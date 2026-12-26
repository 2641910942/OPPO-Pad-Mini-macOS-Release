// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Android Bionic -> macOS Darwin ABI symbol shim for libMNN.so and
// liboplus_audiox.so. Translates all ABI-divergent libc/pthread/math/log
// entrypoints safely into native macOS calls.

#ifndef OPD_AUDIOX_BIONIC_SHIM_H
#define OPD_AUDIOX_BIONIC_SHIM_H

#ifdef __cplusplus
extern "C" {
#endif

// Symbol resolver callback compatible with audiox_elf_load().
void *audiox_bionic_resolve(const char *sym_name, void *ctx);

// Enable or disable verbose logging of __android_log_print calls (default: off).
void audiox_bionic_set_log_level(int min_prio);

#ifdef __cplusplus
}
#endif

#endif // OPD_AUDIOX_BIONIC_SHIM_H
