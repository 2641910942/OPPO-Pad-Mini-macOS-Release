// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real shared-source host unit test for unixnu-corefp-helper Bionic->Darwin ABI shim
// (specifically locking x18-safe qsort required by Android Apple Music 7.1.0+ libFPDIFor3P.so,
// including XNU ARM64 EL0 preemption resilience and multi-threaded per-thread slot isolation).

#undef NDEBUG
#include "bionic_shim.h"
#include "x18_trampoline.h"

#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    void *qsort_tramp;
    void *base;
    size_t nmemb;
    size_t size;
    void *compar;
    uint64_t guest_x18_before;
    uint64_t guest_x18_after;
} guest_qsort_ctx_t;

typedef struct {
    int32_t value;
    uint32_t seq;
    uint64_t expected_darwin_x18;
    void *observe_live_tramp;
    void *peek_slot_tramp;
    void *yield_tramp;
    uint64_t *compar_calls_ptr;
    uint64_t *live_hits_ptr;
    uint64_t *live_mismatches_ptr;
    uint64_t *slot_mismatches_ptr;
    uint64_t *guest_hits_ptr;
    uint64_t *guest_mismatches_ptr;
} mt_sort_item_t;

_Static_assert(sizeof(guest_qsort_ctx_t) == 56, "guest_qsort_ctx_t size mismatch with asm offsets");
_Static_assert(sizeof(mt_sort_item_t) == 88, "mt_sort_item_t size mismatch with asm offsets");
_Static_assert(offsetof(mt_sort_item_t, value) == 0, "value offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, expected_darwin_x18) == 8, "expected_darwin_x18 offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, observe_live_tramp) == 16, "observe_live_tramp offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, peek_slot_tramp) == 24, "peek_slot_tramp offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, yield_tramp) == 32, "yield_tramp offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, compar_calls_ptr) == 40, "compar_calls_ptr offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, live_hits_ptr) == 48, "live_hits_ptr offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, live_mismatches_ptr) == 56, "live_mismatches_ptr offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, slot_mismatches_ptr) == 64, "slot_mismatches_ptr offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, guest_hits_ptr) == 72, "guest_hits_ptr offset mismatch");
_Static_assert(offsetof(mt_sort_item_t, guest_mismatches_ptr) == 80, "guest_mismatches_ptr offset mismatch");

// Single-thread globals accessed from pure-assembly guest comparator stubs
// (no Darwin C / ASan instrumentation executes while x18 is guest-owned).
uint64_t g_corefp_test_compar_calls = 0;
uint64_t g_corefp_test_expected_darwin_x18 = 0;
uint64_t g_corefp_test_nested_x18_hits = 0;
uint64_t g_corefp_test_nested_x18_mismatches = 0;
uint64_t g_corefp_test_slot_x18_mismatches = 0;
uint64_t g_corefp_test_guest_x18_hits = 0;
uint64_t g_corefp_test_guest_x18_mismatches = 0;
void *g_corefp_test_observe_tramp = NULL;
void *g_corefp_test_peek_slot_tramp = NULL;

