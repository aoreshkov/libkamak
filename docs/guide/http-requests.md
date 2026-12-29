# HTTP requests

An application that talks to an HTTP API besides MCP servers, such as a model
API that streams its answer as server-sent events, can use the same libcurl
machinery libkamak's MCP client runs on. `kamak/http_agent.h` offers it as a
small, generic API: an *agent* runs any number of transfers at once, without
threads, and reports each one through callbacks as its bytes arrive.

The agent needs libkamak built with libcurl (`KAMAK_HAS_HTTP_CLIENT` is 1);
otherwise `kamak_http_agent_create()` fails with `KAMAK_ERR_UNSUPPORTED`. In a
multi-threaded program, call `curl_global_init()` once at startup.

## A streaming request

A transfer reports, in order: the response's status and headers once
(`on_response`), then its body, as raw bytes (`on_data`) or as events
(`on_event`), and finally its end (`on_done`), exactly once. The agent makes
progress, and runs the callbacks, only inside `kamak_http_agent_poll()`:

```c
#include <signal.h>

typedef struct answer {
    int status;              /* the HTTP status */
    char error[4096];        /* the start of an error body */
    size_t error_len;
    bool finished;           /* the API's own final event arrived */
    bool done;               /* on_done was called */
    kamak_status end;        /* what on_done reported */
} answer;

/* Header names are compared case-insensitively. */
static bool name_is(kamak_str name, const char *lower)
{
    size_t n = strlen(lower);
    if (name.len != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name.ptr[i];
        if ((c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c) != lower[i]) {
            return false;
        }
    }
    return true;
}

static kamak_status on_head(void *user, int status, const kamak_header *headers, size_t count)
{
    answer *a = user;
    a->status = status;
    for (size_t i = 0; i < count; i++) {
        if (name_is(headers[i].name, "request-id")) {
            fprintf(stderr, "request %.*s\n", (int)headers[i].value.len, headers[i].value.ptr);
        }
    }
    return KAMAK_OK;
}

static kamak_status on_body(void *user, const char *bytes, size_t len)
{
    answer *a = user; /* not an event stream: an error, reported as JSON */
    size_t room = sizeof a->error - a->error_len;
    size_t n = len < room ? len : room;
    memcpy(a->error + a->error_len, bytes, n);
    a->error_len += n;
    return KAMAK_OK;
}

static kamak_status on_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    answer *a = user;
    (void)id;
    if (kamak_str_eq(event, KAMAK_STR("message_stop"))) {
        a->finished = true;
    }
    printf("%.*s: %.*s\n", (int)event.len, event.ptr, (int)data.len, data.ptr);
    return KAMAK_OK; /* any other status stops the transfer, and on_done gets it */
}

static void on_end(void *user, kamak_status st, int http_status)
{
    answer *a = user;
    (void)http_status;
    a->done = true;
    a->end = st;
}

static volatile sig_atomic_t interrupted;

static void on_sigint(int sig)
{
    (void)sig;
    interrupted = 1;
}

/* POSTs @p body to @p url and prints the events of the answer. */
static kamak_status stream(const char *url, const char *token, kamak_str body)
{
    kamak_http_agent *agent = NULL;
    kamak_status st = kamak_http_agent_create(NULL, NULL, &agent);
    if (st != KAMAK_OK) {
        return st;
    }
    answer a = {0};
    kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    cb.on_response = on_head;
    cb.on_data = on_body;
    cb.on_event = on_event;
    cb.on_done = on_end;
    cb.user = &a;
    const kamak_header headers[] = {
        {KAMAK_STR("Content-Type"), KAMAK_STR("application/json")},
        {KAMAK_STR("Authorization"), kamak_str_from_cstr(token)},
    };
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = url;
    o.headers = headers;
    o.header_count = 2;
    o.body = body; /* borrowed until on_done; set copy_body to free it at once */
    o.sse = true;
    o.idle_timeout_ms = 60000; /* the server sends a ping at least this often */
    o.callbacks = &cb;
    kamak_http_transfer *t = NULL;
    st = kamak_http_transfer_start(agent, &o, &t);
    void (*old)(int) = signal(SIGINT, on_sigint);
    while (st == KAMAK_OK && !a.done) {
        if (interrupted && t != NULL) {
            kamak_http_transfer_cancel(t); /* on_done follows, with KAMAK_ERR_CANCELLED */
            t = NULL;
        }
        st = kamak_http_agent_poll(agent, 100);
    }
    signal(SIGINT, old);
    kamak_http_agent_destroy(agent);
    if (st != KAMAK_OK) {
        return st;
    }
    if (a.end == KAMAK_OK && a.status != 200) {
        fprintf(stderr, "HTTP %d: %.*s\n", a.status, (int)a.error_len, a.error);
        return KAMAK_ERR_IO;
    }
    if (a.end == KAMAK_OK && !a.finished) {
        return KAMAK_ERR_IO; /* the stream ended before the API's final event */
    }
    return a.end;
}
```

