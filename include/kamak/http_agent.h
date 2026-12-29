/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file http_agent.h
 * @brief Streaming HTTP requests on libcurl, driven from the caller's loop.
 *
 * An agent runs any number of HTTP or HTTPS requests at once without threads
 * and without blocking: the caller drives it with kamak_http_agent_poll(), or
 * asks kamak_http_agent_poll_fds() which sockets to watch in its own event
 * loop. Each request reports its response headers, then its body as raw bytes
 * or as server-sent events (kamak/sse.h), then its end. An agent keeps
 * connections open between requests to the same server.
 *
 * Available when #KAMAK_HAS_HTTP_CLIENT is 1; otherwise
 * kamak_http_agent_create() fails with #KAMAK_ERR_UNSUPPORTED. In a
 * multi-threaded program call `curl_global_init()` once at startup, before any
 * thread creates an agent.
 *
 * **Callbacks.** Every callback of a request runs inside
 * kamak_http_agent_poll(), except that kamak_http_agent_destroy() ends the
 * requests still running (see there). A callback may start and cancel
 * requests, and may call kamak_http_agent_destroy(), which then takes effect
 * when kamak_http_agent_poll() returns. It must not call
 * kamak_http_agent_poll() or kamak_http_agent_poll_fds().
 *
 * **Policy.** The agent does not retry, does not follow redirects (a 3xx
 * response is reported like any other; its `Location` header tells where to
 * go), and gives no meaning to particular status codes. Those decisions are
 * left to the caller, which sees every status and header.
 *
 * **Security.** TLS certificates and host names are verified, and only
 * `http` and `https` URLs are accepted. Header values given to a request are
 * wiped from memory when it is freed. Whatever the `configure` hook changes on
 * a libcurl handle (turning verification off, following redirects, ...) is the
 * caller's responsibility: libcurl sends custom headers, such as an API key,
 * to every host a redirect leads to.
 *
 * An agent and its requests are not thread-safe: use them from one thread at a
 * time.
 */
#ifndef KAMAK_HTTP_AGENT_H
#define KAMAK_HTTP_AGENT_H

#include "kamak/config.h"
#include "kamak/core.h"
#include "kamak/sse.h"

KAMAK_BEGIN_DECLS

typedef struct kamak_http_agent kamak_http_agent; /**< Runs requests on one libcurl multi handle. */
typedef struct kamak_http_transfer kamak_http_transfer; /**< One request and its response. */

/** Options for kamak_http_agent_create(). */
typedef struct kamak_http_agent_options {
    uint32_t struct_size; /**< sizeof(kamak_http_agent_options); set by the INIT macro. */
    const char *ca_file;  /**< CA bundle for HTTPS. NULL: libcurl's default. Copied. */
    /**
     * Called with each request's `CURL *` easy handle before it starts, to set
     * further libcurl options (proxy, client certificate, ...). Optional. What
     * it sets is the caller's responsibility (see the file description).
     */
    void (*configure)(void *user, void *curl_easy);
    void *user; /**< Passed to @ref configure. */
} kamak_http_agent_options;

/** Initializes a ::kamak_http_agent_options with its defaults. */
#define KAMAK_HTTP_AGENT_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_http_agent_options)

/**
 * What a request reports, in this order: `on_response` once, then `on_data`
 * or `on_event` any number of times, then `on_done` exactly once. Each
 * callback is optional; `user` is passed to all of them. Slices and arrays
 * passed to a callback are borrowed for the duration of the call.
 *
 * A callback that returns a status other than #KAMAK_OK stops the request:
 * nothing more is reported until `on_done`, which gets that status.
 */
