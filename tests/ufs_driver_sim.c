// SPDX-License-Identifier: BSD-2-Clause-Patent
// The storage driver of the kernel (bsd/dev/sm8845_ufs.c, put together from the patches by test_ufs_driver_sim.py) against a simulated UFS
// controller with caches, lost answers, errors and resets. Register numbers, request layout and opcodes: JEDEC JESD223 (UFSHCI), JESD220 (UFS)
// and SBC-4, as in Linux include/ufs/ufshci.h and include/ufs/ufs.h. Every scenario runs in a process of its own.
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

// ---- the kernel around the driver
#define vm_offset_t sim_vm_offset_t     // names of their own: a host's headers may have these too
#define vm_size_t sim_vm_size_t
#define boolean_t sim_boolean_t
#define kern_return_t sim_kern_return_t
#define wait_result_t sim_wait_result_t
#define thread_t sim_thread_t
typedef uintptr_t vm_offset_t; typedef size_t vm_size_t; typedef int boolean_t, kern_return_t, wait_result_t; typedef void *thread_t;
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#undef PAGE_SIZE
#undef PAGE_MASK
#undef MIN
#define PAGE_SIZE 4096u
#define PAGE_MASK 4095u
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define FALSE 0
#define TRUE 1
#define KERN_SUCCESS 0
#define VM_WIMG_IO 0
#define KMA_KOBJECT 0
#define KMA_ZERO 0
#define KMA_DATA 0
#define VM_KERN_MEMORY_IOKIT 0
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull
#define kernel_map NULL
#define __builtin_arm_rsr64(name) 0x40000ull            // 64-byte cache lines
#define LCK_GRP_DECLARE(n, s) int n __unused
#define LCK_MTX_DECLARE(n, g) pthread_mutex_t n = PTHREAD_MUTEX_INITIALIZER
#define LCK_SPIN_DECLARE(n, g) pthread_mutex_t n = PTHREAD_MUTEX_INITIALIZER
#define lck_mtx_lock pthread_mutex_lock
#define lck_mtx_unlock pthread_mutex_unlock
#define lck_spin_lock pthread_mutex_lock
#define lck_spin_unlock pthread_mutex_unlock
#define ml_set_interrupts_enabled(on) 0
#define SPEED 20ull                                     // simulated time runs this much faster

#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAILED line %d: %s: ", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); _exit(1); } } while (0)
static bool g_loud;
static volatile bool g_quiet;                  // the boot core at the end of a sleep: a print would stop it
static int klog(const char *fmt, ...) { if (g_quiet) _exit(9); if (g_loud) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); } return 0; }
#define printf klog
#define sm8845_usbcon_printf klog
static void panic(const char *fmt, ...) { (void)fmt; _exit(42); }

static uint64_t mach_absolute_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return ((uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec) * SPEED; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static void real_sleep(uint64_t ns) { struct timespec t = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) }; nanosleep(&t, NULL); }
static void delay_for_interval(uint32_t n, uint64_t scale) { real_sleep(n * scale / SPEED); }

static pthread_mutex_t w_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t w_cond = PTHREAD_COND_INITIALIZER;
struct waiter { const volatile void *event; bool woken; uint64_t until; struct waiter *next; };
static struct waiter *w_list; static __thread struct waiter w_me;
static void assert_wait_timeout(const volatile void *event, int how, uint64_t n, uint64_t scale) {
    (void)how; pthread_mutex_lock(&w_lock);
    w_me = (struct waiter){ event, false, mach_absolute_time() + n * scale, w_list }; w_list = &w_me;
    pthread_mutex_unlock(&w_lock);
}
static void thread_block(void *c) {
    (void)c; pthread_mutex_lock(&w_lock);
    while (!w_me.woken && mach_absolute_time() < w_me.until) {
        struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 200000; if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; ++t.tv_sec; }
        pthread_cond_timedwait(&w_cond, &w_lock, &t);
    }
    for (struct waiter **p = &w_list; *p; p = &(*p)->next) if (*p == &w_me) { *p = w_me.next; break; }
    pthread_mutex_unlock(&w_lock);
}
static void wake(const volatile void *event, bool one) {
    pthread_mutex_lock(&w_lock);
    for (struct waiter *w = w_list; w; w = w->next) if (w->event == event && !w->woken) { w->woken = true; if (one) break; }
    pthread_cond_broadcast(&w_cond); pthread_mutex_unlock(&w_lock);
}
#define thread_wakeup(e) wake((e), false)
#define thread_wakeup_one(e) wake((e), true)
static thread_t current_thread(void) { return NULL; }
static int thread_terminate(thread_t t) { (void)t; pthread_exit(NULL); return 0; }
#define thread_deallocate(t) ((void)(t))
struct start { void (*fn)(void *, wait_result_t); void *arg; };
static void *start_it(void *p) { struct start s = *(struct start *)p; free(p); s.fn(s.arg, 0); return NULL; }
static int kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *out) {
    struct start *s = malloc(sizeof *s); *s = (struct start){ fn, arg }; pthread_t t; *out = NULL; return pthread_create(&t, NULL, start_it, s);
}

static struct { const char *name; uint32_t value; } g_args[8] = { { "ufsprobe", 1u }, { "data-persist", 2u } };
static bool PE_parse_boot_argn(const char *name, void *out, size_t n) {
    for (unsigned i = 0; i < 8u && g_args[i].name; ++i) if (!strcmp(g_args[i].name, name)) { memcpy(out, &g_args[i].value, n); return true; }
    return false;
}

// Switches by name: a driver without one (the author's) simply does not have it.
struct sysctl_req { bool set; int value, was; };
#define SYSCTL_HANDLER_ARGS (void *oidp __unused, void *arg1 __unused, int arg2 __unused, struct sysctl_req *req)
static int sysctl_io_number(struct sysctl_req *r, long long old, size_t n, void *out, int *changed) {
    (void)n; r->was = (int)old; *changed = 0; if (r->set) { *(int *)out = r->value; *changed = 1; } return 0;
}
static struct { const char *name; int *value; uint64_t *count; int (*fn)(void *, void *, int, struct sysctl_req *); } g_ctl[24]; static unsigned g_ctls;
#define REG(id, ...) __attribute__((constructor)) static void reg_##id(void) { g_ctl[g_ctls].name = #id; __VA_ARGS__; ++g_ctls; }
#define CTLFLAG_RW 0
#define CTLFLAG_RD 0
#define CTLFLAG_KERN 0
#define CTLFLAG_LOCKED 0
#define CTLTYPE_INT 0
#define SYSCTL_INT(parent, nbr, id, access, ptr, val, descr) REG(id, g_ctl[g_ctls].value = (ptr)) struct unused_##id
#define SYSCTL_UINT(parent, nbr, id, access, ptr, val, descr) REG(id, g_ctl[g_ctls].value = (int *)(ptr)) struct unused_##id
#define SYSCTL_QUAD(parent, nbr, id, access, ptr, descr) REG(id, g_ctl[g_ctls].count = (ptr)) struct unused_##id
#define SYSCTL_PROC(parent, nbr, id, access, ptr, arg, handler, fmt, descr) REG(id, g_ctl[g_ctls].fn = (handler)) struct unused_##id
static int ctl(const char *name, bool set, int value) {      // the value it had, or -errno
    for (unsigned i = 0; i < g_ctls; ++i) if (!strcmp(g_ctl[i].name, name)) {
        if (g_ctl[i].count) return (int)*g_ctl[i].count;
        if (g_ctl[i].value) { const int was = *g_ctl[i].value; if (set) *g_ctl[i].value = value; return was; }
        struct sysctl_req r = { set, value, 0 }; const int err = g_ctl[i].fn(NULL, NULL, 0, &r); return err ? -err : r.was;
    }
    return -ENOENT;
}

// ---- memory: what the processors see (cpu), what is in memory (mem), and what a cache line held when it was last in step (last)
#define ARENA (96u << 20)
#define RAM_PA 0x880000000ull
#define IO_VA ((vm_offset_t)1 << 60)          // registers
#define UNCACHED_VA ((vm_offset_t)1 << 61)    // memory past the caches
#define SMMU_VA ((vm_offset_t)1 << 59)        // the translation unit, 1 MB
static uint8_t *a_cpu, *a_mem, *a_last; static size_t a_used; static pthread_mutex_t a_lock = PTHREAD_MUTEX_INITIALIZER;
static bool c_one_slot, c_no_gear, c_no_autoh8, c_no_hclkdiv, c_coherent = true, c_half, c_half_data;     // does the controller look into the caches? c_half: only when it writes to memory; c_half_data: not for the data of a write
static vm_offset_t take(size_t n) {
    pthread_mutex_lock(&a_lock); CHECK(a_used + n <= ARENA, "arena"); const size_t at = a_used; a_used += (n + 4095u) & ~(size_t)4095u; pthread_mutex_unlock(&a_lock);
    return (vm_offset_t)(a_cpu + at);
}
static int kmem_alloc(void *m, vm_offset_t *va, size_t n, int f, int t) { (void)m; (void)f; (void)t; *va = take(n); return 0; }
static int kmem_alloc_contig(void *m, vm_offset_t *va, size_t n, int a, int b, int c, int f, int t) { (void)a; (void)b; (void)c; return kmem_alloc(m, va, n, f, t); }
#define kmem_free(m, va, n) ((void)(va))
static bool in_ram(vm_offset_t v) { return v >= (vm_offset_t)a_cpu && v < (vm_offset_t)a_cpu + ARENA; }
static uint64_t kvtophys(vm_offset_t v) { return in_ram(v) ? v - (vm_offset_t)a_cpu + RAM_PA : 0u; }
static __unused vm_offset_t phystokv(uint64_t pa) { CHECK(pa - RAM_PA < ARENA, "phystokv"); return (vm_offset_t)a_cpu + (pa - RAM_PA); }
static vm_offset_t ml_io_map_unmappable(vm_offset_t pa, size_t n, unsigned f) { (void)n; (void)f; return pa >= RAM_PA ? UNCACHED_VA + (pa - RAM_PA) : pa == 0x15000000u ? SMMU_VA : IO_VA; }