// Pure Linux-AArch64-style assembly stubs:
// Note on XNU ARM64 EL0 preemption (osfmk/arm64/locore.s exception_return_unint):
// On unentitled Darwin ARM64 processes (including macos-26-arm64 CI VM Runners),
// XNU resets the hardware x18 register to 0 on every kernel exception/interrupt/
// syscall return to EL0. Therefore:
//   - Live hardware x18 observations MUST equal either the expected non-zero sentinel
//     (proving positive restoration, counted in *_hits) OR 0 (when an XNU eret landed
//     inside the micro-window), and MUST NEVER equal guest poison or another thread's
//     sentinel (*_mismatches == 0).
//   - In-memory per-thread slot observations via g_corefp_test_peek_slot_tramp MUST
//     equal expected_darwin_x18 on 100% of callbacks with ZERO tolerance for 0
//     (slot_x18_mismatches == 0), deterministically catching any slot clobber on
//     nested Host -> Guest re-entry after preemption.
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_guest_invoke_qsort_entry:\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    str x19, [sp, #16]\n"
    "    mov x29, sp\n"
    "    mov x19, x0\n"
    "    ldr x18, [x19, #40]\n"
    "    ldr x8,  [x19, #0]\n"
    "    ldr x0,  [x19, #8]\n"
    "    ldr x1,  [x19, #16]\n"
    "    ldr x2,  [x19, #24]\n"
    "    ldr x3,  [x19, #32]\n"
    "    blr x8\n"
    "    str x18, [x19, #48]\n"
    "    movz x18, #0xbeef\n"
    "    movk x18, #0xdead, lsl #16\n"
    "    mov x0, #0\n"
    "    ldr x19, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"
    "\n"
    ".p2align 2\n"
    "_guest_int32_compar_asm:\n"
    "    stp x29, x30, [sp, #-48]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    str x21, [sp, #32]\n"
    "    mov x29, sp\n"
    "    ldr w19, [x0]\n"
    "    ldr w20, [x1]\n"
    "    adrp x9, _g_corefp_test_compar_calls@PAGE\n"
    "    ldr  x10, [x9, _g_corefp_test_compar_calls@PAGEOFF]\n"
    "    add  x10, x10, #1\n"
    "    str  x10, [x9, _g_corefp_test_compar_calls@PAGEOFF]\n"
    "    movz x21, #0xf00d\n"
    "    movk x21, #0xe0dd, lsl #16\n"
    "    movk x21, #0xc0ff, lsl #32\n"
    "    movk x21, #0xbadc, lsl #48\n"
    "    mov  x18, x21\n"
    "    adrp x9, _g_corefp_test_observe_tramp@PAGE\n"
    "    ldr  x8, [x9, _g_corefp_test_observe_tramp@PAGEOFF]\n"
    "    cbz  x8, 2f\n"
    "    blr  x8\n"
    "    adrp x9, _g_corefp_test_expected_darwin_x18@PAGE\n"
    "    ldr  x10, [x9, _g_corefp_test_expected_darwin_x18@PAGEOFF]\n"
    "    cmp  x0, x10\n"
    "    b.ne 10f\n"
    "    adrp x9, _g_corefp_test_nested_x18_hits@PAGE\n"
    "    ldr  x11, [x9, _g_corefp_test_nested_x18_hits@PAGEOFF]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9, _g_corefp_test_nested_x18_hits@PAGEOFF]\n"
    "    b    11f\n"
    "10:\n"
    "    cbz  x0, 11f\n"
    "    adrp x9, _g_corefp_test_nested_x18_mismatches@PAGE\n"
    "    ldr  x11, [x9, _g_corefp_test_nested_x18_mismatches@PAGEOFF]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9, _g_corefp_test_nested_x18_mismatches@PAGEOFF]\n"
    "11:\n"
    "    cmp  x18, x21\n"
    "    b.ne 12f\n"
    "    adrp x9, _g_corefp_test_guest_x18_hits@PAGE\n"
    "    ldr  x11, [x9, _g_corefp_test_guest_x18_hits@PAGEOFF]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9, _g_corefp_test_guest_x18_hits@PAGEOFF]\n"
    "    b    13f\n"
    "12:\n"
    "    cbz  x18, 13f\n"
    "    adrp x9, _g_corefp_test_guest_x18_mismatches@PAGE\n"
    "    ldr  x11, [x9, _g_corefp_test_guest_x18_mismatches@PAGEOFF]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9, _g_corefp_test_guest_x18_mismatches@PAGEOFF]\n"
    "13:\n"
    "    mov  x18, x21\n"
    "    adrp x9, _g_corefp_test_peek_slot_tramp@PAGE\n"
    "    ldr  x8, [x9, _g_corefp_test_peek_slot_tramp@PAGEOFF]\n"
    "    cbz  x8, 2f\n"
    "    blr  x8\n"
    "    adrp x9, _g_corefp_test_expected_darwin_x18@PAGE\n"
    "    ldr  x10, [x9, _g_corefp_test_expected_darwin_x18@PAGEOFF]\n"
    "    cmp  x0, x10\n"
    "    b.eq 2f\n"
    "    adrp x9, _g_corefp_test_slot_x18_mismatches@PAGE\n"
    "    ldr  x11, [x9, _g_corefp_test_slot_x18_mismatches@PAGEOFF]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9, _g_corefp_test_slot_x18_mismatches@PAGEOFF]\n"
    "2:\n"
    "    movz x18, #0xface\n"
    "    movk x18, #0xfeed, lsl #16\n"
    "    movk x18, #0xbabe, lsl #32\n"
    "    movk x18, #0xcafe, lsl #48\n"
    "    cmp  w19, w20\n"
    "    cset w0, gt\n"
    "    cset w1, lt\n"
    "    sub  w0, w0, w1\n"
    "    and  x0, x0, #0xffffffff\n"
    "    tbnz w0, #31, 3f\n"
    "    movk x0, #0xdead, lsl #48\n"
    "    b    4f\n"
    "3:\n"
    "    movk x0, #0x7fff, lsl #48\n"
    "4:\n"
    "    ldr x21, [sp, #32]\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #48\n"
    "    ret\n"
    "\n"
    ".p2align 2\n"
    "_guest_mt_compar_asm:\n"
    "    stp x29, x30, [sp, #-64]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    stp x21, x22, [sp, #32]\n"
    "    str x23, [sp, #48]\n"
    "    mov x29, sp\n"
    "    mov x19, x0\n"
    "    ldr w20, [x0, #0]\n"
    "    ldr w21, [x1, #0]\n"
    "    ldr x9,  [x19, #40]\n"
    "    ldr x23, [x9]\n"
    "    add x23, x23, #1\n"
    "    str x23, [x9]\n"
    "    and x10, x23, #31\n"
    "    cmp x10, #1\n"
    "    b.ne Lmt_after_yield\n"
    "    ldr x8, [x19, #32]\n"
    "    cbz x8, Lmt_after_yield\n"
    "    blr x8\n"
    "Lmt_after_yield:\n"
    "    movz x22, #0xf00d\n"
    "    movk x22, #0xe0dd, lsl #16\n"
    "    movk x22, #0xc0ff, lsl #32\n"
    "    movk x22, #0xbadc, lsl #48\n"
    "    ldr  x10, [x19, #8]\n"
    "    and  x10, x10, #0xffff\n"
    "    eor  x22, x22, x10\n"
    "    mov  x18, x22\n"
    "    ldr  x8, [x19, #16]\n"
    "    blr  x8\n"
    "    ldr  x10, [x19, #8]\n"
    "    cmp  x0, x10\n"
    "    b.ne Lmt_check_live_zero\n"
    "    ldr  x9, [x19, #48]\n"
    "    ldr  x11, [x9]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9]\n"
    "    b    Lmt_check_guest_after_live\n"
    "Lmt_check_live_zero:\n"
    "    cbz  x0, Lmt_check_guest_after_live\n"
    "    ldr  x9, [x19, #56]\n"
    "    ldr  x11, [x9]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9]\n"
    "Lmt_check_guest_after_live:\n"
    "    cmp  x18, x22\n"
    "    b.ne Lmt_check_guest_zero\n"
    "    ldr  x9, [x19, #72]\n"
    "    ldr  x11, [x9]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9]\n"
    "    b    Lmt_check_slot\n"
    "Lmt_check_guest_zero:\n"
    "    cbz  x18, Lmt_check_slot\n"
    "    ldr  x9, [x19, #80]\n"
    "    ldr  x11, [x9]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9]\n"
    "Lmt_check_slot:\n"
    "    mov  x18, x22\n"
    "    ldr  x8, [x19, #24]\n"
    "    blr  x8\n"
    "    ldr  x10, [x19, #8]\n"
    "    cmp  x0, x10\n"
    "    b.eq Lmt_done_checks\n"
    "    ldr  x9, [x19, #64]\n"
    "    ldr  x11, [x9]\n"
    "    add  x11, x11, #1\n"
    "    str  x11, [x9]\n"
    "Lmt_done_checks:\n"
    "    movz x18, #0xface\n"
    "    movk x18, #0xfeed, lsl #16\n"
    "    movk x18, #0xbabe, lsl #32\n"
    "    movk x18, #0xcafe, lsl #48\n"
    "    cmp  w20, w21\n"
    "    cset w0, gt\n"
    "    cset w1, lt\n"
    "    sub  w0, w0, w1\n"
    "    and  x0, x0, #0xffffffff\n"
    "    tbnz w0, #31, Lmt_neg\n"
    "    movk x0, #0xdead, lsl #48\n"
    "    b    Lmt_epilogue\n"
    "Lmt_neg:\n"
    "    movk x0, #0x7fff, lsl #48\n"
    "Lmt_epilogue:\n"
    "    ldr x23, [sp, #48]\n"
    "    ldp x21, x22, [sp, #32]\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #64\n"
    "    ret\n"
    "\n"
    ".p2align 2\n"
    "_guest_unaligned_513_compar_asm:\n"
    "    movz x18, #0x7788\n"
    "    movk x18, #0x5566, lsl #16\n"
    "    movk x18, #0x3344, lsl #32\n"
    "    movk x18, #0x1122, lsl #48\n"
    "    ldrb w2, [x0, #0]\n"
    "    ldrb w3, [x0, #1]\n"
    "    orr  w2, w3, w2, lsl #8\n"
    "    ldrb w4, [x1, #0]\n"
    "    ldrb w5, [x1, #1]\n"
    "    orr  w4, w5, w4, lsl #8\n"
    "    cmp  w2, w4\n"
    "    cset w0, hi\n"
    "    cset w1, lo\n"
    "    sub  w0, w0, w1\n"
    "    ret\n"
);

