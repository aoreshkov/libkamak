/* SPDX-License-Identifier: Apache-2.0 */
/* What the tests need beyond kamak/http_client.h. Only with KAMAK_HAS_HTTP_CLIENT. */
#ifndef KAMAK_TRANSPORT_HTTP_CLIENT_INTERNAL_H
#define KAMAK_TRANSPORT_HTTP_CLIENT_INTERNAL_H

#include "internal.h"
#include "kamak/http_client.h"

/* kamak_http_client_transport_create() with the allocator @p alloc, which outlives the transport.
 */
KAMAK_NODISCARD KAMAK__HIDDEN kamak_status
kamak__http_client_transport_create(const kamak_http_client_options *options,
                                    const kamak_allocator *alloc, kamak_client_transport *out);

#endif /* KAMAK_TRANSPORT_HTTP_CLIENT_INTERNAL_H */
