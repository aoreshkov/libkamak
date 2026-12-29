/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The OAuth client: its parsers, and the whole flow over loopback against the
 * library's own resource server and a minimal authorization server.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "crypto.h"
#include "kamak/client.h"
#include "kamak/http.h"
#include "kamak/http_client.h"
#include "kamak/oauth.h"
#include "kamak/server.h"
#include "oauth_internal.h"
#include "sys.h"
#include "utest.h"

#if !defined(_WIN32)
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

/* ---- Parsers -------------------------------------------------------------------------- */

static bool view_is(kamak_str v, const char *want)
{
    return kamak_str_eq(v, kamak_str_from_cstr(want));
}

UTEST(oauth, parses_bearer_challenges)
{
    kamak__bearer_challenge ch;
    kamak__oauth_parse_challenge(
        KAMAK_STR("Bearer resource_metadata=\"https://a.example/.well-known/x\", scope=\"a b\""),
        &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_TRUE(view_is(ch.resource_metadata, "https://a.example/.well-known/x"));
    EXPECT_TRUE(view_is(ch.scope, "a b"));
    EXPECT_EQ((size_t)0, ch.error.len);

    /* Another scheme first (with token68), case-insensitive names, a token value. */
    kamak__oauth_parse_challenge(
        KAMAK_STR("Basic YWxhZGRpbjpvcGVuc2VzYW1l==, bearer Error=insufficient_scope ,SCOPE=\"x\""),
        &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_TRUE(view_is(ch.error, "insufficient_scope"));
    EXPECT_TRUE(view_is(ch.scope, "x"));

    /* Parameters of a later challenge are not the Bearer one's. */
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer realm=\"r\", DPoP scope=\"other\""), &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_EQ((size_t)0, ch.scope.len);

    /* An escaped value is ignored; the first occurrence wins. */
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer scope=\"a\\\"b\", scope=\"c\", scope=\"d\""),
                                 &ch);
    EXPECT_TRUE(view_is(ch.scope, "c"));

    kamak__oauth_parse_challenge(KAMAK_STR("Basic realm=\"x\""), &ch);
    EXPECT_FALSE(ch.found);
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer scope=\"unterminated"), &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_EQ((size_t)0, ch.scope.len);
    kamak__oauth_parse_challenge(KAMAK_STR(""), &ch);
    EXPECT_FALSE(ch.found);
}

UTEST(oauth, resource_must_name_the_server)
{
    static const struct {
        const char *resource, *server;
        bool ok;
    } cases[] = {
        {"https://a.example/mcp", "https://a.example/mcp", true},
        {"https://a.example", "https://a.example/mcp", true},
        {"https://a.example/", "https://a.example/mcp", true},
        {"HTTPS://A.EXAMPLE:443/mcp", "https://a.example/mcp", true},
        {"https://a.example/mcp", "https://a.example/mcp/sub", true},
        {"https://a.example/mc", "https://a.example/mcp", false},
        {"https://a.example/mcp/sub", "https://a.example/mcp", false},
        {"https://evil.example/mcp", "https://a.example/mcp", false},
        {"http://a.example/mcp", "https://a.example/mcp", false},
        {"https://a.example:8443/mcp", "https://a.example/mcp", false},
        {"https://a.example/mcp#f", "https://a.example/mcp", false},
        {"https://a.example/mcp?t=1", "https://a.example/mcp", false},
        {"https://a.example/mcp?t=1", "https://a.example/mcp?t=1", true},
        {"https://u@a.example/mcp", "https://a.example/mcp", false},
        {"mcp", "https://a.example/mcp", false},
        {"https://[2001:db8::1]/mcp", "https://[2001:DB8::1]:443/mcp", true},
        {"https://[2001:db8::1/mcp", "https://[2001:db8::1/mcp", false},
        {"https://[2001:db8::1]x/mcp", "https://[2001:db8::1]x/mcp", false},
        {"https://a.example:/mcp", "https://a.example:/mcp", false},
        {"https://a.example:0/mcp", "https://a.example:0/mcp", false},
        {"https://a.example:65536/mcp", "https://a.example:65536/mcp", false},
        {"https://a.example:100443/mcp", "https://a.example:100443/mcp", false},
        {"https://a.example:44x/mcp", "https://a.example:44x/mcp", false},
        {"https:a.example/mcp", "https:a.example/mcp", false},
        {"https:///mcp", "https:///mcp", false},
        {"https://a.example/m cp", "https://a.example/m cp", false},
        {"https://a.example/m\xc3\xa9", "https://a.example/m\xc3\xa9", false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EXPECT_EQ(cases[i].ok, kamak__oauth_resource_covers(kamak_str_from_cstr(cases[i].resource),
                                                            kamak_str_from_cstr(cases[i].server)));
    }
}

#if !KAMAK_HAS_HTTP_CLIENT

UTEST(oauth, unavailable_without_libcurl)
{
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    kamak_oauth_client *oc = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_create(&o, &oc));
}

#else

/* ---- A minimal authorization server ----------------------------------------------------- */

#  if defined(_WIN32)
typedef SOCKET tsock;
#    define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
#  else
typedef int tsock;
#    define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
#  endif

typedef struct as_state {
    tsock listener;
    uint16_t port;
    atomic_int stop;
    atomic_int registrations;
    atomic_int code_grants;
    atomic_int refresh_grants;
    atomic_int bad_requests; /* token requests without PKCE or resource */
} as_state;

static as_state g_as;
static char g_resource[96]; /* the MCP server's resource identifier */

/* The code_challenge of the last authorization request, published by g_challenge_seq. */
static char g_challenge[64];
static atomic_int g_challenge_seq;
static atomic_int g_as_no_rfc9207; /* the authorization server does not advertise iss */

static void save_challenge(const char *challenge)
{
    (void)snprintf(g_challenge, sizeof g_challenge, "%s", challenge);
    atomic_fetch_add(&g_challenge_seq, 1);
}

/* Whether the form in @p req has a code_verifier whose S256 is the saved challenge (RFC 7636). */
static bool pkce_ok(const char *req)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char *body = strstr(req, "\r\n\r\n");
    const char *v = body != NULL ? strstr(body, "code_verifier=") : NULL;
    if (v == NULL || atomic_load(&g_challenge_seq) == 0) {
        return false;
    }
    v += 14;
    uint8_t h[KAMAK__SHA256_BYTES];
    kamak__sha256(v, strcspn(v, "&"), h);
    char want[48];
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < sizeof h; i++) {
        acc = (acc << 8) | h[i];
        for (bits += 8; bits >= 6; bits -= 6) {
            want[n++] = b64[(acc >> (bits - 6)) & 63];
        }
    }
    if (bits > 0) {
        want[n++] = b64[(acc << (6 - bits)) & 63];
    }
    want[n] = '\0';
    return strcmp(want, g_challenge) == 0;
}

static tsock listen_loopback(uint16_t *port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0 ||
        getsockname(s, (struct sockaddr *)&a, &len) != 0) {
        tclose(s);
        return TBAD;
    }
    *port = ntohs(a.sin_port);
    return s;
}

/* Wakes the accept() of serve_as() so that it sees the stop flag. */
static void wake(uint16_t port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)connect(s, (struct sockaddr *)&a, sizeof a);
    tclose(s);
}

static void reply(tsock s, int status, const char *json)
{
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d X\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                     status, strlen(json));
    (void)send(s, head, n, 0);
    (void)send(s, json, (int)strlen(json), 0);
}

/* Reads one request (head and Content-Length body) into buf. */
static bool read_request(tsock s, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    char *body = NULL;
    size_t want = 0;
    for (;;) {
        if (body == NULL && (body = strstr(buf, "\r\n\r\n")) != NULL) {
            body += 4;
            const char *cl = strstr(buf, "Content-Length: ");
            want = cl != NULL ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
        }
        if (body != NULL && len - (size_t)(body - buf) >= want) {
            return true;
        }
        if (len + 1 >= cap) {
            return false;
        }
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            return false;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
}

static void serve_as(void *arg)
{
    (void)arg;
    static char req[8192];
    char json[1024];
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_as.port);
    while (!atomic_load(&g_as.stop)) {
        tsock s = accept(g_as.listener, NULL, NULL);
        if (s == TBAD) {
            break;
        }
        if (atomic_load(&g_as.stop) || !read_request(s, req, sizeof req)) {
            tclose(s);
            continue;
        }
        if (strncmp(req, "GET /.well-known/oauth-authorization-server ", 44) == 0) {
            (void)snprintf(json, sizeof json,
                           "{\"issuer\":\"%s\",\"authorization_endpoint\":\"%s/authorize\","
                           "\"token_endpoint\":\"%s/token\",\"registration_endpoint\":\"%s/"
                           "register\",\"code_challenge_methods_supported\":[\"S256\"],"
                           "\"token_endpoint_auth_methods_supported\":[\"none\"]%s}",
                           issuer, issuer, issuer, issuer,
                           atomic_load(&g_as_no_rfc9207) != 0
                               ? ""
                               : ",\"authorization_response_iss_parameter_supported\":true");
            reply(s, 200, json);
        } else if (strncmp(req, "POST /register ", 15) == 0) {
            atomic_fetch_add(&g_as.registrations, 1);
            reply(s, 201, "{\"client_id\":\"dyn-1\",\"token_endpoint_auth_method\":\"none\"}");
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=authorization_code") != NULL) {
            if (strstr(req, "code=the-code") == NULL || !pkce_ok(req) ||
                strstr(req, "client_id=dyn-1") == NULL || strstr(req, "resource=") == NULL) {
                atomic_fetch_add(&g_as.bad_requests, 1);
                reply(s, 400, "{\"error\":\"invalid_grant\"}");
            } else if (atomic_fetch_add(&g_as.code_grants, 1) == 0) {
                reply(s, 200,
                      "{\"access_token\":\"tok-1\",\"token_type\":\"Bearer\","
                      "\"refresh_token\":\"ref-1\",\"expires_in\":3600}");
            } else {
                reply(s, 200, "{\"access_token\":\"tok-3\",\"token_type\":\"Bearer\"}");
            }
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=refresh_token&refresh_token=ref-1") != NULL) {
            atomic_fetch_add(&g_as.refresh_grants, 1);
            reply(s, 200, "{\"access_token\":\"tok-2\",\"token_type\":\"bearer\"}");
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "refresh_token=ref-busy") != NULL) {
            reply(s, 503, "{}"); /* a transient failure */
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=refresh_token") != NULL) {
            reply(s, 400, "{\"error\":\"invalid_grant\"}");
        } else {
            reply(s, 404, "{\"error\":\"not_found\"}");
        }
        tclose(s);
    }
}

