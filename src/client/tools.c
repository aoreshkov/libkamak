/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP clients reject tools whose x-mcp-header annotations are
 * invalid: they are removed from the tools/list result. The header parameters
 * of the valid tools are remembered for the Mcp-Param-* headers of tools/call.
 *
 * With validate_structured_content, the output schemas of the listed tools are
 * compiled and remembered too, and tools/call results are checked against them.
 */
#include <string.h>

#include "buf.h"
#include "client_internal.h"

/*
 * Pages remembered at most. A server can lead a client that lists the tools
 * again and again to pages it has not seen, each of which may be as large as a
 * message: the oldest is then forgotten.
 */
#define KAMAK__MAX_TOOL_PAGES 128u

const kamak__ctool *kamak__tools_find(const kamak_client *c, kamak_str name)
{
    for (const kamak__cpage *p = c->tool_pages; p != NULL; p = p->next) {
        for (const kamak__ctool *t = p->tools; t != NULL; t = t->next) {
            if (kamak_str_eq(t->name, name)) {
                return t;
            }
        }
    }
    return NULL;
}

static void drop_page(kamak_client *c, kamak__cpage **at)
{
    kamak__cpage *p = *at;
    *at = p->next;
    c->tool_page_count--;
    for (kamak__ctool *t = p->tools; t != NULL; t = t->next) {
        kamak_schema_free(t->output_schema);
    }
    kamak__arena_destroy(p->arena);
}

void kamak__tools_forget(kamak_client *c)
{
    while (c->tool_pages != NULL) {
        drop_page(c, &c->tool_pages);
    }
}

/* A new page for @p cursor, instead of the one there was. */
static kamak_status add_page(kamak_client *c, kamak_str cursor, kamak__cpage **out)
{
    for (kamak__cpage **pp = &c->tool_pages; *pp != NULL;) {
        if (kamak_str_eq((*pp)->cursor, cursor) ||
            ((*pp)->next == NULL && c->tool_page_count >= KAMAK__MAX_TOOL_PAGES)) {
            drop_page(c, pp);
        } else {
            pp = &(*pp)->next;
        }
    }
    kamak__arena *a = NULL;
    KAMAK__TRY(kamak__arena_create(c->alloc, 1024, 0, &a));
    kamak__cpage *p = kamak__arena_alloc(a, sizeof *p, 0);
    kamak_str copy = kamak__arena_strdup(a, cursor);
    if (p == NULL || copy.ptr == NULL) {
        kamak__arena_destroy(a);
        return KAMAK_ERR_NO_MEMORY;
    }
    *p = (kamak__cpage){a, copy, NULL, c->tool_pages};
    c->tool_pages = p;
    c->tool_page_count++;
    *out = p;
    return KAMAK_OK;
}

static kamak_status remember(kamak__cpage *page, kamak_str name, kamak__hdr_param *params,
                             size_t count, kamak_schema *output_schema)
{
    kamak__ctool *t = kamak__arena_alloc(page->arena, sizeof *t, 0);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->name = kamak__arena_strdup(page->arena, name);
    if (t->name.ptr == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->params = params;
    t->count = count;
    t->output_schema = output_schema;
    t->next = page->tools;
    page->tools = t;
    return KAMAK_OK;
}

/* A copy of the result without the tools marked in drop[]. */
static kamak_status rebuild(kamak_client *c, kamak_client_request *rq, const kamak_json *tools,
                            const bool *drop)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str k;
    kamak_status st = KAMAK_OK;
    (void)kamak_json_obj_iter_init(rq->result, &it);
    while (st == KAMAK_OK && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
        if (v != tools) {
            st = kamak__json_mut_obj_add(b, res, k, kamak_json_mut_copy(b, v));
            continue;
        }
        kamak_json_mut *arr = kamak_json_mut_array(b);
        kamak_json_iter ti;
        const kamak_json *tool;
        size_t i = 0;
        (void)kamak_json_arr_iter_init(tools, &ti);
        while (st == KAMAK_OK && (tool = kamak_json_arr_iter_next(&ti)) != NULL) {
            if (!drop[i++]) {
                st = kamak_json_mut_arr_push(b, arr, kamak_json_mut_copy(b, tool));
            }
        }
        if (st == KAMAK_OK) {
            st = kamak__json_mut_obj_add(b, res, k, arr);
        }
    }
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, res, c->alloc, &text, &len);
    }
    kamak_json_builder_free(b);
    kamak_json_doc *doc = NULL;
    if (st == KAMAK_OK) {
        st = kamak__client_reparse(c, (kamak_str){text, len}, &doc);
    }
    kamak__free(c->alloc, text);
    if (st == KAMAK_OK) {
        kamak_json_doc_free(rq->doc);
        rq->doc = doc;
        rq->result = kamak_json_doc_root(doc);
    }
    return st;
}