// The storage stream's bank of the translation unit (Arm SMMUv2: IDR1, SMR, S2CR, the bank's SCTLR). As the boot firmware left it, translation
// is off and the controller is as coherent as it is built.
#define T_BANK 5u
#define T_CB (0x40000u + T_BANK * 0x10000u)
static uint32_t t_reg[0x100000 / 4]; static int t_wrong;       // 2: another stream in the first place, 3: another stream on the same bank, 5: translation is on
static void t_start(void) { t_reg[0x24 / 4] = 0x90000020u; t_reg[0x800 / 4] = t_wrong == 2 ? 0x80000061u : 0x80000060u; t_reg[0xc00 / 4] = T_BANK; if (t_wrong == 3) { t_reg[0x81c / 4] = 0x80000100u; t_reg[0xc1c / 4] = T_BANK; } t_reg[T_CB / 4u] = t_wrong == 5 ? 0x61u : 0x60u; }
static bool t_coherent(uint64_t pa) { (void)pa; return c_coherent; }
static void sim_civac(uintptr_t p) {
    if (!in_ram(p)) return;
    const size_t at = (p - (vm_offset_t)a_cpu) & ~(size_t)63u;
    if (memcmp(a_cpu + at, a_last + at, 64u)) memcpy(a_mem + at, a_cpu + at, 64u); else memcpy(a_cpu + at, a_mem + at, 64u);
    memcpy(a_last + at, a_cpu + at, 64u);
}
static void dma_out_as(uint64_t pa, void *dst, size_t n, bool seen) { CHECK(pa - RAM_PA + n <= ARENA, "read outside memory %#llx", (unsigned long long)pa); memcpy(dst, (t_coherent(pa) && seen ? a_cpu : a_mem) + (pa - RAM_PA), n); }
static void dma_out(uint64_t pa, void *dst, size_t n) { dma_out_as(pa, dst, n, !c_half); }
static void dma_in(uint64_t pa, const void *src, size_t n) {
    CHECK(pa - RAM_PA + n <= ARENA, "write outside memory %#llx", (unsigned long long)pa); memcpy(a_mem + (pa - RAM_PA), src, n);
    if (t_coherent(pa)) { memcpy(a_cpu + (pa - RAM_PA), src, n); memcpy(a_last + (pa - RAM_PA), src, n); }
}
static uint32_t sim_rd32(vm_offset_t a); static void sim_wr32(vm_offset_t a, uint32_t v);

#include "sm8845_ufs.host.c"                            // the driver

#undef printf
// ---- the controller and the flash behind it
#define DISK_BLOCKS 8192u
#define WIN_FIRST (300000ull + (20ull << 30) / 4096u)   // the Data window: 20 GiB behind the start of the partition
static pthread_mutex_t c_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t c_cond = PTHREAD_COND_INITIALIZER;
static uint32_t c_reg[0x3000 / 4], c_attr[0x10000], c_boot_attr[0x10000], c_pending;
static uint8_t (*c_disk)[4096], c_head[8][4096]; static bool c_ready, c_cached, c_wb[3];
static int c_efisp_mode; /* 0=none, 1=stock BDS + macOS slot0, 2=LUN0 EF00 conflict, 3=foreign slot0 */
static uint8_t c_lun4_head[8][4096];
static uint8_t c_efisp_head[4][4096];
static uint8_t c_efisp_tail[4096];
static unsigned c_efisp_writes;
#define SIM_EFISP_FIRST 100ull
#define SIM_EFISP_BLOCKS 768ull
#define SIM_EFISP_TAIL (SIM_EFISP_FIRST + SIM_EFISP_BLOCKS - 1ull)
static unsigned c_init, c_ua[8];                        // reads of fDeviceInit until it is done; UNIT ATTENTION still to be reported, per unit
struct req { uint64_t utrd, ucd, at; uint32_t dw6, dw7, entries; uint8_t u[32]; struct { uint64_t pa; uint32_t bytes; } e[64]; };
static struct req c_kept[32]; static uint32_t c_held;   // never answered, but the controller still has them: carried out six seconds later, unless it is stopped or told to forget
static bool f_hold;                                     // answer nothing for now but the requests of a reset (slot 16)
static uint64_t f_hold_lba;                             // answer no read or write behind this block for now
static unsigned f_together, f_gather;                   // keep an answer back until so many commands are there (together: multi-block I/O only, 10 ms at most; gather: once)
static uint64_t f_busy_until, f_busy_after, f_bad_lba = ~0ull;         // BUSY or TASK SET FULL until then, and so long after a reset; a block that cannot be read or written
static int f_busy, f_ocs, f_mute, f_mute_after, f_op, f_nolink, f_nostop, f_noclear; static unsigned f_rate; static bool f_each; static uint32_t c_each;    // f_each: only reads and writes stay without an answer, and each group of 16 blocks once
static uint32_t c_seed = 99u;
static unsigned c_resets, c_syncs, c_most, c_count[256], c_fua, c_lates, c_ahit_writes;
#define R(o) c_reg[(o) / 4u]
static uint32_t rnd(uint32_t *s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }
static uint8_t *block_at(uint64_t lba) { return lba < 8u ? c_head[lba] : lba - WIN_FIRST < DISK_BLOCKS ? c_disk[lba - WIN_FIRST] : NULL; }

// Every block that reaches the flash is looked at: it is what is there already, or what a write to this block asked for that is on its way or was an
// error, and may therefore still be carried out. Never anything older than the last write that was reported as done.
static struct { uint64_t want[8]; uint32_t n; } c_asked[DISK_BLOCKS];
static uint64_t c_sum(const void *p) { uint64_t h = 14695981039346656037ull; for (uint32_t i = 0; i < 512u; ++i) { uint64_t v; memcpy(&v, (const uint8_t *)p + i * 8u, 8); h = (h ^ v) * 1099511628211ull; h ^= h >> 29; } return h; }
static bool c_may_write(uint64_t block, const uint8_t *b) {
    if (!memcmp(c_disk[block], b, 4096)) return true;
    const uint64_t s = c_sum(b); for (uint32_t i = 0; i < c_asked[block].n; ++i) if (c_asked[block].want[i] == s) return true;
    return false;
}
static int asked(uint64_t lba, uint32_t n, const void *p, const uint64_t *pages, int fua) {     // around the driver's own function
    uint64_t *s = malloc(n * 8u); for (uint32_t i = 0; i < n; ++i) s[i] = c_sum(pages ? (const uint8_t *)phystokv(pages[i]) : (const uint8_t *)p + i * 4096u);
    pthread_mutex_lock(&c_lock); for (uint32_t i = 0; i < n && lba + i - WIN_FIRST < DISK_BLOCKS; ++i) {
        uint64_t *w = c_asked[lba + i - WIN_FIRST].want; uint32_t *m = &c_asked[lba + i - WIN_FIRST].n; if (*m == 8u) memmove(w, w + 1, 7u * 8u), --*m;
        w[(*m)++] = s[i];
    }
    pthread_mutex_unlock(&c_lock);
#ifdef HAVE_PAGES
    const int rc = pages ? sm8845_ufs_write_pages(lba, n, pages, fua) : sm8845_ufs_write_blocks(lba, n, p, fua);
#else
    const int rc = sm8845_ufs_write_blocks(lba, n, p, fua);
#endif
    pthread_mutex_lock(&c_lock); for (uint32_t i = 0; rc == 0 && i < n; ++i) {
        CHECK(c_sum(c_disk[lba + i - WIN_FIRST]) == s[i], "block %u was reported as written and is not", (unsigned)(lba + i - WIN_FIRST)); c_asked[lba + i - WIN_FIRST].n = 0;
    }
    pthread_mutex_unlock(&c_lock); free(s); return rc;
}
#define sm8845_ufs_write_blocks(lba, n, p, fua) asked(lba, n, p, NULL, fua)
#define sm8845_ufs_write_pages(lba, n, pages, fua) asked(lba, n, NULL, pages, fua)