/* ---- The protected MCP server ------------------------------------------------------------ */

static atomic_int g_revoked;    /* tok-1 no longer accepted */
static atomic_int g_refuse_all; /* no token accepted */

static kamak_status verify(void *ctx, kamak_str token, kamak_auth_grant *g)
{
    (void)ctx;
    const char *scopes = NULL;
    if (atomic_load(&g_refuse_all)) {
        scopes = NULL;
    } else if (kamak_str_eq(token, KAMAK_STR("tok-1")) && !atomic_load(&g_revoked)) {
        scopes = "mcp:tools";
    } else if (kamak_str_eq(token, KAMAK_STR("tok-2"))) {
        scopes = "mcp:tools";
    } else if (kamak_str_eq(token, KAMAK_STR("tok-3"))) {
        scopes = "mcp:tools mcp:admin";
    }
    if (scopes == NULL) {
        return KAMAK_ERR_NOT_FOUND;
    }
    if (kamak_auth_grant_set_subject(g, KAMAK_STR("alice")) != KAMAK_OK ||
        kamak_auth_grant_add_audience(g, kamak_str_from_cstr(g_resource)) != KAMAK_OK ||
        kamak_auth_grant_add_scopes(g, kamak_str_from_cstr(scopes)) != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    return KAMAK_OK;
}

static kamak_status op_scopes(void *ctx, kamak_str method, kamak_str name, const kamak_str **scopes,
                              size_t *count)
{
    (void)ctx;
    static const kamak_str admin[] = {KAMAK_STR_INIT("mcp:admin")};
    if (kamak_str_eq(method, KAMAK_STR("tools/call")) && kamak_str_eq(name, KAMAK_STR("admin"))) {
        *scopes = admin;
        *count = 1;
    }
    return KAMAK_OK;
}

static kamak_status h_whoami(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, kamak_call_principal(call));
}

static kamak_status h_admin(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, kamak_call_has_scope(call, KAMAK_STR("mcp:admin"))
                                         ? KAMAK_STR("admin")
                                         : KAMAK_STR("not admin"));
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("protected");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("whoami");
    t.fn = h_whoami;
    kamak_status st = kamak_server_add_tool(srv, &t);
    t.name = KAMAK_STR("admin");
    t.fn = h_admin;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &t);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static void run_server(void *arg)
{
    if (kamak_http_server_run(arg) != KAMAK_OK) {
        return;
    }
}

/* ---- The client side ----------------------------------------------------------------------- */

static int g_authorizations;
static char g_last_scope[128];
static kamak_status g_authorize_result;
static kamak_client_request *g_drop;  /* set: approve() cancels and frees this request */
static kamak_oauth_client *g_reenter; /* set: approve() calls back into this client */
static kamak_status g_reenter_status;

/* How approve() spoils its redirect or the PKCE exchange that follows, to test the checks. */
typedef enum {
    SPOIL_NONE,
    SPOIL_STATE,       /* a state from another flow */
    SPOIL_STATE_TWICE, /* the right state, and a second one */
    SPOIL_ISS,         /* an iss naming another issuer */
    SPOIL_NO_ISS,      /* no iss */
    SPOIL_CHALLENGE,   /* the authorization server keeps a different challenge */
} spoil_mode;
static spoil_mode g_spoil;

/* The value of query parameter @p name in @p url (still percent-encoded). */
static bool query_param(const char *url, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = strchr(url, '?'); p != NULL; p = strchr(p + 1, '&')) {
        if (strncmp(p + 1, name, nl) == 0 && p[1 + nl] == '=') {
            size_t vl = strcspn(p + 2 + nl, "&#");
            if (vl >= cap) {
                return false;
            }
            memcpy(out, p + 2 + nl, vl);
            out[vl] = '\0';
            return true;
        }
    }
    return false;
}

/* The user approves at once: the authorization server's redirect, built here. */
static kamak_status approve(void *user, const char *url, const char *redirect_uri, char *out,
                            size_t cap)
{
    (void)user;
    g_authorizations++;
    char state[64], method[16], resource[128];
    if (!query_param(url, "state", state, sizeof state) ||
        !query_param(url, "code_challenge_method", method, sizeof method) ||
        strcmp(method, "S256") != 0 || !query_param(url, "code_challenge", out, cap) ||
        !query_param(url, "resource", resource, sizeof resource)) {
        return KAMAK_ERR_PROTOCOL;
    }
    if (g_spoil == SPOIL_CHALLENGE) {
        out[0] = out[0] == 'A' ? 'B' : 'A';
    }
    save_challenge(out);
    if (!query_param(url, "scope", g_last_scope, sizeof g_last_scope)) {
        g_last_scope[0] = '\0';
    }
    if (g_authorize_result != KAMAK_OK) {
        return g_authorize_result;
    }
    if (g_drop != NULL) {
        kamak_client_request_cancel(g_drop);
        kamak_client_request_free(g_drop);
        g_drop = NULL;
    }
    if (g_reenter != NULL) {
        kamak_oauth_credentials r = {
            (uint32_t)sizeof(kamak_oauth_credentials), "https://as.example", "id", NULL, NULL, 0};
        g_reenter_status = kamak_oauth_client_set_registration(g_reenter, &r);
        kamak_oauth_client_destroy(g_reenter); /* deferred until the flow returns */
        g_reenter = NULL;
    }
    const char *extra = g_spoil == SPOIL_STATE_TWICE ? "&state=other" : "";
    if (g_spoil == SPOIL_STATE) {
        state[0] = state[0] == 'A' ? 'B' : 'A';
    }
    unsigned iss_port = g_spoil == SPOIL_ISS ? (unsigned)g_as.port + 1u : (unsigned)g_as.port;
    int n =
        g_spoil == SPOIL_NO_ISS
            ? snprintf(out, cap, "%s?code=the-code&state=%s", redirect_uri, state)
            : snprintf(out, cap, "%s?code=the-code&state=%s&iss=http%%3A%%2F%%2F127.0.0.1%%3A%u%s",
                       redirect_uri, state, iss_port, extra);
    return n > 0 && (size_t)n < cap ? KAMAK_OK : KAMAK_ERR_BUFFER_TOO_SMALL;
}

/* The loopback helper's open_url: a browser in which the user approves at once. */
static kamak__thread g_browser;
static bool g_browser_running;
static uint16_t g_redirect_port;
static char g_redirect_target[256];
static int g_browser_status;