/* Compiles the tool's outputSchema, if it has one. One that does not compile is reported and
   left out: the tool's results are then not checked. Fails only for want of memory. */
static kamak_status compile_output_schema(const kamak_client *c, const kamak_json *tool,
                                          kamak_str name, kamak__warnings *w, kamak_schema **out)
{
    *out = NULL;
    const kamak_json *schema = kamak_json_obj_get(tool, KAMAK_STR("outputSchema"));
    if (schema == NULL) {
        return KAMAK_OK;
    }
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st = kamak_schema_compile(schema, &c->schema_opts, c->alloc, out, &err);
    if (st == KAMAK_ERR_NO_MEMORY) {
        return st;
    }
    if (st != KAMAK_OK) {
        kamak__warnings_add(w, c,
                            "a tool's outputSchema does not compile; its results are not checked",
                            name, err.message);
    }
    return KAMAK_OK;
}

kamak_status kamak__tools_filter(kamak_client *c, kamak_client_request *rq, kamak__warnings *w)
{
    const kamak_json *tools = kamak_json_obj_get(rq->result, KAMAK_STR("tools"));
    size_t count = kamak_json_size(tools);
    if (kamak_json_type_of(tools) != KAMAK_JSON_ARRAY) {
        return KAMAK_OK;
    }
    kamak_str cursor = {NULL, 0};
    if (kamak_json_get_string(
            kamak_json_obj_get(kamak_json_doc_root(rq->params_doc), KAMAK_STR("cursor")),
            &cursor) != KAMAK_OK) {
        /* A first page starts a new snapshot of the tool list. Its other pages are fetched
           again too: one from the cache would not say what its tools need. */
        cursor = KAMAK_STR("");
        kamak__tools_forget(c);
        kamak__cache_drop(c, KAMAK_STR(KAMAK_METHOD_TOOLS_LIST), KAMAK_STR(""));
    }
    bool headers = c->http && !rq->legacy;
    kamak__cpage *page = NULL;
    KAMAK__TRY(add_page(c, cursor, &page));
    if (count == 0) {
        return KAMAK_OK;
    }
    bool *drop = kamak__calloc(c->alloc, count, sizeof *drop);
    if (drop == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st = KAMAK_OK;
    bool any = false;
    kamak_json_iter it;
    const kamak_json *tool;
    size_t i = 0;
    (void)kamak_json_arr_iter_init(tools, &it);
    while (st == KAMAK_OK && (tool = kamak_json_arr_iter_next(&it)) != NULL) {
        kamak_str name = {NULL, 0};
        if (kamak_json_get_string(kamak_json_obj_get(tool, KAMAK_STR("name")), &name) != KAMAK_OK) {
            name = (kamak_str){NULL, 0};
        }
        kamak__hdr_param *params = NULL;
        size_t n = 0;
        const char *reason = NULL;
        if (headers) {
            st = kamak__xhdr_collect(c->alloc, page->arena,
                                     kamak_json_obj_get(tool, KAMAK_STR("inputSchema")), &params,
                                     &n, &reason);
        }
        if (st == KAMAK_ERR_INVALID_ARGUMENT) {
            kamak__warnings_add(w, c, "excluded a tool with an invalid x-mcp-header", name, reason);
            drop[i] = true;
            any = true;
            st = KAMAK_OK;
        } else if (st == KAMAK_OK && name.ptr != NULL) {
            kamak_schema *schema = NULL;
            if (c->o.validate_structured_content) {
                st = compile_output_schema(c, tool, name, w, &schema);
            }
            if (st == KAMAK_OK) {
                st = remember(page, name, params, n, schema);
            }
            if (st != KAMAK_OK) {
                kamak_schema_free(schema);
            }
        }
        i++;
    }
    if (st == KAMAK_OK && any) {
        st = rebuild(c, rq, tools, drop);
    }
    kamak__free(c->alloc, drop);
    return st;
}

/* The most violations reported to on_warning for one result. */
#define KAMAK__MAX_RESULT_PROBLEMS 16

typedef struct result_report {
    const kamak_client *c;
    kamak_str tool;
    size_t count;
    kamak__warnings *warnings; /* reported when the schema is no longer in use */
} result_report;

static void on_result_violation(void *user, kamak_str where, kamak_str message)
{
    result_report *r = user;
    if (r->count++ >= KAMAK__MAX_RESULT_PROBLEMS || r->c->o.on_warning == NULL) {
        return;
    }
    kamak__buf b;
    kamak__buf_init(&b, r->c->alloc, 0);
    kamak_str intro = KAMAK_STR("structuredContent");
    kamak_status st = kamak__buf_append(&b, intro.ptr, intro.len);
    if (st == KAMAK_OK) {
        size_t shown = kamak__utf8_cut(where, KAMAK__POINTER_SHOWN);
        st = kamak__buf_append(&b, where.ptr, shown);
        if (st == KAMAK_OK && shown < where.len) {
            st = kamak__buf_append(&b, "...", 3);
        }
    }
    if (st == KAMAK_OK) {
        st = kamak__buf_append(&b, ": ", 2);
    }
    if (st == KAMAK_OK) {
        st = kamak__buf_append(&b, message.ptr, message.len);
    }
    kamak__warnings_add(r->warnings, r->c, "a tool result does not match its outputSchema", r->tool,
                        st == KAMAK_OK ? b.data : NULL);
    kamak__buf_dispose(&b);
}

kamak_status kamak__tools_check_result(kamak_client *c, kamak_client_request *rq)
{
    const kamak__ctool *t = kamak__tools_find(c, rq->name);
    const kamak_json *res = rq->result;
    if (t == NULL || t->output_schema == NULL || kamak_json_type_of(res) != KAMAK_JSON_OBJECT) {
        return KAMAK_OK;
    }
    kamak_str type;
    const kamak_json *rt = kamak_json_obj_get(res, KAMAK_STR("resultType"));
    if (rt != NULL && (kamak_json_get_string(rt, &type) != KAMAK_OK ||
                       !kamak_str_eq(type, KAMAK_STR(KAMAK_RESULT_TYPE_COMPLETE)))) {
        return KAMAK_OK; /* a task the application follows itself */
    }
    bool is_error = false;
    if (kamak_json_get_bool(kamak_json_obj_get(res, KAMAK_STR("isError")), &is_error) == KAMAK_OK &&
        is_error) {
        return KAMAK_OK;
    }
    const kamak_json *sc = kamak_json_obj_get(res, KAMAK_STR("structuredContent"));
    if (sc == NULL) {
        kamak__client_warn(c, "a tool result does not match its outputSchema", rq->name,
                           "structuredContent is missing");
        return KAMAK_ERR_SCHEMA_VIOLATION;
    }
    kamak__warnings warnings;
    kamak__warnings_init(&warnings, c);
    result_report r = {c, rq->name, 0, &warnings};
    kamak_status st = kamak_schema_validate(t->output_schema, sc, on_result_violation, &r);
    if (st == KAMAK_ERR_LIMIT_EXCEEDED) {
        kamak__warnings_add(&warnings, c, "a tool result does not match its outputSchema", rq->name,
                            "structuredContent is too deeply nested or too complex to check");
        st = KAMAK_ERR_SCHEMA_VIOLATION;
    }
    kamak__warnings_flush(&warnings, c); /* may forget the tool and its schema */
    return st;
}