extern uint64_t guest_invoke_qsort_entry(uint64_t ctx_addr, uint64_t unused);
extern int guest_int32_compar_asm(const void *a, const void *b);
extern int guest_mt_compar_asm(const void *a, const void *b);
extern int guest_unaligned_513_compar_asm(const void *a, const void *b);

typedef struct {
    uint8_t key_hi;
    uint8_t key_lo;
    uint8_t payload[511]; // total 513 bytes (unaligned, > 256 B)
} unaligned_513_t;

static uint64_t g_outer_darwin_sentinel_hits = 0;
static uint64_t g_outer_guest_sentinel_hits = 0;

static void run_guest_qsort(void *qsort_tramp, void *base, size_t nmemb, size_t size, void *compar) {
    const uint64_t darwin_sentinel = 0x18181818a5a55a5aULL;
    const uint64_t guest_sentinel = 0x7766554433221100ULL;
    g_corefp_test_expected_darwin_x18 = darwin_sentinel;
    uint64_t darwin_after = 0;
    guest_qsort_ctx_t ctx = {
        .qsort_tramp = qsort_tramp,
        .base = base,
        .nmemb = nmemb,
        .size = size,
        .compar = compar,
        .guest_x18_before = guest_sentinel,
        .guest_x18_after = 0,
    };
    (void)corefp_x18_call_with_sentinel(
        (void *)(uintptr_t)guest_invoke_qsort_entry,
        (uint64_t)(uintptr_t)&ctx,
        0,
        darwin_sentinel,
        &darwin_after
    );
    assert(darwin_after == darwin_sentinel || darwin_after == 0);
    assert(ctx.guest_x18_after == guest_sentinel || ctx.guest_x18_after == 0);
    if (darwin_after == darwin_sentinel) g_outer_darwin_sentinel_hits++;
    if (ctx.guest_x18_after == guest_sentinel) g_outer_guest_sentinel_hits++;

    uint64_t depth_after = 99;
    assert(corefp_x18_slot_peek(&depth_after) == 0);
    assert(depth_after == 0);
}

