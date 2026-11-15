/*
 * S3-3 (EMU-ONLY speed study, ON by default, kill switch OURS_S3_ENVCACHE=0):
 * cached environment probes for diagnostic switches that the original code
 * re-reads with getenv() on every timer tick / register access.
 *
 *   unset, or any value other than "0"
 *                        OURS_ENV_IS_SET("X") reads getenv("X") once per call
 *                        site and then answers from the cached result.
 *   OURS_S3_ENVCACHE=0   OURS_ENV_IS_SET("X") is exactly getenv("X") != NULL
 *                        on every call (the original behaviour).
 *
 * The environment of a running QEMU process never changes, so the two modes
 * give the same answers; only the host cost differs (getenv() walks the whole
 * environment under a lock).  Used at: hw/core/ptimer.c (OURS_TIMER_STATS),
 * hw/timer/armv7m_systick.c (OURS_SYSTICK_LOG), hw/arm/best1700_i2c.c
 * (OURS_I2C_TRACE), hw/arm/ots_regdev.c (OURS_REGDEV_LOG).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OURS_ENVCACHE_H
#define OURS_ENVCACHE_H

#include <stdlib.h>
#include <string.h>

static inline bool ours_s3_envcache_on(void)
{
    static int on = -1;

    if (on < 0) {
        on = ours_s3_switch_on("OURS_S3_ENVCACHE");
    }
    return on;
}

#define OURS_ENV_IS_SET(name) ({                                        \
    static int ours_c_ = -1;                                            \
    bool ours_r_;                                                       \
    if (!ours_s3_envcache_on()) {                                       \
        ours_r_ = getenv(name) != NULL;                                 \
    } else {                                                            \
        if (ours_c_ < 0) {                                              \
            ours_c_ = getenv(name) != NULL;                             \
        } else {                                                        \
            ours_s3_envcache_hits++;                                    \
        }                                                               \
        ours_r_ = ours_c_;                                              \
    }                                                                   \
    ours_r_;                                                            \
})

#endif
