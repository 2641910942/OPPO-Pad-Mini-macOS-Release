// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.

#include "audiox_elf_loader.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Standard ELF64 definitions (self-contained, no Linux <elf.h> needed on macOS)
#define EI_NIDENT 16
#define ELFMAG0 0x7f
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ET_DYN 3
#define EM_AARCH64 183

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_TLS 7
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_GNU_HASH 0x6ffffef5u

#define SHN_UNDEF 0
#define STB_LOCAL 0
#define STB_GLOBAL 1
#define STB_WEAK 2
#define ELF64_ST_BIND(i) ((i) >> 4)
#define ELF64_R_SYM(i) ((uint32_t)((i) >> 32))
#define ELF64_R_TYPE(i) ((uint32_t)((i) & 0xffffffffu))

#define R_AARCH64_NONE 0
#define R_AARCH64_ABS64 257
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026
#define R_AARCH64_RELATIVE 1027

typedef struct {
    unsigned char e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    int64_t d_tag;
    uint64_t d_val;
} Elf64_Dyn;

typedef struct {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} Elf64_Rela;

struct AudioxElfModule {
    uint8_t *base;
    size_t map_size;
    int uses_jit;
    const Elf64_Sym *dynsym;
    const char *dynstr;
    size_t dynstr_sz;
    size_t nsyms;
    const uint32_t *sysv_hash;
    const uint32_t *gnu_hash;
    void (**fini_array)(void);
    size_t fini_count;
};

static size_t page_align_down(size_t v, size_t ps) { return v & ~(ps - 1); }
static size_t page_align_up(size_t v, size_t ps) { return (v + ps - 1) & ~(ps - 1); }

static uint32_t elf_sysv_hash(const char *name) {
    uint32_t h = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static uint32_t elf_gnu_hash(const char *name) {
    uint32_t h = 5381u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h = (h << 5) + h + *p;
    }
    return h;
}

static const Elf64_Sym *lookup_sym_sysv(const AudioxElfModule *mod, const char *name) {
    if (!mod->sysv_hash || !mod->dynsym || !mod->dynstr) return NULL;
    uint32_t nbuckets = mod->sysv_hash[0];
    uint32_t nchains = mod->sysv_hash[1];
    if (nbuckets == 0 || nchains == 0) return NULL;
    const uint32_t *buckets = mod->sysv_hash + 2;
    const uint32_t *chains = buckets + nbuckets;
    uint32_t h = elf_sysv_hash(name);
    for (uint32_t idx = buckets[h % nbuckets]; idx != 0 && idx < nchains; idx = chains[idx]) {
        const Elf64_Sym *s = &mod->dynsym[idx];
        if (s->st_name < mod->dynstr_sz && strcmp(mod->dynstr + s->st_name, name) == 0) {
            if (s->st_shndx != SHN_UNDEF) return s;
        }
    }
    return NULL;
}

static const Elf64_Sym *lookup_sym_gnu(const AudioxElfModule *mod, const char *name) {
    if (!mod->gnu_hash || !mod->dynsym || !mod->dynstr) return NULL;
    uint32_t nbuckets = mod->gnu_hash[0];
    uint32_t symoffset = mod->gnu_hash[1];
    uint32_t bloom_size = mod->gnu_hash[2];
    uint32_t bloom_shift = mod->gnu_hash[3];
    if (nbuckets == 0 || bloom_size == 0) return NULL;

    const uint64_t *bloom = (const uint64_t *)(mod->gnu_hash + 4);
    const uint32_t *buckets = (const uint32_t *)(bloom + bloom_size);
    const uint32_t *chain = buckets + nbuckets;

    uint32_t h = elf_gnu_hash(name);
    uint64_t word = bloom[(h / 64u) % bloom_size];
    uint64_t mask = (1ull << (h % 64u)) | (1ull << ((h >> bloom_shift) % 64u));
    if ((word & mask) != mask) return NULL;

    uint32_t idx = buckets[h % nbuckets];
    if (idx < symoffset) return NULL;
    for (;;) {
        const Elf64_Sym *s = &mod->dynsym[idx];
        uint32_t ch = chain[idx - symoffset];
        if (((ch ^ h) & ~1u) == 0) {
            if (s->st_name < mod->dynstr_sz && strcmp(mod->dynstr + s->st_name, name) == 0) {
                if (s->st_shndx != SHN_UNDEF) return s;
            }
        }
        if (ch & 1u) break;
        idx++;
    }
    return NULL;
}