typedef struct kamak_http_transfer_callbacks {
    uint32_t struct_size; /**< sizeof(kamak_http_transfer_callbacks); set by the INIT macro. */
    /**
     * The status and header fields of the response, once they have all
     * arrived. Informational (1xx) responses are skipped. Field names are as
     * the server sent them (compare them case-insensitively); values have no
     * surrounding whitespace.
     */
    kamak_status (*on_response)(void *user, int http_status, const kamak_header *headers,
                                size_t header_count);
    /**
     * The next bytes of the body, as they arrive. Used unless the body is read
     * as events (see kamak_http_transfer_options.sse).
     */
    kamak_status (*on_data)(void *user, const char *bytes, size_t len);
    /**
     * One server-sent event, when the body is read as events. Every event is
     * passed on, including one that reports an error inside a 200 response:
     * what an event means is the caller's business, and it does not change the
     * status `on_done` gets. An event left incomplete when the stream ends is
     * dropped (see kamak/sse.h).
     */
    kamak_sse_event_fn on_event;
    /**
     * The request is over; called exactly once. After it returns, the request
     * handle is freed.
     *
     * @param st #KAMAK_OK when the whole response arrived, whatever its HTTP
     *           status; #KAMAK_ERR_CANCELLED after kamak_http_transfer_cancel()
     *           or kamak_http_agent_destroy(); #KAMAK_ERR_TIMEOUT when a
     *           timeout passed; #KAMAK_ERR_LIMIT_EXCEEDED when the body, an
     *           event or the header block was too large;
     *           #KAMAK_ERR_PROTOCOL when the header block is malformed;
     *           #KAMAK_ERR_UNSUPPORTED when libcurl cannot speak to the URL;
     *           #KAMAK_ERR_NO_MEMORY; the status a callback stopped it with; or
     *           #KAMAK_ERR_IO for any other failure (no connection, TLS, a
     *           connection closed before the end of the response, ...).
     * @param http_status The response's status, or 0 if none arrived.
     */
    void (*on_done)(void *user, kamak_status st, int http_status);
    void *user; /**< Passed to every callback. */
} kamak_http_transfer_callbacks;

/** Initializes a ::kamak_http_transfer_callbacks with its defaults. */
#define KAMAK_HTTP_TRANSFER_CALLBACKS_INIT KAMAK_STRUCT_INIT(kamak_http_transfer_callbacks)

/** Options for kamak_http_transfer_start(). */
typedef struct kamak_http_transfer_options {
    uint32_t struct_size; /**< sizeof(kamak_http_transfer_options); set by the INIT macro. */
    /**
     * The method, such as "GET", "POST" or "DELETE". NULL: "GET" without a
     * body, "POST" with one. "HEAD" asks for no body.
     */
    const char *method;
    const char *url; /**< Required: an `http://` or `https://` URL. Copied. */
    /**
     * Request header fields. Copied; their values are wiped when the request
     * is freed. A field given here replaces one libcurl would send by itself,
     * such as `User-Agent` (default `libkamak/` and the version). No
     * `Content-Type` is sent unless given here. With `sse`, `Accept:
     * text/event-stream` is sent unless an `Accept` field is given.
     */
    const kamak_header *headers;
    size_t header_count; /**< Number of entries in `headers`. */
    /**
     * The request body; any bytes. Borrowed until `on_done` returns, unless
     * `copy_body`. A NULL `ptr` with a zero `len` sends no body.
     */
    kamak_str body;
    bool copy_body; /**< Copy `body`, so that the caller may free it at once. */
    /**
     * Read the body as server-sent events, passed to `on_event`, if the
     * response's `Content-Type` is `text/event-stream`. A response of any
     * other type, such as an error reported as JSON, goes to `on_data`.
     */
    bool sse;
    /**
     * With `sse`: the longest line, and the most data in one event. 0: 16 MiB,
     * the same as a whole message of the MCP HTTP client
     * (kamak_http_client_options.max_message_bytes), since one event carries
     * one message. (The standalone parser of kamak/sse.h defaults to 4 MiB:
     * it is not tied to a protocol.)
     */
    size_t max_event_bytes;
    size_t max_body_bytes; /**< A body passed to `on_data`, in total. 0: 64 MiB. */
    /** Time to connect, including the TLS handshake. 0: 10 s. At most INT32_MAX. */
    uint32_t connect_timeout_ms;
    /**
     * Time without a byte sent or received, counted from the start and from
     * each byte since. 0: no limit. A long-lived event stream should set this
     * a little above the interval the server sends events or keep-alive
     * comments at.
     */
    uint32_t idle_timeout_ms;
    uint32_t total_timeout_ms; /**< Time for the whole request. 0: no limit. At most INT32_MAX. */
    /** Required: what the request reports. Copied; not embedded (see VERSIONING.md). */
    const kamak_http_transfer_callbacks *callbacks;
} kamak_http_transfer_options;

/** Initializes a ::kamak_http_transfer_options with its defaults. */
#define KAMAK_HTTP_TRANSFER_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_http_transfer_options)

