// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Minimal AArch64 ELF64 shared-object loader for running user-supplied Android
// DSP libraries (libMNN.so + liboplus_audiox.so) natively in macOS ARM64
// userspace without emulation or proprietary binary redistribution.

#ifndef OPD_AUDIOX_ELF_LOADER_H
#define OPD_AUDIOX_ELF_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *(*audiox_sym_resolver_fn)(const char *sym_name, void *ctx);

typedef struct AudioxElfModule AudioxElfModule;

// Load an AArch64 ET_DYN ELF shared object from `path`, apply all AArch64
// relocations (resolving external symbols via `deps[0..dep_count-1]` first and
// then `resolver(sym, ctx)`), protect RX segments, flush icache, and run
// DT_INIT_ARRAY constructors.
AudioxElfModule *audiox_elf_load(const char *path,
                                 AudioxElfModule *const *deps,
                                 size_t dep_count,
                                 audiox_sym_resolver_fn resolver,
                                 void *resolver_ctx,
                                 int verbose);

// Look up an exported symbol in a loaded ELF module (returns NULL if absent).
void *audiox_elf_sym(const AudioxElfModule *mod, const char *sym_name);

// Unload a loaded ELF module (unmaps memory).
void audiox_elf_unload(AudioxElfModule *mod);

#ifdef __cplusplus
}
#endif

#endif // OPD_AUDIOX_ELF_LOADER_H