static void c_attention(void) { c_ua[0] = 2u; for (unsigned i = 1; i < 8u; ++i) c_ua[i] = 1u; }
static void c_stop(void) {      // the controller off: every register and link attribute back to nothing, every request forgotten
    const uint32_t cap = R(REG_CAP), ver = R(REG_VER); memset(c_reg, 0, sizeof c_reg); memset(c_attr, 0, sizeof c_attr); R(REG_CAP) = cap; R(REG_VER) = ver;
    ++c_resets; c_pending = c_held = 0; c_ready = false; memset(c_wb, 0, sizeof c_wb); c_attention();
}
static void c_fetch(uint32_t slot, struct req *q); static unsigned c_multi_io(uint32_t mask); static void c_keep(uint32_t slot, const struct req *q) { c_kept[slot] = *q; c_kept[slot].at = mach_absolute_time() + 6000000000ull; c_held |= 1u << slot; }
static uint32_t sim_rd32(vm_offset_t a) {
    if (a >= UNCACHED_VA) { uint32_t v; memcpy(&v, a_mem + (a - UNCACHED_VA), 4); return v; }
    if (a >= SMMU_VA && a < SMMU_VA + sizeof t_reg) { pthread_mutex_lock(&c_lock); const uint32_t v = t_reg[(a - SMMU_VA) / 4u]; pthread_mutex_unlock(&c_lock); return v; }
    if (a < IO_VA || a >= IO_VA + 0x3000u) return __atomic_load_n((uint32_t *)a, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c_lock); const uint32_t v = R(a - IO_VA); pthread_mutex_unlock(&c_lock); return v;
}
static void c_uic(uint32_t op) {
    const uint32_t id = R(REG_UCMDARG1) >> 16; R(REG_UCMDARG2) = 0; R(REG_IS) |= IS_UCCS;
    if (op == 0x01u || op == 0x03u) R(REG_UCMDARG3) = c_attr[id];
    else if (op == 0x02u || op == 0x04u) {
        c_attr[id] = R(REG_UCMDARG3);
        if (id == 0x1571u && op == 0x02u) {             // power mode change: the link runs as it did under the boot firmware, or not at all
            for (unsigned k = 0; k < 0x10000u; ++k) CHECK(c_attr[k] == c_boot_attr[k], "attribute %#x is %#x, was %#x", k, c_attr[k], c_boot_attr[k]);
            R(REG_IS) |= IS_UPMS; R(REG_HCS) |= 1u << 8;
        }
    } else if (op == 0x16u) { if (f_nolink) R(REG_UCMDARG2) = 1u; else R(REG_HCS) |= HCS_DP; }
    else if (op == 0x18u) R(REG_IS) |= IS_UHXS;
}
static void sim_wr32(vm_offset_t a, uint32_t v) {
    if (a >= UNCACHED_VA) { const size_t at = a - UNCACHED_VA; memcpy(a_mem + at, &v, 4); memcpy(a_cpu + at, &v, 4); memcpy(a_last + at, &v, 4); return; }  // no cache line holds it
    CHECK(a < SMMU_VA || a >= SMMU_VA + sizeof t_reg, "write to the translation unit");
    if (a < IO_VA || a >= IO_VA + 0x3000u) { __atomic_store_n((uint32_t *)a, v, __ATOMIC_RELAXED); return; }
    pthread_mutex_lock(&c_lock);
    switch (a - IO_VA) {
    case REG_IS: R(REG_IS) &= ~v; break;
#ifdef REG_AHIT
    case REG_AHIT:
        if (v != 0u || !g_resetting) {
            CHECK(R(REG_UTRLDBR) == 0u && c_pending == 0u,
                  "REG_AHIT written (%#x) with active UTP transfer (DBR=%#x pending=%#x)",
                  v, R(REG_UTRLDBR), c_pending);
            CHECK((R(REG_HCS) & HCS_UCRDY) != 0u,
                  "REG_AHIT written (%#x) while HCS.UCRDY=0 (HCS=%#x)", v, R(REG_HCS));
            ++c_ahit_writes;
        }
        R(REG_AHIT) = v;
        break;
#endif
    case REG_HCE:
        if ((v & 1u) == 0u && f_nostop) break;          // it goes on with what it has
        if ((v & 1u) == 0u && (R(REG_HCE) & 1u)) c_stop();
        R(REG_HCE) = v & 1u; if (v & 1u) R(REG_HCS) |= HCS_UCRDY;
        break;
    case REG_UICCMD: c_uic(v); break;
    case REG_UTRLRSR:           // from 1 to 0: the doorbell is cleared (JESD223), which says nothing about what the controller has fetched already
        if (!(v & 1u) && (R(REG_UTRLRSR) & 1u)) { for (uint32_t s = 0; s < 32u; ++s) if ((c_pending >> s) & 1u) { struct req q; c_fetch(s, &q); c_keep(s, &q); } c_pending = 0; R(REG_UTRLDBR) = 0; }
        R(REG_UTRLRSR) = v & 1u; if (v & 1u) R(REG_HCS) |= HCS_UTRLRDY; else R(REG_HCS) &= ~HCS_UTRLRDY; break;
    case REG_UTRLCLR: if (!f_noclear) { R(REG_UTRLDBR) &= v; c_pending &= v; c_held &= v; } break;
    case REG_UTRLDBR:
        CHECK((R(REG_UTRLDBR) & v) == 0u, "slot %#x sent while it is busy", v);
        CHECK((R(REG_HCE) & 1u) && (R(REG_UTRLRSR) & 1u) && (R(REG_HCS) & HCS_DP), "request to a stopped controller"); CHECK((c_held & v) == 0u, "slot %#x sent again while the controller has its last request", v);
        R(REG_UTRLDBR) |= v; c_pending |= v; if (f_together != 0u) { const unsigned n = c_multi_io(c_pending); if (n > c_most) c_most = n; }
        pthread_cond_signal(&c_cond); break;
    default: R(a - IO_VA) = v;
    }
    pthread_mutex_unlock(&c_lock);
}
static uint32_t in32(uint64_t pa) { uint32_t v; dma_out(pa, &v, 4); return v; }
static uint32_t cdb32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void c_fetch(uint32_t slot, struct req *q) {
    q->utrd = (R(REG_UTRLBA) | ((uint64_t)R(REG_UTRLBAU) << 32)) + slot * 32u; q->ucd = in32(q->utrd + 16u) | ((uint64_t)in32(q->utrd + 20u) << 32);
    q->dw6 = in32(q->utrd + 24u); q->dw7 = in32(q->utrd + 28u); q->entries = q->dw7 & 0xffffu; CHECK(q->entries <= 64u, "%u entries", q->entries); dma_out(q->ucd, q->u, 32);
    for (uint32_t i = 0; i < q->entries; ++i) { const uint64_t e = q->ucd + (q->dw7 >> 16) * 4u + 16u * i; q->e[i].pa = in32(e) | ((uint64_t)in32(e + 4u) << 32); q->e[i].bytes = in32(e + 12u) + 1u; }
}
static unsigned c_multi_io(uint32_t mask) {     // pending multi-block READ(16)/WRITE(16); never stalls 1-block probes or admin/reset commands
    unsigned n = 0;
    for (uint32_t s = 0; s < 32u; ++s) if ((mask >> s) & 1u) {
        struct req q; c_fetch(s, &q);
        if (q.u[0] == 0x01u && (q.u[16] == 0x88u || q.u[16] == 0x8au) && cdb32(q.u + 26) > 1u) ++n;
    }
    return n;
}
static uint64_t c_lba(const struct req *q) { return ((uint64_t)cdb32(q->u + 18) << 32) | cdb32(q->u + 22); }
static uint8_t *lun4_block_at(uint64_t lba) {
    if (!c_efisp_mode) return NULL;
    if (lba < 8u) return c_lun4_head[lba];
    if (lba >= SIM_EFISP_FIRST && lba < SIM_EFISP_FIRST + 4u) return c_efisp_head[lba - SIM_EFISP_FIRST];
    if (lba == SIM_EFISP_TAIL) return c_efisp_tail;
    return NULL;
}
static void c_data(const struct req *q, bool half) {    // READ(16) or WRITE(16); half: it gives up in the middle
    const bool write = q->u[16] == 0x8au; const uint8_t lun = q->u[2]; const uint64_t lba = c_lba(q); uint32_t left = cdb32(q->u + 26) * 4096u, entry = 0, room = 0; uint64_t at = 0;
    CHECK((lun == 0u || (lun >= 1u && lun <= 5u && (!write || (lun == 4u && c_efisp_mode != 0)))) && left == cdb32(q->u + 12), "lun/length");
    if (half) left = left / 2u & ~4095u;      // a block is written whole or not at all
    for (uint32_t off = 0; left; left -= MIN(left, 4096u), ++off) {
        if (!room) { CHECK(entry < q->entries, "scatter list too short"); at = q->e[entry].pa; room = q->e[entry++].bytes; }
        uint8_t b[4096] = { 0 }; const uint32_t n = MIN(left, 4096u);
        if (lun == 0u) {
            uint8_t *d = block_at(lba + off);
            if (write) { CHECK(lba + off - WIN_FIRST < DISK_BLOCKS, "write outside the window"); dma_out_as(at, b, n, !c_half && !c_half_data); CHECK(c_may_write(lba + off - WIN_FIRST, b), "block %u: nobody asked for this, or something newer was reported as done", (unsigned)(lba + off - WIN_FIRST)); memcpy(d, b, n); c_cached = true; }
            else { if (d) memcpy(b, d, n); dma_in(at, b, n); }
        } else {
            uint8_t *d = (lun == 4u) ? lun4_block_at(lba + off) : NULL;
            if (write) { CHECK(lun == 4u && lba + off == SIM_EFISP_TAIL && cdb32(q->u + 26) == 1u, "illegal LUN4 write lba=%llu", (unsigned long long)(lba + off)); dma_out_as(at, b, n, !c_half && !c_half_data); memcpy(c_efisp_tail, b, n); ++c_efisp_writes; }
            else { if (d) memcpy(b, d, n); dma_in(at, b, n); }
        }
        at += n; room -= n;
    }
}
// One request, c_lock held. false: never answered.
static bool c_serve(uint32_t slot) {
    struct req q; c_fetch(slot, &q); const uint8_t *u = q.u; uint8_t r[64] = { 0 }; r[3] = u[3];
    uint32_t ocs = 0u; const uint8_t op = u[0] == 0x01u ? u[16] : 0u; const bool io = op == 0x88u || op == 0x8au;
    bool hit = f_op == 0 || f_op == op; const bool chance = f_rate != 0u && u[0] == 0x01u && rnd(&c_seed) % 1000u < f_rate;
    if (u[0] == 0x01u) { ++c_count[op]; if (op == 0x8au && (u[17] & 8u)) ++c_fua; }
    if (f_each && hit) hit = io && c_lba(&q) - WIN_FIRST < 512u && !(c_each >> (c_lba(&q) - WIN_FIRST) / 16u & 1u);
    if (f_mute > 0 && hit && u[0] == 0x01u && !(f_mute_after > 0 && f_mute_after--)) { --f_mute; if (f_each) c_each |= 1u << (c_lba(&q) - WIN_FIRST) / 16u; c_keep(slot, &q); return false; }
    if (u[0] == 0x00u) r[0] = 0x20;
    else if (u[0] == 0x16u) {
        r[0] = 0x36; memcpy(r + 12, u + 12, 8); uint32_t v = 0;
        if (u[12] == 0x03u) v = u[13] == 0x02u ? 0x11u : 0u;
        else if (u[13] == 0x01u) { if (u[12] == 0x06u) c_init = 3u; else if (c_init) { v = 1u; if (--c_init == 0u) { c_ready = true; if (f_busy_after) f_busy_until = mach_absolute_time() + f_busy_after; } } }
        else if (u[13] >= 0x0eu && u[13] <= 0x10u) { bool *f = &c_wb[u[13] - 0x0eu]; if (u[12] == 0x06u) *f = true; if (u[12] == 0x07u) *f = false; v = *f; }
        for (int i = 0; i < 4; ++i) r[20 + i] = (uint8_t)(v >> (24 - 8 * i));
    } else {
        r[0] = 0x21; CHECK(u[0] == 0x01u, "UPIU %#x", u[0]); CHECK(c_ready, "command before the device was initialised");
        if (u[2] < 8u && op != 0x12u && c_ua[u[2]]) { --c_ua[u[2]]; r[7] = 0x02; }                      // CHECK CONDITION, UNIT ATTENTION: there was a reset
        else if ((f_busy > 0 && hit && f_busy--) || (hit && mach_absolute_time() < f_busy_until) || (chance && rnd(&c_seed) % 2u)) r[7] = rnd(&c_seed) % 2u ? 0x08 : 0x28;   // BUSY, TASK SET FULL
        else if (io && f_bad_lba - c_lba(&q) < cdb32(u + 26)) r[7] = 0x02;                             // CHECK CONDITION, MEDIUM ERROR
        else {
            if ((f_ocs > 0 && hit && f_ocs--) || chance) ocs = 0x07u;                                  // the controller gave up half way
            if (io) c_data(&q, ocs != 0u);
            else if (op == 0x35u) { if (!ocs) { c_cached = false; ++c_syncs; } }
            else if (op == 0x9eu) { uint8_t b[32] = { 0 }; const uint64_t last = (48ull << 30) / 4096u - 1u; for (int i = 0; i < 8; ++i) b[i] = (uint8_t)(last >> (56 - 8 * i)); b[10] = 0x10; dma_in(q.e[0].pa, b, 32); }
        }
    }
    dma_in(q.ucd + (q.dw6 >> 16) * 4u, r, 64); dma_in(q.utrd + 8u, &ocs, 4);
    return true;
}
static uint32_t c_may(void) {   // which of the waiting requests may be answered now
    if (f_hold) return c_pending & 0x10000u;
    if ((unsigned)__builtin_popcount(c_pending) < f_gather) return 0; else f_gather = 0;
    uint32_t may = c_pending; for (uint32_t s = 0; f_hold_lba && s < 32u; ++s) if ((may >> s) & 1u) { struct req q; c_fetch(s, &q); if (q.u[0] == 0x01u && (q.u[16] == 0x88u || q.u[16] == 0x8au) && c_lba(&q) >= f_hold_lba) may &= ~(1u << s); }
    return may;
}
static void c_late(void) {
    for (uint32_t s = 0; s < 32u; ++s) if (((c_held >> s) & 1u) && mach_absolute_time() > c_kept[s].at) {
        const struct req *q = &c_kept[s]; c_held &= ~(1u << s); ++c_lates; if (q->u[0] == 0x01u && (q->u[16] == 0x88u || q->u[16] == 0x8au)) c_data(q, false);
    }
}
static void *c_run(void *arg) {
    (void)arg; pthread_mutex_lock(&c_lock);
    for (;;) {
        uint32_t may; c_late();
        while ((may = c_may()) == 0u) {
            struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_nsec += 2000000; if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
            if (c_held || c_pending) pthread_cond_timedwait(&c_cond, &c_lock, &until); else pthread_cond_wait(&c_cond, &c_lock);
            c_late();
        }
        if (c_most < f_together && c_multi_io(may) == (unsigned)__builtin_popcount(may)) {
            struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_nsec += 10000000; if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
            while (c_pending && c_most < f_together && c_multi_io(c_pending) == (unsigned)__builtin_popcount(c_pending) && pthread_cond_timedwait(&c_cond, &c_lock, &until) == 0) {}
            if ((may = c_may()) == 0u) continue;
        }
        uint32_t pick = rnd(&c_seed) % 32u; while (!((may >> pick) & 1u)) pick = (pick + 1u) % 32u;       // any order
        c_pending &= ~(1u << pick);
        const bool answered = c_serve(pick), irq = answered && (R(REG_IE) & IS_UTRCS) != 0u;
        if (answered) { R(REG_UTRLDBR) &= ~(1u << pick); R(REG_IS) |= IS_UTRCS; }
        pthread_mutex_unlock(&c_lock); if (irq) sm8845_ufs_irq_handler(NULL); if (rnd(&c_seed) % 4u == 0u) real_sleep(20000); pthread_mutex_lock(&c_lock);
    }
    return NULL;
}
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i)); }
static void sim_start(void) {
    a_cpu = aligned_alloc(4096, ARENA); a_mem = calloc(1, ARENA); a_last = calloc(1, ARENA); c_disk = calloc(DISK_BLOCKS, 4096); memset(a_cpu, 0, ARENA); (void)take(4096); t_start();
    c_attention(); R(REG_CAP) = (c_one_slot ? 0u : 31u) | (c_no_autoh8 ? 0u : (1u << 23)); R(REG_HCE) = 1u; R(REG_HCS) = HCS_UCRDY | HCS_DP | (1u << 8); R(0xc0) = 0x13u; R(0xc4) = 0x15u; R(0xe0) = 0x77u; R(0xfc) = c_no_hclkdiv ? 0u : 0x19u; R(0x284c) = 3u; c_ready = true;
    static const uint16_t set[] = { 0xd002, 0x9007, 0x155e, 0xa00b, 0x9004, 0x15a8, 0x15a7, 0x1568, 0x1583, 0x1560, 0x1580, 0x1569, 0x1584, 0x156a, 0x15b0, 0x15b1, 0x15b2, 0x15b3, 0x15b4, 0x15b5, 0xd041, 0xd042, 0xd043 };
    for (unsigned i = 0; i < sizeof set / sizeof set[0]; ++i) c_attr[set[i]] = 3u + i;
    c_attr[0x1568] = c_no_gear ? 0u : 4u; c_attr[0x1583] = 4u; c_attr[0x15d4] = 1u; c_attr[0x1571] = 0x11u; memcpy(c_boot_attr, c_attr, sizeof c_attr);
    uint8_t *h = c_head[1], *e = c_head[2]; memcpy(h, "EFI PART", 8); h[12] = 92; h[72] = 2; h[80] = 4; h[84] = 128;
    put64(e + 32, 300000u); put64(e + 40, 300000u + (24ull << 30) / 4096u); for (int i = 0; i < 6; ++i) e[56 + 2 * i] = (uint8_t)"unixnu"[i]; e[0] = 1;
    if (c_efisp_mode == 2) {
        static const uint8_t ef00[16] = { 0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b };
        uint8_t *e2 = e + 128; memcpy(e2, ef00, 16); put64(e2 + 32, 1000u); put64(e2 + 40, 2000u);
        for (int i = 0; i < 10; ++i) e2[56 + 2 * i] = (uint8_t)"unixnu_esp"[i];
    }
    const uint32_t ec = crc32_le(e, 512); memcpy(h + 88, &ec, 4); uint32_t hc = crc32_le(h, 92);
    if (c_efisp_mode == 5) hc ^= 0xffffffffu;
    memcpy(h + 16, &hc, 4);
    if (c_efisp_mode != 0) {
        static const uint8_t ef00[16] = { 0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b };
        uint8_t *h4 = c_lun4_head[1], *e4 = c_lun4_head[2];
        memcpy(h4, "EFI PART", 8); h4[12] = 92; h4[72] = 2; h4[80] = 4; h4[84] = 128;
        memcpy(e4, ef00, 16); put64(e4 + 32, SIM_EFISP_FIRST); put64(e4 + 40, SIM_EFISP_TAIL);
        for (int i = 0; i < 5; ++i) e4[56 + 2 * i] = (uint8_t)"efisp"[i];
        const uint32_t ec4 = crc32_le(e4, 512); memcpy(h4 + 88, &ec4, 4);
        uint32_t hc4 = crc32_le(h4, 92);
        if (c_efisp_mode == 4) hc4 ^= 0xffffffffu;
        memcpy(h4 + 16, &hc4, 4);
        c_efisp_head[0][0] = 'M'; c_efisp_head[0][1] = 'Z';
        memcpy(c_efisp_head[1] + 16, "SFB1", 4);
        memset(c_efisp_tail, 0, sizeof(c_efisp_tail));
        for (unsigned i = 0; i < 2048u; ++i) c_efisp_tail[i] = (uint8_t)(0x33u ^ (i & 0xffu));
        const char *slot1 = "SFB1|USB|\\EFI\\CUSTOM.EFI|Custom";
        memcpy(c_efisp_tail + 3072u, slot1, strlen(slot1));
        if (c_efisp_mode == 3) {
            memset(c_efisp_tail + 2048u, 0xdd, 64);
        } else {
            const char *macRec = "SFB1||\\efisp\\UniXNU.efi|macOS 27.3";
            memcpy(c_efisp_tail + 2048u, macRec, strlen(macRec));
        }
    }
    pthread_t t; pthread_create(&t, NULL, c_run, NULL);
    sm8845_ufs_init(); uint64_t blocks = 0; uint32_t size = 0;
    CHECK(sm8845_ufs_wait_ready(60000, &blocks, &size) == 0 && size == 4096u, "the driver does not start"); sm8845_ufs_enable_irq(1);
    if (c_efisp_mode == 5)
        CHECK(sm8845_ufs_set_data_window(WIN_FIRST, DISK_BLOCKS, 1) != 0, "window must fail without LUN0 GPT");
    else
        CHECK(sm8845_ufs_set_data_window(WIN_FIRST, DISK_BLOCKS, 1) == 0, "window");
    real_sleep(30000000);
}

