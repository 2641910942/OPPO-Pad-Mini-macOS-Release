/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* Minimal host-test kernel API shim so production C drivers (e.g. Opd2515Firmware.c)
 * compile and run directly on macOS/Linux under ASan/UBSan with zero copied code. */
#ifndef OPD_HOST_KERNEL_SHIM_H
#define OPD_HOST_KERNEL_SHIM_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef EFTYPE
#define EFTYPE 79
#endif

typedef int boolean_t;

static inline void *IOMallocData(size_t sz) {
    return calloc(1u, sz ? sz : 1u);
}

static inline void IOFreeData(void *p, size_t sz) {
    (void)sz;
    free(p);
}

#define IOMallocType(T) ((T *)calloc(1u, sizeof(T)))
#define IOFreeType(p, T) do { (void)sizeof(T); free(p); } while (0)

static inline void IOSleep(unsigned ms) {
    (void)ms;
}

#ifndef __APPLE__
static inline size_t strlcpy(char *dst, const char *src, size_t cap) {
    size_t slen = strlen(src);
    if (cap > 0u) {
        size_t take = (slen < cap - 1u) ? slen : (cap - 1u);
        memcpy(dst, src, take);
        dst[take] = '\0';
    }
    return slen;
}
#endif

#endif /* OPD_HOST_KERNEL_SHIM_H */