static void test_qsort_resolution_and_x18_safety(void) {
    corefp_bionic_init();

    void *qsort_tramp = corefp_bionic_resolve_symbol("qsort", NULL);
    if (!qsort_tramp) {
        fprintf(stderr, "FAIL: corefp_bionic_resolve_symbol(\"qsort\") returned NULL\n");
        exit(1);
    }
    g_corefp_test_observe_tramp = corefp_bionic_resolve_symbol("unixnu_test_observe_x18", NULL);
    g_corefp_test_peek_slot_tramp = corefp_bionic_resolve_symbol("unixnu_test_peek_slot_x18", NULL);
    assert(g_corefp_test_observe_tramp != NULL);
    assert(g_corefp_test_peek_slot_tramp != NULL);

    g_outer_darwin_sentinel_hits = 0;
    g_outer_guest_sentinel_hits = 0;

    // 1. Boundary & negative/overflow guards (must never dereference or invoke comparator)
    int32_t dummy[2] = { 9, 1 };
    g_corefp_test_compar_calls = 0;
    g_corefp_test_nested_x18_hits = 0;
    g_corefp_test_nested_x18_mismatches = 0;
    g_corefp_test_slot_x18_mismatches = 0;
    g_corefp_test_guest_x18_hits = 0;
    g_corefp_test_guest_x18_mismatches = 0;
    run_guest_qsort(qsort_tramp, NULL, 4, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    run_guest_qsort(qsort_tramp, dummy, 4, sizeof(int32_t), NULL);
    run_guest_qsort(qsort_tramp, dummy, 0, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    run_guest_qsort(qsort_tramp, dummy, 1, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    run_guest_qsort(qsort_tramp, dummy, 2, 0, (void *)(uintptr_t)guest_int32_compar_asm);
    run_guest_qsort(qsort_tramp, dummy, (SIZE_MAX / 8u) + 2u, 8u, (void *)(uintptr_t)guest_int32_compar_asm);
    assert(g_corefp_test_compar_calls == 0);
    assert(dummy[0] == 9 && dummy[1] == 1);

    // 1b. Minimal sortable boundary nmemb = 2 (unsorted, already-sorted, equal)
    run_guest_qsort(qsort_tramp, dummy, 2, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    assert(dummy[0] == 1 && dummy[1] == 9);
    run_guest_qsort(qsort_tramp, dummy, 2, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    assert(dummy[0] == 1 && dummy[1] == 9);
    int32_t pair_eq[2] = { 5, 5 };
    run_guest_qsort(qsort_tramp, pair_eq, 2, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    assert(pair_eq[0] == 5 && pair_eq[1] == 5);
    assert(g_corefp_test_nested_x18_mismatches == 0);
    assert(g_corefp_test_slot_x18_mismatches == 0);
    assert(g_corefp_test_guest_x18_mismatches == 0);

    // 2. Pseudo-random N=257 int32_t array with duplicates, signed extremes, dirty x0[63:32], & nested x18 checks
    enum { kCount = 257 };
    int32_t arr[kCount];
    uint64_t sum_before = 0;
    uint64_t xor_before = 0;
    uint32_t lcg = 0x2515c0deu;
    for (size_t i = 0; i < kCount; ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        if (i == 0) arr[i] = INT32_MAX;
        else if (i == 1) arr[i] = INT32_MIN;
        else if (i % 7 == 0) arr[i] = -42;
        else arr[i] = (int32_t)(lcg >> 16) - 16384;
        sum_before += (uint64_t)(uint32_t)arr[i];
        xor_before ^= (uint64_t)(uint32_t)arr[i];
    }

    g_corefp_test_compar_calls = 0;
    g_corefp_test_nested_x18_hits = 0;
    g_corefp_test_nested_x18_mismatches = 0;
    g_corefp_test_slot_x18_mismatches = 0;
    g_corefp_test_guest_x18_hits = 0;
    g_corefp_test_guest_x18_mismatches = 0;
    run_guest_qsort(qsort_tramp, arr, kCount, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    assert(g_corefp_test_compar_calls > 0);
    assert(g_corefp_test_nested_x18_hits > 0);
    assert(g_corefp_test_guest_x18_hits > 0);
    assert(g_corefp_test_nested_x18_mismatches == 0);
    assert(g_corefp_test_slot_x18_mismatches == 0);
    assert(g_corefp_test_guest_x18_mismatches == 0);

    uint64_t sum_after = 0;
    uint64_t xor_after = 0;
    for (size_t i = 0; i < kCount; ++i) {
        if (i > 0) assert(arr[i - 1] <= arr[i]);
        sum_after += (uint64_t)(uint32_t)arr[i];
        xor_after ^= (uint64_t)(uint32_t)arr[i];
    }
    assert(arr[0] == INT32_MIN);
    assert(arr[kCount - 1] == INT32_MAX);
    assert(sum_before == sum_after && xor_before == xor_after);

    // 3. Already-sorted & all-equal idempotence
    run_guest_qsort(qsort_tramp, arr, kCount, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    for (size_t i = 1; i < kCount; ++i) {
        assert(arr[i - 1] <= arr[i]);
    }
    int32_t same[19];
    for (size_t i = 0; i < 19; ++i) same[i] = 777;
    run_guest_qsort(qsort_tramp, same, 19, sizeof(int32_t), (void *)(uintptr_t)guest_int32_compar_asm);
    for (size_t i = 0; i < 19; ++i) assert(same[i] == 777);
    assert(g_corefp_test_nested_x18_mismatches == 0);
    assert(g_corefp_test_slot_x18_mismatches == 0);
    assert(g_corefp_test_guest_x18_mismatches == 0);

    // 4. Unaligned large element size (513 bytes) verifying full payload integrity
    enum { kBigCount = 37 };
    unaligned_513_t big[kBigCount];
    for (size_t i = 0; i < kBigCount; ++i) {
        uint16_t key = (uint16_t)((kBigCount - 1u - i) * 3u);
        big[i].key_hi = (uint8_t)(key >> 8);
        big[i].key_lo = (uint8_t)(key & 0xffu);
        memset(big[i].payload, (int)(0xa0u ^ (key & 0x7fu)), sizeof(big[i].payload));
    }
    run_guest_qsort(qsort_tramp, big, kBigCount, sizeof(unaligned_513_t), (void *)(uintptr_t)guest_unaligned_513_compar_asm);
    for (size_t i = 0; i < kBigCount; ++i) {
        uint16_t expect_key = (uint16_t)(i * 3u);
        uint16_t got_key = ((uint16_t)big[i].key_hi << 8) | big[i].key_lo;
        assert(got_key == expect_key);
        uint8_t expect_fill = (uint8_t)(0xa0u ^ (expect_key & 0x7fu));
        for (size_t b = 0; b < sizeof(big[i].payload); ++b) {
            assert(big[i].payload[b] == expect_fill);
        }
    }

    assert(g_outer_darwin_sentinel_hits > 0);
    assert(g_outer_guest_sentinel_hits > 0);
}

typedef struct {
    uint32_t thread_idx;
    void *qsort_tramp;
    void *observe_tramp;
    void *peek_slot_tramp;
    void *yield_tramp;
} mt_worker_arg_t;

static void *mt_preemption_worker(void *raw) {
    const mt_worker_arg_t *arg = (const mt_worker_arg_t *)raw;
    const uint64_t darwin_sentinel = 0x1818181800000000ULL | ((uint64_t)(arg->thread_idx + 1u) * 0x11111111ULL);
    const uint64_t guest_sentinel = 0x7766554400000000ULL | ((uint64_t)(arg->thread_idx + 1u) * 0x2222ULL);

    uint64_t compar_calls = 0;
    uint64_t live_hits = 0;
    uint64_t live_mismatches = 0;
    uint64_t slot_mismatches = 0;
    uint64_t guest_hits = 0;
    uint64_t guest_mismatches = 0;
    uint64_t outer_darwin_hits = 0;
    uint64_t outer_guest_hits = 0;

    enum { kItems = 97, kRounds = 16 };
    mt_sort_item_t items[kItems];

    for (size_t round = 0; round < kRounds; ++round) {
        uint32_t lcg = 0x9e3779b9u ^ ((uint32_t)round * 0x10203u) ^ (arg->thread_idx * 0x7f4au);
        uint64_t sum_before = 0;
        for (size_t i = 0; i < kItems; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            items[i] = (mt_sort_item_t){
                .value = (int32_t)(lcg >> 15) - 32768,
                .seq = (uint32_t)i,
                .expected_darwin_x18 = darwin_sentinel,
                .observe_live_tramp = arg->observe_tramp,
                .peek_slot_tramp = arg->peek_slot_tramp,
                .yield_tramp = arg->yield_tramp,
                .compar_calls_ptr = &compar_calls,
                .live_hits_ptr = &live_hits,
                .live_mismatches_ptr = &live_mismatches,
                .slot_mismatches_ptr = &slot_mismatches,
                .guest_hits_ptr = &guest_hits,
                .guest_mismatches_ptr = &guest_mismatches,
            };
            sum_before += (uint64_t)(uint32_t)items[i].value;
        }

        uint64_t darwin_after = 0;
        guest_qsort_ctx_t ctx = {
            .qsort_tramp = arg->qsort_tramp,
            .base = items,
            .nmemb = kItems,
            .size = sizeof(mt_sort_item_t),
            .compar = (void *)(uintptr_t)guest_mt_compar_asm,
            .guest_x18_before = guest_sentinel,
            .guest_x18_after = 0,
        };
        (void)corefp_x18_call_with_sentinel(
            (void *)(uintptr_t)guest_invoke_qsort_entry,
            (uint64_t)(uintptr_t)&ctx,
            0,
            darwin_sentinel,
            &darwin_after
        );
        assert(darwin_after == darwin_sentinel || darwin_after == 0);
        assert(ctx.guest_x18_after == guest_sentinel || ctx.guest_x18_after == 0);
        if (darwin_after == darwin_sentinel) outer_darwin_hits++;
        if (ctx.guest_x18_after == guest_sentinel) outer_guest_hits++;

        uint64_t depth_after = 99;
        assert(corefp_x18_slot_peek(&depth_after) == 0);
        assert(depth_after == 0);

        uint64_t sum_after = 0;
        for (size_t i = 0; i < kItems; ++i) {
            if (i > 0) assert(items[i - 1].value <= items[i].value);
            sum_after += (uint64_t)(uint32_t)items[i].value;
        }
        assert(sum_before == sum_after);
    }

    assert(compar_calls > 0);
    assert(live_hits > 0);
    assert(guest_hits > 0);
    assert(outer_darwin_hits > 0);
    assert(outer_guest_hits > 0);
    assert(live_mismatches == 0);
    assert(slot_mismatches == 0);
    assert(guest_mismatches == 0);
    return NULL;
}

// Deterministic Fail-before-Fix regression for macos-26-arm64 CI preemption:
// Concurrent threads with distinct Darwin sentinels invoke sched_yield() + mutex-locked
// slot peeks mid-qsort, forcing XNU EL0 eret (mov x18, #0) and g_x18_slot_lock contention.
static void test_qsort_preemption_and_multithread_isolation(void) {
    void *qsort_tramp = corefp_bionic_resolve_symbol("qsort", NULL);
    void *observe_tramp = corefp_bionic_resolve_symbol("unixnu_test_observe_x18", NULL);
    void *peek_slot_tramp = corefp_bionic_resolve_symbol("unixnu_test_peek_slot_x18", NULL);
    void *yield_tramp = corefp_bionic_resolve_symbol("sched_yield", NULL);
    assert(qsort_tramp && observe_tramp && peek_slot_tramp && yield_tramp);

    enum { kThreads = 4 };
    pthread_t tids[kThreads];
    mt_worker_arg_t args[kThreads];
    for (uint32_t t = 0; t < kThreads; ++t) {
        args[t] = (mt_worker_arg_t){
            .thread_idx = t,
            .qsort_tramp = qsort_tramp,
            .observe_tramp = observe_tramp,
            .peek_slot_tramp = peek_slot_tramp,
            .yield_tramp = yield_tramp,
        };
        int rc = pthread_create(&tids[t], NULL, mt_preemption_worker, &args[t]);
        assert(rc == 0);
    }
    for (uint32_t t = 0; t < kThreads; ++t) {
        int rc = pthread_join(tids[t], NULL);
        assert(rc == 0);
    }
}

int main(void) {
    test_qsort_resolution_and_x18_safety();
    test_qsort_preemption_and_multithread_isolation();
    printf("PASS: corefp_shim_host_test (qsort Bionic->Darwin x18 safety, XNU preemption & 4-thread isolation OK)\n");
    return 0;
}
