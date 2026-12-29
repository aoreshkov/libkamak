/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Extension points: extensions and custom methods (SEP-3371).
 *
 * Both are registered before the server starts and fixed afterwards, so
 * requests read the lists without a lock. They live in the server's arena.
 * What an extension depends on is checked at start, when registration is
 * complete; that makes the order of registration irrelevant.
 */
#include "kamak/protocol.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool ascii_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool ascii_alnum(unsigned char c)
{
    return ascii_alpha(c) || (c >= '0' && c <= '9');
}

/* `prefix/name` with the syntax of `_meta` keys: the prefix is labels separated by dots, each
   starting with a letter, ending with a letter or digit and holding hyphens in between; the name
   starts and ends with a letter or digit and holds `-`, `_` and `.` in between. */
static bool extension_id_ok(kamak_str id)
{
    const char *slash = id.ptr != NULL ? memchr(id.ptr, '/', id.len) : NULL;
    if (slash == NULL) {
        return false;
    }
    size_t plen = (size_t)(slash - id.ptr);
    unsigned char prev = '.';
    for (size_t i = 0; i < plen; i++) {
        unsigned char c = (unsigned char)id.ptr[i];
        if (prev == '.' ? !ascii_alpha(c) : !(ascii_alnum(c) || c == '-' || c == '.')) {
            return false;
        }
        if (c == '.' && prev == '-') {
            return false;
        }
        prev = c;
    }
    if (!ascii_alnum(prev)) {
        return false; /* an empty prefix, or one ending with a dot or hyphen */
    }
    const char *name = slash + 1;
    size_t nlen = id.len - plen - 1;
    if (nlen == 0 || !ascii_alnum((unsigned char)name[0]) ||
        !ascii_alnum((unsigned char)name[nlen - 1])) {
        return false;
    }
    for (size_t i = 0; i < nlen; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(ascii_alnum(c) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

/* Visible ASCII only, so that the name fits the Mcp-Method header. `rpc.` is JSON-RPC's. */
static bool method_name_ok(kamak_str s)
{
    if (s.ptr == NULL || s.len == 0 || (s.len >= 4 && memcmp(s.ptr, "rpc.", 4) == 0)) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] <= 0x20 || s.ptr[i] >= 0x7f) {
            return false;
        }
    }
    return true;
}

/* The methods of every revision and of the Tasks extension, in both directions. */
static bool protocol_method(kamak_str name)
{
    static const char *const names[] = {
        KAMAK_METHOD_SERVER_DISCOVER,
        KAMAK_METHOD_SUBSCRIPTIONS_LISTEN,
        KAMAK_METHOD_TOOLS_LIST,
        KAMAK_METHOD_TOOLS_CALL,
        KAMAK_METHOD_RESOURCES_LIST,
        KAMAK_METHOD_RESOURCES_READ,
        KAMAK_METHOD_RESOURCES_TEMPLATES_LIST,
        KAMAK_METHOD_PROMPTS_LIST,
        KAMAK_METHOD_PROMPTS_GET,
        KAMAK_METHOD_COMPLETION_COMPLETE,
        KAMAK_METHOD_INITIALIZE,
        KAMAK_METHOD_PING,
        KAMAK_METHOD_LOGGING_SET_LEVEL,
        KAMAK_METHOD_RESOURCES_SUBSCRIBE,
        KAMAK_METHOD_RESOURCES_UNSUBSCRIBE,
        KAMAK_METHOD_TASKS_GET,
        KAMAK_METHOD_TASKS_UPDATE,
        KAMAK_METHOD_TASKS_CANCEL,
        "tasks/list",   /* 2025-11-25 */
        "tasks/result", /* 2025-11-25 */
        KAMAK_METHOD_ELICITATION_CREATE,
        KAMAK_METHOD_SAMPLING_CREATE_MESSAGE,
        KAMAK_METHOD_ROOTS_LIST,
        KAMAK_NOTIFICATION_CANCELLED,
        KAMAK_NOTIFICATION_PROGRESS,
        KAMAK_NOTIFICATION_MESSAGE,
        KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED,
        KAMAK_NOTIFICATION_PROMPTS_LIST_CHANGED,
        KAMAK_NOTIFICATION_RESOURCES_LIST_CHANGED,
        KAMAK_NOTIFICATION_RESOURCES_UPDATED,
        KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED,
        KAMAK_NOTIFICATION_TASKS,
        "notifications/tasks/status", /* 2025-11-25 */
        KAMAK_NOTIFICATION_INITIALIZED,
        KAMAK_NOTIFICATION_ROOTS_LIST_CHANGED,
        KAMAK_NOTIFICATION_ELICITATION_COMPLETE,
    };
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(names); i++) {
        if (kamak_str_eq(name, kamak_str_from_cstr(names[i]))) {
            return true;
        }
    }
    return false;
}

