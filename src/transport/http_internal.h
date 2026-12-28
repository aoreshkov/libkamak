/* SPDX-License-Identifier: Apache-2.0 */
/* Parts of the Streamable HTTP adapter for the built-in server. */
#ifndef KAMAK_TRANSPORT_HTTP_INTERNAL_H
#define KAMAK_TRANSPORT_HTTP_INTERNAL_H

#include "kamak/http.h"

#include "internal.h"

/*
 * Gets the exchange of a POST before its message is dispatched, so that it can
 * be cancelled while a handler still runs inside kamak__http_handle(). The
 * exchange is borrowed: take a reference to keep it. Other requests, and those
 * answered without the engine, have none.
 */
typedef struct kamak__http_watch {
    void (*begun)(void *ctx, kamak_http_exchange *x);
    void *ctx;
} kamak__http_watch;

/* kamak_http_handle() with a watch (NULL: none). */
KAMAK__HIDDEN kamak_status kamak__http_handle(kamak_http_endpoint *ep,
                                              const kamak_http_request *req,
                                              const kamak_http_responder *res,
                                              const kamak__http_watch *watch,
                                              kamak_http_exchange **out);
KAMAK__HIDDEN void kamak__http_exchange_ref(kamak_http_exchange *x);
KAMAK__HIDDEN void kamak__http_exchange_unref(kamak_http_exchange *x);
/*
 * The client of an exchange that kamak__http_handle() is still working on has
 * gone: cancels its request, also one not dispatched yet, unless the client
 * can resume the stream. force: cancels that one as well. The exchange stays
 * to be closed as usual. Not under a lock that the responder takes.
 */
KAMAK__HIDDEN void kamak__http_exchange_abort(kamak_http_exchange *x, bool force);

#endif /* KAMAK_TRANSPORT_HTTP_INTERNAL_H */