// ---- what the disk is used for
static int ask_reset(void) {
    const int was = ctl("opd_ufs_reset", true, 1);
    return was;
}
static bool g_scattered; static volatile bool g_stop; static int g_errors;
static bool io(bool write, uint64_t lba, uint32_t n, uint8_t *p, uint32_t *seed) {
#ifdef HAVE_PAGES
    if (g_scattered && n <= 512u) {                     // one piece of memory per 4 KB, in no order
        uint64_t pages[512]; uint32_t at[512];
        for (uint32_t i = 0; i < n; ++i) at[i] = i;
        for (uint32_t i = n - 1u; i > 0u; --i) if (rnd(seed) % 3u == 0u) { const uint32_t k = rnd(seed) % (i + 1u), t = at[i]; at[i] = at[k]; at[k] = t; }
        uint8_t *copy = malloc((size_t)n * 4096u); if (write) memcpy(copy, p, (size_t)n * 4096u);
        for (uint32_t i = 0; i < n; ++i) { pages[i] = kvtophys((vm_offset_t)p + at[i] * 4096u); if (write) memcpy(p + (size_t)at[i] * 4096u, copy + (size_t)i * 4096u, 4096u); }
        const struct sm8845_ufs_run run = { WIN_FIRST + lba, n, NULL, pages };
        const bool ok = write ? sm8845_ufs_write_pages(WIN_FIRST + lba, n, pages, 0) == 0 : sm8845_ufs_read_runs(&run, 1u) == 0;
        if (!write) { for (uint32_t i = 0; i < n; ++i) memcpy(copy + (size_t)i * 4096u, p + (size_t)at[i] * 4096u, 4096u); memcpy(p, copy, (size_t)n * 4096u); }
        free(copy); return ok;
    }
#endif
    (void)seed; return (write ? sm8845_ufs_write_blocks(WIN_FIRST + lba, n, p, 0) : sm8845_ufs_read_blocks(WIN_FIRST + lba, n, p)) == 0;
}
#define THREADS 6u
#define SPAN (DISK_BLOCKS / THREADS)
static void *worker(void *arg) {
    const uint32_t me = (uint32_t)(uintptr_t)arg; uint32_t seed = me * 7919u + 1u; uint32_t *want = calloc(SPAN, 4); uint8_t *p = (uint8_t *)take(600u * 4096u);
    for (int round = 0; round < 90; ++round) {
        const uint32_t n = rnd(&seed) % 3u ? 1u + rnd(&seed) % 8u : 1u + rnd(&seed) % 600u, at = rnd(&seed) % (SPAN - n); const bool write = rnd(&seed) % 2u;
        for (uint32_t i = 0; i < n; ++i) for (uint32_t w = 0; w < 1024u; ++w) ((uint32_t *)p)[i * 1024u + w] = write ? (me << 28) ^ ((uint32_t)round << 12) ^ (at + i) ^ (w << 20) : 0xdeadbeefu;
        if (!io(write, me * SPAN + at, n, p, &seed)) { __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED); if (write) for (uint32_t i = 0; i < n; ++i) want[at + i] = ~0u; continue; }
        if (write) memset(p, 0x33, (size_t)n * 4096u);                   // the memory is the caller's again
        for (uint32_t i = 0; i < n; ++i) {
            if (write) { want[at + i] = (uint32_t)round + 1u; continue; }
            for (uint32_t w = 0; want[at + i] != ~0u && w < 1024u; ++w) {
                const uint32_t v = want[at + i] ? (me << 28) ^ ((want[at + i] - 1u) << 12) ^ (at + i) ^ (w << 20) : 0u;
                CHECK(((uint32_t *)p)[i * 1024u + w] == v, "thread %u round %d block %u word %u: %#x, written was %#x", me, round, at + i, w, ((uint32_t *)p)[i * 1024u + w], v);
            }
        }
        if (round % 16 == 15 && sm8845_ufs_sync() != 0) __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
    }
    free(want); return NULL;
}
static void *resetter(void *arg) { (void)arg; while (!g_stop) { (void)ask_reset(); real_sleep(15000000); } return NULL; }
static void load(bool resets) {
    pthread_t t[THREADS], r; g_stop = false; if (resets) pthread_create(&r, NULL, resetter, NULL);
    for (uintptr_t i = 0; i < THREADS; ++i) pthread_create(&t[i], NULL, worker, (void *)i);
    for (unsigned i = 0; i < THREADS; ++i) pthread_join(t[i], NULL);
    g_stop = true; if (resets) pthread_join(r, NULL);
}
static uint32_t pending(void) { pthread_mutex_lock(&c_lock); const uint32_t v = c_pending & 0xffffu; pthread_mutex_unlock(&c_lock); return v; }
struct job { bool write; uint64_t lba; uint32_t n; uint8_t *p; volatile int rc; pthread_t t; };
static void *job_run(void *arg) { struct job *j = arg; uint32_t seed = (uint32_t)j->lba; j->rc = io(j->write, j->lba, j->n, j->p, &seed) ? 0 : -1; return NULL; }
static void job_start(struct job *j, bool write, uint64_t lba, uint32_t n, uint8_t fill) {
    *j = (struct job){ .write = write, .lba = lba, .n = n, .p = (uint8_t *)take((size_t)n * 4096u), .rc = 99 }; memset(j->p, fill, (size_t)n * 4096u); pthread_create(&j->t, NULL, job_run, j);
}
static bool all_are(const uint8_t *p, size_t n, uint8_t v) { for (size_t i = 0; i < n; ++i) if (p[i] != v) return false; return true; }
static uint64_t from_now(uint32_t seconds) { return mach_absolute_time() + seconds * 1000000000ull; }
static uint8_t *buffer(uint8_t fill) { uint8_t *p = (uint8_t *)take(256u * 4096u); memset(p, fill, 256u * 4096u); return p; }