static bool is_tasks_extension(kamak_str id)
{
    return kamak_str_eq(id, KAMAK_STR(KAMAK_EXTENSION_TASKS));
}

static const kamak__ext *ext_find(const kamak_server *srv, kamak_str id)
{
    for (const kamak__ext *x = srv->exts; x != NULL; x = x->next) {
        if (kamak_str_eq(x->id, id)) {
            return x;
        }
    }
    return NULL;
}

void kamak__server_warn(const kamak_server *srv, const kamak_str *parts, size_t n)
{
    if (srv->opts.on_warning == NULL) {
        return;
    }
    kamak__buf b;
    kamak__buf_init(&b, srv->alloc, 0);
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; i < n && st == KAMAK_OK; i++) {
        st = parts[i].ptr != NULL ? kamak__buf_append(&b, parts[i].ptr, parts[i].len) : KAMAK_OK;
    }
    srv->opts.on_warning(srv->opts.warning_user, st == KAMAK_OK && b.data != NULL
                                                     ? (kamak_str){b.data, b.len}
                                                     : KAMAK_STR("out of memory for a warning"));
    kamak__buf_dispose(&b);
}

/* ------------------------------------------------------------------------- */
/* Extensions                                                                */
/* ------------------------------------------------------------------------- */

#define ALL_FEATURES                                                                               \
    ((unsigned)(KAMAK_FEATURE_TOOLS | KAMAK_FEATURE_PROMPTS | KAMAK_FEATURE_RESOURCES |            \
                KAMAK_FEATURE_COMPLETION | KAMAK_FEATURE_TASKS))