static void follow_redirect(void *arg)
{
    (void)arg;
    g_browser_status = -1;
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(g_redirect_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    char buf[2048];
    int n = snprintf(buf, sizeof buf, "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                     g_redirect_target, (unsigned)g_redirect_port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && send(s, buf, n, 0) == n) {
        long got = (long)recv(s, buf, (int)sizeof buf - 1, 0);
        buf[got > 0 ? got : 0] = '\0';
        if (sscanf(buf, "HTTP/1.1 %d", &g_browser_status) != 1) {
            g_browser_status = -1;
        }
    }
    tclose(s);
}

static kamak_status open_in_browser(void *user, const char *url)
{
    (void)user;
    g_authorizations++;
    char state[64], challenge[64];
    if (!query_param(url, "state", state, sizeof state) ||
        !query_param(url, "code_challenge", challenge, sizeof challenge)) {
        return KAMAK_ERR_PROTOCOL;
    }
    save_challenge(challenge);
    (void)snprintf(g_redirect_target, sizeof g_redirect_target,
                   "/callback?code=the-code&state=%s&iss=http%%3A%%2F%%2F127.0.0.1%%3A%u", state,
                   (unsigned)g_as.port);
    g_browser_running = kamak__thread_create(&g_browser, follow_redirect, NULL) == KAMAK_OK;
    return g_browser_running ? KAMAK_OK : KAMAK_ERR_IO;
}

static char g_log[512];

static void on_log(void *user, const char *message)
{
    (void)user;
    (void)snprintf(g_log, sizeof g_log, "%s", message);
}

/* What the save callbacks were last given: the application's token store. */
typedef struct saved_state {
    int token_saves;
    int forgets;
    int registration_saves;
    char server_url[96], resource[96], issuer[64], scope[64], access[32], refresh[32];
    int64_t expires_at;
    char reg_issuer[64], client_id[32], method[32];
    bool reg_has_secret;
    int deprecations;
    kamak_deprecation deprecated;
} saved_state;

static saved_state g_saved;

static void copy_opt(char *dst, size_t cap, const char *src)
{
    (void)snprintf(dst, cap, "%s", src != NULL ? src : "");
}

static void save_tokens(void *user, const kamak_oauth_tokens *t)
{
    (void)user;
    g_saved.token_saves++;
    if (t->access_token == NULL && t->refresh_token == NULL) {
        g_saved.forgets++;
    }
    copy_opt(g_saved.server_url, sizeof g_saved.server_url, t->server_url);
    copy_opt(g_saved.resource, sizeof g_saved.resource, t->resource);
    copy_opt(g_saved.issuer, sizeof g_saved.issuer, t->issuer);
    copy_opt(g_saved.scope, sizeof g_saved.scope, t->scope);
    copy_opt(g_saved.access, sizeof g_saved.access, t->access_token);
    copy_opt(g_saved.refresh, sizeof g_saved.refresh, t->refresh_token);
    g_saved.expires_at = t->expires_at;
}

static void save_registration(void *user, const kamak_oauth_credentials *r)
{
    (void)user;
    g_saved.registration_saves++;
    copy_opt(g_saved.reg_issuer, sizeof g_saved.reg_issuer, r->issuer);
    copy_opt(g_saved.client_id, sizeof g_saved.client_id, r->client_id);
    copy_opt(g_saved.method, sizeof g_saved.method, r->token_endpoint_auth_method);
    g_saved.reg_has_secret = r->client_secret != NULL;
}

static void on_deprecation(void *user, kamak_deprecation feature, kamak_str detail)
{
    (void)user;
    (void)detail;
    g_saved.deprecations++;
    g_saved.deprecated = feature;
}

/* The saved tokens, with the access and refresh token replaced when given. */
static kamak_oauth_tokens saved_tokens(const char *access, const char *refresh)
{
    kamak_oauth_tokens t = {
        .struct_size = (uint32_t)sizeof t,
        .server_url = g_saved.server_url,
        .resource = g_saved.resource,
        .issuer = g_saved.issuer,
        .scope = g_saved.scope[0] != '\0' ? g_saved.scope : NULL,
        .access_token =
            access != NULL ? access : (g_saved.access[0] != '\0' ? g_saved.access : NULL),
        .refresh_token =
            refresh != NULL ? refresh : (g_saved.refresh[0] != '\0' ? g_saved.refresh : NULL),
        .expires_at = g_saved.expires_at,
    };
    return t;
}

static kamak_oauth_credentials saved_registration(void)
{
    kamak_oauth_credentials r = KAMAK_OAUTH_CREDENTIALS_INIT;
    r.issuer = g_saved.reg_issuer;
    r.client_id = g_saved.client_id;
    r.token_endpoint_auth_method = g_saved.method[0] != '\0' ? g_saved.method : NULL;
    return r;
}

static kamak_client *connect_with(const char *url, kamak_oauth_client *oc)
{
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    ho.oauth = oc;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_http_client_transport_create(&ho, &tr) != KAMAK_OK) {
        return NULL;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("oauth-test");
    o.info.version = KAMAK_STR("1");
    o.request_timeout_ms = 10000;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

static kamak_status call(kamak_client *c, const char *tool, const char *want_text, int *http)
{
    kamak_client_request *rq = NULL;
    kamak_status st =
        kamak_client_call_tool(c, kamak_str_from_cstr(tool), KAMAK_STR(""), NULL, &rq);
    if (st != KAMAK_OK) {
        return st;
    }
    st = kamak_client_wait(rq);
    if (http != NULL) {
        *http = kamak_client_request_http_status(rq);
    }
    if (st == KAMAK_OK && want_text != NULL) {
        const kamak_json *content =
            kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
        kamak_str t = {NULL, 0};
        if (kamak_json_get_string(
                kamak_json_obj_get(kamak_json_arr_get(content, 0), KAMAK_STR("text")), &t) !=
                KAMAK_OK ||
            !kamak_str_eq(t, kamak_str_from_cstr(want_text))) {
            st = KAMAK_ERR_PROTOCOL;
        }
    }
    kamak_client_request_free(rq);
    return st;
}

UTEST(oauth, options_are_validated)
{
    kamak_oauth_client *oc = NULL;
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(NULL, &oc));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc)); /* no redirect */
    o.struct_size = (uint32_t)(sizeof o + 8); /* from a newer libkamak: refused as such */
    o.redirect_uri = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_create(&o, &oc));
    EXPECT_TRUE(oc == NULL);
    o.struct_size = (uint32_t)sizeof o;
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc)); /* no authorize */
    o.authorize = approve;
    {
        /* Client Identifier URLs: draft-ietf-oauth-client-id-metadata-document-03 §3. */
        static const char *const bad_url[] = {
            "http://client.example/metadata.json", /* not https */
            "http://127.0.0.1:8080/metadata.json", /* loopback is no exception */
            "http://localhost/metadata.json",
            "https://client.example", /* no path */
            "https://client.example/",
            "https://client.example?a=/b",
            "https://client.example/./metadata.json", /* dot segments */
            "https://client.example/a/../metadata.json",
            "https://client.example/a/..",
            "https://client.example/a/.?q",
            "https://client.example/%2e/metadata.json",
            "https://client.example/a/.%2E/metadata.json",
            "https://user@client.example/metadata.json",
            "https://client.example/metadata.json#frag",
            "client.example/metadata.json",
            ""};
        static const char *const ok_url[] = {
            "https://client.example/metadata.json",
            "https://client.example:8443/a/b/",
            "https://client.example/.well-known/client",
            "https://client.example/.../a..b/c.", /* dots, but no dot segment */
            "https://client.example/%2ewell-known/%2",
            "https://client.example/metadata.json?v=/../1"}; /* a query is allowed */
        for (size_t i = 0; i < sizeof bad_url / sizeof bad_url[0]; i++) {
            o.client_metadata_url = bad_url[i];
            EXPECT_EQ_MSG(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc),
                          bad_url[i]);
        }
        for (size_t i = 0; i < sizeof ok_url / sizeof ok_url[0]; i++) {
            o.client_metadata_url = ok_url[i];
            kamak_oauth_client *tmp = NULL;
            EXPECT_EQ_MSG(KAMAK_OK, kamak_oauth_client_create(&o, &tmp), ok_url[i]);
            kamak_oauth_client_destroy(tmp);
        }
    }
    o.client_metadata_url = NULL;
    o.redirect_uri = "http://127.0.0.1/callback#frag";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "http://app.example/callback"; /* plain http off loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "HTTP://app.example/callback";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "/callback"; /* no scheme */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    {
        /* https, loopback http and private-use schemes are accepted. */
        static const char *const ok[] = {"https://app.example/callback",
                                         "http://localhost:8765/callback",
                                         "http://[::1]:8765/callback", "com.example.app:/callback"};
        for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
            o.redirect_uri = ok[i];
            kamak_oauth_client *tmp = NULL;
            EXPECT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &tmp));
            kamak_oauth_client_destroy(tmp);
        }
    }
    o.redirect_uri = "http://127.0.0.1:8765/call\xff";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    o.client_name = "caf\xe9"; /* not UTF-8: it could not be registered */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.client_name = NULL;
    kamak_oauth_credentials bad = {
        (uint32_t)sizeof(kamak_oauth_credentials), "https://as.example", NULL, NULL, NULL, 0};
    const kamak_oauth_credentials *bad_list[] = {&bad};
    o.credentials = bad_list;
    o.credential_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials no_secret = {(uint32_t)sizeof(kamak_oauth_credentials),
                                         "https://as.example",
                                         "id",
                                         NULL,
                                         "client_secret_post",
                                         0};
    const kamak_oauth_credentials *no_secret_list[] = {&no_secret};
    o.credentials = no_secret_list;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials unknown = {(uint32_t)sizeof(kamak_oauth_credentials),
                                       "https://as.example",
                                       "id",
                                       "secret",
                                       "private_key_jwt",
                                       0};
    const kamak_oauth_credentials *unknown_list[] = {&unknown};
    o.credentials = unknown_list;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials good = {
        (uint32_t)sizeof(kamak_oauth_credentials), "https://as.example", "id", "secret", NULL, 0};
    const kamak_oauth_credentials *good_list[] = {&good};
    o.credentials = good_list;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));

    /* Restored state is checked the same way. */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &bad));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &no_secret));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(NULL, &good));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &good));
    /* Both structs are extensible: too small is invalid, larger than this build unsupported. */
    {
        struct {
            kamak_oauth_credentials k;
            char newer[8];
        } big = {good, {0}};
        big.k.struct_size = (uint32_t)sizeof big;
        EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_set_registration(oc, &big.k));
        kamak_oauth_credentials zero = good;
        zero.struct_size = 0;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &zero));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, NULL));
        /* An older caller's struct ends before token_endpoint_auth_method: read as NULL. */
        kamak_oauth_credentials older = good;
        older.struct_size = (uint32_t)offsetof(kamak_oauth_credentials, token_endpoint_auth_method);
        older.token_endpoint_auth_method = "private_key_jwt"; /* past its end: not read */
        EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &older));
        kamak_oauth_tokens tz = KAMAK_OAUTH_TOKENS_INIT;
        tz.server_url = "https://mcp.example/api/mcp";
        tz.struct_size = 0;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &tz));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, NULL));
        struct {
            kamak_oauth_tokens t;
            char newer[8];
        } bigt = {KAMAK_OAUTH_TOKENS_INIT, {0}};
        bigt.t.server_url = "https://mcp.example/api/mcp";
        bigt.t.struct_size = (uint32_t)sizeof bigt;
        EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_set_tokens(oc, &bigt.t));
    }
    kamak_oauth_tokens t = {
        .struct_size = (uint32_t)sizeof t,
        .server_url = "https://mcp.example/api/mcp",
        .resource = "https://mcp.example/api",
        .issuer = "https://as.example",
        .scope = "mcp:tools",
        .access_token = "at",
        .refresh_token = "rt",
    };
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example/other"; /* not a prefix of the server's path */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example.evil/api"; /* another origin */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example/api";
    t.issuer = "http://as.example"; /* http off loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.issuer = "http://127.0.0.1:9000"; /* loopback http, but the server is not on loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "http://mcp.example/api/mcp"; /* tokens never go over cleartext */
    t.resource = "http://mcp.example/api";
    t.issuer = "https://as.example";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "http://127.0.0.1:9001/api/mcp"; /* loopback: both may be http */
    t.resource = "http://127.0.0.1:9001/api";
    t.issuer = "http://127.0.0.1:9000";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "https://mcp.example/api/mcp";
    t.resource = "https://mcp.example/api";
    t.issuer = "https://as.example";
    t.access_token = "a b";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.access_token = NULL; /* a refresh token alone is kept */
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.scope = "bad\"scope";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    kamak_oauth_tokens none = KAMAK_OAUTH_TOKENS_INIT;
    none.server_url = "https://mcp.example/api/mcp";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &none)); /* forgets */
    none.server_url = "https://unknown.example/mcp";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &none));
    /* Nothing listens on port 1: no metadata, no token. */
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, "http://127.0.0.1:1/mcp"));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_authorize(oc, NULL));
    /* A cleartext server off loopback: refused before any request. */
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, "http://mcp.example/mcp"));

    /* A transport with OAuth: https, or http on loopback only. */
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.oauth = oc;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ho.url = "http://mcp.example/mcp";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&ho, &tr));
    ho.url = "http://localhost:9/mcp";
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    tr.destroy(tr.ctx);
    ho.oauth = NULL; /* without OAuth, cleartext is the application's choice */
    ho.url = "http://mcp.example/mcp";
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    tr.destroy(tr.ctx);
    kamak_oauth_client_destroy(oc);
    kamak_oauth_client_destroy(NULL);
}

