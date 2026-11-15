/*
 * Patch D3 (EMU-ONLY): bounded printf accumulation for the logger's text buffers.
 *
 * `used += snprintf(buf + used, size - used, ...)` lets `used` pass `size` when a line is truncated (snprintf returns the
 * length it WOULD have written), and the next call then computes `size - used` as a huge size_t.  cov_appendf() returns
 * the new fill level, never more than size - 1, so the buffer stays NUL-terminated and later calls are harmless no-ops.
 * Standalone on purpose (libc only) so that the unit test cov3/test/test_cov_append.c can include it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OURS_COV_APPEND_H
#define OURS_COV_APPEND_H

#include <stdarg.h>
#include <stdio.h>
#include <stddef.h>

static inline size_t __attribute__((format(printf, 4, 5)))
cov_appendf(char *buf, size_t size, size_t used, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (size == 0) {
        return 0;
    }
    if (used >= size - 1) {
        buf[size - 1] = '\0';
        return size - 1;
    }
    va_start(ap, fmt);
    n = vsnprintf(buf + used, size - used, fmt, ap);
    va_end(ap);
    if (n < 0) {
        buf[used] = '\0';
        return used;
    }
    if ((size_t)n >= size - used) {
        return size - 1;    /* truncated: snprintf wrote size - used - 1 characters and the NUL */
    }
    return used + (size_t)n;
}

#endif
