#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Same-source ASan/UBSan host regression tests for XNU code-signing / timebase
/ cs-lazy fault patches (0023, 0044, 0087, 0088).

Extracts the EXACT production C code directly from:
  - board/opd2515/patches/xnu/0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch
  - board/opd2515/patches/xnu/0044-opd2515-cs-bitmap-skip-text-fixup-pages.patch
  - board/opd2515/patches/xnu/0087-opd2515-cs-lazy-fetch-skip-pagein-throttle.patch
  - board/opd2515/patches/xnu/0088-opd2515-timebase-user-fixup-page-tail.patch

Compiles the extracted production functions with AddressSanitizer +
UndefinedBehaviorSanitizer on the host and verifies:
  1-7. Patch 0044 (Issue #107): CHECK_CS_VALIDATION_BITMAP must not bypass
       cs_text_fixup_page() or ml_timebase_user_fixup() after clean external
       page eviction on MNT_ROOTFS (Red -> Green, revalidate_text_page,
       pre-seeded defense-in-depth, normal fastpath, overflow/NULL).
  8.   Patch 0088: 4 KiB page-tail (offset 0xfdc) mach_absolute_time fixup and
       symmetric cs_timebase_find_hits() reversion (Red -> Green on exact
       macOS 27.3 26C5035r arm64 libsystem_kernel.dylib 0x70fdc layout, ASan
       exact-size malloc(PAGE_SIZE) guard at byte 4096, 3x eviction/re-fault +
       revalidate_text_page bitmap non-leak, 16 KiB multi-page APFS/CS round-trip,
       non-4K-aligned base_offset, anti-false-positive non-tail 9-word and
       cross-page 0xfe0 straddle rejection, short/NULL/fixups==0/MAX_HITS/wrap).
  9.   Patch 0087: cs-lazy=1 nested vm_fault_cs_lazy_fetch() pagein-throttle
       deadlock fix (Red -> Green: >16 concurrent outer faults deadlock pre-0087
       and drain cleanly post-0087, while normal external faults with
       fi_cs_lazy_fetch==FALSE or fault_info==NULL still throttle safely).
"""

from __future__ import annotations

import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATCH_0023 = ROOT / "board/opd2515/patches/xnu/0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch"
PATCH_0044 = ROOT / "board/opd2515/patches/xnu/0044-opd2515-cs-bitmap-skip-text-fixup-pages.patch"
PATCH_0087 = ROOT / "board/opd2515/patches/xnu/0087-opd2515-cs-lazy-fetch-skip-pagein-throttle.patch"
PATCH_0088 = ROOT / "board/opd2515/patches/xnu/0088-opd2515-timebase-user-fixup-page-tail.patch"


def _file_section(patch_text: str, file_path: str) -> str:
    file_marker = f"diff --git a/{file_path} b/{file_path}"
    idx = patch_text.find(file_marker)
    if idx < 0:
        raise AssertionError(f"Missing {file_marker} in patch")
    next_idx = patch_text.find("\ndiff --git ", idx + len(file_marker))
    return patch_text[idx:] if next_idx < 0 else patch_text[idx:next_idx]


def _extract_added_c_block(patch_text: str, file_path: str, start_anchor: str, end_anchor: str | None = None) -> str:
    """Extract added ('+') lines for a specific file hunk from a unified diff."""
    section = _file_section(patch_text, file_path)
    added_lines: list[str] = []
    for line in section.splitlines():
        if line.startswith("+++ ") or line.startswith("--- ") or line.startswith("@@ "):
            continue
        if line.startswith("+"):
            added_lines.append(line[1:])
    joined = "\n".join(added_lines)
    s_idx = joined.find(start_anchor)
    if s_idx < 0:
        raise AssertionError(f"Start anchor {start_anchor!r} not found in {file_path} additions")
    if end_anchor is None:
        return joined[s_idx:]
    e_idx = joined.find(end_anchor, s_idx)
    if e_idx < 0:
        raise AssertionError(f"End anchor {end_anchor!r} not found in {file_path} additions")
    return joined[s_idx:e_idx + len(end_anchor)]


def _extract_c_function(source: str, func_name: str) -> str:
    m = re.search(rf"(?m)^(?:static\s+)?[\w\s*]+\n{re.escape(func_name)}\s*\(", source)
    if m is None:
        raise AssertionError(f"Function {func_name} not found")
    brace = source.index("{", m.end())
    depth = 1
    pos = brace + 1
    while depth > 0:
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
        pos += 1
    return source[m.start():pos]


def _apply_hunk(hunk_body: str, mode: str = "post") -> str:
    """Reconstruct pre-patch ('pre') or post-patch ('post') lines from a unified diff hunk."""
    out: list[str] = []
    for line in hunk_body.splitlines()[1:]:
        if line == "-- ":
            break
        if line.startswith("\\ "):
            continue
        if mode == "post":
            if line.startswith("-"):
                continue
            if line.startswith("+") or line.startswith(" "):
                out.append(line[1:])
        elif mode == "pre":
            if line.startswith("+"):
                continue
            if line.startswith("-") or line.startswith(" "):
                out.append(line[1:])
        else:
            raise ValueError(f"Unknown mode: {mode}")
    return "\n".join(out)


def _extract_vm_fault_patch_logic(patch_text: str) -> tuple[str, str]:
    """Verify exact production conditionals in 0044's vm_fault.c hunks."""
    section = _file_section(patch_text, "osfmk/vm/vm_fault.c")
    for needle in (
        "!cs_text_fixup_page_targeted(vnode_pager_lookup_vnode(object->pager),",
        "bool fixup_skip_bitmap = false;",
        "&& !fixup_skip_bitmap &&",
        "!cs_text_fixup_page_targeted(vnode, mo_offset) &&",
        "!cs_timebase_page_has_fixup(fixup_kva)",
    ):
        if needle not in section:
            raise AssertionError(f"Missing expected vm_fault.c guard in 0044 patch: {needle!r}")

    hunks = section.split("\n@@ ")
    if len(hunks) < 3:
        raise AssertionError("Expected 2 hunks in osfmk/vm/vm_fault.c")
    return _apply_hunk(hunks[1], "post"), _apply_hunk(hunks[2], "post")


def _extract_patch_0088_sources(patch_text: str) -> dict[str, str]:
    """Extract verbatim pre-0088 and post-0088 production C from Patch 0088."""
    mr_sec = _file_section(patch_text, "osfmk/arm64/machine_routines.c")
    mr_hunks = mr_sec.split("\n@@ ")
    if len(mr_hunks) < 3:
        raise AssertionError("Expected 2 hunks in 0088 osfmk/arm64/machine_routines.c")
    mr_fn_hunk = mr_hunks[2]
    ml_pre_body = _apply_hunk(mr_fn_hunk, "pre")
    ml_post_body = _apply_hunk(mr_fn_hunk, "post")
    for required in ("static const uint32_t routine[10]", "return changed;"):
        if required not in ml_pre_body or required not in ml_post_body:
            raise AssertionError(f"0088 machine_routines.c hunk missing {required!r}")

    ubc_sec = _file_section(patch_text, "bsd/kern/ubc_subr.c")
    ubc_hunks = ubc_sec.split("\n@@ ")
    if len(ubc_hunks) < 5:
        raise AssertionError(f"Expected 4 hunks in 0088 bsd/kern/ubc_subr.c, got {len(ubc_hunks) - 1}")

    tb_pre_full = _apply_hunk(ubc_hunks[1], "pre")
    tb_post_full = _apply_hunk(ubc_hunks[1], "post")
    orig_anchor = "static const uint32_t cs_tb_original[3]"
    orig_idx = tb_post_full.find(orig_anchor)
    if orig_idx < 0:
        raise AssertionError("0088 ubc_subr.c hunk 1 missing cs_tb_original anchor")
    tb_post_block = tb_post_full[orig_idx:]
    tb_pre_fn = _extract_c_function(tb_pre_full, "cs_timebase_find_hits").replace(
        "cs_timebase_find_hits(", "cs_timebase_find_hits_pre0088(", 1
    )
    has_fixup_post = _extract_c_function(_apply_hunk(ubc_hunks[2], "post"), "cs_timebase_page_has_fixup")

    # Verify both multi-page/file callers in ubc_subr.c forward base_offset
    hash_post = _apply_hunk(ubc_hunks[3], "post")
    copy_post = _apply_hunk(ubc_hunks[4], "post")
    if "cs_timebase_find_hits(source, length, (uint64_t)offset, tb_hits);" not in hash_post:
        raise AssertionError("0088 cs_text_fixup_hash does not pass (uint64_t)offset to cs_timebase_find_hits")
    if (
        "const uint64_t base_offset = offset >= 0 ? (uint64_t)offset : 0;" not in copy_post
        or "cs_timebase_find_hits(source, length, base_offset, tb_hits);" not in copy_post
    ):
        raise AssertionError("0088 cs_text_fixup_signed_copy does not pass clamped base_offset to cs_timebase_find_hits")

    return {
        "ml_pre_body": ml_pre_body,
        "ml_post_body": ml_post_body,
        "tb_pre_fn": tb_pre_fn,
        "tb_post_block": tb_post_block,
        "has_fixup_post": has_fixup_post,
    }


def _extract_patch_0087_predicates(patch_text: str) -> tuple[str, str]:
    """Extract exact pre-0087 and post-0087 pagein-throttle if-conditions from Patch 0087."""
    section = _file_section(patch_text, "osfmk/vm/vm_fault.c")
    hunks = section.split("\n@@ ")
    if len(hunks) < 2:
        raise AssertionError("Expected at least 1 hunk in 0087 osfmk/vm/vm_fault.c")
    pre_lines: list[str] = []
    post_lines: list[str] = []
    for line in hunks[1].splitlines()[1:]:
        if line == "-- ":
            break
        if line.startswith("-"):
            pre_lines.append(line[1:].strip())
        elif line.startswith("+"):
            post_lines.append(line[1:].strip())
    pre_stmt = " ".join(pre_lines)
    post_stmt = " ".join(post_lines)
    m_pre = re.fullmatch(r"if\s*\((.+)\)\s*\{", pre_stmt)
    m_post = re.fullmatch(r"if\s*\((.+)\)\s*\{", post_stmt)
    if m_pre is None or m_post is None:
        raise AssertionError(f"Unexpected 0087 throttle if-statement: pre={pre_stmt!r} post={post_stmt!r}")
    return m_pre.group(1), m_post.group(1)


def _host_has_live_timebase_user_fixup() -> bool:
    """Detect running directly on an OPD2515 kernel with timebase-user=1 active.

    On a live OPD2515 host with timebase-user=1, the running kernel's own
    ml_timebase_user_fixup() and cs_text_fixup_hash() scan every signed Mach-O
    page for the literal 10-word mach_absolute_time / cs_tb_patched sequences,
    which would otherwise mutate or CS-reject the test binary's own __TEXT,__const.
    """
    try:
        res = subprocess.run(
            ["sysctl", "-n", "kern.bootargs"],
            capture_output=True,
            text=True,
            timeout=5,
        )
    except Exception:
        return False
    return res.returncode == 0 and bool(re.search(r"(?:^|\s)timebase-user=1(?:\s|$)", res.stdout))


def _mask_rodata_u32_array(c_code: str, array_name: str, helper_name: str, file_scope: bool) -> tuple[str, str]:
    """Replace a literal `static const uint32_t <name>[10] = { ... };` extracted
    verbatim from a patch with an identical-value runtime-unmasked uint32_t[10]
    array (parsing the exact 10 words from c_code) so the host OPD2515 kernel's
    timebase-user=1 scanner cannot collide with the test binary's own __TEXT,__const.
    """
    pat = re.compile(
        rf"static\s+const\s+uint32_t\s+{re.escape(array_name)}\[10\]\s*=\s*\{{([^}}]+)\}};"
    )
    m = pat.search(c_code)
    if m is None:
        raise AssertionError(f"Expected static const uint32_t {array_name}[10] initializer")
    words = [int(tok.strip().rstrip("uU"), 0) for tok in m.group(1).split(",") if tok.strip()]
    if len(words) != 10:
        raise AssertionError(f"Expected 10 words in {array_name}, got {len(words)}")
    masked = ", ".join(f"0x{(w ^ 0x5A5A5A5A) & 0xFFFFFFFF:08x}u" for w in words)
    if file_scope:
        decl = (
            f"static uint32_t {array_name}[10];\n"
            f"__attribute__((constructor)) static void {helper_name}(void) {{\n"
            f"    static const uint32_t masked[10] = {{ {masked} }};\n"
            f"    uint32_t k = g_host_tb_rodata_xor;\n"
            f"    for (size_t i = 0; i < 10; i++) {array_name}[i] = masked[i] ^ k;\n"
            f"}}"
        )
        return pat.sub(decl, c_code, count=1), ""
    helper = (
        f"static void {helper_name}(uint32_t out[10]) {{\n"
        f"    static const uint32_t masked[10] = {{ {masked} }};\n"
        f"    uint32_t k = g_host_tb_rodata_xor;\n"
        f"    for (size_t i = 0; i < 10; i++) out[i] = masked[i] ^ k;\n"
        f"}}\n"
    )
    local_repl = f"uint32_t {array_name}[10]; {helper_name}({array_name});"
    return pat.sub(local_repl, c_code, count=1), helper


def _build_host_harness(tmpdir: Path) -> Path:
    p0023 = PATCH_0023.read_text(encoding="utf-8")
    p0044 = PATCH_0044.read_text(encoding="utf-8")
    p0087 = PATCH_0087.read_text(encoding="utf-8")
    p0088 = PATCH_0088.read_text(encoding="utf-8")

    # 1. Extract cs_tb_patched verbatim from 0023
    tb_patched_decl = _extract_added_c_block(
        p0023,
        "bsd/kern/ubc_subr.c",
        "static const uint32_t cs_tb_patched[10]",
        "};",
    )

    # 2. Extract cs_text_fixup_page_targeted verbatim from 0044
    ubc_0044 = _extract_added_c_block(p0044, "bsd/kern/ubc_subr.c", "bool\ncs_timebase_page_has_fixup")
    fn_targeted = _extract_c_function(ubc_0044, "cs_text_fixup_page_targeted")

    # 3. Extract verbatim post-patch vm_fault.c fast-path and slow-path bodies from 0044
    fast_body, slow_body = _extract_vm_fault_patch_logic(p0044)

    # 4. Extract verbatim pre-0088 and post-0088 ml_timebase_user_fixup + cs_timebase_find_hits from 0088
    s0088 = _extract_patch_0088_sources(p0088)

    # 5. Extract verbatim pre-0087 and post-0087 throttle predicates from 0087
    pre0087_cond, post0087_cond = _extract_patch_0087_predicates(p0087)

    def render_source(mask_host_rodata: bool) -> str:
        tb_patched_code = tb_patched_decl
        ml_pre_code = s0088["ml_pre_body"]
        ml_post_code = s0088["ml_post_body"]
        tb_orig_init = (
            "const uint32_t tb_orig[10] = {\n"
            "        0xd5033fdf, 0xf9400061, 0xd53be040, 0xf9400062, 0xeb02003f, 0x54ffff81,\n"
            "        0x8b010000, 0xd65f03c0, 0xf9400061, 0xd53be0c0\n"
            "    };"
        )
        rodata_helpers = ""
        if mask_host_rodata:
            tb_patched_code, _ = _mask_rodata_u32_array(
                tb_patched_code, "cs_tb_patched", "_init_cs_tb_patched", file_scope=True
            )
            ml_pre_code, h1 = _mask_rodata_u32_array(
                ml_pre_code, "routine", "_init_routine_pre0088", file_scope=False
            )
            ml_post_code, h2 = _mask_rodata_u32_array(
                ml_post_code, "routine", "_init_routine_post0088", file_scope=False
            )
            tb_orig_init_tmp, h3 = _mask_rodata_u32_array(
                "static " + tb_orig_init, "tb_orig", "_init_tb_orig_vec", file_scope=False
            )
            tb_orig_init = tb_orig_init_tmp
            rodata_helpers = "static volatile uint32_t g_host_tb_rodata_xor = 0x5a5a5a5au;\n" + h1 + h2 + h3

        return f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 4096U
#define PAGE_SHIFT 12U
#define CS_TEXT_FIXUP_MAX 64
#define CS_TEXT_FIXUP_BYTES 16
#define NULLVP ((struct vnode *)0)
#define TRUE 1
#define FALSE 0
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define VMP_CS_ALL_TRUE 1
#define VMP_CS_ALL_FALSE 0
#define CS_BITMAP_SET 1
#define CS_BITMAP_CLEAR 2
#define CS_BITMAP_CHECK 3
#define CHECK_CS_VALIDATION_BITMAP 1
#ifndef __arm64__
#define __arm64__ 1
#endif

typedef int boolean_t;
typedef int kern_return_t;
typedef uint64_t memory_object_offset_t;
typedef uint64_t pmap_paddr_t;
typedef uint32_t ppnum_t;

struct vnode {{
    const char *v_name;
    uint8_t bitmap[1024]; /* 8192 pages = 32 MiB */
}};

struct memory_object {{
    struct vnode *vp;
}};
typedef struct memory_object *memory_object_t;

struct vm_object {{
    memory_object_t pager;
    memory_object_offset_t paging_offset;
}};
typedef struct vm_object *vm_object_t;

struct vm_page {{
    memory_object_offset_t vmp_offset;
    uint8_t *phys_page;
    int vmp_cs_validated;
    int vmp_cs_tainted;
}};
typedef struct vm_page *vm_page_t;

struct cs_text_fixup {{
    char name[64];
    uint64_t offset;
    uint8_t original[CS_TEXT_FIXUP_BYTES];
    uint8_t replacement[CS_TEXT_FIXUP_BYTES];
    uint32_t length;
}};

static struct cs_text_fixup cs_text_fixups[CS_TEXT_FIXUP_MAX];
static uint32_t cs_text_fixup_count = 0;
static uint32_t cs_text_fixup_applied = 0;
static volatile uint32_t ml_timebase_user_fixups = 0;
static unsigned long vm_cs_bitmap_validated = 0;
static unsigned long g_cache_syncs = 0;
static unsigned long g_slow_validations = 0;
static bool g_timebase_user_scaled = true;

#define os_atomic_load(ptr, ord) (*(ptr))
#define os_atomic_inc(ptr, ord) (++(*(ptr)))
#define os_atomic_add(ptr, val, ord) ((*(ptr)) += (val))

{rodata_helpers}

static bool ml_timebase_user_scaled(void) {{
    return g_timebase_user_scaled;
}}

static struct vnode *vnode_pager_lookup_vnode(memory_object_t pager) {{
    return pager ? pager->vp : NULLVP;
}}

static kern_return_t vnode_pager_cs_check_validation_bitmap(
    memory_object_t pager, memory_object_offset_t offset, int op) {{
    if (!pager || !pager->vp) return KERN_FAILURE;
    uint64_t bit = offset >> PAGE_SHIFT;
    uint64_t byte = bit >> 3;
    if (byte >= sizeof(pager->vp->bitmap)) return KERN_FAILURE;
    if (op == CS_BITMAP_SET) {{
        pager->vp->bitmap[byte] |= (uint8_t)(1u << (bit & 7u));
        return KERN_SUCCESS;
    }} else if (op == CS_BITMAP_CLEAR) {{
        pager->vp->bitmap[byte] &= (uint8_t)~(1u << (bit & 7u));
        return KERN_SUCCESS;
    }} else if (op == CS_BITMAP_CHECK) {{
        return (pager->vp->bitmap[byte] & (1u << (bit & 7u))) ? KERN_SUCCESS : KERN_FAILURE;
    }}
    return KERN_FAILURE;
}}

static uint8_t *g_phys_page_slot = NULL;
static ppnum_t VM_PAGE_GET_PHYS_PAGE(vm_page_t p) {{
    g_phys_page_slot = p->phys_page;
    return 1;
}}
static uintptr_t phystokv(pmap_paddr_t pa) {{
    (void)pa;
    return (uintptr_t)g_phys_page_slot;
}}
static void cache_sync_page(ppnum_t pp) {{
    (void)pp;
    g_cache_syncs++;
}}

/* Exact production cs_tb_patched from Patch 0023 */
{tb_patched_code}

/* Exact production cs_tb_original / CS_TB_* / cs_timebase_find_hits from Patch 0088 */
{s0088["tb_post_block"]}

/* Exact pre-0088 cs_timebase_find_hits (Red control) extracted from Patch 0088 */
{s0088["tb_pre_fn"]}

/* Exact production cs_timebase_page_has_fixup from Patch 0044 + Patch 0088 */
{s0088["has_fixup_post"]}

/* Production cs_text_fixup_page semantics (native-text-fixup.patch) */
static uint32_t cs_text_fixup_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva) {{
    uint32_t written = 0;
    for (uint32_t i = 0; i < cs_text_fixup_count; i++) {{
        const struct cs_text_fixup *f = &cs_text_fixups[i];
        if (f->offset < page_offset || (f->offset - page_offset) >= PAGE_SIZE ||
            f->length > PAGE_SIZE - (f->offset - page_offset)) {{
            continue;
        }}
        if (vp == NULLVP || vp->v_name == NULL || strcmp(vp->v_name, f->name) != 0) {{
            continue;
        }}
        uint8_t *at = (uint8_t *)kva + (f->offset - page_offset);
        if (memcmp(at, f->original, f->length) != 0) {{
            continue;
        }}
        memcpy(at, f->replacement, f->length);
        written++;
        os_atomic_inc(&cs_text_fixup_applied, relaxed);
    }}
    return written;
}}

