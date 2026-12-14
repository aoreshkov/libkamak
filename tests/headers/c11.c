/* SPDX-License-Identifier: Apache-2.0 */
/* Public headers must compile as strict C11 with every warning enabled. */
#include "kamak/kamak.h"

int kamak_header_check_c11(void);
int kamak_header_check_c11(void)
{
    kamak_str s = KAMAK_STR("x");
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    kamak_sse_options sse = KAMAK_SSE_OPTIONS_INIT;
    return (int)s.len + (int)lim.max_depth + (int)sse.max_event_bytes;
}
