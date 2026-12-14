/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

kamak_str kamak_str_from_cstr(const char *s)
{
    kamak_str r = {NULL, 0};
    if (s != NULL) {
        r.ptr = s;
        r.len = strlen(s);
    }
    return r;
}

bool kamak_str_eq(kamak_str a, kamak_str b)
{
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

void kamak__blank_newlines(char *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '\n' || p[i] == '\r') {
            p[i] = ' ';
        }
    }
}

kamak_status kamak__write_blanking_newlines(kamak__write_fn write, void *ctx, kamak_str msg)
{
    size_t start = 0;
    for (size_t i = 0; i < msg.len; i++) {
        if (msg.ptr[i] != '\n' && msg.ptr[i] != '\r') {
            continue;
        }
        if (i > start) {
            KAMAK__TRY(write(ctx, msg.ptr + start, i - start));
        }
        KAMAK__TRY(write(ctx, " ", 1));
        start = i + 1;
    }
    return msg.len > start ? write(ctx, msg.ptr + start, msg.len - start) : KAMAK_OK;
}