/* Exact production cs_text_fixup_page_targeted from Patch 0044 */
{fn_targeted}

/* Exact pre-0088 ml_timebase_user_fixup (Red control) extracted from Patch 0088 */
static unsigned int
ml_timebase_user_fixup_pre0088(void *page)
{{
{ml_pre_code}

/* Exact post-0088 production ml_timebase_user_fixup extracted from Patch 0088 */
unsigned int
ml_timebase_user_fixup(void *page)
{{
{ml_post_code}

/* === Patch 0087 verbatim throttle predicates === */
struct throttle_vm_object {{
    boolean_t internal;
    boolean_t phys_contiguous;
    uint32_t paging_in_progress;
}};

struct throttle_fault_info {{
    boolean_t fi_cs_lazy_fetch;
}};

static bool should_throttle_pre0087(
    const struct throttle_vm_object *object,
    const struct throttle_fault_info *fault_info,
    uint32_t vm_object_pagein_throttle) {{
    (void)fault_info;
    if ({pre0087_cond}) {{
        return true;
    }}
    return false;
}}

static bool should_throttle_post0087(
    const struct throttle_vm_object *object,
    const struct throttle_fault_info *fault_info,
    uint32_t vm_object_pagein_throttle) {{
    if ({post0087_cond}) {{
        return true;
    }}
    return false;
}}

/* === Pre-0044 (BUGGY) baseline model === */
static boolean_t validate_fast_buggy(vm_object_t object, vm_page_t page) {{
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE) return TRUE;
    kern_return_t kr = vnode_pager_cs_check_validation_bitmap(
        object->pager, page->vmp_offset + object->paging_offset, CS_BITMAP_CHECK);
    if (kr == KERN_SUCCESS) {{
        page->vmp_cs_validated = VMP_CS_ALL_TRUE;
        page->vmp_cs_tainted = VMP_CS_ALL_FALSE;
        vm_cs_bitmap_validated++;
        return TRUE;
    }}
    return FALSE;
}}

static void validate_slow_buggy(vm_object_t object, vm_page_t page) {{
    struct vnode *vnode = vnode_pager_lookup_vnode(object->pager);
    memory_object_offset_t mo_offset = page->vmp_offset + object->paging_offset;
    int validated = VMP_CS_ALL_TRUE, tainted = VMP_CS_ALL_FALSE;
    page->vmp_cs_validated |= validated;
    page->vmp_cs_tainted |= tainted;
    if (cs_text_fixup_page(vnode, mo_offset, (void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT)) != 0) {{
        cache_sync_page(VM_PAGE_GET_PHYS_PAGE(page));
    }}
    if (ml_timebase_user_fixup((void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT)) != 0) {{
        cache_sync_page(VM_PAGE_GET_PHYS_PAGE(page));
    }}
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE && page->vmp_cs_tainted == VMP_CS_ALL_FALSE) {{
        vnode_pager_cs_check_validation_bitmap(object->pager, mo_offset, CS_BITMAP_SET);
    }}
}}

/* === Post-0044 (PRODUCTION) functions compiled verbatim from Patch 0044 === */
static boolean_t validate_fast_fixed(vm_object_t object, vm_page_t page) {{
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE) return TRUE;
    kern_return_t kr;
    kr = vnode_pager_cs_check_validation_bitmap(
{fast_body}
        return TRUE;
    }}
    return FALSE;
}}