UTEST(oauth, authorizes_refreshes_and_steps_up_over_loopback)
{
    /* The MCP server's port is part of its resource identifier: find a free one first. */
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    kamak_http_server *hs = NULL;
    memset(&g_as, 0, sizeof g_as);
    g_as.listener = listen_loopback(&g_as.port); /* first: it must not get the port found below */
    ASSERT_TRUE(g_as.listener != TBAD);
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_as.port);
    kamak_str servers[] = {kamak_str_from_cstr(issuer)};
    static const kamak_str supported[] = {KAMAK_STR_INIT("mcp:tools")};
    kamak_auth_resource_options a = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    a.authorization_servers = servers;
    a.authorization_server_count = 1;
    a.scopes_supported = supported;
    a.scopes_supported_count = 1;
    a.verify = verify;
    a.operation_scopes = op_scopes;
    kamak_http_endpoint_options ho = KAMAK_HTTP_ENDPOINT_OPTIONS_INIT;
    ho.auth = &a;
    /* Another process may take the free port before it is bound again: try some more. */
    for (int i = 0; i < 10 && hs == NULL; i++) {
        so.port = 0;
        so.http = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
        so.port = kamak_http_server_port(hs);
        kamak_http_server_destroy(hs);
        hs = NULL;
        (void)snprintf(g_resource, sizeof g_resource, "http://127.0.0.1:%u/mcp", (unsigned)so.port);
        a.resource = kamak_str_from_cstr(g_resource);
        so.http = &ho;
        kamak_status made = kamak_http_server_create(srv, &so, &hs);
        ASSERT_TRUE(made == KAMAK_OK || made == KAMAK_ERR_IO);
    }
    ASSERT_TRUE(hs != NULL);
    kamak__thread th, as_th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&as_th, serve_as, NULL));

    /* Without authorization: refused, and no fallback to the legacy handshake. */
    kamak_client *plain = connect_with(g_resource, NULL);
    ASSERT_TRUE(plain != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(plain, NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_client_wait(rq));
    EXPECT_EQ(401, kamak_client_request_http_status(rq));
    kamak_client_request_free(rq);
    int http = 0;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(plain, "whoami", NULL, &http)); /* never sent */
    kamak_client_destroy(plain);

    kamak_oauth_client_options oo = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    oo.redirect_uri = "http://127.0.0.1:8765/callback";
    oo.authorize = approve;
    oo.log = on_log;
    oo.save_tokens = save_tokens;
    oo.save_registration = save_registration;
    oo.on_deprecation = on_deprecation;
    memset(&g_saved, 0, sizeof g_saved);
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    kamak_client *c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);

    /* 401: discovery, registration, the code flow; the request is sent again. */
    g_authorizations = 0;
    g_authorize_result = KAMAK_OK;
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(1, g_authorizations);
    EXPECT_STREQ("mcp%3Atools", g_last_scope); /* scopes_supported: no scope in the challenge */
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_EQ(1, atomic_load(&g_as.code_grants));
    EXPECT_EQ(0, atomic_load(&g_as.bad_requests));
    /* The store was given the registration and the tokens. */
    EXPECT_EQ(1, g_saved.registration_saves);
    EXPECT_STREQ(issuer, g_saved.reg_issuer);
    EXPECT_STREQ("dyn-1", g_saved.client_id);
    EXPECT_STREQ("none", g_saved.method);
    EXPECT_FALSE(g_saved.reg_has_secret);
    /* Dynamic Client Registration is reported as deprecated. */
    EXPECT_EQ(1, g_saved.deprecations);
    EXPECT_EQ(KAMAK_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION, g_saved.deprecated);
    EXPECT_EQ(1, g_saved.token_saves);
    EXPECT_STREQ(g_resource, g_saved.server_url);
    EXPECT_STREQ(g_resource, g_saved.resource);
    EXPECT_STREQ(issuer, g_saved.issuer);
    EXPECT_STREQ("mcp:tools", g_saved.scope);
    EXPECT_STREQ("tok-1", g_saved.access);
    EXPECT_STREQ("ref-1", g_saved.refresh);
    EXPECT_TRUE(g_saved.expires_at > (int64_t)time(NULL) + 3000);

    /* The token is revoked: the refresh token gets another, without the user. */
    atomic_store(&g_revoked, 1);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(1, g_authorizations);
    EXPECT_EQ(1, atomic_load(&g_as.refresh_grants));
    EXPECT_STREQ("tok-2", g_saved.access);
    EXPECT_STREQ("ref-1", g_saved.refresh); /* no new one issued: the old one is kept */
    EXPECT_EQ(0, g_saved.expires_at);

    /* 403 insufficient_scope: authorized again for the union of scopes. */
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    EXPECT_STREQ("mcp%3Atools%20mcp%3Aadmin", g_last_scope);
    EXPECT_EQ(1, atomic_load(&g_as.registrations)); /* the registration is kept per issuer */
    EXPECT_STREQ("tok-3", g_saved.access);
    EXPECT_STREQ("", g_saved.refresh); /* a new grant without one drops the old grant's */
    EXPECT_STREQ("mcp:tools mcp:admin", g_saved.scope);
    EXPECT_EQ(0, g_saved.forgets);
    kamak_client_destroy(c);

    /* Another client, same OAuth client: the token is reused. */
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* A new OAuth client, as in the next run: the saved state is restored and used as is. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    kamak_oauth_credentials reg = saved_registration();
    kamak_oauth_tokens restored = saved_tokens(NULL, NULL);
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /*
     * A restored access token that was revoked: the restored refresh token,
     * after fetching only the issuer's metadata, and with the restored
     * registration (no new registration, no user).
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-1", "ref-1");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(2, g_authorizations);
    EXPECT_EQ(2, atomic_load(&g_as.refresh_grants));
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_STREQ("tok-2", g_saved.access);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* Both restored tokens refused: the store is told to forget them, then the user is asked. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-x", "ref-x");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(1, g_saved.forgets);
    EXPECT_EQ(3, g_authorizations);
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_STREQ("tok-3", g_saved.access);
    EXPECT_STREQ("mcp:tools mcp:admin", g_saved.scope); /* the restored scope was asked again */
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /*
     * The token endpoint fails (503): the refresh token is kept, not forgotten,
     * and the user is not asked, since the endpoint may come back.
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-x", "ref-busy");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "admin", "admin", NULL));
    EXPECT_EQ(1, g_saved.forgets);
    EXPECT_EQ(3, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* The loopback helper as the redirect URI and the authorize callback. */
    kamak_oauth_loopback_options lo = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    lo.open_url = open_in_browser;
    lo.timeout_ms = 10000;
    kamak_oauth_loopback *lb = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_loopback_create(&lo, &lb));
    g_redirect_port = (uint16_t)strtoul(kamak_oauth_loopback_redirect_uri(lb) + 17, NULL, 10);
    kamak_oauth_client_options lbo = oo;
    lbo.redirect_uri = kamak_oauth_loopback_redirect_uri(lb);
    lbo.authorize = kamak_oauth_loopback_authorize;
    lbo.user = lb;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&lbo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    if (g_browser_running) {
        kamak__thread_join(&g_browser);
        g_browser_running = false;
    }
    EXPECT_EQ(4, g_authorizations);
    EXPECT_EQ(200, g_browser_status);
    EXPECT_EQ(2, atomic_load(&g_as.registrations)); /* a new client, with the new redirect URI */
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    kamak_oauth_loopback_destroy(lb);

    /* A server that refuses every token: the user is asked once for the request, not three times.
     */
    atomic_store(&g_refuse_all, 1);
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "whoami", NULL, &http));
    EXPECT_EQ(5, g_authorizations);
    EXPECT_TRUE(strstr(g_log, "not asking again") != NULL);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    atomic_store(&g_refuse_all, 0);

    /*
     * The authorize callback calls back into the client: changing its state is
     * refused, and destroying it takes effect when the flow returns.
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    g_reenter = oc;
    g_reenter_status = KAMAK_OK;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource)); /* frees oc */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, g_reenter_status);
    EXPECT_EQ(6, g_authorizations);

    /* It cancels the very request that waits for the authorization: the request is not sent
       again, and the token serves the next one. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &g_drop));
    for (int i = 0; i < 1000 && g_drop != NULL; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    EXPECT_TRUE(g_drop == NULL);
    EXPECT_EQ(7, g_authorizations);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(7, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* The user declines: the request fails, and the reason is logged. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    g_authorize_result = KAMAK_ERR_CANCELLED;
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "whoami", NULL, &http));
    EXPECT_TRUE(strstr(g_log, "abandoned") != NULL);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    g_authorize_result = KAMAK_OK;

    /*
     * A redirect that does not answer this flow's request is refused before
     * its code is exchanged, and so is a code exchanged with the wrong PKCE
     * verifier.
     */
    static const struct {
        spoil_mode mode;
        const char *log;
    } spoiled[] = {
        {SPOIL_STATE, "state does not match"},
        {SPOIL_STATE_TWICE, "repeats a parameter"},
        {SPOIL_ISS, "is not the issuer"},
        {SPOIL_NO_ISS, "has no iss"}, /* although the metadata promised one */
    };
    for (size_t i = 0; i < sizeof spoiled / sizeof spoiled[0]; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
        int grants = atomic_load(&g_as.code_grants);
        g_spoil = spoiled[i].mode;
        g_log[0] = '\0';
        EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, g_resource));
        EXPECT_TRUE(strstr(g_log, spoiled[i].log) != NULL);
        EXPECT_EQ(grants, atomic_load(&g_as.code_grants));
        kamak_oauth_client_destroy(oc);
    }
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    int grants = atomic_load(&g_as.code_grants);
    int bad = atomic_load(&g_as.bad_requests);
    g_spoil = SPOIL_CHALLENGE;
    EXPECT_NE(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants, atomic_load(&g_as.code_grants));
    EXPECT_EQ(bad + 1, atomic_load(&g_as.bad_requests));
    /* The same client, unspoiled: the exchange succeeds, so the check is the verifier's. */
    g_spoil = SPOIL_NONE;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants + 1, atomic_load(&g_as.code_grants));
    kamak_oauth_client_destroy(oc);

    /*
     * An authorization server without RFC 9207: a redirect without iss is
     * accepted, unless require_iss refuses such servers before the user is
     * asked.
     */
    atomic_store(&g_as_no_rfc9207, 1);
    g_spoil = SPOIL_NO_ISS;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants + 2, atomic_load(&g_as.code_grants));
    kamak_oauth_client_destroy(oc);
    oo.require_iss = true;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    int asked = g_authorizations;
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(asked, g_authorizations);
    EXPECT_TRUE(strstr(g_log, "RFC 9207") != NULL);
    kamak_oauth_client_destroy(oc);
    /* With the server advertising it, the same client goes ahead. */
    atomic_store(&g_as_no_rfc9207, 0);
    g_spoil = SPOIL_NONE;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    kamak_oauth_client_destroy(oc);
    oo.require_iss = false;

    atomic_store(&g_as.stop, 1);
    wake(g_as.port);
    kamak__thread_join(&as_th);
    tclose(g_as.listener);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* ---- A scripted authorization server ----------------------------------------------------------
 */