/* Copies def into a new extension that is not listed yet. */
static kamak_status ext_new(kamak_server *srv, const kamak_extension_def *def, kamak__ext **out)
{
    kamak__arena *a = srv->arena;
    kamak__ext *x = kamak__arena_alloc(a, sizeof *x, 0);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memset(x, 0, sizeof *x);
    x->needs = def->needs;
    x->destroy = def->destroy;
    x->user = def->user;
    x->id = kamak__arena_strdup(a, def->id);
    if (x->id.ptr == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (def->depends_on_count != 0) {
        x->depends_on = kamak__arena_alloc_n(a, def->depends_on_count, sizeof *x->depends_on);
        if (x->depends_on == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        for (size_t i = 0; i < def->depends_on_count; i++) {
            x->depends_on[i] = kamak__arena_strdup(a, def->depends_on[i]);
            if (x->depends_on[i].ptr == NULL) {
                return KAMAK_ERR_NO_MEMORY;
            }
        }
        x->depends_on_count = def->depends_on_count;
    }
    if (def->settings.len != 0) {
        KAMAK__TRY(kamak_json_parse(def->settings.ptr, def->settings.len, NULL, srv->alloc,
                                    &x->settings, NULL));
        if (kamak_json_type_of(kamak_json_doc_root(x->settings)) != KAMAK_JSON_OBJECT) {
            kamak_json_doc_free(x->settings);
            return KAMAK_ERR_TYPE_MISMATCH;
        }
    }
    *out = x;
    return KAMAK_OK;
}

kamak_status kamak_server_add_extension(kamak_server *srv, const kamak_extension_def *def)
{
    if (srv == NULL || kamak__atomic_load(&srv->started) != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(def, kamak_extension_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_extension_def);
    }
    kamak_extension_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!extension_id_ok(d.id) || (d.settings.ptr == NULL && d.settings.len != 0) ||
        (d.needs & ~ALL_FEATURES) != 0 || (d.depends_on == NULL && d.depends_on_count != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < d.depends_on_count; i++) {
        if (!extension_id_ok(d.depends_on[i])) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    if (is_tasks_extension(d.id) || ext_find(srv, d.id) != NULL) {
        return KAMAK_ERR_DUPLICATE_KEY;
    }
    kamak__ext *x = NULL;
    KAMAK__TRY(ext_new(srv, &d, &x));
    /* Listed before its setup, which registers methods in its name. */
    x->prev = srv->last_ext;
    if (srv->last_ext != NULL) {
        srv->last_ext->next = x;
    } else {
        srv->exts = x;
    }
    srv->last_ext = x;
    if (d.setup == NULL) {
        return KAMAK_OK;
    }
    srv->setups++;
    kamak_status st = d.setup(srv, d.user);
    srv->setups--;
    if (st != KAMAK_OK) {
        x->failed = true;
        if (srv->setup_status == KAMAK_OK) {
            srv->setup_status = st;
        }
        const kamak_str parts[] = {KAMAK_STR("extension "), x->id, KAMAK_STR(": setup failed: "),
                                   kamak_str_from_cstr(kamak_status_str(st))};
        kamak__server_warn(srv, parts, KAMAK__ARRAY_LEN(parts));
    }
    return st;
}

bool kamak_server_has_extension(const kamak_server *srv, kamak_str id)
{
    if (srv == NULL) {
        return false;
    }
    if (is_tasks_extension(id)) {
        return srv->tasks_enabled;
    }
    const kamak__ext *x = ext_find(srv, id);
    return x != NULL && !x->failed;
}

kamak_status kamak__exts_declare(const kamak_server *srv, kamak_json_builder *b, kamak_json_mut *x)
{
    for (const kamak__ext *e = srv->exts; e != NULL; e = e->next) {
        KAMAK__TRY(kamak_json_mut_obj_put(
            b, x, e->id,
            e->settings != NULL ? kamak_json_mut_copy(b, kamak_json_doc_root(e->settings))
                                : kamak_json_mut_object(b)));
    }
    return KAMAK_OK;
}

kamak_status kamak__exts_check(const kamak_server *srv, const kamak__catalog *c,
                               const kamak__ext **ext, kamak_str *what)
{
    const struct {
        unsigned bit;
        bool on;
        kamak_str name;
    } features[] = {
        {KAMAK_FEATURE_TOOLS, kamak__catalog_has_tools(srv, c), KAMAK_STR("tools")},
        {KAMAK_FEATURE_PROMPTS, kamak__catalog_has_prompts(srv, c), KAMAK_STR("prompts")},
        {KAMAK_FEATURE_RESOURCES, kamak__catalog_has_resources(srv, c), KAMAK_STR("resources")},
        {KAMAK_FEATURE_COMPLETION, srv->completion_fn != NULL, KAMAK_STR("completions")},
        {KAMAK_FEATURE_TASKS, srv->tasks_enabled, KAMAK_STR(KAMAK_EXTENSION_TASKS)},
    };
    for (const kamak__ext *x = srv->exts; x != NULL; x = x->next) {
        *ext = x;
        for (size_t i = 0; i < KAMAK__ARRAY_LEN(features); i++) {
            if ((x->needs & features[i].bit) != 0 && !features[i].on) {
                *what = features[i].name;
                return KAMAK_ERR_NOT_FOUND;
            }
        }
        for (size_t i = 0; i < x->depends_on_count; i++) {
            if (!kamak_server_has_extension(srv, x->depends_on[i])) {
                *what = x->depends_on[i];
                return KAMAK_ERR_NOT_FOUND;
            }
        }
    }
    return KAMAK_OK;
}

void kamak__exts_destroy(kamak_server *srv)
{
    for (kamak__custom *m = srv->customs; m != NULL; m = m->next) {
        kamak_schema_free(m->params_schema);
        kamak_schema_free(m->result_schema);
    }
    for (kamak__ext *x = srv->last_ext; x != NULL; x = x->prev) {
        kamak_json_doc_free(x->settings);
        if (x->destroy != NULL && !x->failed) {
            x->destroy(x->user);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Custom methods                                                            */
/* ------------------------------------------------------------------------- */

const kamak__custom *kamak__custom_find(const kamak_server *srv, kamak_str name)
{
    for (const kamak__custom *m = srv->customs; m != NULL; m = m->next) {
        if (kamak_str_eq(m->name, name)) {
            return m;
        }
    }
    return NULL;
}

static kamak_status compile_schema(kamak_server *srv, kamak_str text,
                                   const kamak_schema_options *options, kamak_schema **out)
{
    if (text.len == 0) {
        return KAMAK_OK;
    }
    kamak_json_doc *doc = NULL;
    KAMAK__TRY(kamak_json_parse(text.ptr, text.len, NULL, srv->alloc, &doc, NULL));
    kamak_status st =
        kamak_schema_compile(kamak_json_doc_root(doc), options, srv->alloc, out, NULL);
    kamak_json_doc_free(doc);
    return st;
}

kamak_status kamak_server_add_method(kamak_server *srv, const kamak_method_def *def)
{
    if (srv == NULL || kamak__atomic_load(&srv->started) != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(def, kamak_method_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_method_def);
    }
    kamak_method_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    bool request = d.kind == KAMAK_METHOD_REQUEST;
    if ((!request && d.kind != KAMAK_METHOD_NOTIFICATION) || !method_name_ok(d.name) ||
        (d.extension.ptr == NULL && d.extension.len != 0) ||
        (d.params_schema.ptr == NULL && d.params_schema.len != 0) ||
        (d.result_schema.ptr == NULL && d.result_schema.len != 0) || (request && d.fn == NULL) ||
        (!request && (d.result_schema.len != 0 || d.require_client)) ||
        (d.require_client && d.extension.len == 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (d.extension.len != 0 && !kamak_server_has_extension(srv, d.extension)) {
        return KAMAK_ERR_NOT_FOUND;
    }
    if (protocol_method(d.name) || kamak__custom_find(srv, d.name) != NULL) {
        return KAMAK_ERR_DUPLICATE_KEY;
    }
    if (d.params_schema.len != 0 && srv->empty_args == NULL) {
        KAMAK__TRY(kamak_json_parse("{}", 2, NULL, srv->alloc, &srv->empty_args, NULL));
    }
    kamak__custom *m = kamak__arena_alloc(srv->arena, sizeof *m, 0);
    if (m == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memset(m, 0, sizeof *m);
    m->kind = d.kind;
    m->require_client = d.require_client;
    m->fn = d.fn;
    m->user = d.user;
    m->name = kamak__arena_strdup(srv->arena, d.name);
    m->extension = kamak__arena_strdup(srv->arena, d.extension);
    if (m->name.ptr == NULL || m->extension.ptr == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st = compile_schema(srv, d.params_schema, d.schema_options, &m->params_schema);
    if (st == KAMAK_OK) {
        st = compile_schema(srv, d.result_schema, d.schema_options, &m->result_schema);
    }
    if (st != KAMAK_OK) {
        kamak_schema_free(m->params_schema);
        return st;
    }
    m->next = srv->customs;
    srv->customs = m;
    return KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Checking values against schemas                                           */
/* ------------------------------------------------------------------------- */

/* The most violations listed in one message. */
#define KAMAK__MAX_VIOLATIONS 16

typedef struct violations {
    kamak__buf *text;
    kamak_str label;
    size_t count;
    kamak_status st;
} violations;

static void append_str(violations *v, kamak_str s)
{
    if (v->st == KAMAK_OK && s.len != 0) {
        v->st = kamak__buf_append(v->text, s.ptr, s.len);
    }
}

static void on_violation(void *user, kamak_str where, kamak_str message)
{
    violations *v = user;
    if (v->count++ >= KAMAK__MAX_VIOLATIONS) {
        return;
    }
    append_str(v, KAMAK_STR("\n"));
    append_str(v, v->label);
    size_t shown = kamak__utf8_cut(where, KAMAK__POINTER_SHOWN);
    append_str(v, (kamak_str){where.ptr, shown});
    append_str(v, shown < where.len ? KAMAK_STR("...: ") : KAMAK_STR(": "));
    append_str(v, message);
}

/* Appends the decimal digits of n. */
static void append_size(violations *v, size_t n)
{
    char digits[24];
    size_t i = sizeof digits;
    do {
        digits[--i] = (char)('0' + n % 10);
        n /= 10;
    } while (n != 0);
    append_str(v, (kamak_str){digits + i, sizeof digits - i});
}

kamak_status kamak__schema_check(const kamak_schema *schema, const kamak_json *value,
                                 kamak_str label, kamak__buf *msg)
{
    violations v = {msg, label, 0, KAMAK_OK};
    kamak_status st = kamak_schema_validate(schema, value, on_violation, &v);
    if (st != KAMAK_ERR_SCHEMA_VIOLATION && st != KAMAK_ERR_LIMIT_EXCEEDED) {
        return st;
    }
    if (v.count > KAMAK__MAX_VIOLATIONS) {
        append_str(&v, KAMAK_STR("\nand "));
        append_size(&v, v.count - KAMAK__MAX_VIOLATIONS);
        append_str(&v, KAMAK_STR(" more"));
    } else if (v.count == 0) {
        /* a limit stopped validation before any violation was found */
        append_str(&v, KAMAK_STR("\n"));
        append_str(&v, label);
        append_str(&v, KAMAK_STR(": too deeply nested or too complex to check"));
    }
    return v.st == KAMAK_OK ? KAMAK_ERR_SCHEMA_VIOLATION : v.st;
}

kamak_status kamak__params_check(const kamak_server *srv, const kamak_schema *schema,
                                 const kamak_json *params, kamak__buf *msg)
{
    const kamak_str label = KAMAK_STR("params");
    if (schema == NULL) {
        return KAMAK_OK;
    }
    if (params == NULL) {
        return kamak__schema_check(schema, kamak_json_doc_root(srv->empty_args), label, msg);
    }
    if (kamak_json_obj_get(params, KAMAK_STR("_meta")) == NULL) {
        return kamak__schema_check(schema, params, label, msg);
    }
    kamak_json_doc *own = NULL;
    KAMAK__TRY(kamak__json_without(params, KAMAK_STR("_meta"), srv->alloc, &own));
    kamak_status st = kamak__schema_check(schema, kamak_json_doc_root(own), label, msg);
    kamak_json_doc_free(own);
    return st;
}
