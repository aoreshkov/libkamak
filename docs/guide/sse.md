# Server-sent events

Many HTTP APIs stream a response as server-sent events (SSE): a body of
`text/event-stream` in which each event is a few `field: value` lines followed
by a blank line. libkamak's HTTP transports read and write such streams
themselves. `kamak/sse.h` offers the same parser to applications that read an
event stream from another source, such as an HTTP library they already use.

## Parsing a stream

Create a parser, feed it each piece of the body as it arrives, and handle the
events in a callback. The pieces may be cut anywhere, even inside a line or
inside a CRLF; the parser keeps what it needs:

```c
typedef struct stream_state {
    bool finished; /* the API's own "done" event arrived */
} stream_state;

static kamak_status on_sse_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    stream_state *s = user;
    (void)id; /* the last event ID, for a reconnect */
    if (kamak_str_eq(event, KAMAK_STR("done"))) {
        s->finished = true;
        return KAMAK_OK;
    }
    printf("%.*s: %.*s\n", (int)event.len, event.ptr, (int)data.len, data.ptr);
    return KAMAK_OK; /* any other status stops kamak_sse_feed(), which returns it */
}

/* Parses a body that arrived in @p count pieces. */
static kamak_status read_body(const kamak_str *pieces, size_t count)
{
    kamak_sse *parser = NULL;
    kamak_status st = kamak_sse_create(NULL /* 4 MiB events */, NULL /* malloc */, &parser);
    stream_state s = {false};
    for (size_t i = 0; st == KAMAK_OK && i < count; i++) {
        st = kamak_sse_feed(parser, pieces[i].ptr, pieces[i].len, on_sse_event, &s);
    }
    kamak_sse_free(parser);
    if (st == KAMAK_OK && !s.finished) {
        st = KAMAK_ERR_IO; /* the stream was cut short */
    }
    return st;
}
```

The callback runs once for each event that has data. `event` is `"message"`
when the stream sent no `event` field, and `data` joins the event's `data`
lines with LF. The slices are borrowed for the duration of the call, and the
bytes are passed on as received, without a UTF-8 check: a JSON payload is
checked when it is parsed.

A stream that ends inside an event loses that event: the standard discards
an event that no blank line has ended, and the parser reports no error for
it. So the check above looks for the API's own final event rather than
trusting the end of the body.

## Limits and errors

`kamak_sse_options.max_event_bytes` bounds both one line and the data of one
event (4 MiB by default), and an `event` field may be at most 256 bytes.
Longer input fails with `KAMAK_ERR_LIMIT_EXCEEDED`. After any error,
including one the callback returned, the parser refuses further input until
it is reset.

## Reconnecting

`kamak_sse_last_event_id()` is the `id` of the last event dispatched, and
`kamak_sse_retry_ms()` the reconnection time the server asked for (-1 if it
sent none). To resume after a dropped connection, wait that long, send the ID
as the `Last-Event-ID` header of the new request, call `kamak_sse_reset()` and
feed the new body to the same parser. The reset discards the half-read event
and any failure, and keeps the ID and the reconnection time.