/*
 * One loopback server that is both the MCP server's metadata host and the authorization server.
 * Each document is configured per case; every "@" in one becomes "http://127.0.0.1:PORT".
 */
typedef struct world {
    tsock listener;
    uint16_t port;
    atomic_int stop;
    /* Set by the test while no request is in flight. */
    const char *prm, *as, *as_path, *registration, *token;
    const char *redirect; /* after the redirect URI; "$" is the state */
    int registration_status, token_status, as_status;
    /* What was received. */
    char url[2048]; /* the authorization request */
    char register_req[4096], token_req[4096];
    int registrations, token_requests, asked;
    char log[4096];
    /* The MCP server at /mcp. */
    enum { W_MCP_NONE, W_MCP_RESUME, W_MCP_SSE } mcp;
    int gets, refused_gets; /* GETs with the token "tok", and without */
    char last_id[32];       /* the Last-Event-ID of the latest GET */
    char call_id[32];
    tsock stream; /* W_MCP_SSE: the open stream */
} world;

static world g_w;

#  define W_PRM "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@\"]}"
#  define W_AS_BASE                                                                                \
      "\"authorization_endpoint\":\"@/authorize\",\"token_endpoint\":\"@/token\","                 \
      "\"code_challenge_methods_supported\":[\"plain\",\"S256\"]"
#  define W_AS(more) "{\"issuer\":\"@\"," W_AS_BASE more "}"
#  define W_REG ",\"registration_endpoint\":\"@/register\""

/* Copies `in` to out, replacing each `from` by `to`. */
static void expand(char *out, size_t cap, const char *in, char from, const char *to)
{
    size_t n = 0;
    for (; *in != '\0' && n + 1 < cap; in++) {
        if (*in == from) {
            int k = snprintf(out + n, cap - n, "%s", to);
            n += k > 0 && (size_t)k < cap - n ? (size_t)k : 0;
        } else {
            out[n++] = *in;
        }
    }
    out[n] = '\0';
}

static void w_raw(tsock s, int status, const char *headers, const char *body)
{
    char head[1024];
    (void)snprintf(head, sizeof head, "HTTP/1.1 %d X\r\n%sConnection: close\r\n\r\n%s", status,
                   headers, body);
    (void)send(s, head, (int)strlen(head), 0);
}

/* The answer to the request in req, whose id is `id`. */
static void w_mcp_answer(char *out, size_t cap, const char *req, const char *id)
{
    const char *result = "{\"content\":[{\"type\":\"text\",\"text\":\"resumed\"}]}";
    if (strstr(req, "\"method\":\"initialize\"") != NULL) {
        result = g_w.mcp == W_MCP_SSE
                     ? "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},"
                       "\"serverInfo\":{\"name\":\"w\",\"version\":\"1\"}}"
                     : "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"tools\":{}},"
                       "\"serverInfo\":{\"name\":\"w\",\"version\":\"1\"}}";
    }
    (void)snprintf(out, cap, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":%s}", id, result);
}

/* Serves a request for /mcp or /messages. True if the connection stays open. */
static bool serve_w_mcp(tsock s, const char *req, const char *path)
{
    static const char sse[] = "Content-Type: text/event-stream\r\n";
    static const char none[] = "Content-Length: 0\r\n";
    char id[32] = "";
    char answer[512];
    char event[640];
    const char *ip = strstr(req, "\"id\":");
    if (ip != NULL) {
        size_t n = strcspn(ip + 5, ",}");
        if (n < sizeof id) {
            memcpy(id, ip + 5, n);
            id[n] = '\0';
        }
    }
    if (strncmp(req, "GET ", 4) == 0) {
        const char *last = strstr(req, "\r\nLast-Event-ID: ");
        if (g_w.mcp == W_MCP_RESUME && last == NULL) {
            w_raw(s, 405, none, "");
            return false;
        }
        if (last != NULL) {
            size_t n = strcspn(last + 17, "\r");
            (void)snprintf(g_w.last_id, sizeof g_w.last_id, "%.*s", (int)n, last + 17);
        }
        if (strstr(req, "\r\nAuthorization: Bearer tok\r\n") == NULL) {
            g_w.refused_gets++;
            w_raw(s, 401, "WWW-Authenticate: Bearer\r\nContent-Length: 0\r\n", "");
            return false;
        }
        g_w.gets++;
        if (g_w.mcp == W_MCP_SSE) {
            w_raw(s, 200, sse, "event: endpoint\ndata: /messages\n\n");
            g_w.stream = s;
            return true;
        }
        w_mcp_answer(answer, sizeof answer, "", g_w.call_id);
        (void)snprintf(event, sizeof event, "id: e2\ndata: %s\n\n", answer);
        w_raw(s, 200, sse, event);
        return false;
    }
    if (g_w.mcp == W_MCP_SSE && strcmp(path, "/mcp") == 0) {
        w_raw(s, 405, none, "");
        return false;
    }
    w_mcp_answer(answer, sizeof answer, req, id);
    if (id[0] == '\0' || g_w.mcp == W_MCP_SSE) {
        w_raw(s, strncmp(req, "DELETE ", 7) == 0 ? 200 : 202, none, "");
        if (id[0] != '\0' && g_w.stream != TBAD) {
            (void)snprintf(event, sizeof event, "event: message\ndata: %s\n\n", answer);
            (void)send(g_w.stream, event, (int)strlen(event), 0);
        }
    } else if (strstr(req, "\"method\":\"tools/call\"") != NULL &&
               strstr(req, "\r\nMcp-Session-Id: ") != NULL) {
        /* The stream breaks after an event to resume from. */
        (void)snprintf(g_w.call_id, sizeof g_w.call_id, "%s", id);
        w_raw(s, 200, sse, "id: e1\nretry: 1\ndata:\n\n");
    } else if (strstr(req, "\"method\":\"initialize\"") != NULL) {
        char headers[128];
        (void)snprintf(headers, sizeof headers,
                       "Content-Type: application/json\r\nMcp-Session-Id: s1\r\n"
                       "Content-Length: %u\r\n",
                       (unsigned)strlen(answer));
        w_raw(s, 200, headers, answer);
    } else {
        w_raw(s, 400, none, ""); /* the probe: a server of the session-based revisions */
    }
    return false;
}

static void serve_world(void *arg)
{
    (void)arg;
    static char req[4096];
    static char body[8192];
    char origin[64];
    (void)snprintf(origin, sizeof origin, "http://127.0.0.1:%u", (unsigned)g_w.port);
    for (;;) {
        tsock s = accept(g_w.listener, NULL, NULL);
        if (s == TBAD || atomic_load(&g_w.stop)) {
            if (s != TBAD) {
                tclose(s);
            }
            return;
        }
        if (!read_request(s, req, sizeof req)) {
            tclose(s);
            continue;
        }
        char path[256] = "";
        char method[8] = "";
        (void)sscanf(req, "%7s %255s", method, path);
        if (g_w.mcp != W_MCP_NONE &&
            (strcmp(path, "/mcp") == 0 || strcmp(path, "/messages") == 0)) {
            tsock old = g_w.stream;
            if (!serve_w_mcp(s, req, path)) {
                tclose(s);
            } else if (old != TBAD) {
                tclose(old);
            }
            continue;
        }
        const char *doc = NULL;
        int status = 200;
        if (strncmp(path, "/.well-known/oauth-protected-resource", 37) == 0) {
            doc = g_w.prm;
        } else if (strcmp(path, g_w.as_path) == 0) {
            doc = g_w.as;
            status = g_w.as_status;
        } else if (strcmp(path, "/register") == 0) {
            g_w.registrations++;
            (void)snprintf(g_w.register_req, sizeof g_w.register_req, "%s", req);
            doc = g_w.registration;
            status = g_w.registration_status;
        } else if (strcmp(path, "/token") == 0) {
            g_w.token_requests++;
            (void)snprintf(g_w.token_req, sizeof g_w.token_req, "%s", req);
            doc = g_w.token;
            status = g_w.token_status;
        }
        if (doc == NULL) {
            reply(s, 404, "{}");
        } else {
            expand(body, sizeof body, doc, '@', origin);
            reply(s, status, body);
        }
        tclose(s);
    }
}

static void w_log(void *user, const char *message)
{
    (void)user;
    size_t n = strlen(g_w.log);
    (void)snprintf(g_w.log + n, sizeof g_w.log - n, "%s\n", message);
}