static void validate_slow_fixed(vm_object_t object, vm_page_t page, int local_validated) {{
    struct vnode *vnode = vnode_pager_lookup_vnode(object->pager);
    memory_object_offset_t mo_offset = page->vmp_offset + object->paging_offset;
    int validated = local_validated, tainted = VMP_CS_ALL_FALSE;
    g_slow_validations++;
    page->vmp_cs_validated |= validated;
    page->vmp_cs_tainted |= tainted;
    if (0) {{
{slow_body}
    }}
#endif
}}

static void fault_page_buggy(vm_object_t obj, vm_page_t pg) {{
    if (!validate_fast_buggy(obj, pg)) validate_slow_buggy(obj, pg);
}}

static void fault_page_fixed(vm_object_t obj, vm_page_t pg) {{
    if (!validate_fast_fixed(obj, pg)) validate_slow_fixed(obj, pg, VMP_CS_ALL_TRUE);
}}

static void add_fixup(const char *name, uint64_t offset, const uint8_t *orig, const uint8_t *repl, uint32_t len) {{
    assert(cs_text_fixup_count < CS_TEXT_FIXUP_MAX);
    struct cs_text_fixup *f = &cs_text_fixups[cs_text_fixup_count++];
    memset(f, 0, sizeof(*f));
    strncpy(f->name, name, sizeof(f->name) - 1);
    f->offset = offset;
    f->length = len;
    memcpy(f->original, orig, len);
    memcpy(f->replacement, repl, len);
}}