/**
 * Creates an agent.
 *
 * @param options NULL for the defaults; copied.
 * @param alloc   NULL for the default allocator; used for the agent's own
 *                memory (libcurl uses its own). Must outlive the agent.
 * @param out     Receives the agent, to free with kamak_http_agent_destroy();
 *                NULL on failure.
 * @return #KAMAK_OK, #KAMAK_ERR_NO_MEMORY, #KAMAK_ERR_UNSUPPORTED without
 *         libcurl, or #KAMAK_ERR_INVALID_ARGUMENT (#KAMAK_ERR_UNSUPPORTED) for
 *         a bad `struct_size`.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_agent_create(
    const kamak_http_agent_options *options, const kamak_allocator *alloc, kamak_http_agent **out);

/**
 * Starts a transfer: one request and its response. It makes progress in
 * kamak_http_agent_poll(). When this
 * returns #KAMAK_OK, `on_done` will be called exactly once; otherwise no
 * callback is.
 *
 * @param agent   The agent.
 * @param options The request.
 * @param out     Receives the transfer, for kamak_http_transfer_cancel(); valid
 *                until its `on_done` returns. May be NULL.
 * @return #KAMAK_OK; #KAMAK_ERR_NO_MEMORY; #KAMAK_ERR_UNSUPPORTED when libcurl
 *         refuses an option; #KAMAK_ERR_IO when the transfer cannot be added;
 *         #KAMAK_ERR_INVALID_ARGUMENT (#KAMAK_ERR_UNSUPPORTED) for a bad
 *         `struct_size` of @p options or of its callbacks; or
 *         #KAMAK_ERR_INVALID_ARGUMENT for a NULL @p agent or `url` or
 *         `callbacks`, a URL that is not `http` or `https`, a method that is
 *         not an HTTP token, a header name that is not a token or a value with
 *         CR, LF or NUL, a NULL body `ptr` with a nonzero `len`, or an agent
 *         being destroyed.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_transfer_start(
    kamak_http_agent *agent, const kamak_http_transfer_options *options, kamak_http_transfer **out);

/**
 * Cancels a transfer: its connection is closed, and nothing more is reported
 * but `on_done` with #KAMAK_ERR_CANCELLED, from the next
 * kamak_http_agent_poll(). Does nothing for NULL, for a transfer already
 * cancelled, or from within the transfer's own `on_done`.
 *
 * @param transfer The transfer.
 */
KAMAK_API void kamak_http_transfer_cancel(kamak_http_transfer *transfer);

/**
 * The sockets for an external event loop to watch, and how long it may wait.
 *
 * Wait until one of @p fds is ready for one of its events (an error or a
 * hang-up counts as ready), or until @p timeout_ms has passed (-1: no limit),
 * then call `kamak_http_agent_poll(agent, 0)`. Ask again after every call into
 * the agent: the set changes as requests start and end. The sockets belong to
 * libcurl: watch them, never read, write or close them.
 *
 * Writes at most @p cap entries to @p fds (which may be NULL when @p cap is 0)
 * and sets @p count to the number the agent has. If that is more than @p cap,
 * returns #KAMAK_ERR_BUFFER_TOO_SMALL: ask again with room for @p count.
 *
 * @return #KAMAK_OK, #KAMAK_ERR_BUFFER_TOO_SMALL, #KAMAK_ERR_NO_MEMORY,
 *         #KAMAK_ERR_IO, or #KAMAK_ERR_INVALID_ARGUMENT for a NULL argument or
 *         a call from a callback.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_agent_poll_fds(kamak_http_agent *agent,
                                                                 kamak_poll_fd *fds, size_t cap,
                                                                 size_t *count, int *timeout_ms);

/**
 * Makes progress on every request and runs their callbacks. If nothing is
 * ready, waits up to @p timeout_ms for something to be (-1: no limit, 0: does
 * not wait); returns at once when no request is running.
 *
 * @return #KAMAK_OK; #KAMAK_ERR_IO or #KAMAK_ERR_NO_MEMORY when libcurl
 *         fails as a whole (each request's own failure goes to its
 *         `on_done`); or #KAMAK_ERR_INVALID_ARGUMENT for a NULL @p agent or a
 *         call from a callback.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_agent_poll(kamak_http_agent *agent,
                                                             int timeout_ms);

/**
 * Destroys the agent. Every request still running is cancelled first: its
 * `on_done` is called, from here, with #KAMAK_ERR_CANCELLED, and may not start
 * new requests. Called from a callback, it takes effect when
 * kamak_http_agent_poll() returns.
 *
 * @param agent The agent; NULL does nothing.
 */
KAMAK_API void kamak_http_agent_destroy(kamak_http_agent *agent);

KAMAK_END_DECLS

#endif /* KAMAK_HTTP_AGENT_H */