static kamak_status w_authorize(void *user, const char *url, const char *redirect_uri, char *out,
                                size_t cap)
{
    (void)user;
    g_w.asked++;
    (void)snprintf(g_w.url, sizeof g_w.url, "%s", url);
    if (strcmp(g_w.redirect, "TOO LONG") == 0) {
        memset(out, 'a', cap); /* no terminator */
        return KAMAK_OK;
    }
    char state[64];
    if (!query_param(url, "state", state, sizeof state)) {
        return KAMAK_ERR_PROTOCOL;
    }
    char origin[64];
    char with_iss[512];
    char tail[512];
    (void)snprintf(origin, sizeof origin, "http://127.0.0.1:%u", (unsigned)g_w.port);
    expand(with_iss, sizeof with_iss, g_w.redirect, '@', origin);
    expand(tail, sizeof tail, with_iss, '$', state);
    int n = snprintf(out, cap, "%s%s", tail[0] == 'h' ? "" : redirect_uri, tail);
    return n > 0 && (size_t)n < cap ? KAMAK_OK : KAMAK_ERR_BUFFER_TOO_SMALL;
}

static kamak_oauth_client_options w_options(void)
{
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    o.authorize = w_authorize;
    o.log = w_log;
    return o;
}

/* The defaults: everything succeeds, with dynamic registration. */
static void w_reset(void)
{
    g_w.prm = W_PRM;
    g_w.as = W_AS(W_REG);
    g_w.as_path = "/.well-known/oauth-authorization-server";
    g_w.registration = "{\"client_id\":\"dyn\"}";
    g_w.registration_status = 201;
    g_w.token = "{\"access_token\":\"tok\",\"token_type\":\"Bearer\"}";
    g_w.token_status = 200;
    g_w.as_status = 200;
    g_w.redirect = "?code=c&state=$";
    g_w.url[0] = g_w.register_req[0] = g_w.token_req[0] = g_w.log[0] = '\0';
    g_w.registrations = g_w.token_requests = g_w.asked = 0;
}

/* Authorizes a new client with `o`; its token is then held, or not, accordingly. */
static kamak_status w_run(const kamak_oauth_client_options *o)
{
    char server[64];
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client *oc = NULL;
    kamak_status st = kamak_oauth_client_create(o, &oc);
    if (st != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    st = kamak_oauth_client_authorize(oc, server);
    uint64_t gen = 0;
    const char *token = kamak__oauth_token(oc, server, &gen);
    if ((st == KAMAK_OK) != (token != NULL)) {
        st = KAMAK_ERR_INTERNAL;
    }
    kamak_oauth_client_destroy(oc);
    return st;
}

static kamak__thread g_w_thread;

static bool w_start(void)
{
    memset(&g_w, 0, sizeof g_w);
    w_reset();
    g_w.stream = TBAD;
    g_w.listener = listen_loopback(&g_w.port);
    return g_w.listener != TBAD && kamak__thread_create(&g_w_thread, serve_world, NULL) == KAMAK_OK;
}

static void w_stop(void)
{
    atomic_store(&g_w.stop, 1);
    wake(g_w.port);
    kamak__thread_join(&g_w_thread);
    tclose(g_w.listener);
    if (g_w.stream != TBAD) {
        tclose(g_w.stream);
    }
}

/* Each broken document, answer or redirect ends the flow with no token, and says why. */
UTEST(oauth, broken_servers_are_refused)
{
    static const struct {
        const char *log;                                        /* expected in the log */
        const char *prm, *as, *registration, *token, *redirect; /* NULL: the default */
        int registration_status, token_status;
        int asked; /* whether the user was asked */
    } cases[] = {
        {.log = "no resource", .prm = "{\"authorization_servers\":[\"@\"]}"},
        {.log = "not a JSON object", .prm = "[1]"},
        {.log = "no protected resource metadata", .prm = "{"},
        {.log = "does not name the server",
         .prm = "{\"resource\":\"https://other.example/mcp\",\"authorization_servers\":[\"@\"]}"},
        {.log = "no usable authorization server", .prm = "{\"resource\":\"@/mcp\"}"},
        {.log = "no usable authorization server",
         .prm = "{\"resource\":\"@/mcp\",\"authorization_servers\":[7]}"},
        {.log = "no usable authorization server", /* cleartext off loopback */
         .prm = "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"http://as.example\"]}"},
        {.log = "no usable authorization server",
         .prm = "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@?tenant=1\"]}"},
        {.log = "no authorization server metadata", .as = "[]"},
        {.log = "is not http://127.0.0.1",
         .as = "{\"issuer\":\"https://as.example\"," W_AS_BASE "}"},
        {.log = "is not http://127.0.0.1", .as = "{" W_AS_BASE "}"},
        {.log = "no usable authorization or token endpoint",
         .as = "{\"issuer\":\"@\",\"authorization_endpoint\":\"http://as.example/a\","
               "\"token_endpoint\":\"@/token\"}"},
        {.log = "no usable authorization or token endpoint",
         .as = "{\"issuer\":\"@\",\"authorization_endpoint\":\"@/a\"}"},
        {.log = "PKCE S256 is not supported",
         .as = "{\"issuer\":\"@\",\"authorization_endpoint\":\"@/a\",\"token_endpoint\":\"@/t\","
               "\"code_challenge_methods_supported\":[\"plain\"]}"},
        {.log = "offers no way to register", .as = W_AS("")},
        {.log = "registration failed (HTTP 403)", .registration_status = 403},
        {.log = "has no client_id", .registration = "{\"client_secret\":\"s\"}"},
        {.log = "no supported token endpoint authentication",
         .registration = "{\"client_id\":\"i\",\"client_secret\":\"s\","
                         "\"token_endpoint_auth_method\":\"private_key_jwt\"}"},
        {.log = "no supported token endpoint authentication", /* and no secret for it */
         .registration = "{\"client_id\":\"i\","
                         "\"token_endpoint_auth_method\":\"client_secret_basic\"}"},
        {.log = "client_id or client_secret is malformed",
         .registration = "{\"client_id\":\"i\\u0000j\"}"},
        {.log = "client_id or client_secret is malformed",
         .registration = "{\"client_id\":\"i\",\"client_secret\":\"\\u00e9\"}"},
        {.log = "does not go to", .redirect = "x?code=c&state=$", .asked = 1},
        {.log = "does not go to",
         .redirect = "http://127.0.0.1:8765/other?code=c&state=$",
         .asked = 1},
        {.log = "does not go to", .redirect = "#code=c&state=$", .asked = 1},
        {.log = "authorization denied: access_denied: not today",
         .redirect = "?error=access_denied&error_description=not+tod%61y&state=$",
         .asked = 1},
        {.log = "authorization denied: server_error",
         .redirect = "?error=server_error&state=$&iss=@",
         .asked = 1},
        {.log = "state does not match", .redirect = "?error=server_error", .asked = 1},
        {.log = "is not the issuer",
         .redirect = "?error=server_error&state=$&iss=https%3A%2F%2Fas.example",
         .asked = 1},
        {.log = "query is malformed", .redirect = "?code=%6&state=$", .asked = 1},
        {.log = "query is malformed", .redirect = "?code=%zz&state=$", .asked = 1},
        {.log = "has no code", .redirect = "?state=$", .asked = 1},
        {.log = "has no code", .redirect = "?code=&state=$", .asked = 1},
        {.log = "state does not match", .redirect = "?code=c", .asked = 1},
        {.log = "the redirect URL is too long", .redirect = "TOO LONG", .asked = 1},
        {.log = "token request refused (HTTP 400)", .token_status = 400, .asked = 1},
        {.log = "token request refused (HTTP 500)", .token_status = 500, .asked = 1},
        {.log = "no Bearer access token", .token = "{\"token_type\":\"Bearer\"}", .asked = 1},
        {.log = "no Bearer access token",
         .token = "{\"access_token\":\"t\",\"token_type\":\"DPoP\"}",
         .asked = 1},
        {.log = "no Bearer access token", /* would split the Authorization header */
         .token = "{\"access_token\":\"t\\r\\nX: y\",\"token_type\":\"Bearer\"}",
         .asked = 1},
    };
    ASSERT_TRUE(w_start());
    kamak_oauth_client_options o = w_options();
    EXPECT_EQ(KAMAK_OK, w_run(&o)); /* the default world works */
    EXPECT_STREQ("", g_w.log);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        w_reset();
        g_w.prm = cases[i].prm != NULL ? cases[i].prm : g_w.prm;
        g_w.as = cases[i].as != NULL ? cases[i].as : g_w.as;
        g_w.registration = cases[i].registration != NULL ? cases[i].registration : g_w.registration;
        g_w.token = cases[i].token != NULL ? cases[i].token : g_w.token;
        g_w.redirect = cases[i].redirect != NULL ? cases[i].redirect : g_w.redirect;
        if (cases[i].registration_status != 0) {
            g_w.registration_status = cases[i].registration_status;
        }
        if (cases[i].token_status != 0) {
            g_w.token_status = cases[i].token_status;
        }
        EXPECT_EQ_MSG(KAMAK_ERR_UNAUTHORIZED, w_run(&o), cases[i].log);
        EXPECT_TRUE_MSG(strstr(g_w.log, cases[i].log) != NULL, g_w.log);
        EXPECT_EQ_MSG(cases[i].asked, g_w.asked, cases[i].log);
    }
    w_stop();
}

/* How the client identifies itself at the token endpoint. */
UTEST(oauth, client_authentication_methods)
{
    ASSERT_TRUE(w_start());
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_w.port);
    kamak_oauth_credentials cr = {(uint32_t)sizeof cr, issuer, "my id", "s:e&c", NULL, 0};
    const kamak_oauth_credentials *list[] = {&cr};
    kamak_oauth_client_options o = w_options();
    o.credentials = list;
    o.credential_count = 1;

    /* RFC 6749 section 2.3.1: base64 of the form-encoded id and secret, my%20id:s%3Ae%26c. */
    static const char basic[] = "Authorization: Basic bXklMjBpZDpzJTNBZSUyNmM=\r\n";
    static const struct {
        const char *method, *as;
        bool basic, post;
    } cases[] = {
        {"client_secret_basic", W_AS(""), true, false},
        {"client_secret_post", W_AS(""), false, true},
        {"none", W_AS(""), false, false},
        /* Not configured: what the metadata says, and basic when it says nothing (RFC 8414). */
        {NULL, W_AS(""), true, false},
        {NULL, W_AS(",\"token_endpoint_auth_methods_supported\":[\"client_secret_post\"]"), false,
         true},
        {NULL,
         W_AS(",\"token_endpoint_auth_methods_supported\":[\"client_secret_post\","
              "\"client_secret_basic\"]"),
         true, false},
        {NULL, W_AS(",\"token_endpoint_auth_methods_supported\":[\"none\"]"), false, false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        w_reset();
        g_w.as = cases[i].as;
        cr.token_endpoint_auth_method = cases[i].method;
        EXPECT_EQ(KAMAK_OK, w_run(&o));
        EXPECT_EQ(0, g_w.registrations);
        EXPECT_EQ(cases[i].basic, strstr(g_w.token_req, basic) != NULL);
        EXPECT_EQ(cases[i].basic, strstr(g_w.token_req, "Authorization:") != NULL);
        /* The id goes into the body unless the header has it; the secret only with "post". */
        EXPECT_EQ(!cases[i].basic, strstr(g_w.token_req, "client_id=my%20id") != NULL);
        EXPECT_EQ(cases[i].post, strstr(g_w.token_req, "client_secret=s%3Ae%26c") != NULL);
        EXPECT_EQ(cases[i].post, strstr(g_w.token_req, "client_secret") != NULL);
    }
    w_reset();
    g_w.as = W_AS(",\"token_endpoint_auth_methods_supported\":[\"private_key_jwt\"]");
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, w_run(&o));
    EXPECT_TRUE(strstr(g_w.log, "no supported token endpoint authentication") != NULL);
    EXPECT_EQ(0, g_w.token_requests);

    /* Dynamic registration asks for a method the server has, and keeps the secret it gets. */
    o.credentials = NULL;
    o.credential_count = 0;
    static const char *const offered[] = {"client_secret_basic", "client_secret_post"};
    static const char *const metadata[] = {
        W_AS(W_REG ",\"token_endpoint_auth_methods_supported\":[\"client_secret_basic\"]"),
        W_AS(W_REG ",\"token_endpoint_auth_methods_supported\":[\"client_secret_post\"]")};
    for (size_t i = 0; i < 2; i++) {
        w_reset();
        g_w.as = metadata[i];
        g_w.registration = "{\"client_id\":\"my id\",\"client_secret\":\"s:e&c\"}";
        EXPECT_EQ(KAMAK_OK, w_run(&o));
        char want[80];
        (void)snprintf(want, sizeof want, "\"token_endpoint_auth_method\":\"%s\"", offered[i]);
        EXPECT_TRUE(strstr(g_w.register_req, want) != NULL);
        EXPECT_TRUE(strstr(g_w.register_req, "\"application_type\":\"native\"") != NULL);
        EXPECT_EQ(i == 0, strstr(g_w.token_req, basic) != NULL);
        EXPECT_EQ(i == 1, strstr(g_w.token_req, "client_secret=s%3Ae%26c") != NULL);
    }
    o.no_dynamic_registration = true;
    w_reset();
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, w_run(&o));
    EXPECT_EQ(0, g_w.registrations);
    w_stop();
}