static void reset_state(void) {{
    cs_text_fixup_count = 0;
    cs_text_fixup_applied = 0;
    ml_timebase_user_fixups = 0;
    vm_cs_bitmap_validated = 0;
    g_cache_syncs = 0;
    g_slow_validations = 0;
    g_timebase_user_scaled = true;
}}

static void apply_reversions(uint8_t *buf, const size_t *hits, uint32_t count) {{
    for (uint32_t i = 0; i < count; i++) {{
        memcpy(buf + hits[i], cs_tb_original, CS_TB_PATCH_LEN);
    }}
}}

/* Simulate N concurrent simulator daemons faulting on dyld_sim_shared_cache_arm64
 * under cs-lazy=1 (each outer fault holds paging_in_progress while calling nested
 * vm_fault_cs_lazy_fetch with fi_cs_lazy_fetch=TRUE and interruptible=THREAD_UNINT).
 * Returns number of completed daemons (0 == total deadlock). */
static uint32_t simulate_cs_lazy_wave(uint32_t num_daemons, uint32_t throttle, bool use_post0087) {{
    struct throttle_vm_object obj = {{
        .internal = FALSE,
        .phys_contiguous = FALSE,
        .paging_in_progress = num_daemons, /* all outer faults entered vm_object_paging_begin */
    }};
    struct throttle_fault_info lazy_fi = {{ .fi_cs_lazy_fetch = TRUE }};
    struct throttle_fault_info normal_fi = {{ .fi_cs_lazy_fetch = FALSE }};
    bool done[64];
    assert(num_daemons <= 64);
    memset(done, 0, sizeof(done));

    /* Verify an additional normal external fault IS throttled while > throttle */
    if (num_daemons > throttle) {{
        bool (*pred)(const struct throttle_vm_object *, const struct throttle_fault_info *, uint32_t) =
            use_post0087 ? should_throttle_post0087 : should_throttle_pre0087;
        assert(pred(&obj, &normal_fi, throttle) == true);
        assert(pred(&obj, NULL, throttle) == true);
    }}

    uint32_t completed = 0;
    for (uint32_t round = 0; round < num_daemons + 2; round++) {{
        uint32_t progressed = 0;
        for (uint32_t i = 0; i < num_daemons; i++) {{
            if (done[i]) continue;
            bool blocked = use_post0087
                ? should_throttle_post0087(&obj, &lazy_fi, throttle)
                : should_throttle_pre0087(&obj, &lazy_fi, throttle);
            if (!blocked) {{
                /* Nested lazy CS fetch succeeds -> outer fault finishes & releases paging_in_progress */
                done[i] = true;
                completed++;
                progressed++;
                obj.paging_in_progress--;
            }}
        }}
        if (progressed == 0) break;
    }}

    if (completed == num_daemons) {{
        assert(obj.paging_in_progress == 0);
        /* Waiting normal fault and vm_object_copy_delayed can now proceed */
        assert(should_throttle_post0087(&obj, &normal_fi, throttle) == false);
    }}
    return completed;
}}

