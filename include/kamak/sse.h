/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file sse.h
 * @brief An incremental parser for server-sent events.
 *
 * The parser follows the WHATWG HTML rules for parsing an event stream: CRLF,
 * LF or CR line endings, an optional leading byte order mark, comments, data
 * spread over several lines, and the `event`, `id` and `retry` fields. Feed it
 * the bytes of a stream in pieces of any size; it calls back once for each
 * complete event. Bytes are passed on as received: they are not checked as
 * UTF-8.
 *
 * At the end of a stream, an event that has not been ended by a blank line is
 * never dispatched: the standard discards it. A stream that was cut short
 * therefore loses its last event without an error, so a protocol that needs
 * to know must look for its own final event.
 *
 * A parser is not thread-safe, and it makes no system calls.
 */
#ifndef KAMAK_SSE_H
#define KAMAK_SSE_H

#include "kamak/core.h"

KAMAK_BEGIN_DECLS

typedef struct kamak_sse kamak_sse; /**< An incremental event-stream parser. */

/** Options for kamak_sse_create(). */
typedef struct kamak_sse_options {
    uint32_t struct_size; /**< sizeof(kamak_sse_options); set by the INIT macro. */
    /**
     * The longest line, and the most data in one event (counting the LF that
     * joins two `data` lines). 0: 4 MiB. Longer input fails with
     * #KAMAK_ERR_LIMIT_EXCEEDED.
     */
    size_t max_event_bytes;
} kamak_sse_options;

/** Initializes a ::kamak_sse_options with its defaults. */
#define KAMAK_SSE_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_sse_options)

/**
 * Called once for each complete event that has data. The three slices are
 * borrowed for the duration of the call.
 *
 * @param user  The pointer given to kamak_sse_feed().
 * @param event The event type: "message" unless an `event` field set it.
 * @param data  The values of the event's `data` fields, joined by LF.
 * @param id    The last event ID as of this event (see
 *              kamak_sse_last_event_id()); empty if there is none.
 * @return #KAMAK_OK to go on. Any other status stops kamak_sse_feed(), which
 *         returns it.
 */
typedef kamak_status (*kamak_sse_event_fn)(void *user, kamak_str event, kamak_str data,
                                           kamak_str id);

/**
 * Creates a parser.
 *
 * @param options NULL for the defaults; copied.
 * @param alloc   NULL for the default allocator. Must outlive the parser.
 * @param out     Receives the parser, to free with kamak_sse_free(); NULL on
 *                failure.
 * @return #KAMAK_OK, #KAMAK_ERR_NO_MEMORY, or #KAMAK_ERR_INVALID_ARGUMENT
 *         (#KAMAK_ERR_UNSUPPORTED) for a bad `struct_size`.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_sse_create(const kamak_sse_options *options,
                                                        const kamak_allocator *alloc,
                                                        kamak_sse **out);

/**
 * Parses the next @p len bytes of the stream, and calls @p fn for each event
 * they complete. The bytes are not kept: what the parser still needs is
 * copied.
 *
 * After any error the parser refuses further input with
 * #KAMAK_ERR_INVALID_ARGUMENT until kamak_sse_reset(). @p fn must not call
 * kamak_sse_feed(), kamak_sse_reset() or kamak_sse_free() on the same parser.
 *
 * @param p     The parser.
 * @param bytes The bytes; may be NULL when @p len is 0.
 * @param len   The number of bytes.
 * @param fn    Called for each event.
 * @param user  Passed to @p fn.
 * @return #KAMAK_OK; #KAMAK_ERR_LIMIT_EXCEEDED for a line or an event over
 *         `max_event_bytes`, or an `event` field over 256 bytes;
 *         #KAMAK_ERR_NO_MEMORY; the first status other than #KAMAK_OK that
 *         @p fn returned; or #KAMAK_ERR_INVALID_ARGUMENT for a NULL @p p or
 *         @p fn, NULL @p bytes with a nonzero @p len, a call from @p fn, or a
 *         parser that has failed.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_sse_feed(kamak_sse *p, const char *bytes, size_t len,
                                                      kamak_sse_event_fn fn, void *user);

/**
 * The last event ID: the value of the last `id` field of the last event
 * dispatched, even one without data (which is not passed to the callback).
 * Send it as `Last-Event-ID` when reconnecting. An `id` value longer than 255
 * bytes, or one that contains a NUL byte, is ignored.
 *
 * @param p The parser.
 * @return The ID, borrowed until the next call that changes the parser; empty
 *         if there is none or @p p is NULL.
 */
KAMAK_API kamak_str kamak_sse_last_event_id(const kamak_sse *p);

/**
 * The reconnection time the stream asked for, from its last valid `retry`
 * field (one made only of ASCII digits). Values above 86400000 (a day) are
 * read as 86400000.
 *
 * @param p The parser.
 * @return The time in milliseconds, or -1 if no valid `retry` field was
 *         received or @p p is NULL.
 */
KAMAK_API int64_t kamak_sse_retry_ms(const kamak_sse *p);

/**
 * Prepares @p p for a new stream, as after a reconnect: discards the line
 * and the event being read, any earlier failure, and the state of a leading
 * byte order mark. The last event ID and the reconnection time are kept, so
 * an `id` field of the discarded event is dropped.
 *
 * @param p The parser; NULL does nothing.
 */
KAMAK_API void kamak_sse_reset(kamak_sse *p);

/**
 * Frees @p p.
 *
 * @param p The parser; NULL does nothing.
 */
KAMAK_API void kamak_sse_free(kamak_sse *p);

KAMAK_END_DECLS

#endif /* KAMAK_SSE_H */