UTEST(oauth, discovery_paths_scopes_and_metadata_documents)
{
    ASSERT_TRUE(w_start());
    kamak_oauth_client_options o = w_options();

    /* An issuer with a path: each of the three places its metadata may be (RFC 8414, OIDC). */
    static const char *const paths[] = {"/.well-known/oauth-authorization-server/tenant",
                                        "/.well-known/openid-configuration/tenant",
                                        "/tenant/.well-known/openid-configuration"};
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        w_reset();
        g_w.prm = "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@/tenant\"]}";
        g_w.as = "{\"issuer\":\"@/tenant\"," W_AS_BASE W_REG "}";
        g_w.as_path = paths[i];
        EXPECT_EQ_MSG(KAMAK_OK, w_run(&o), paths[i]);
    }

    /* A Client ID Metadata Document is the client_id where the server supports it. */
    w_reset();
    o.client_metadata_url = "https://client.example/metadata.json";
    g_w.as = W_AS(W_REG ",\"client_id_metadata_document_supported\":true");
    EXPECT_EQ(KAMAK_OK, w_run(&o));
    EXPECT_EQ(0, g_w.registrations);
    char id[128] = "";
    EXPECT_TRUE(query_param(g_w.url, "client_id", id, sizeof id));
    EXPECT_STREQ("https%3A%2F%2Fclient.example%2Fmetadata.json", id);
    EXPECT_TRUE(strstr(g_w.token_req, "client_id=https%3A%2F%2Fclient.example") != NULL);
    w_reset(); /* not supported: registers */
    EXPECT_EQ(KAMAK_OK, w_run(&o));
    EXPECT_EQ(1, g_w.registrations);
    o.client_metadata_url = NULL;

    /* offline_access is asked for only when wanted and offered; the endpoint keeps its query. */
    char scope[64] = "";
    o.offline_access = true;
    w_reset();
    g_w.prm =
        "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@\"],"
        "\"scopes_supported\":[\"a\",7,\"b c\",\"a\",\"d\"]}"; /* only "a" and "d" are usable */
    g_w.as = "{\"issuer\":\"@\",\"authorization_endpoint\":\"@/authorize?x=1\","
             "\"token_endpoint\":\"@/token\",\"code_challenge_methods_supported\":[\"S256\"],"
             "\"scopes_supported\":[\"offline_access\"]" W_REG "}";
    EXPECT_EQ(KAMAK_OK, w_run(&o));
    EXPECT_TRUE(query_param(g_w.url, "scope", scope, sizeof scope));
    EXPECT_STREQ("a%20d%20offline_access", scope);
    EXPECT_TRUE(strstr(g_w.url, "/authorize?x=1&response_type=code&") != NULL);
    w_reset();
    EXPECT_EQ(KAMAK_OK, w_run(&o));
    EXPECT_FALSE(query_param(g_w.url, "scope", scope, sizeof scope));
    w_stop();
}

/* Tokens saved by an earlier run are enough where the client is its metadata document. */
UTEST(oauth, restored_tokens_are_refreshed_without_the_user)
{
    ASSERT_TRUE(w_start());
    char server[64];
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_w.port);
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client_options o = w_options();
    o.client_metadata_url = "https://client.example/metadata.json";
    g_w.as = W_AS(W_REG ",\"client_id_metadata_document_supported\":true");
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_tokens t = KAMAK_OAUTH_TOKENS_INIT;
    t.server_url = server;
    t.resource = server;
    t.issuer = issuer;
    t.access_token = "old";
    t.refresh_token = "ref";
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    uint64_t gen = 0;
    bool asked = false;
    ASSERT_TRUE(kamak__oauth_token(oc, server, &gen) != NULL);

    /* The authorization server is down for a moment: no reason to ask the user. */
    g_w.as_status = 503;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED,
              kamak__oauth_challenge(oc, server, 401, KAMAK_STR("Bearer"), gen, 0, &asked));
    EXPECT_EQ(0, g_w.asked);
    g_w.as_status = 200;
    EXPECT_EQ(KAMAK_OK,
              kamak__oauth_challenge(oc, server, 401, KAMAK_STR("Bearer"), gen, 0, &asked));
    EXPECT_STREQ("tok", kamak__oauth_token(oc, server, &gen));
    EXPECT_EQ(0, g_w.asked);
    EXPECT_EQ(0, g_w.registrations);
    EXPECT_TRUE(strstr(g_w.token_req, "refresh_token=ref") != NULL);
    EXPECT_TRUE(strstr(g_w.token_req, "client_id=https%3A%2F%2Fclient.example") != NULL);
    kamak_oauth_client_destroy(oc);
    w_stop();
}

static int64_t g_secret_expires;

static void w_save_registration(void *user, const kamak_oauth_credentials *r)
{
    (void)user;
    g_secret_expires = r->client_secret_expires_at;
}

UTEST(oauth, a_dead_registration_is_replaced)
{
    ASSERT_TRUE(w_start());
    char server[64];
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_w.port);
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client_options o = w_options();
    o.save_registration = w_save_registration;
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));

    /* Its secret expired in 1970. */
    g_w.registration = "{\"client_id\":\"dyn\",\"client_secret\":\"s\","
                       "\"client_secret_expires_at\":7}";
    g_secret_expires = 0;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(1, g_w.registrations);
    EXPECT_EQ(7, g_secret_expires);
    g_w.registration = "{\"client_id\":\"dyn2\",\"client_secret\":\"s\","
                       "\"client_secret_expires_at\":0}";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(2, g_w.registrations);
    EXPECT_EQ(0, g_secret_expires);
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server)); /* kept */
    EXPECT_EQ(2, g_w.registrations);

    /* The authorization server no longer knows it. */
    const char *token = g_w.token;
    g_w.token = "{\"error\":\"invalid_client\"}";
    g_w.token_status = 401;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(2, g_w.registrations);
    g_w.token = token;
    g_w.token_status = 200;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(3, g_w.registrations);
    kamak_oauth_client_destroy(oc);

    /* A client the application configured is not replaced by another. */
    kamak_oauth_credentials cr = {(uint32_t)sizeof cr, issuer, "mine", NULL, NULL, 0};
    const kamak_oauth_credentials *list[] = {&cr};
    o.credentials = list;
    o.credential_count = 1;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
    g_w.token = "{\"error\":\"invalid_client\"}";
    g_w.token_status = 401;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, server));
    EXPECT_EQ(3, g_w.registrations);
    EXPECT_TRUE(strstr(g_w.token_req, "client_id=mine") != NULL);
    kamak_oauth_client_destroy(oc);
    w_stop();
}

/* A server that names a new issuer each time does not make the client keep them all. */
UTEST(oauth, registrations_are_bounded)
{
    ASSERT_TRUE(w_start());
    char server[64];
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client_options o = w_options();
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
    static char prm[128];
    static char as[512];
    static char path[128];
    for (int i = 0; i < 20; i++) {
        int k = i < 18 ? i : i == 18 ? 17 : 0; /* then one just used, and the first */
        (void)snprintf(prm, sizeof prm,
                       "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@/i%d\"]}", k);
        (void)snprintf(as, sizeof as, "{\"issuer\":\"@/i%d\"," W_AS_BASE W_REG "}", k);
        (void)snprintf(path, sizeof path, "/.well-known/oauth-authorization-server/i%d", k);
        g_w.prm = prm;
        g_w.as = as;
        g_w.as_path = path;
        EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server));
        EXPECT_EQ(i < 18 ? i + 1 : i, g_w.registrations);
    }
    kamak_oauth_client_destroy(oc);
    w_stop();
}