int main(void) {{
    /* Real OPD2515 26C5035r vectors from board/opd2515/board.toml */
    const uint8_t sh_orig[4] = {{ 0x8b, 0x00, 0x00, 0x54 }}; /* b.lt +0x10 */
    const uint8_t sh_repl[4] = {{ 0x1f, 0x20, 0x03, 0xd5 }}; /* nop */
    const uint8_t rp1_orig[4] = {{ 0x74, 0x05, 0x00, 0xb5 }};
    const uint8_t rp1_repl[4] = {{ 0x2b, 0x00, 0x00, 0x14 }};
    const uint8_t rp2_orig[4] = {{ 0xc0, 0x11, 0x00, 0x54 }};
    const uint8_t rp2_repl[4] = {{ 0x1f, 0x20, 0x03, 0xd5 }};
    {tb_orig_init}

    /* Suite 1: Fail-before-Fix (Red) — reproduce Issue #107 verbatim on buggy baseline */
    reset_state();
    add_fixup("sharingd", 0x116e8, sh_orig, sh_repl, 4);
    struct vnode sh_vp = {{ .v_name = "sharingd" }};
    struct memory_object sh_mo = {{ .vp = &sh_vp }};
    struct vm_object sh_obj = {{ .pager = &sh_mo, .paging_offset = 0 }};
    uint8_t disk_page[PAGE_SIZE];
    memset(disk_page, 0xaa, sizeof(disk_page));
    memcpy(disk_page + 0x6e8, sh_orig, 4);

    uint8_t ram_page[PAGE_SIZE];
    memcpy(ram_page, disk_page, PAGE_SIZE);
    struct vm_page pg = {{ .vmp_offset = 0x11000, .phys_page = ram_page, .vmp_cs_validated = 0, .vmp_cs_tainted = 0 }};
    fault_page_buggy(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0); /* 1st fault patched */
    /* Evict clean page & re-fault from disk */
    memcpy(ram_page, disk_page, PAGE_SIZE);
    pg.vmp_cs_validated = 0;
    fault_page_buggy(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_orig, 4) == 0); /* BUG REPRODUCED: reverted to b.lt! */
    assert(vm_cs_bitmap_validated == 1);

    /* Suite 2: Post-0044 (Green) — 5x eviction/re-fault cycles keep sharingd + rapportd patched */
    reset_state();
    add_fixup("sharingd", 0x116e8, sh_orig, sh_repl, 4);
    add_fixup("rapportd", 0xcf2ec, rp1_orig, rp1_repl, 4);
    add_fixup("rapportd", 0xdb3bc, rp2_orig, rp2_repl, 4);
    memset(&sh_vp.bitmap, 0, sizeof(sh_vp.bitmap));
    for (int cycle = 0; cycle < 5; cycle++) {{
        memcpy(ram_page, disk_page, PAGE_SIZE);
        pg.vmp_cs_validated = 0;
        fault_page_fixed(&sh_obj, &pg);
        assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0);
        assert(pg.vmp_cs_validated == VMP_CS_ALL_TRUE);
        assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);
    }}
    assert(vm_cs_bitmap_validated == 0);
    assert(g_slow_validations == 5);

    struct vnode rp_vp = {{ .v_name = "rapportd" }};
    struct memory_object rp_mo = {{ .vp = &rp_vp }};
    struct vm_object rp_obj = {{ .pager = &rp_mo, .paging_offset = 0 }};
    uint8_t rp1_disk[PAGE_SIZE], rp2_disk[PAGE_SIZE];
    memset(rp1_disk, 0x55, sizeof(rp1_disk));
    memset(rp2_disk, 0x66, sizeof(rp2_disk));
    memcpy(rp1_disk + 0x2ec, rp1_orig, 4);
    memcpy(rp2_disk + 0x3bc, rp2_orig, 4);
    for (int cycle = 0; cycle < 3; cycle++) {{
        memcpy(ram_page, rp1_disk, PAGE_SIZE);
        struct vm_page p1 = {{ .vmp_offset = 0xcf000, .phys_page = ram_page }};
        fault_page_fixed(&rp_obj, &p1);
        assert(memcmp(ram_page + 0x2ec, rp1_repl, 4) == 0);

        memcpy(ram_page, rp2_disk, PAGE_SIZE);
        struct vm_page p2 = {{ .vmp_offset = 0xdb000, .phys_page = ram_page }};
        fault_page_fixed(&rp_obj, &p2);
        assert(memcmp(ram_page + 0x3bc, rp2_repl, 4) == 0);
    }}

    /* Suite 3: ml_timebase_user_fixup survives eviction AND revalidation of already-patched page */
    struct vnode dsc_vp = {{ .v_name = "dyld_shared_cache_arm64e" }};
    struct memory_object dsc_mo = {{ .vp = &dsc_vp }};
    struct vm_object dsc_obj = {{ .pager = &dsc_mo, .paging_offset = 0 }};
    uint8_t tb_disk[PAGE_SIZE];
    memset(tb_disk, 0, sizeof(tb_disk));
    memcpy(tb_disk + 0x69c, tb_orig, sizeof(tb_orig));
    for (int cycle = 0; cycle < 3; cycle++) {{
        memcpy(ram_page, tb_disk, PAGE_SIZE);
        struct vm_page tpg = {{ .vmp_offset = 0x10000, .phys_page = ram_page }};
        fault_page_fixed(&dsc_obj, &tpg);
        uint32_t patched_w6 = 0;
        memcpy(&patched_w6, ram_page + 0x69c + 6 * 4, 4);
        assert(patched_w6 == 0x8b400800u); /* add x0, x0, x0, lsr #2 */
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
        /* Revalidate ALREADY-PATCHED page (both local validated=1 and revalidate_text_page local validated=0!) */
        tpg.vmp_cs_validated = 0;
        validate_slow_fixed(&dsc_obj, &tpg, VMP_CS_ALL_TRUE);
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
        validate_slow_fixed(&dsc_obj, &tpg, VMP_CS_ALL_FALSE);
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
    }}

    /* Suite 4: Revalidation of already-patched sharingd page (local validated=0 or 1) never leaks bitmap bit */
    memcpy(ram_page, disk_page, PAGE_SIZE);
    memcpy(ram_page + 0x6e8, sh_repl, 4); /* already patched */
    pg.vmp_cs_validated = VMP_CS_ALL_TRUE;
    validate_slow_fixed(&sh_obj, &pg, VMP_CS_ALL_FALSE);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);
    pg.vmp_cs_validated = 0;
    validate_slow_fixed(&sh_obj, &pg, VMP_CS_ALL_TRUE);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);

    /* Suite 5: Defense-in-depth — even an artificially pre-seeded bitmap bit cannot bypass fixup */
    vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_SET);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_SUCCESS);
    memcpy(ram_page, disk_page, PAGE_SIZE);
    pg.vmp_cs_validated = 0;
    assert(validate_fast_fixed(&sh_obj, &pg) == FALSE);
    fault_page_fixed(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0);

    /* Suite 6: Non-targeted normal rootfs pages STILL use the fast bitmap optimization */
    uint8_t norm_page[PAGE_SIZE];
    memset(norm_page, 0x33, sizeof(norm_page));
    struct vm_page npg = {{ .vmp_offset = 0x20000, .phys_page = norm_page }};
    unsigned long slow_before = g_slow_validations;
    unsigned long fast_before = vm_cs_bitmap_validated;
    fault_page_fixed(&sh_obj, &npg);
    assert(g_slow_validations == slow_before + 1);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x20000, CS_BITMAP_CHECK) == KERN_SUCCESS);
    /* Evict & re-fault non-targeted page -> MUST hit fast bitmap path! */
    npg.vmp_cs_validated = 0;
    fault_page_fixed(&sh_obj, &npg);
    assert(g_slow_validations == slow_before + 1);
    assert(vm_cs_bitmap_validated == fast_before + 1);

    /* Suite 7: Overflow, NULL, empty-table, and boundary edge checks */
    assert(cs_text_fixup_page_targeted(NULLVP, 0x11000) == false);
    struct vnode nullname_vp = {{ .v_name = NULL }};
    assert(cs_text_fixup_page_targeted(&nullname_vp, 0x11000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, UINT64_MAX - 0xfffULL) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x10000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x12000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x11000) == true);
    cs_text_fixup_count = 0;
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x11000) == false);

    /* =========================================================================
     * Suite 8: Patch 0088 Red -> Green (4 KiB page-tail 0xfdc timebase fixup +
     * symmetric cs_timebase_find_hits, ASan exact-size buffers, negative cases)
     * Independent vector: macOS 27.3 (26C5035r) universal libsystem_kernel.dylib
     * arm64 slice offset 0x0fdc (file offset 0x70fdc): words [0..8] at 0xfdc..0xfff,
     * unmodified word [9] (0xd53be0c0) at 0x1000.
     * ========================================================================= */
    reset_state();
    {{
        /* Exact-size heap allocation so byte 4096 is an ASan redzone */
        uint8_t *tail_disk = (uint8_t *)malloc(PAGE_SIZE);
        uint8_t *tail_page = (uint8_t *)malloc(PAGE_SIZE);
        assert(tail_disk != NULL && tail_page != NULL);
        memset(tail_disk, 0x00, PAGE_SIZE);
        memcpy(tail_disk + 0xfdc, tb_orig, 9 * sizeof(uint32_t));

        /* 8a. Red (pre-0088): misses 0xfdc completely; pre-0088 finder misses patched 0xfdc */
        memcpy(tail_page, tail_disk, PAGE_SIZE);
        assert(ml_timebase_user_fixup_pre0088(tail_page) == 0);
        assert(memcmp(tail_page + 0xfdc, tb_orig, 9 * sizeof(uint32_t)) == 0);

        /* 8b. Green (post-0088): patches exact 4K heap page at 0xfdc, survives 3x eviction + revalidate */
        struct vnode lsk_vp = {{ .v_name = "libsystem_kernel.dylib" }};
        struct memory_object lsk_mo = {{ .vp = &lsk_vp }};
        struct vm_object lsk_obj = {{ .pager = &lsk_mo, .paging_offset = 0 }};
        for (int cycle = 0; cycle < 3; cycle++) {{
            memcpy(tail_page, tail_disk, PAGE_SIZE);
            struct vm_page tpg = {{ .vmp_offset = 0x70000, .phys_page = tail_page }};
            fault_page_fixed(&lsk_obj, &tpg);
            uint32_t w6 = 0, w7 = 0, w8 = 0;
            memcpy(&w6, tail_page + 0xff4, 4);
            memcpy(&w7, tail_page + 0xff8, 4);
            memcpy(&w8, tail_page + 0xffc, 4);
            assert(w6 == 0x8b400800u && w7 == 0x8b010000u && w8 == 0xd65f03c0u);
            assert(ml_timebase_user_fixups > 0);
            assert(cs_timebase_page_has_fixup(tail_page) == true);
            assert(vnode_pager_cs_check_validation_bitmap(&lsk_mo, 0x70000, CS_BITMAP_CHECK) == KERN_FAILURE);
            /* Revalidation of already-patched page must never leak bitmap bit */
            tpg.vmp_cs_validated = 0;
            validate_slow_fixed(&lsk_obj, &tpg, VMP_CS_ALL_TRUE);
            assert(vnode_pager_cs_check_validation_bitmap(&lsk_mo, 0x70000, CS_BITMAP_CHECK) == KERN_FAILURE);
            validate_slow_fixed(&lsk_obj, &tpg, VMP_CS_ALL_FALSE);
            assert(vnode_pager_cs_check_validation_bitmap(&lsk_mo, 0x70000, CS_BITMAP_CHECK) == KERN_FAILURE);
        }}
        /* Pre-0088 cs_timebase_find_hits misses patched 0xfdc (would trigger APFS/CS EBADMSG) */
        size_t hits[CS_TB_MAX_HITS];
        assert(cs_timebase_find_hits_pre0088(tail_page, PAGE_SIZE, hits) == 0);
        /* Post-0088 cs_timebase_find_hits finds 0xff4 and restores exact signed bytes */
        uint32_t n_hits = cs_timebase_find_hits(tail_page, PAGE_SIZE, 0x70000, hits);
        assert(n_hits == 1 && hits[0] == 0xff4);
        apply_reversions(tail_page, hits, n_hits);
        assert(memcmp(tail_page, tail_disk, PAGE_SIZE) == 0);

        /* 8c. 16 KiB APFS/CS multi-page buffer: page 0 tail (0x0fdc + 0x1000 word[9]) & page 3 tail (0x3fdc) */
        const size_t blk16k = 4 * PAGE_SIZE;
        uint8_t *orig16k = (uint8_t *)malloc(blk16k);
        uint8_t *live16k = (uint8_t *)malloc(blk16k);
        assert(orig16k != NULL && live16k != NULL);
        memset(orig16k, 0x11, blk16k);
        memcpy(orig16k + 0x0fdc, tb_orig, sizeof(tb_orig)); /* spans 0x0fdc..0x1003 */
        memcpy(orig16k + 0x3fdc, tb_orig, 9 * sizeof(uint32_t)); /* exact 16K buffer tail */
        memcpy(live16k, orig16k, blk16k);
        assert(ml_timebase_user_fixup(live16k + 0 * PAGE_SIZE) == 1);
        assert(ml_timebase_user_fixup(live16k + 1 * PAGE_SIZE) == 0);
        assert(ml_timebase_user_fixup(live16k + 2 * PAGE_SIZE) == 0);
        assert(ml_timebase_user_fixup(live16k + 3 * PAGE_SIZE) == 1);
        uint32_t w9_after = 0;
        memcpy(&w9_after, live16k + 0x1000, 4);
        assert(w9_after == 0xd53be0c0u); /* word[9] untouched on page 1 */
        n_hits = cs_timebase_find_hits(live16k, blk16k, 0x70000, hits);
        assert(n_hits == 2 && hits[0] == 0x0ff4 && hits[1] == 0x3ff4);
        apply_reversions(live16k, hits, n_hits);
        assert(memcmp(live16k, orig16k, blk16k) == 0);
        /* Also works with base_offset == 0 */
        memcpy(live16k, orig16k, blk16k);
        assert(ml_timebase_user_fixup(live16k) == 1);
        assert(ml_timebase_user_fixup(live16k + 3 * PAGE_SIZE) == 1);
        n_hits = cs_timebase_find_hits(live16k, blk16k, 0, hits);
        assert(n_hits == 2 && hits[0] == 0x0ff4 && hits[1] == 0x3ff4);

        /* 8d. Non-4K-aligned base_offset (0x800) & non-4-byte-aligned base_offset (0xfda) */
        uint8_t *half_buf = (uint8_t *)malloc(PAGE_SIZE);
        assert(half_buf != NULL);
        memset(half_buf, 0x22, PAGE_SIZE);
        memcpy(half_buf + 0x7dc, cs_tb_patched, CS_TB_TAIL_LEN); /* (0x800 + 0x7dc) & 0xfff == 0xfdc */
        memcpy(half_buf + 0xfdc, cs_tb_patched, CS_TB_TAIL_LEN); /* (0x800 + 0xfdc) & 0xfff == 0x7dc (NOT tail!) */
        n_hits = cs_timebase_find_hits(half_buf, PAGE_SIZE, 0x800, hits);
        assert(n_hits == 1 && hits[0] == 0x7f4);
        /* Non-4-byte-aligned base_offset=0xfda with exact 38-byte heap buffer */
        uint8_t *unaligned_buf = (uint8_t *)malloc(38);
        assert(unaligned_buf != NULL);
        unaligned_buf[0] = 0xde;
        unaligned_buf[1] = 0xad;
        memcpy(unaligned_buf + 2, cs_tb_patched, CS_TB_TAIL_LEN); /* (0xfda + 2) & 0xfff == 0xfdc */
        n_hits = cs_timebase_find_hits(unaligned_buf, 38, 0xfda, hits);
        assert(n_hits == 1 && hits[0] == 2 + CS_TB_PATCH_OFF);
        /* Wrap-safe high uint64 base_offset */
        n_hits = cs_timebase_find_hits(tail_disk, PAGE_SIZE, UINT64_MAX - 0xfffULL, hits);
        assert(n_hits == 0);
        free(unaligned_buf);
        free(half_buf);

        /* 8e. Negative checks: non-tail 9-word prefix with wrong 10th word MUST NOT patch or match */
        uint8_t *neg_page = (uint8_t *)malloc(PAGE_SIZE);
        assert(neg_page != NULL);
        memset(neg_page, 0x00, PAGE_SIZE);
        const uint32_t bad_w9 = 0xd503201fu; /* nop instead of cntvctss_el0 */
        memcpy(neg_page + 0x69c, tb_orig, 9 * sizeof(uint32_t));
        memcpy(neg_page + 0x69c + 9 * sizeof(uint32_t), &bad_w9, 4);
        memcpy(neg_page + 0xfd8, tb_orig, 9 * sizeof(uint32_t));
        memcpy(neg_page + 0xfd8 + 9 * sizeof(uint32_t), &bad_w9, 4);
        assert(ml_timebase_user_fixup(neg_page) == 0);
        /* Same negative check for cs_timebase_find_hits on non-tail 9-word patched prefix */
        memset(neg_page, 0x00, PAGE_SIZE);
        memcpy(neg_page + 0x69c, cs_tb_patched, 9 * sizeof(uint32_t));
        memcpy(neg_page + 0x69c + 9 * sizeof(uint32_t), &bad_w9, 4);
        memcpy(neg_page + 0xfd8, cs_tb_patched, 9 * sizeof(uint32_t));
        memcpy(neg_page + 0xfd8 + 9 * sizeof(uint32_t), &bad_w9, 4);
        assert(cs_timebase_find_hits(neg_page, PAGE_SIZE, 0, hits) == 0);

        /* 8f. Cross-page straddle at 0xfe0 in a 16 KiB buffer MUST NOT match (1:1 with ml_timebase_user_fixup) */
        memset(live16k, 0x00, blk16k);
        memcpy(live16k + 0x0fe0, cs_tb_patched, sizeof(cs_tb_patched)); /* spans 0x0fe0..0x1007 */
        assert(cs_timebase_find_hits(live16k, blk16k, 0, hits) == 0);
        /* Even if unpatched routine sits at 0x0fe0, ml_timebase_user_fixup leaves page 0 untouched */
        memset(live16k, 0x00, blk16k);
        memcpy(live16k + 0x0fe0, tb_orig, sizeof(tb_orig));
        assert(ml_timebase_user_fixup(live16k) == 0);

        /* 8g. Exact last full 10-word slot (0xfd8..0xfff) still patches & reverts cleanly */
        memset(neg_page, 0x00, PAGE_SIZE);
        memcpy(neg_page + 0xfd8, tb_orig, sizeof(tb_orig));
        assert(ml_timebase_user_fixup(neg_page) == 1);
        n_hits = cs_timebase_find_hits(neg_page, PAGE_SIZE, 0, hits);
        assert(n_hits == 1 && hits[0] == 0xfd8 + CS_TB_PATCH_OFF);
        apply_reversions(neg_page, hits, n_hits);
        assert(memcmp(neg_page + 0xfd8, tb_orig, sizeof(tb_orig)) == 0);

        /* 8h. NULL, short exact-size buffers, fixups==0 fast-exit, and CS_TB_MAX_HITS cap */
        assert(ml_timebase_user_fixup(NULL) == 0);
        assert(cs_timebase_find_hits(NULL, PAGE_SIZE, 0, hits) == 0);
        const size_t short_lens[] = {{ 0, 35, 36, 39, 40, 4092 }};
        for (size_t k = 0; k < sizeof(short_lens) / sizeof(short_lens[0]); k++) {{
            size_t len = short_lens[k];
            uint8_t *sb = (uint8_t *)malloc(len ? len : 1);
            assert(sb != NULL);
            if (len > 0) memset(sb, 0, len);
            if (len >= CS_TB_TAIL_LEN) {{
                memcpy(sb, cs_tb_patched, len >= sizeof(cs_tb_patched) ? sizeof(cs_tb_patched) : CS_TB_TAIL_LEN);
            }}
            uint32_t c0 = cs_timebase_find_hits(sb, len, 0, hits);
            if (len >= sizeof(cs_tb_patched)) {{
                assert(c0 == 1 && hits[0] == CS_TB_PATCH_OFF);
            }} else {{
                assert(c0 == 0);
            }}
            uint32_t c_tail = cs_timebase_find_hits(sb, len, 0xfdc, hits);
            if (len >= CS_TB_TAIL_LEN) {{
                assert(c_tail == 1 && hits[0] == CS_TB_PATCH_OFF);
            }} else {{
                assert(c_tail == 0);
            }}
            free(sb);
        }}
        /* CS_TB_MAX_HITS cap (10 routines in one page -> capped cleanly at 8) */
        memset(neg_page, 0, PAGE_SIZE);
        for (int m = 0; m < 10; m++) {{
            memcpy(neg_page + m * 64, cs_tb_patched, sizeof(cs_tb_patched));
        }}
        assert(cs_timebase_find_hits(neg_page, PAGE_SIZE, 0, hits) == CS_TB_MAX_HITS);
        /* ml_timebase_user_fixups == 0 fast-exit */
        ml_timebase_user_fixups = 0;
        assert(cs_timebase_find_hits(neg_page, PAGE_SIZE, 0, hits) == 0);

        free(neg_page);
        free(live16k);
        free(orig16k);
        free(tail_page);
        free(tail_disk);
    }}

    /* =========================================================================
     * Suite 9: Patch 0087 Red -> Green (cs-lazy=1 pagein-throttle deadlock)
     * Independent parameters: XNU vm_object_pagein_throttle == 16; 20 concurrent
     * iOS Simulator daemons faulting against dyld_sim_shared_cache_arm64.
     * ========================================================================= */
    {{
        const uint32_t kThrottle = 16;
        /* 9a. Red (pre-0087): 20 concurrent outer faults deadlock in nested vm_fault_cs_lazy_fetch */
        assert(simulate_cs_lazy_wave(20, kThrottle, false) == 0);
        /* 9b. Green (post-0087): all 20 nested fi_cs_lazy_fetch calls proceed and drain 20 -> 0 */
        assert(simulate_cs_lazy_wave(20, kThrottle, true) == 20);
        /* 9c. Negative / boundary checks: normal external faults and NULL fault_info still throttle */
        struct throttle_vm_object ext_over = {{ .internal = FALSE, .phys_contiguous = FALSE, .paging_in_progress = 17 }};
        struct throttle_vm_object ext_eq   = {{ .internal = FALSE, .phys_contiguous = FALSE, .paging_in_progress = 16 }};
        struct throttle_vm_object int_over = {{ .internal = TRUE,  .phys_contiguous = FALSE, .paging_in_progress = 32 }};
        struct throttle_vm_object phy_over = {{ .internal = FALSE, .phys_contiguous = TRUE,  .paging_in_progress = 32 }};
        struct throttle_fault_info fi_normal = {{ .fi_cs_lazy_fetch = FALSE }};
        struct throttle_fault_info fi_lazy   = {{ .fi_cs_lazy_fetch = TRUE }};

        assert(should_throttle_post0087(&ext_over, &fi_normal, kThrottle) == true);
        assert(should_throttle_post0087(&ext_over, NULL,       kThrottle) == true);
        assert(should_throttle_post0087(&ext_over, &fi_lazy,   kThrottle) == false);
        assert(should_throttle_post0087(&ext_eq,   &fi_normal, kThrottle) == false);
        assert(should_throttle_post0087(&ext_eq,   NULL,       kThrottle) == false);
        assert(should_throttle_post0087(&int_over, &fi_normal, kThrottle) == false);
        assert(should_throttle_post0087(&phy_over, &fi_normal, kThrottle) == false);
    }}

    printf("PASS: cs_bitmap_text_fixup_host_test (9/9 suites: 0044 Issue#107 + 0088 page-tail 0xfdc + 0087 cs-lazy throttle Red->Green + ASan/UBSan)\\n");
    return 0;
}}
"""

    cc = os.environ.get("CC", "clang")
    base_flags = [
        "-std=c11", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-const-variable",
        "-Wno-unused-but-set-variable", "-Wno-unused-but-set-global", "-Wno-unknown-warning-option",
    ]
    raw_src_path = tmpdir / "cs_bitmap_text_fixup_raw.c"
    raw_src_path.write_text(render_source(mask_host_rodata=False), encoding="utf-8")

    live_tb_host = _host_has_live_timebase_user_fixup()
    if live_tb_host:
        # Always syntax/type-check the 100% raw verbatim extracted C first.
        chk = subprocess.run([cc, *base_flags, "-fsyntax-only", str(raw_src_path)], capture_output=True, text=True)
        if chk.returncode != 0:
            raise AssertionError(f"Verbatim harness syntax check failed (rc={chk.returncode}):\n{chk.stderr}")
        src_path = tmpdir / "cs_bitmap_text_fixup_test.c"
        src_path.write_text(render_source(mask_host_rodata=True), encoding="utf-8")
    else:
        src_path = raw_src_path

    bin_path = tmpdir / "cs_bitmap_text_fixup_test"
    cmd = [
        cc, *base_flags,
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        str(src_path), "-o", str(bin_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise AssertionError(
            f"Host harness compile failed (rc={res.returncode}):\n{res.stderr}\n--- C source snippet ---\n{fast_body}\n---\n{slow_body}"
        )
    return bin_path


class CsBitmapTextFixupTests(unittest.TestCase):
    def test_same_source_patches_0044_0087_0088_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-cs-bitmap-") as td:
            bin_path = _build_host_harness(Path(td))
            res = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Test binary failed:\n{res.stdout}\n{res.stderr}")
            self.assertIn("PASS: cs_bitmap_text_fixup_host_test", res.stdout)


if __name__ == "__main__":
    unittest.main()