// ---- scenarios
static uint32_t g_boosts, g_boost_inflight;     // the bandwidth vote: calls of the hook, and whether the governor would have seen the transfer then
static void boost_hook(void) { ++g_boosts; g_boost_inflight = sm8845_ufs_get_inflight(); CHECK(pending() == 0u, "sent before the bandwidth was raised"); }
static void s_boost(void) {     // every transfer of data raises the memory bandwidth before its first command, and is active for the governor by then
    uint8_t *p = buffer(1); sm8845_ufs_set_io_boost_hook(boost_hook);
    #define RAISES(what, call) do { g_boosts = g_boost_inflight = 0u; CHECK((call) == 0, what); CHECK(g_boosts != 0u, "%s: not raised", what); CHECK(g_boost_inflight != 0u, "%s: may be lowered meanwhile", what); CHECK(sm8845_ufs_get_inflight() == 0u, "%s: stays active", what); } while (0)
    RAISES("read", sm8845_ufs_read_blocks(WIN_FIRST, 4u, p)); RAISES("write", sm8845_ufs_write_blocks(WIN_FIRST, 4u, p, 0)); RAISES("long write", sm8845_ufs_write_blocks(WIN_FIRST, 256u, p, 1));
#ifdef HAVE_PAGES
    uint64_t pages[4]; for (unsigned i = 0; i < 4u; ++i) pages[i] = kvtophys((vm_offset_t)p + i * 4096u);
    RAISES("write from pages", sm8845_ufs_write_pages(WIN_FIRST, 4u, pages, 0));
#endif
    g_esp_win_first = WIN_FIRST; g_esp_win_last = WIN_FIRST + 256u; g_esp_win_rw = g_esp_win_set = true; g_esp_lease_deadline_us = ~0ull;     // the simulated disk has no ESP: a window onto blocks it has
    RAISES("ESP write", sm8845_ufs_esp_write_blocks(0u, 4u, p, 1)); g_esp_win_set = g_esp_win_rw = false;
    CHECK(sm8845_ufs_write_blocks(1u, 1u, p, 0) != 0 && sm8845_ufs_get_inflight() == 0u, "a refused write stays active");
}
static void s_plain(void) { load(false); CHECK(!g_errors, "%d", g_errors); }
static void s_pages(void) { g_scattered = true; load(false); CHECK(!g_errors, "%d", g_errors); }
static void s_errors(void) { f_rate = 20u; load(false); CHECK(!g_errors, "%d requests were not sent again", g_errors); }
static void s_errors_pages(void) { g_scattered = true; s_errors(); }
static void s_resets(void) { load(true); CHECK(!g_errors, "%d requests lost", g_errors); CHECK(c_resets >= 3u, "%u resets", c_resets); }
static void s_resets_pages(void) { g_scattered = true; s_resets(); }
static void s_sync(void) {      // a refused SYNCHRONIZE CACHE; RamBlock stops all writing for good when this returns an error
    uint8_t *p = buffer(1); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 4u, p, 0) == 0 && c_cached, "write");
    f_op = 0x35; f_busy = 1; CHECK(sm8845_ufs_sync() == 0, "one BUSY to SYNCHRONIZE CACHE is an error for the disk"); CHECK(!c_cached && c_syncs == 1u, "not durable");
}
static void s_busy(void) {      // the device takes nothing for five seconds, then goes on; if it never does, there is an error in the end
    static const int op[3] = { 0x8a, 0x35, 0x88 }; uint8_t *p = buffer(2), *q = buffer(0);
    for (int i = 0; i < 3; ++i) {
        f_op = op[i]; f_busy_until = from_now(5u); const int rc = i == 0 ? sm8845_ufs_write_blocks(WIN_FIRST, 100u, p, 0) : i == 1 ? sm8845_ufs_sync() : sm8845_ufs_read_blocks(WIN_FIRST, 100u, q);
        CHECK(rc == 0, "five seconds of BUSY to %#x are an error for the disk", op[i]); CHECK(mach_absolute_time() >= f_busy_until, "too early");
    }
    CHECK(!memcmp(p, q, 409600u) && !c_cached, "data"); f_op = 0x8a; f_busy_until = ~0ull; const uint64_t t0 = mach_absolute_time();
    CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 4u, p, 0) != 0, "a write that was never taken"); CHECK(mach_absolute_time() - t0 < 60000000000ull, "too late");
}
static void write_and_look(uint32_t seed) {     // straight from the disk of the simulation: what the controller took, not what the caches hold
    static uint8_t *p, *q; if (!p) { p = buffer(0); q = buffer(0); } for (uint32_t i = 0; i < 100u * 4096u; ++i) p[i] = (uint8_t)(rnd(&seed) + i); memset(q, 0, 409600u);
    CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 100u, p, 0) == 0 && !memcmp(c_disk, p, 409600u), "old data on the disk"); CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 100u, q) == 0 && !memcmp(p, q, 409600u), "old data read");
}
static void s_slow_start(void) { f_busy_after = 1500000000ull; CHECK(ask_reset() >= 0, "a device that is busy for a while after a reset"); write_and_look(1u); }
static void s_real_errors(void) {       // what stays an error is reported as one, by a read and a write of several commands too, and by SYNCHRONIZE CACHE
    uint8_t *p = buffer(4);
    for (uint64_t bad = 10u; bad < 256u; bad += 64u) {
        f_bad_lba = WIN_FIRST + bad; CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 256u, p, 0) != 0, "block %d was not written", (int)bad); CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 256u, p) != 0, "block %d was not read", (int)bad);
    }
    f_bad_lba = ~0ull; f_op = 0x35; f_ocs = 100; CHECK(sm8845_ufs_sync() != 0, "nothing was made durable"); f_ocs = 0; CHECK(sm8845_ufs_sync() == 0 && c_syncs == 1u, "the next one works");
}
static void s_waits_for_all(void) {     // a call must not return while the controller still has commands with its memory
    for (int write = 0; write < 2; ++write) {
        struct job j; f_bad_lba = WIN_FIRST + 10u; f_hold_lba = WIN_FIRST + 64u; memset(c_count, 0, sizeof c_count); job_start(&j, write, 0, 256u, 3u);
        for (int i = 0; i < 2000 && c_count[write ? 0x8a : 0x88] < 5u; ++i) real_sleep(100000);
        real_sleep(20000000); CHECK(j.rc == 99, "returned with %#x still on their way", pending()); f_hold_lba = 0; pthread_join(j.t, NULL); CHECK(j.rc != 0 && !pending(), "result %d", j.rc); f_bad_lba = ~0ull;
    }
}
static void s_fua(void) { uint8_t *p = buffer(5); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 100u, p, 0) == 0 && !c_fua, "not asked for"); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 100u, p, 1) == 0 && c_fua == 2u, "force unit access: %u commands", c_fua); }
static void s_silent(void) {    // five requests without an answer; the author's driver gives the disk up after four
    uint8_t *p = buffer(7), *q = buffer(0);
    for (int i = 0; i < 5; ++i) {
        f_op = i % 2 ? 0x8a : 0x88; f_mute = 1;
        CHECK((i % 2 ? sm8845_ufs_write_blocks(WIN_FIRST, 64u, p, 0) : sm8845_ufs_read_blocks(WIN_FIRST, 64u, q)) == 0, "request %d without an answer", i);
    }
    CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 64u, q) == 0 && !memcmp(p, q, 64u * 4096u), "data");
}
static void s_one_reset(void) { // six requests without an answer at once: one reset is enough for all of them
    struct job j[6]; f_gather = 6u; f_op = 0x8a; f_mute = 6; for (unsigned i = 0; i < 6u; ++i) job_start(&j[i], true, i * 16u, 16u, (uint8_t)(i + 1u));
    for (unsigned i = 0; i < 6u; ++i) { pthread_join(j[i].t, NULL); CHECK(j[i].rc == 0 && all_are(c_disk[i * 16u], 16u * 4096u, (uint8_t)(i + 1u)), "write %u", i); } CHECK(c_resets == 1u, "%u resets", c_resets);
}
static void silent_many(unsigned n) {   // the memory of a request belongs to its caller again when the call returns: whatever the controller still has must not touch it
    struct job j[20]; f_each = true; f_mute = (int)n; for (unsigned i = 0; i < n; ++i) job_start(&j[i], i % 2u, i * 16u, 16u, (uint8_t)(i + 1u));
    for (unsigned i = 0; i < n; ++i) { pthread_join(j[i].t, NULL); if (ctl("opd_ufs_recover", false, 0) == 1) CHECK(j[i].rc == 0, "request %u", i); memset(j[i].p, 0x77, 16u * 4096u); }
    real_sleep(400000000); for (unsigned i = 0; i < n; ++i) { CHECK(all_are(j[i].p, 16u * 4096u, 0x77), "request %u wrote into memory that was given back", i); if (i % 2u) CHECK(c_disk[i * 16u][0] != 0x77, "memory of somebody else on the disk"); }
}
static void s_silent_many(void) { silent_many(14u); }
static void s_silent_pages(void) { g_scattered = true; silent_many(14u); }
static void s_silent_more(void) { silent_many(20u); uint8_t *p = buffer(1); CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 64u, p) == 0 && c_resets >= 1u, "after %u resets", c_resets); }
static void s_silent_write(void) {      // without a reset nobody knows what became of a write: an error, and never a second one that the first could overtake
    uint8_t *p = buffer(6); f_op = 0x8a; f_mute = 1; memset(c_count, 0, sizeof c_count); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 16u, p, 0) != 0 && !c_resets, "a write without an answer"); CHECK(c_count[0x8a] == 1u, "sent %u times", c_count[0x8a]);
}
static void s_no_clear(void) {  // no reset, and the controller does not let the request go: panic (42) here too
    uint8_t *p = buffer(1); f_noclear = 1; f_op = 0x88; f_mute = 1; (void)sm8845_ufs_read_blocks(WIN_FIRST, 8u, p); _exit(7);
}
static void s_few_slots(void) { // every slot lost: errors, not a wait for ever
    uint8_t *p = buffer(1); alarm(20); f_op = 0x8a; f_mute = 4; for (int i = 0; i < 4; ++i) CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 8u, p, 0) != 0, "write %d", i);
    CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 8u, p, 0) != 0 && sm8845_ufs_read_blocks(WIN_FIRST, 8u, p) != 0, "a disk without slots answers");
}
static uint8_t *g_mine; static volatile int g_rc = 99;
static void *one_write(void *arg) { (void)arg; g_rc = sm8845_ufs_write_blocks(WIN_FIRST, 64u, g_mine, 0); return NULL; }
static void s_bystander(void) { // six resets for other reasons take the same write away: not its fault, so it must not fail (Linux: DID_REQUEUE)
    pthread_t t; uint8_t *q = buffer(0); g_mine = buffer(6); f_hold = true; pthread_create(&t, NULL, one_write, NULL);
    for (int i = 0; i < 6; ++i) { while (!pending() && g_rc == 99) real_sleep(20000); (void)ask_reset(); }
    pthread_mutex_lock(&c_lock); f_hold = false; pthread_cond_signal(&c_cond); pthread_mutex_unlock(&c_lock); pthread_join(t, NULL);
    CHECK(c_resets >= 6u, "%u resets", c_resets); CHECK(g_rc == 0, "a write failed because of the resets of others"); CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 64u, q) == 0 && !memcmp(g_mine, q, 64u * 4096u), "data");
}
static void *switcher(void *arg) {      // every switch may be changed while the disk is in use
    static const char *const all[] = { "opd_ufs_coherent", "opd_ufs_direct", "opd_ufs_read_pipe", "opd_ufs_write_pipe", "opd_ufs_no_early_poll" };
    uint32_t s = 5u; (void)arg;
    while (!g_stop) { const uint32_t k = rnd(&s) % 5u; (void)ctl(all[k], true, (int)(rnd(&s) % (k == 2u || k == 3u ? 9u : 2u))); real_sleep(300000); }
    return NULL;
}
static void s_switches(void) {
    pthread_t t; f_rate = 30u; g_stop = false; pthread_create(&t, NULL, switcher, NULL); load(false); pthread_join(t, NULL); CHECK(!g_errors, "%d", g_errors);
}
static void s_silent_sync(void) { uint8_t *p = buffer(3); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 1u, p, 0) == 0, "write"); f_op = 0x35; f_mute = 1; CHECK(sm8845_ufs_sync() == 0 && !c_cached, "SYNCHRONIZE CACHE lost to a reset"); }
static void s_no_link(void) {   // the link never comes back: errors for everybody, no hang, no write
    uint8_t *p = buffer(1); f_nolink = 1; f_op = 0x88; f_mute = 1;
    CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 8u, p) != 0 && sm8845_ufs_write_blocks(WIN_FIRST, 8u, p, 0) != 0 && sm8845_ufs_sync() != 0, "a disk without a link answers");
}
static void s_no_stop(void) {   // it cannot even be stopped and still holds the memory of a request: panic (42) instead of a write into memory of others
    uint8_t *p = buffer(1); f_nostop = 1; f_op = 0x88; f_mute = 1; (void)sm8845_ufs_read_blocks(WIN_FIRST, 8u, p); _exit(7);
}
static void s_no_stop_many(void) {      // the same with six: stopping the list clears the doorbell, which must not count as "they are done"
    struct job j[6]; f_nostop = 1; f_mute = 6; for (unsigned i = 0; i < 6u; ++i) job_start(&j[i], i % 2u, i * 16u, 16u, 1u);
    for (unsigned i = 0; i < 6u; ++i) pthread_join(j[i].t, NULL); _exit(7);
}
static void s_old_ways(void) {  // recovery off: an error goes to the caller, and the controller forgets the request before its memory is given back
    uint8_t *p = buffer(1); (void)ctl("opd_ufs_recover", true, 0); f_op = 0x88; f_busy = 1; CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 8u, p) != 0, "sent again although switched off");
    f_mute = 1; CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 8u, p) != 0 && !c_resets, "reset although switched off");
    if (ctl("opd_ufs_direct", false, 0) == 1) CHECK((R(REG_UTRLDBR) | c_held) == 0u, "the controller still has the request");
    f_mute = 0; CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 8u, p) == 0, "the next one works");
}
static void set_together(unsigned n) { pthread_mutex_lock(&c_lock); c_most = 0; f_together = n; pthread_cond_signal(&c_cond); pthread_mutex_unlock(&c_lock); }
static unsigned most_seen(void) { pthread_mutex_lock(&c_lock); const unsigned v = c_most; pthread_mutex_unlock(&c_lock); return v; }
static unsigned resets_seen(void) { pthread_mutex_lock(&c_lock); const unsigned v = c_resets; pthread_mutex_unlock(&c_lock); return v; }
static void s_parallel(void) { uint8_t *p = buffer(5); set_together(2u); for (int i = 0; i < 20 && most_seen() < 2u; ++i) CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 256u, p) == 0, "read"); CHECK(most_seen() >= 2u, "one command at a time"); CHECK(resets_seen() == 0u, "%u resets", resets_seen()); }
static void s_parallel_write(void) { uint8_t *p = buffer(5); set_together(2u); for (int i = 0; i < 20 && most_seen() < 2u; ++i) CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 256u, p, 0) == 0, "write"); CHECK(most_seen() >= 2u, "one command at a time"); CHECK(resets_seen() == 0u, "%u resets", resets_seen()); }
static int coherent_now(void) { for (int i = 0; i < 200 && ctl("opd_ufs_coherent", false, 0) == 0; ++i) real_sleep(10000000); return ctl("opd_ufs_coherent", false, 0); }     // decided by the start thread
static void s_coherent(void) {  // used only with a controller that looks into the caches, for writes only when that was seen too; may be switched under load
    const bool full = c_coherent && !c_half; const int now = coherent_now(); CHECK((now == 1) == full, "coherent=%d with a controller that is %scoherent", now, full ? "" : "not ");
    CHECK(ctl("opd_ufs_coherent_writes", false, 0) <= 0, "writes before any was looked at"); for (uint32_t i = 0; i < 40u; ++i) write_and_look(i);
    const int w = ctl("opd_ufs_coherent_writes", false, 0); CHECK(w == (!full ? 0 : c_half_data ? -1 : 1), "writes=%d", w);
    if (full) for (int on = 0; on < 2; ++on) { CHECK(ctl("opd_ufs_coherent", true, on) == !on && ctl("opd_ufs_coherent", false, 0) == on && ctl("opd_ufs_coherent_writes", false, 0) == 0, "switched to %d", on); for (uint32_t i = 0; i < 40u; ++i) write_and_look(i + 50u); }
}
static void s_preconditions(void) { const int now = coherent_now(); CHECK(now == -t_wrong, "coherent=%d", now); write_and_look(1u); }     // the stream is not as expected: left alone
static void s_proof_reset(void) {       // a command of the proof gets no answer; the reset has to work whatever the controller sees, and the slot must not be used while the controller has it
    CHECK(coherent_now() != 1 || ctl("opd_ufs_coherent", true, 0) == 1, "off"); const bool recover = ctl("opd_ufs_recover", false, 0) == 1; f_op = 0x88; f_mute_after = 2; f_mute = 1; (void)ctl("opd_ufs_coherent", true, 1);
    CHECK(f_mute == 0 && c_resets == recover, "%u resets", c_resets); f_op = 0; load(false); CHECK(!g_errors, "%d", g_errors);
}
static void *reader(void *arg) {        // 1 MB at a time, without a pause
    uint8_t *p = (uint8_t *)take(256u * 4096u); (void)arg; while (!g_stop) if (sm8845_ufs_read_blocks(WIN_FIRST, 256u, p) != 0 || !all_are(p, 256u * 4096u, 9u)) __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED); return NULL;
}
static void s_switch_load(void) {       // the switch works while eight threads read all the time, and does not stop them
    pthread_t t[8]; uint8_t *p = buffer(9); int bad = 0; CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 256u, p, 0) == 0 && coherent_now() == 1, "start");
    for (int i = 0; i < 8; ++i) pthread_create(&t[i], NULL, reader, NULL); real_sleep(5000000);
    for (int i = 0; i < 20; ++i) { bad += ctl("opd_ufs_coherent", true, i % 2) < 0; const unsigned was = c_count[0x88]; for (int k = 0; k < 1000 && c_count[0x88] == was; ++k) real_sleep(100000); CHECK(c_count[0x88] != was, "the readers stand still"); }
    g_stop = true; for (int i = 0; i < 8; ++i) pthread_join(t[i], NULL); CHECK(!bad && !g_errors, "%d of 20 switches failed, %d reads", bad, g_errors);
}
static void s_booster(void) {
    uint8_t *p = buffer(1); for (int i = 0; i < 200 && ctl("opd_ufs_wb", false, 0) != 1; ++i) real_sleep(10000000);     // done by the start thread
    CHECK(c_wb[0] && c_wb[1] && c_wb[2] && ctl("opd_ufs_wb", false, 0) == 1, "not on after the start");
    CHECK(ask_reset() >= 0 && !c_wb[0], "reset"); CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 1u, p, 0) == 0 && c_wb[0] && c_wb[2], "not on again after a reset");
    CHECK(ctl("opd_ufs_wb", true, 0) == 1 && !c_wb[0] && !c_wb[1] && !c_wb[2], "off");
}