void *audiox_elf_sym(const AudioxElfModule *mod, const char *sym_name) {
    if (!mod || !sym_name) return NULL;
    const Elf64_Sym *s = NULL;
    if (mod->gnu_hash) s = lookup_sym_gnu(mod, sym_name);
    if (!s && mod->sysv_hash) s = lookup_sym_sysv(mod, sym_name);
    if (!s && mod->dynsym && mod->dynstr && mod->nsyms > 0) {
        for (size_t i = 0; i < mod->nsyms; i++) {
            const Elf64_Sym *cand = &mod->dynsym[i];
            if (cand->st_shndx != SHN_UNDEF && cand->st_name < mod->dynstr_sz &&
                strcmp(mod->dynstr + cand->st_name, sym_name) == 0) {
                s = cand;
                break;
            }
        }
    }
    if (!s || s->st_shndx == SHN_UNDEF) return NULL;
    return mod->base + s->st_value;
}

static void *resolve_symbol(const AudioxElfModule *self,
                            uint32_t sym_idx,
                            AudioxElfModule *const *deps,
                            size_t dep_count,
                            audiox_sym_resolver_fn resolver,
                            void *resolver_ctx,
                            int verbose) {
    const Elf64_Sym *sym = &self->dynsym[sym_idx];
    const char *name = (sym->st_name < self->dynstr_sz) ? (self->dynstr + sym->st_name) : "";
    uint8_t bind = ELF64_ST_BIND(sym->st_info);

    // If defined in self and non-weak (or local), use self definition.
    if (sym->st_shndx != SHN_UNDEF && bind != STB_WEAK) {
        return self->base + sym->st_value;
    }

    // Check dependencies first (e.g., libMNN.so before shims)
    for (size_t i = 0; i < dep_count; i++) {
        void *p = audiox_elf_sym(deps[i], name);
        if (p) return p;
    }

    // If weak and defined in self, prefer self before shim unless shim overrides?
    // Actually check shim first for libc/libm/etc., then self weak definition.
    if (resolver) {
        void *p = resolver(name, resolver_ctx);
        if (p) return p;
    }

    if (sym->st_shndx != SHN_UNDEF) {
        return self->base + sym->st_value;
    }

    if (bind == STB_WEAK) {
        if (verbose) fprintf(stderr, "[elf] weak unresolved symbol (NULL): %s\n", name);
        return NULL;
    }

    fprintf(stderr, "[elf] ERROR: unresolved symbol: %s\n", name);
    return NULL;
}

static int apply_rela(const AudioxElfModule *mod,
                      const Elf64_Rela *rela,
                      size_t count,
                      AudioxElfModule *const *deps,
                      size_t dep_count,
                      audiox_sym_resolver_fn resolver,
                      void *resolver_ctx,
                      int verbose) {
    int unresolved = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t *target = (uint64_t *)(mod->base + rela[i].r_offset);
        uint32_t rtype = ELF64_R_TYPE(rela[i].r_info);
        uint32_t rsym = ELF64_R_SYM(rela[i].r_info);

        switch (rtype) {
        case R_AARCH64_NONE:
            break;
        case R_AARCH64_RELATIVE:
            *target = (uint64_t)(uintptr_t)(mod->base + rela[i].r_addend);
            break;
        case R_AARCH64_ABS64:
        case R_AARCH64_GLOB_DAT:
        case R_AARCH64_JUMP_SLOT: {
            void *addr = resolve_symbol(mod, rsym, deps, dep_count, resolver, resolver_ctx, verbose);
            const Elf64_Sym *sym = &mod->dynsym[rsym];
            if (!addr && ELF64_ST_BIND(sym->st_info) != STB_WEAK) {
                unresolved++;
            } else {
                uint64_t val = (uint64_t)(uintptr_t)addr;
                if (rtype == R_AARCH64_ABS64) val += (uint64_t)rela[i].r_addend;
                *target = val;
            }
            break;
        }
        default:
            fprintf(stderr, "[elf] ERROR: unsupported AArch64 reloc type %u at offset 0x%llx\n",
                    rtype, (unsigned long long)rela[i].r_offset);
            return -1;
        }
    }
    return unresolved == 0 ? 0 : -1;
}

