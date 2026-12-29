/* SPDX-License-Identifier: Apache-2.0 */
/* Public headers must compile as strict C11 with every warning enabled. */
#include "kamak/kamak.h"

int kamak_header_check_c11(void);
int kamak_header_check_c11(void)
{
    kamak_str s = KAMAK_STR("x");
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    kamak_sse_options sse = KAMAK_SSE_OPTIONS_INIT;
    kamak_schema_options so = KAMAK_SCHEMA_OPTIONS_INIT;
    kamak_http_agent_options ao = KAMAK_HTTP_AGENT_OPTIONS_INIT;
    kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    kamak_http_transfer_options to = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    return (int)s.len + (int)lim.max_depth + (int)sse.max_event_bytes + (int)ao.struct_size +
           (int)cb.struct_size + (int)to.max_body_bytes + (int)so.max_depth;
}