#  if !defined(_WIN32)
UTEST(oauth, a_loopback_server_is_reached_without_the_environments_proxy)
{
    ASSERT_TRUE(w_start());
    ASSERT_EQ(0, setenv("http_proxy", "http://127.0.0.1:1", 1)); /* nothing listens there */
    kamak_oauth_client_options o = w_options();
    o.timeout_ms = UINT32_MAX; /* must not become negative where long has 32 bits */
    EXPECT_EQ(KAMAK_OK, w_run(&o));
    EXPECT_STREQ("", g_w.log);
    (void)unsetenv("http_proxy");
    w_stop();
}
#  endif

/* kamak__oauth_challenge(): 401 and 403 answers of a server, as the transport reports them. */
UTEST(oauth, challenges_step_up_and_move)
{
    ASSERT_TRUE(w_start());
    char server[64];
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client_options o = w_options();
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
    uint64_t gen = 0;
    bool asked = false;

    /* A 403 that asks for no usable scope is final: the user is not asked. */
    static const char *const refused[] = {"", "Bearer error=\"access_denied\", scope=\"x\"",
                                          "Bearer error=\"insufficient_scope\"",
                                          "Bearer error=\"insufficient_scope\", scope=\"a\x01\""};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        EXPECT_EQ(
            KAMAK_ERR_UNAUTHORIZED,
            kamak__oauth_challenge(oc, server, 403, kamak_str_from_cstr(refused[i]), 0, 0, &asked));
    }
    EXPECT_EQ(0, g_w.asked);
    EXPECT_TRUE(strstr(g_w.log, "refused the request (403)") != NULL);

    /* A 403 before any token: discovery first, then the scope it names. */
    char scope[64] = "";
    EXPECT_EQ(KAMAK_OK,
              kamak__oauth_challenge(oc, server, 403,
                                     KAMAK_STR("Bearer error=\"insufficient_scope\", scope=\"w\""),
                                     0, 0, &asked));
    EXPECT_EQ(1, g_w.asked);
    EXPECT_TRUE(query_param(g_w.url, "scope", scope, sizeof scope));
    EXPECT_STREQ("w", scope);
    EXPECT_STREQ("tok", kamak__oauth_token(oc, server, &gen));
    /* Refused with an older token: the newer one is tried first. */
    EXPECT_EQ(KAMAK_OK,
              kamak__oauth_challenge(oc, server, 401, KAMAK_STR("Bearer"), gen + 1, 0, &asked));
    EXPECT_EQ(1, g_w.asked);
    /* The same scope again: it was granted, so asking once more would loop. */
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED,
              kamak__oauth_challenge(oc, server, 403,
                                     KAMAK_STR("Bearer error=\"insufficient_scope\", scope=\"w\""),
                                     gen, 0, &asked));
    EXPECT_EQ(1, g_w.asked);
    EXPECT_TRUE(strstr(g_w.log, "which was granted: not asking again") != NULL);

    /* The server names another issuer: its tokens and granted scopes are not carried over. */
    g_w.prm = "{\"resource\":\"@/mcp\",\"authorization_servers\":[\"@/two\"]}";
    g_w.as = "{\"issuer\":\"@/two\"," W_AS_BASE W_REG "}";
    g_w.as_path = "/.well-known/oauth-authorization-server/two";
    g_w.redirect = "?error=access_denied&state=$";
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED,
              kamak__oauth_challenge(
                  oc, server, 401,
                  KAMAK_STR("Bearer resource_metadata=\"http://evil.example/prm\", scope=\"r\""),
                  gen, 0, &asked));
    EXPECT_TRUE(strstr(g_w.log, "ignoring resource_metadata http://evil.example/prm") != NULL);
    EXPECT_EQ(2, g_w.asked);
    EXPECT_TRUE(query_param(g_w.url, "scope", scope, sizeof scope));
    EXPECT_STREQ("r", scope); /* not "w": another server granted that */
    EXPECT_TRUE(kamak__oauth_token(oc, server, &gen) == NULL);
    EXPECT_EQ(2, g_w.registrations); /* a registration belongs to one issuer */
    kamak_oauth_client_destroy(oc);
    w_stop();
}

/* Two requests refused at once for different scopes: the user is asked for each. */
UTEST(oauth, concurrent_requests_each_get_their_step_up)
{
    ASSERT_TRUE(w_start());
    char server[64];
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    kamak_oauth_client_options o = w_options();
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, server));
    ASSERT_EQ(1, g_w.asked);
    uint64_t old = 0;
    uint64_t gen = 0;
    ASSERT_TRUE(kamak__oauth_token(oc, server, &old) != NULL);
    const kamak_str need_a = KAMAK_STR("Bearer error=\"insufficient_scope\", scope=\"a\"");
    const kamak_str need_b = KAMAK_STR("Bearer error=\"insufficient_scope\", scope=\"b\"");
    const kamak_str need_c = KAMAK_STR("Bearer error=\"insufficient_scope\", scope=\"c\"");
    bool asked_a = false;
    bool asked_b = false;
    EXPECT_EQ(KAMAK_OK, kamak__oauth_challenge(oc, server, 403, need_a, old, 0, &asked_a));
    EXPECT_TRUE(asked_a);
    EXPECT_EQ(2, g_w.asked);
    /* The other one was sent with the old token as well: the new one is tried first. */
    EXPECT_EQ(KAMAK_OK, kamak__oauth_challenge(oc, server, 403, need_b, old, 0, &asked_b));
    EXPECT_FALSE(asked_b);
    EXPECT_EQ(2, g_w.asked);
    /* That was granted for the first request only. */
    ASSERT_TRUE(kamak__oauth_token(oc, server, &gen) != NULL);
    EXPECT_EQ(KAMAK_OK, kamak__oauth_challenge(oc, server, 403, need_b, gen, 1, &asked_b));
    EXPECT_TRUE(asked_b);
    EXPECT_EQ(3, g_w.asked);
    char scope[64] = "";
    EXPECT_TRUE(query_param(g_w.url, "scope", scope, sizeof scope));
    EXPECT_TRUE(strchr(scope, 'a') != NULL && strchr(scope, 'b') != NULL);
    /* A request the user was asked for is not asked for again, nor is a refused token. */
    ASSERT_TRUE(kamak__oauth_token(oc, server, &gen) != NULL);
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED,
              kamak__oauth_challenge(oc, server, 403, need_c, gen, 2, &asked_b));
    asked_a = false;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED,
              kamak__oauth_challenge(oc, server, 401, KAMAK_STR("Bearer"), gen, 1, &asked_a));
    EXPECT_EQ(3, g_w.asked);
    kamak_oauth_client_destroy(oc);
    w_stop();
}

/* The MCP server of the scripted world on an event stream, resumed with the last event id sent. */
UTEST(oauth, a_refused_resumption_is_authorized)
{
    ASSERT_TRUE(w_start());
    g_w.mcp = W_MCP_RESUME;
    char server[64];
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_w.port);
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    for (int pass = 0; pass < 2; pass++) {
        w_reset();
        g_w.gets = g_w.refused_gets = 0;
        g_w.last_id[0] = '\0';
        kamak_oauth_client_options o = w_options();
        kamak_oauth_client *oc = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
        kamak_oauth_tokens t = KAMAK_OAUTH_TOKENS_INIT;
        t.server_url = server;
        t.resource = server;
        t.issuer = issuer;
        t.access_token = "old"; /* good for POSTs only: as if it expired before the GET */
        ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
        if (pass == 1) {
            g_w.redirect = "?error=access_denied&state=$";
        }
        kamak_client *c = connect_with(server, oc);
        ASSERT_TRUE(c != NULL);
        int http = 0;
        kamak_status st = call(c, "x", pass == 0 ? "resumed" : NULL, &http);
        EXPECT_EQ(pass == 0 ? KAMAK_OK : KAMAK_ERR_UNAUTHORIZED, st);
        EXPECT_EQ(1, g_w.asked);
        EXPECT_EQ(1, g_w.refused_gets);
        EXPECT_EQ(pass == 0 ? 1 : 0, g_w.gets);
        EXPECT_STREQ("e1", g_w.last_id); /* on both GETs */
        EXPECT_EQ(pass == 0 ? http : 401, http);
        kamak_client_destroy(c);
        kamak_oauth_client_destroy(oc);
    }
    w_stop();
}

/* An HTTP+SSE server refuses the GET that opens its stream. */
UTEST(oauth, a_refused_http_sse_stream_is_authorized)
{
    ASSERT_TRUE(w_start());
    g_w.mcp = W_MCP_SSE;
    char server[64];
    (void)snprintf(server, sizeof server, "http://127.0.0.1:%u/mcp", (unsigned)g_w.port);
    for (int pass = 0; pass < 2; pass++) {
        w_reset();
        g_w.gets = g_w.refused_gets = 0;
        kamak_oauth_client_options o = w_options();
        kamak_oauth_client *oc = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));
        if (pass == 1) {
            g_w.redirect = "?error=access_denied&state=$";
        }
        kamak_client *c = connect_with(server, oc);
        ASSERT_TRUE(c != NULL);
        int http = 0;
        kamak_status st = call(c, "x", pass == 0 ? "resumed" : NULL, &http);
        EXPECT_EQ(pass == 0 ? KAMAK_OK : KAMAK_ERR_UNAUTHORIZED, st);
        EXPECT_EQ(1, g_w.asked);
        EXPECT_EQ(1, g_w.refused_gets);
        EXPECT_EQ(pass == 0 ? 1 : 0, g_w.gets);
        kamak_client_destroy(c);
        kamak_oauth_client_destroy(oc);
    }
    w_stop();
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