static void s_keeps(void) {     // what was set before a reset is so after it: registers of the vendor, interrupt, request list, auto-hibernate; and a write booster that is off
    static const uint32_t reg[] = { 0x18, REG_IE, REG_UTRLBA, REG_UTRLBAU, REG_UTRLRSR, 0xc0, 0xc4, 0xd0, 0xd8, 0xdc, 0xe0, 0xf8, 0xfc, 0x284c }; uint32_t was[sizeof reg / sizeof reg[0]]; uint8_t *p = buffer(1);
    real_sleep(100000000); R(0x18) = 0x1005u; for (unsigned i = 0; i < sizeof reg / sizeof reg[0]; ++i) was[i] = R(reg[i]); CHECK(R(REG_IE) == IS_UTRCS, "no interrupt"); CHECK(ask_reset() >= 0 && c_resets == 1u, "reset");
    for (unsigned i = 0; i < sizeof reg / sizeof reg[0]; ++i) CHECK(R(reg[i]) == was[i], "register %#x is %#x, was %#x", reg[i], R(reg[i]), was[i]);
    CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 1u, p, 0) == 0 && !c_wb[0] && !c_wb[1] && !c_wb[2], "the write booster was off");
}
#ifdef HAVE_SLEEP
static int g_lost;      // what the translation unit forgets in the sleep, 0 = nothing
static void *writer(void *arg) {        // until the disk is gone
    uint8_t *p = (uint8_t *)take(16u * 4096u); const uint64_t at = WIN_FIRST + (uint64_t)(uintptr_t)arg * 16u;
    for (uint32_t i = 1; !g_stop; ++i) { memset(p, (int)(i % 251u), 16u * 4096u); if (sm8845_ufs_write_blocks(at, 16u, p, 0) != 0) { __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED); break; } }
    return NULL;
}
static unsigned all_sent(void) { unsigned n = 0; pthread_mutex_lock(&c_lock); for (unsigned i = 0; i < 256u; ++i) n += c_count[i]; pthread_mutex_unlock(&c_lock); return n; }
static void s_sleep(void) {     // the platform sleeps under four writers, and the interconnect looks into the caches afterwards only if nothing is forgotten
    static const struct { uint32_t reg, flip; } lost[] = { { 0, 0 }, { 0x800, 1 }, { 0xc00, 0x100 }, { 0x10000u + 4u * T_BANK, 0x300 }, { 0x10800u + 4u * T_BANK, 1 }, { T_CB, 0x20 }, { T_CB, 1 }, { 0, 1 }, { 0x804, 0x80000100u } };
    CHECK(g_lost >= 0 && g_lost < (int)(sizeof lost / sizeof lost[0]), "which"); if (g_lost == 8) t_reg[0xc04 / 4] = T_BANK;     // 8: another stream on the same bank
    const bool relies = coherent_now() == 1; pthread_t t[4]; for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, writer, (void *)(uintptr_t)i);
    for (int i = 0; i < 1000 && relies && ctl("opd_ufs_coherent_writes", false, 0) != 1; ++i) real_sleep(1000000); real_sleep(5000000); CHECK(!g_errors, "before the sleep");
    for (;;) { lck_spin_lock(&g_q_lock); if (R(REG_UTRLDBR) == 0u) break; lck_spin_unlock(&g_q_lock); real_sleep(20000); }        // no request on its way, and every thread stands somewhere
    pthread_mutex_lock(&c_lock); t_reg[lost[g_lost].reg / 4] ^= lost[g_lost].flip; if (g_lost) c_coherent = false; pthread_mutex_unlock(&c_lock);
    const unsigned sent = all_sent(); g_quiet = true; sm8845_ufs_coherent_check(); g_quiet = false; lck_spin_unlock(&g_q_lock);
    const bool gone = g_lost != 0 && relies; CHECK(ctl("opd_ufs_coherent_lost", false, 0) == gone && g_dead == gone, "%d: %s", g_lost, gone ? "not noticed" : "the disk was given up");
    real_sleep(20000000); g_stop = true; for (int i = 0; i < 4; ++i) pthread_join(t[i], NULL); CHECK(g_errors == (gone ? 4 : 0), "%d writers failed", g_errors);
    uint8_t *p = buffer(3); CHECK(gone ? all_sent() == sent : all_sent() > sent, "%u requests after the sleep", all_sent() - sent); if (!gone) { write_and_look(3); return; }
    CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 1u, p) != 0 && sm8845_ufs_write_blocks(WIN_FIRST, 1u, p, 0) != 0 && sm8845_ufs_sync() != 0 && all_sent() == sent, "a disk that was given up answers");
}
#endif
#ifdef HAVE_EFISP_SWITCH
static void s_efisp_switch_stock(void) {
    uint8_t orig_prefix[2048], orig_slot1[1024];
    memcpy(orig_prefix, c_efisp_tail, 2048);
    memcpy(orig_slot1, c_efisp_tail + 3072, 1024);
    int probed = 0, ok = 0, lun0_ef00 = 0, d3d = 0, d3e = 0, kind = 0;
    sm8845_ufs_efisp_get_caps(&probed, &ok, &lun0_ef00, &d3d, &d3e, &kind);
    CHECK(probed == 1 && ok == 1 && lun0_ef00 == 0 && d3d == 0 && d3e == 0 && kind == OPD_EFISP_SLOT_MACOS,
          "bad stock probe: probed=%d ok=%d ef00=%d 3d=%d 3e=%d kind=%d", probed, ok, lun0_ef00, d3d, d3e, kind);
    CHECK(c_efisp_writes == 0u, "writes before switch");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_OK, "switch failed");
    CHECK(c_efisp_writes == 1u, "expected 1 efisp write, got %u", c_efisp_writes);
    CHECK(!g_efisp_tail_armed, "tail arm left open!");
    CHECK(memcmp(c_efisp_tail, orig_prefix, 2048) == 0, "prefix corrupted");
    CHECK(memcmp(c_efisp_tail + 3072, orig_slot1, 1024) == 0, "slot1 corrupted");
    CHECK(strcmp((const char *)(c_efisp_tail + 2048), OPD_EFISP_ANDROID_RECORD) == 0, "slot0 mismatch");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_ALREADY, "second call not idempotent");
    CHECK(c_efisp_writes == 1u, "second call should perform 0 writes");
}
static void s_efisp_lun0_ef00(void) {
    int probed = 0, ok = 0, lun0_ef00 = 0, d3d = 0, d3e = 0, kind = 0;
    sm8845_ufs_efisp_get_caps(&probed, &ok, &lun0_ef00, &d3d, &d3e, &kind);
    CHECK(probed == 1 && ok == 0 && lun0_ef00 == 1, "LUN0 EF00 not detected");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_UNAVAIL, "must refuse on LUN0 EF00");
    CHECK(c_efisp_writes == 0u, "must perform 0 writes on LUN0 EF00");
}
static void s_efisp_foreign_slot0(void) {
    int probed = 0, ok = 0, lun0_ef00 = 0, d3d = 0, d3e = 0, kind = 0;
    sm8845_ufs_efisp_get_caps(&probed, &ok, &lun0_ef00, &d3d, &d3e, &kind);
    CHECK(probed == 1 && ok == 0 && kind == OPD_EFISP_SLOT_FOREIGN, "foreign slot0 not detected");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_UNAVAIL, "must refuse foreign slot0");
    CHECK(c_efisp_writes == 0u, "must perform 0 writes on foreign slot0");
}
static void s_efisp_bad_lun4_crc(void) {
    int probed = 0, ok = 0, lun0_ef00 = 0, d3d = 0, d3e = 0, kind = 0;
    sm8845_ufs_efisp_get_caps(&probed, &ok, &lun0_ef00, &d3d, &d3e, &kind);
    CHECK(probed == 1 && ok == 0 && lun0_ef00 == 0, "corrupt LUN4 GPT CRC must fail closed");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_UNAVAIL, "must refuse corrupt LUN4 GPT");
    CHECK(c_efisp_writes == 0u, "must perform 0 writes on corrupt LUN4 GPT");
}
static void s_efisp_bad_lun0_gpt(void) {
    int probed = 0, ok = 0, lun0_ef00 = 0, d3d = 0, d3e = 0, kind = 0;
    sm8845_ufs_efisp_get_caps(&probed, &ok, &lun0_ef00, &d3d, &d3e, &kind);
    CHECK(probed == 1 && ok == 0, "unverified LUN0 GPT must fail closed");
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_UNAVAIL, "must refuse when LUN0 GPT unverified");
    CHECK(c_efisp_writes == 0u, "must perform 0 writes when LUN0 GPT unverified");
}
static void s_efisp_write_error(void) {
    /* First fail pre-arm read, then fail post-arm WRITE(16) (0x8a) to prove disarm on write error. */
    f_bad_lba = SIM_EFISP_TAIL;
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_IO_ERR, "expected IO error on bad tail read");
    CHECK(!g_efisp_tail_armed, "tail arm must remain cleared on read error");
    f_bad_lba = ~0ull;
    f_op = 0x8a; f_ocs = 100;
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_IO_ERR, "expected IO error on post-arm WRITE(16)");
    CHECK(!g_efisp_tail_armed, "tail arm must be cleared on post-arm WRITE(16) error");
    f_op = 0; f_ocs = 0;
    CHECK(sm8845_ufs_efisp_switch_to_android() == OPD_EFISP_SW_OK, "subsequent switch must succeed after error");
    CHECK(!g_efisp_tail_armed, "tail arm must be cleared after retry success");
    CHECK(strcmp((const char *)(c_efisp_tail + 2048), OPD_EFISP_ANDROID_RECORD) == 0, "slot0 mismatch after retry");
}
#endif
#ifdef HAVE_AH8
static void s_ah8_basic(void) {
    uint32_t st[9] = { 0 }, out[9] = { 0 };
    (void)coherent_now();
    CHECK(sm8845_ufs_ah8_status(st) == 0, "status failed");
    CHECK(st[2] == 0u && R(REG_AHIT) == 0u, "AHIT must default OFF at boot (got %#x)", st[2]);
    CHECK(c_ahit_writes == 0u, "unexpected AHIT write at boot");

    CHECK(sm8845_ufs_ah8_set(10u, out) == 0, "enable 10ms failed");
    CHECK(out[1] == 0u && out[2] == ((3u << 10) | 10u) && R(REG_AHIT) == ((3u << 10) | 10u), "10ms AHIT mismatch: %#x", out[2]);

    CHECK(sm8845_ufs_ah8_set(150u, out) == 0, "update 150ms failed");
    CHECK(out[1] == ((3u << 10) | 10u) && out[2] == ((3u << 10) | 150u), "150ms AHIT mismatch: %#x", out[2]);

    CHECK(sm8845_ufs_ah8_set(1024u, out) == -2, "req_ms=1024 must be rejected");
    CHECK(R(REG_AHIT) == ((3u << 10) | 150u), "rejected set mutated AHIT");

    write_and_look(11u);
    CHECK(ask_reset() >= 0 && c_resets >= 1u, "reset with AH8 active failed");
    CHECK(sm8845_ufs_ah8_status(st) == 0 && st[2] == ((3u << 10) | 150u), "reset lost AHIT: %#x", st[2]);
    write_and_look(12u);

    CHECK(sm8845_ufs_ah8_set(0u, out) == 0, "disable failed");
    CHECK(out[1] == ((3u << 10) | 150u) && out[2] == 0u && R(REG_AHIT) == 0u, "disable AHIT mismatch: %#x", out[2]);
}
static void s_ah8_reject(void) {
    uint32_t out[9] = { 0 };
    (void)coherent_now();
    CHECK(sm8845_ufs_ah8_set(10u, out) == -2, "unsupported controller/zero HCLKDIV must reject enable");
    CHECK(R(REG_AHIT) == 0u && c_ahit_writes == 0u, "rejected enable wrote AHIT");
    if (c_no_autoh8) {
        CHECK(sm8845_ufs_ah8_set(0u, out) == -2 && c_ahit_writes == 0u, "no-autoh8 must reject disable too");
    } else {
        CHECK(sm8845_ufs_ah8_set(0u, out) == 0 && R(REG_AHIT) == 0u, "zero-hclkdiv must still allow disable (0)");
    }
}
static void *ah8_toggler(void *arg) {
    (void)arg;
    static const uint32_t vals[4] = { 10u, 50u, 150u, 0u };
    for (unsigned i = 0; !g_stop; ++i) {
        uint32_t out[9] = { 0 };
        const int rc = sm8845_ufs_ah8_set(vals[i & 3u], out);
        if (rc != 0 && rc != -3) __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
        real_sleep(200000);
    }
    return NULL;
}
static void s_ah8_load(void) {
    pthread_t r[8]; uint8_t *p = buffer(9);
    (void)coherent_now();
    CHECK(sm8845_ufs_write_blocks(WIN_FIRST, 256u, p, 0) == 0, "seed write");
    g_stop = false; g_errors = 0; c_ahit_writes = 0u;
    for (int i = 0; i < 8; ++i) pthread_create(&r[i], NULL, reader, NULL);
    real_sleep(3000000);
    for (unsigned i = 0; i < 20u; ++i) {
        uint32_t out[9] = { 0 };
        const uint32_t ms = (i % 2u) ? 0u : (10u + (i * 5u));
        int rc = -3;
        for (int tries = 0; tries < 5 && rc == -3; ++tries) rc = sm8845_ufs_ah8_set(ms, out);
        CHECK(rc == 0, "ah8 toggle %u under load failed (rc=%d)", i, rc);
        const uint32_t want = ms ? ((3u << 10) | ms) : 0u;
        CHECK(out[2] == want && R(REG_AHIT) == want, "ah8 toggle %u readback %#x != %#x", i, out[2], want);
        const unsigned was = c_count[0x88];
        for (int k = 0; k < 1000 && c_count[0x88] == was; ++k) real_sleep(100000);
        CHECK(c_count[0x88] != was, "readers stalled after ah8 toggle %u", i);
    }
    g_stop = true;
    for (int i = 0; i < 8; ++i) pthread_join(r[i], NULL);
    CHECK(!g_errors && c_ahit_writes >= 20u, "errors=%d writes=%u", g_errors, c_ahit_writes);
    CHECK(sm8845_ufs_ah8_set(0u, NULL) == 0 && R(REG_AHIT) == 0u, "final disable failed");
}
static void s_ah8_resets(void) {
    pthread_t tog;
    (void)coherent_now();
    g_stop = false; g_errors = 0; c_ahit_writes = 0u;
    pthread_create(&tog, NULL, ah8_toggler, NULL);
    load(true);
    pthread_join(tog, NULL);
    CHECK(!g_errors && c_resets >= 3u && c_ahit_writes > 0u, "errors=%d resets=%u ahit_writes=%u", g_errors, c_resets, c_ahit_writes);
    CHECK(sm8845_ufs_ah8_set(0u, NULL) == 0 && R(REG_AHIT) == 0u, "final disable failed");
}
static void s_ah8_timeout(void) {
    pthread_t t; uint8_t *q = buffer(0); uint32_t out[9] = { 0 };
    (void)coherent_now();
    g_mine = buffer(6); g_rc = 99; c_ahit_writes = 0u;
    pthread_mutex_lock(&c_lock); f_hold = true; pthread_mutex_unlock(&c_lock);
    pthread_create(&t, NULL, one_write, NULL);
    while (!pending() && g_rc == 99) real_sleep(20000);
    CHECK(sm8845_ufs_ah8_set(10u, out) == -3, "held transfer must cause AH8 drain timeout (-3)");
    CHECK(R(REG_AHIT) == 0u && c_ahit_writes == 0u, "timed-out AH8 set wrote REG_AHIT");
    pthread_mutex_lock(&c_lock); f_hold = false; pthread_cond_signal(&c_cond); pthread_mutex_unlock(&c_lock);
    pthread_join(t, NULL);
    CHECK(g_rc == 0, "held write failed after AH8 timeout: %d", g_rc);
    CHECK(sm8845_ufs_read_blocks(WIN_FIRST, 64u, q) == 0 && !memcmp(g_mine, q, 64u * 4096u), "data mismatch after timeout recovery");
    CHECK(sm8845_ufs_ah8_set(10u, out) == 0 && R(REG_AHIT) == ((3u << 10) | 10u), "AH8 set after timeout recovery failed");
    CHECK(sm8845_ufs_ah8_set(0u, out) == 0 && R(REG_AHIT) == 0u, "AH8 disable failed");
}
#endif
static const struct { const char *name; void (*fn)(void); int want; } g_all[] = {
#ifdef HAVE_AH8
    { "ah8_basic", s_ah8_basic, 0 },
    { "ah8_reject", s_ah8_reject, 0 },
    { "ah8_load", s_ah8_load, 0 },
    { "ah8_resets", s_ah8_resets, 0 },
    { "ah8_timeout", s_ah8_timeout, 0 },
#endif
#ifdef HAVE_EFISP_SWITCH
    { "efisp_switch_stock", s_efisp_switch_stock, 0 },
    { "efisp_lun0_ef00", s_efisp_lun0_ef00, 0 },
    { "efisp_foreign_slot0", s_efisp_foreign_slot0, 0 },
    { "efisp_bad_lun4_crc", s_efisp_bad_lun4_crc, 0 },
    { "efisp_bad_lun0_gpt", s_efisp_bad_lun0_gpt, 0 },
    { "efisp_write_error", s_efisp_write_error, 0 },
#endif
#ifdef HAVE_SLEEP
    { "sleep", s_sleep, 0 },
#endif
    { "keeps", s_keeps, 0 }, { "busy", s_busy, 0 }, { "slow_start", s_slow_start, 0 }, { "real_errors", s_real_errors, 0 }, { "waits_for_all", s_waits_for_all, 0 }, { "fua", s_fua, 0 }, { "one_reset", s_one_reset, 0 },
    { "silent_many", s_silent_many, 0 }, { "silent_pages", s_silent_pages, 0 }, { "silent_more", s_silent_more, 0 }, { "silent_write", s_silent_write, 0 }, { "no_clear", s_no_clear, 42 }, { "few_slots", s_few_slots, 0 },
    { "no_stop_many", s_no_stop_many, 42 }, { "preconditions", s_preconditions, 0 }, { "proof_reset", s_proof_reset, 0 }, { "switch_load", s_switch_load, 0 },
    { "boost", s_boost, 0 }, { "plain", s_plain, 0 }, { "sync", s_sync, 0 }, { "errors", s_errors, 0 }, { "silent", s_silent, 0 }, { "silent_sync", s_silent_sync, 0 }, { "resets", s_resets, 0 },
    { "no_link", s_no_link, 0 }, { "old_ways", s_old_ways, 0 }, { "parallel", s_parallel, 0 }, { "parallel_write", s_parallel_write, 0 }, { "no_stop", s_no_stop, 42 },
    { "bystander", s_bystander, 0 }, { "coherent", s_coherent, 0 }, { "switches", s_switches, 0 }, { "booster", s_booster, 0 }, { "pages", s_pages, 0 }, { "errors_pages", s_errors_pages, 0 }, { "resets_pages", s_resets_pages, 0 } };