AudioxElfModule *audiox_elf_load(const char *path,
                                 AudioxElfModule *const *deps,
                                 size_t dep_count,
                                 audiox_sym_resolver_fn resolver,
                                 void *resolver_ctx,
                                 int verbose) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[elf] open('%s') failed: %s\n", path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        fprintf(stderr, "[elf] fstat('%s') failed\n", path);
        close(fd);
        return NULL;
    }
    size_t fsize = (size_t)st.st_size;
    uint8_t *file_buf = (uint8_t *)malloc(fsize);
    if (!file_buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < fsize) {
        ssize_t n = read(fd, file_buf + got, fsize - got);
        if (n <= 0) {
            free(file_buf);
            close(fd);
            return NULL;
        }
        got += (size_t)n;
    }
    close(fd);

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file_buf;
    if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
        eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_type != ET_DYN || eh->e_machine != EM_AARCH64) {
        fprintf(stderr, "[elf] '%s' is not an AArch64 ET_DYN ELF64 shared object\n", path);
        free(file_buf);
        return NULL;
    }

    if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0 ||
        eh->e_phoff > fsize ||
        (size_t)eh->e_phnum > (fsize - (size_t)eh->e_phoff) / sizeof(Elf64_Phdr)) {
        fprintf(stderr, "[elf] truncated or invalid program header table in '%s'\n", path);
        free(file_buf);
        return NULL;
    }

    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)(file_buf + eh->e_phoff);
    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_vaddr = 0;
    const Elf64_Phdr *dyn_phdr = NULL;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_TLS) {
            fprintf(stderr, "[elf] ERROR: PT_TLS not supported in '%s'\n", path);
            free(file_buf);
            return NULL;
        }
        if (phdrs[i].p_type == PT_LOAD) {
            if (phdrs[i].p_vaddr < min_vaddr) min_vaddr = phdrs[i].p_vaddr;
            uint64_t end = phdrs[i].p_vaddr + phdrs[i].p_memsz;
            if (end > max_vaddr) max_vaddr = end;
        } else if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
        }
    }
    if (min_vaddr != 0 || max_vaddr == 0 || !dyn_phdr) {
        fprintf(stderr, "[elf] invalid PT_LOAD / PT_DYNAMIC layout in '%s'\n", path);
        free(file_buf);
        return NULL;
    }

    size_t map_size = page_align_up((size_t)max_vaddr, page_sz);
    int uses_jit = 0;
    // Try standard anonymous RW mapping first (allows mprotect -> RX without MAP_JIT).
    void *base = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "[elf] mmap(%zu) failed: %s\n", map_size, strerror(errno));
        free(file_buf);
        return NULL;
    }

    // Check if mprotect -> RX is allowed on plain anonymous memory; if not, retry with MAP_JIT.
    if (mprotect(base, page_sz, PROT_READ | PROT_EXEC) != 0) {
        munmap(base, map_size);
        base = mmap(NULL, map_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (base == MAP_FAILED) {
            fprintf(stderr, "[elf] MAP_JIT mmap(%zu) failed: %s\n", map_size, strerror(errno));
            free(file_buf);
            return NULL;
        }
        uses_jit = 1;
#if defined(__APPLE__) && defined(__aarch64__)
        pthread_jit_write_protect_np(0);
#endif
    } else {
        mprotect(base, page_sz, PROT_READ | PROT_WRITE);
    }

    memset(base, 0, map_size);

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (phdrs[i].p_filesz > phdrs[i].p_memsz ||
            phdrs[i].p_offset > fsize ||
            phdrs[i].p_filesz > fsize - phdrs[i].p_offset) {
            fprintf(stderr, "[elf] truncated PT_LOAD in '%s'\n", path);
            munmap(base, map_size);
            free(file_buf);
            return NULL;
        }
        memcpy((uint8_t *)base + phdrs[i].p_vaddr, file_buf + phdrs[i].p_offset,
               (size_t)phdrs[i].p_filesz);
        // Rewrite Android Bionic stack-canary `mrs xN, TPIDR_EL0` (0xd53bd040|Rd)
        // to Darwin `mrs xN, TPIDRRO_EL0` (0xd53bd060|Rd), because XNU reserves
        // TPIDR_EL0 for libmalloc CPU/magazine IDs while TPIDRRO_EL0 holds the
        // per-thread aligned TSD pointer readable at +0x28.
        if (phdrs[i].p_flags & PF_X) {
            uint32_t *insns = (uint32_t *)((uint8_t *)base + phdrs[i].p_vaddr);
            size_t n_insns = (size_t)phdrs[i].p_filesz / 4u;
            size_t patched = 0;
            for (size_t k = 0; k < n_insns; k++) {
                if ((insns[k] & 0xffffffe0u) == 0xd53bd040u) {
                    insns[k] = 0xd53bd060u | (insns[k] & 0x1fu);
                    patched++;
                }
            }
            if (verbose && patched > 0) {
                fprintf(stderr, "[elf] patched %zu TPIDR_EL0 -> TPIDRRO_EL0 instructions in '%s'\n",
                        patched, path);
            }
        }
    }
    // dyn_phdr points into file_buf: keep only its value before the buffer is released.
    const uint64_t dyn_vaddr = dyn_phdr->p_vaddr;
    free(file_buf);

    AudioxElfModule *mod = (AudioxElfModule *)calloc(1, sizeof(AudioxElfModule));
    if (!mod) {
        munmap(base, map_size);
        return NULL;
    }
    mod->base = (uint8_t *)base;
    mod->map_size = map_size;
    mod->uses_jit = uses_jit;

    const Elf64_Dyn *dyn = (const Elf64_Dyn *)(mod->base + dyn_vaddr);
    const Elf64_Rela *rela = NULL;
    size_t relasz = 0;
    const Elf64_Rela *jmprel = NULL;
    size_t pltrelsz = 0;
    void (**init_array)(void) = NULL;
    size_t init_count = 0;

    for (const Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_SYMTAB:
            mod->dynsym = (const Elf64_Sym *)(mod->base + d->d_val);
            break;
        case DT_STRTAB:
            mod->dynstr = (const char *)(mod->base + d->d_val);
            break;
        case DT_STRSZ:
            mod->dynstr_sz = (size_t)d->d_val;
            break;
        case DT_HASH:
            mod->sysv_hash = (const uint32_t *)(mod->base + d->d_val);
            mod->nsyms = mod->sysv_hash[1];
            break;
        case DT_GNU_HASH:
            mod->gnu_hash = (const uint32_t *)(mod->base + d->d_val);
            break;
        case DT_RELA:
            rela = (const Elf64_Rela *)(mod->base + d->d_val);
            break;
        case DT_RELASZ:
            relasz = (size_t)d->d_val;
            break;
        case DT_JMPREL:
            jmprel = (const Elf64_Rela *)(mod->base + d->d_val);
            break;
        case DT_PLTRELSZ:
            pltrelsz = (size_t)d->d_val;
            break;
        case DT_INIT_ARRAY:
            init_array = (void (**)(void))(mod->base + d->d_val);
            break;
        case DT_INIT_ARRAYSZ:
            init_count = (size_t)(d->d_val / sizeof(void *));
            break;
        case DT_FINI_ARRAY:
            mod->fini_array = (void (**)(void))(mod->base + d->d_val);
            break;
        case DT_FINI_ARRAYSZ:
            mod->fini_count = (size_t)(d->d_val / sizeof(void *));
            break;
        default:
            break;
        }
    }

    if (rela && relasz > 0) {
        if (apply_rela(mod, rela, relasz / sizeof(Elf64_Rela), deps, dep_count,
                       resolver, resolver_ctx, verbose) != 0) {
            audiox_elf_unload(mod);
            return NULL;
        }
    }
    if (jmprel && pltrelsz > 0) {
        if (apply_rela(mod, jmprel, pltrelsz / sizeof(Elf64_Rela), deps, dep_count,
                       resolver, resolver_ctx, verbose) != 0) {
            audiox_elf_unload(mod);
            return NULL;
        }
    }

    if (!uses_jit) {
        // Re-read phdrs from mapped ELF header at base+0 (PT_LOAD[0] maps offset 0 at vaddr 0)
        const Elf64_Ehdr *meh = (const Elf64_Ehdr *)mod->base;
        const Elf64_Phdr *mph = (const Elf64_Phdr *)(mod->base + meh->e_phoff);
        for (uint16_t i = 0; i < meh->e_phnum; i++) {
            if (mph[i].p_type != PT_LOAD) continue;
            int prot = 0;
            if (mph[i].p_flags & PF_R) prot |= PROT_READ;
            if (mph[i].p_flags & PF_W) prot |= PROT_WRITE;
            if (mph[i].p_flags & PF_X) prot |= PROT_EXEC;
            size_t seg_start = page_align_down((size_t)mph[i].p_vaddr, page_sz);
            size_t seg_end = page_align_up((size_t)(mph[i].p_vaddr + mph[i].p_memsz), page_sz);
            if (mprotect(mod->base + seg_start, seg_end - seg_start, prot) != 0) {
                fprintf(stderr, "[elf] mprotect(0x%zx..0x%zx, %d) failed: %s\n",
                        seg_start, seg_end, prot, strerror(errno));
                audiox_elf_unload(mod);
                return NULL;
            }
        }
    } else {
#if defined(__APPLE__) && defined(__aarch64__)
        pthread_jit_write_protect_np(1);
#endif
    }

    sys_icache_invalidate(mod->base, mod->map_size);

    if (verbose) {
        fprintf(stderr, "[elf] loaded '%s' @ %p (%zu bytes, jit=%d, init=%zu)\n",
                path, (void *)mod->base, mod->map_size, uses_jit, init_count);
    }

    // Run DT_INIT_ARRAY constructors
    for (size_t i = 0; i < init_count; i++) {
        uintptr_t fn = (uintptr_t)init_array[i];
        if (fn != 0 && fn != (uintptr_t)-1) {
            init_array[i]();
        }
    }

    return mod;
}

void audiox_elf_unload(AudioxElfModule *mod) {
    if (!mod) return;
    if (mod->base && mod->map_size > 0) {
        munmap(mod->base, mod->map_size);
    }
    free(mod);
}
