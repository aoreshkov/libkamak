/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streams one HTTP request with the HTTP agent (kamak/http_agent.h) and
 * prints what comes back: each server-sent event, or the body as it arrives.
 *
 *   ./http_stream https://example.com/events
 *   ./http_stream -H 'Authorization: Bearer TOKEN' https://api.example.com/v1/run '{"q":1}'
 *
 * With a body, the request is a POST of JSON; without one, a GET. Ctrl-C
 * cancels the request. The exit status is 0 for a complete 2xx response.
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#  include <fcntl.h>
#  include <io.h>
#endif

#include "kamak/kamak.h"

#define MAX_HEADERS 16

typedef struct state {
    int status;
    bool done;
    kamak_status end;
} state;

static volatile sig_atomic_t interrupted;

static void on_sigint(int sig)
{
    (void)sig;
    interrupted = 1;
}

static kamak_status on_response(void *user, int status, const kamak_header *headers, size_t count)
{
    state *s = user;
    s->status = status;
    fprintf(stderr, "HTTP %d\n", status);
    for (size_t i = 0; i < count; i++) {
        fprintf(stderr, "%.*s: %.*s\n", (int)headers[i].name.len, headers[i].name.ptr,
                (int)headers[i].value.len, headers[i].value.ptr);
    }
    fputc('\n', stderr);
    return KAMAK_OK;
}

static kamak_status on_data(void *user, const char *bytes, size_t len)
{
    (void)user;
    fwrite(bytes, 1, len, stdout);
    fflush(stdout);
    return KAMAK_OK;
}

static kamak_status on_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    (void)user;
    printf("event: %.*s", (int)event.len, event.ptr);
    if (id.len != 0) {
        printf(" (id %.*s)", (int)id.len, id.ptr);
    }
    printf("\n%.*s\n\n", (int)data.len, data.ptr);
    fflush(stdout);
    return KAMAK_OK;
}

static void on_done(void *user, kamak_status st, int http_status)
{
    state *s = user;
    (void)http_status;
    s->done = true;
    s->end = st;
}

/* "Name: value" into a header field (the slices point into @p line). */
static bool parse_header(const char *line, kamak_header *out)
{
    const char *colon = strchr(line, ':');
    if (colon == NULL || colon == line) {
        return false;
    }
    const char *v = colon + 1;
    while (*v == ' ') {
        v++;
    }
    out->name = (kamak_str){line, (size_t)(colon - line)};
    out->value = kamak_str_from_cstr(v);
    return true;
}

int main(int argc, char **argv)
{
#if defined(_WIN32)
    (void)_setmode(_fileno(stdout), _O_BINARY); /* the body as it is: no CR before each LF */
#endif
    kamak_header headers[MAX_HEADERS + 1];
    size_t count = 0;
    int i = 1;
    for (; i + 1 < argc && strcmp(argv[i], "-H") == 0; i += 2) {
        if (count == MAX_HEADERS || !parse_header(argv[i + 1], &headers[count])) {
            fprintf(stderr, "bad header: %s\n", argv[i + 1]);
            return 2;
        }
        count++;
    }
    if (i >= argc || argc - i > 2) {
        fprintf(stderr, "usage: %s [-H 'Name: value']... URL [JSON-BODY]\n", argv[0]);
        return 2;
    }
    const char *url = argv[i];
    const char *body = i + 1 < argc ? argv[i + 1] : NULL;
    if (body != NULL) {
        headers[count].name = KAMAK_STR("Content-Type");
        headers[count].value = KAMAK_STR("application/json");
        count++;
    }

    kamak_http_agent *agent = NULL;
    kamak_status st = kamak_http_agent_create(NULL, NULL, &agent);
    if (st != KAMAK_OK) {
        fprintf(stderr, "agent: %s\n", kamak_status_str(st));
        return 1;
    }
    state s = {0, false, KAMAK_OK};
    kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    cb.on_response = on_response;
    cb.on_data = on_data;
    cb.on_event = on_event;
    cb.on_done = on_done;
    cb.user = &s;
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = url;
    o.headers = headers;
    o.header_count = count;
    if (body != NULL) {
        o.body = kamak_str_from_cstr(body);
    }
    o.sse = true;
    o.callbacks = &cb;
    kamak_http_transfer *t = NULL;
    st = kamak_http_transfer_start(agent, &o, &t);
    (void)signal(SIGINT, on_sigint);
    while (st == KAMAK_OK && !s.done) {
        if (interrupted && t != NULL) {
            kamak_http_transfer_cancel(t);
            t = NULL;
        }
        st = kamak_http_agent_poll(agent, 100);
    }
    kamak_http_agent_destroy(agent);
    if (st == KAMAK_OK) {
        st = s.end;
    }
    if (st != KAMAK_OK) {
        fprintf(stderr, "request: %s\n", kamak_status_str(st));
        return 1;
    }
    return s.status >= 200 && s.status < 300 ? 0 : 1;
}
