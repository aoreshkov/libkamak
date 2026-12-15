/* SPDX-License-Identifier: Apache-2.0 */
/*
 * What the library's own users of the HTTP agent (the MCP HTTP client) need
 * beyond kamak/http_agent.h. Only with KAMAK_HAS_HTTP_CLIENT.
 */
#ifndef KAMAK_TRANSPORT_HTTP_AGENT_INTERNAL_H
#define KAMAK_TRANSPORT_HTTP_AGENT_INTERNAL_H

#include "internal.h"
#include "kamak/http_agent.h"
#include "sse.h"

/*
 * The event-stream parser of @p tr: seed its last_id before the response
 * arrives (a resumed stream without ids keeps its position), read last_id and
 * retry_ms in on_done.
 */
KAMAK__HIDDEN kamak__sse *kamak__http_transfer_sse(kamak_http_transfer *tr);

/*
 * Cancels @p tr without reporting anything more: not even on_done. The
 * transfer's borrowed body and user data may be freed once this returns. Not
 * from inside libcurl, that is, not from on_response, on_data or on_event.
 */
KAMAK__HIDDEN void kamak__http_transfer_abandon(kamak_http_transfer *tr);

/* Waits up to @p timeout_ms for a socket of @p a, even when no transfer runs. */
KAMAK__HIDDEN void kamak__http_agent_wait(kamak_http_agent *a, int timeout_ms);

#endif /* KAMAK_TRANSPORT_HTTP_AGENT_INTERNAL_H */