The callbacks get borrowed slices: copy what must outlive the call. The
transfer handle is valid until its `on_done` returns; the example drops it
once cancelled for that reason. Pass NULL for the handle if the transfer
will never be cancelled.

## Status codes and errors

`on_done` reports how the transfer went, not what the server said:
`KAMAK_OK` means the whole response arrived, whatever its status. A 4xx or
5xx response is reported to `on_response` like a 200 one, and its body goes
to `on_data`. With `sse`, only a body of type `text/event-stream` is read as
events, so an error the server reports as JSON reaches `on_data` rather than
being lost to the event parser.

The other statuses of `on_done` are failures of the transfer itself:
`KAMAK_ERR_CANCELLED`, `KAMAK_ERR_TIMEOUT`, `KAMAK_ERR_LIMIT_EXCEEDED` for a
body, an event or a header block over its limit, `KAMAK_ERR_IO` when the
connection failed or closed before the end of the response, or the status a
callback stopped the transfer with. An event that reports an error inside a
200 stream is an event like any other: what it means is the application's
business.

The agent decides nothing on the application's behalf. It does not retry, it
gives no meaning to 429 or 503, and it does not follow redirects: a 3xx
response is reported with its `Location` header, and the application may
start a new transfer there. Retry policy, backoff and `retry-after` belong to
the application, which sees every status and header.

## Cancelling and timeouts

`kamak_http_transfer_cancel()` closes the transfer's connection at once;
`on_done` then reports `KAMAK_ERR_CANCELLED` from the next poll, and nothing
else is reported for it. A callback may cancel its own transfer or another
one, and may start new ones.

Three timeouts bound a transfer: `connect_timeout_ms` (10 seconds by
default) for the connection and the TLS handshake, `total_timeout_ms` for the
whole transfer, and `idle_timeout_ms` for a silence: no byte sent or received
for that long. A long event stream should leave the total open and set the
idle timeout a little above the interval at which the server sends events or
keep-alive comments.

`kamak_http_agent_destroy()` cancels whatever is still running and calls
each `on_done` before it returns, so per-transfer state can always be freed
in `on_done`.

## An external event loop

An application with its own loop asks the agent which sockets to watch and
how long it may wait, waits together with its other descriptors, then lets
the agent run with a zero timeout:

```c
/* The application's own wait: poll(), epoll, kqueue, WSAPoll(), ... */
int app_wait(const kamak_poll_fd *fds, size_t count, int timeout_ms);

static kamak_status agent_round(kamak_http_agent *agent)
{
    kamak_poll_fd fds[32];
    size_t count = 0;
    int timeout_ms = -1;
    kamak_status st = kamak_http_agent_poll_fds(agent, fds, 32, &count, &timeout_ms);
    if (st != KAMAK_OK) {
        return st; /* KAMAK_ERR_BUFFER_TOO_SMALL: ask again with room for count */
    }
    (void)app_wait(fds, count, timeout_ms);
    return kamak_http_agent_poll(agent, 0);
}
```

Ask again after every call into the agent: the sockets change as transfers
start and end. They belong to libcurl, so watch them but never read, write
or close them. This is also how to react to a signal at once: wait on a
self-pipe or `signalfd` next to the agent's sockets, and cancel from there.

## Limits

A body passed to `on_data` is limited to `max_body_bytes` (64 MiB by
default), and one event, or one line of the stream, to `max_event_bytes` (16
MiB by default, the size of a whole message in the MCP HTTP client). The
standalone parser of [Server-sent events](sse.md) defaults to 4 MiB instead,
since it is not tied to a protocol. A response's header block is limited to
128 KiB and 1024 fields.

## Security

TLS certificates and host names are verified, and only `http` and `https`
URLs are accepted; `ca_file` in `kamak_http_agent_options` names another CA
bundle. The values of the headers a transfer sends are wiped from memory
when it is freed, so an API key does not linger in freed memory.

`configure` hands over each transfer's libcurl handle, for a proxy or a
client certificate. Whatever it changes is the application's responsibility:
turning verification off removes the protection TLS gives, and turning on
`CURLOPT_FOLLOWLOCATION` sends every custom header, an API key included, to
whatever host a redirect names: libcurl drops only custom `Authorization`
and `Cookie` headers when a redirect leads to another host.