// scenario [plain-controller | half-controller | data-controller | one-slot | unknown-link | stream-2 | stream-3 | stream-5 | forgets-1 ... forgets-8] [switch=value | boot-arg=value ...]
int main(int argc, char **argv) {
    unsigned args = 2; void (*fn)(void) = NULL; int want = 0;
    for (unsigned i = 0; i < sizeof g_all / sizeof g_all[0] && argc > 1; ++i) if (!strcmp(argv[1], g_all[i].name)) { fn = g_all[i].fn; want = g_all[i].want; }
    if (!fn) return 2;
    g_loud = getenv("UFS_SIM_LOG") != NULL;
    for (int i = 2; i < argc; ++i) { char *v = strchr(argv[i], '='); if (!v) { if (!strcmp(argv[i], "half-controller")) c_half = true; else if (!strcmp(argv[i], "data-controller")) c_half_data = true; else if (!strcmp(argv[i], "one-slot")) c_one_slot = true; else if (!strcmp(argv[i], "unknown-link")) c_no_gear = true; else if (!strcmp(argv[i], "no-autoh8")) c_no_autoh8 = true; else if (!strcmp(argv[i], "no-hclkdiv")) c_no_hclkdiv = true; else if (!strncmp(argv[i], "stream-", 7)) t_wrong = atoi(argv[i] + 7); else if (!strncmp(argv[i], "efisp-", 6)) c_efisp_mode = atoi(argv[i] + 6);
#ifdef HAVE_SLEEP
        else if (!strncmp(argv[i], "forgets-", 8)) g_lost = atoi(argv[i] + 8);
#endif
         else c_coherent = false; } else if (!strncmp(argv[i], "opd-", 4) || !strncmp(argv[i], "ufs-", 4)) { *v = 0; g_args[args].name = argv[i]; g_args[args++].value = (uint32_t)atoi(v + 1); } }
    fflush(NULL); const pid_t child = fork();
    if (child == 0) {
        alarm(120); sim_start();
        for (int i = 2; i < argc; ++i) { char *v = strchr(argv[i], '='); if (v) { *v = 0; if (ctl(argv[i], true, atoi(v + 1)) < 0) _exit(3); } }
        fn(); _exit(0);
    }
    int st = 0; waitpid(child, &st, 0); const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == want;
    if (!ok) fprintf(stderr, "%s: %s %d\n", argv[1], WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
    return ok ? 0 : 1;
}
