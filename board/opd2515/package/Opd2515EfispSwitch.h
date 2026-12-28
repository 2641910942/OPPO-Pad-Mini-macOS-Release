// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency SuperFb (BDS.efi) efisp tail-store & capability core
// for OPPO Pad Mini (OPD2515 / SM8845P). Shared directly between:
//   - bsd/dev/sm8845_ufs.c (XNU kernel C driver)
//   - tests/efisp_switch_host_test.cpp (Gate C Mac host ASan+UBSan unit test)
//
// Layout verified against GuangYiDing/gbl_root_canoe SuperFbStore.c & stock BDS.efi:
//   - Partition name: "efisp", GPT Type GUID EF00 (C12A7328-F81F-11D2-BA4B-00A0C93EC93B)
//   - Lives on non-LUN0 UFS LUN (LUN4 sde88 or LUN5 sdf88), size 3 MiB (768 x 4 KiB)
//   - Blocks 0..70 (first 284 KiB): BDS.efi PE/COFF binary ("MZ")
//   - Last 4 KiB block (tail_lba = first + blocks - 1):
//       [0..2048)    : untouched zero/scratch prefix (MUST preserve verbatim)
//       [2048..3072) : SFB_STORE_DEFAULT (1024 B NUL-padded ASCII "SFB1|<label>|<path>|<desc>")
//       [3072..4096) : SFB_STORE_CUSTOM  (1024 B NUL-padded ASCII, MUST preserve verbatim)

#ifndef OPD2515_EFISP_SWITCH_H
#define OPD2515_EFISP_SWITCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_EFISP_BLOCK_SIZE        4096u
#define OPD_EFISP_SLOT_BYTES        1024u
#define OPD_EFISP_SLOT0_OFF         2048u /* PartitionEnd - 2048 within last 4 KiB block */
#define OPD_EFISP_SLOT1_OFF         3072u /* PartitionEnd - 1024 within last 4 KiB block */
#define OPD_EFISP_MIN_BLOCKS        256u  /* 1 MiB (matches SFB_STORE_MIN_PARTITION_BYTES) */
#define OPD_EFISP_MAX_BLOCKS        16384u /* 64 MiB upper sanity cap */
#define OPD_EFISP_SCAN_MAX_BLOCKS   128u  /* 512 KiB max BDS.efi capability scan window */

/* Exact SuperFb record written by BDS.efi when Normal Boot (Android) is selected. */
#define OPD_EFISP_ANDROID_RECORD    "SFB1||\\efisp\\ABL_normal.efi|Normal Boot"
#define OPD_EFISP_MACOS_RECORD      "SFB1||\\efisp\\UniXNU.efi|macOS 27.3"

typedef enum {
    OPD_EFISP_SLOT_EMPTY = 0,
    OPD_EFISP_SLOT_ANDROID = 1,
    OPD_EFISP_SLOT_MACOS = 2,
    OPD_EFISP_SLOT_OTHER = 3,
    OPD_EFISP_SLOT_FOREIGN = 4
} OpdEfispSlotKind;

typedef enum {
    OPD_EFISP_SW_OK = 0,        /* Tail sector updated, flushed, and readback-verified */
    OPD_EFISP_SW_ALREADY = 1,   /* Tail slot 0 already pointed to target (0 flash writes) */
    OPD_EFISP_SW_UNAVAIL = -1,  /* efisp not verified or LUN0 EF00 conflict */
    OPD_EFISP_SW_FOREIGN = -2,  /* Unexpected non-SFB1 bytes in tail slot 0 */
    OPD_EFISP_SW_IO_ERR = -3,   /* UFS read/write/sync failed */
    OPD_EFISP_SW_VERIFY = -4,   /* Post-write 4 KiB readback mismatch */
    OPD_EFISP_SW_BADARG = -5
} OpdEfispSwitchResult;

typedef struct {
    bool    has_mz;
    bool    has_sfb1;
    bool    has_oneshot_0x3d;
    bool    has_oneshot_0x3e;
    uint8_t overlap[32];
    uint32_t overlap_len;
} OpdEfispBdsScan;

/* EFI System Partition GUID (EF00): C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
static inline bool opd_efisp_is_gpt_efi_system_guid(const uint8_t guid[16]) {
    static const uint8_t kEfiSysGuid[16] = {
        0x28u, 0x73u, 0x2au, 0xc1u, 0x1fu, 0xf8u, 0xd2u, 0x11u,
        0xbau, 0x4bu, 0x00u, 0xa0u, 0xc9u, 0x3eu, 0xc9u, 0x3bu
    };
    unsigned i;
    if (!guid) {
        return false;
    }
    for (i = 0u; i < 16u; ++i) {
        if (guid[i] != kEfiSysGuid[i]) {
            return false;
        }
    }
    return true;
}

/* Validate non-LUN0 efisp GPT bounds: 1 MiB..64 MiB, strictly away from primary & backup GPT. */
static inline bool opd_efisp_validate_geometry(uint32_t lun, uint64_t first,
                                               uint64_t last, uint64_t lun_blocks) {
    uint64_t blocks;
    if (lun == 0u || lun > 5u) {
        return false;
    }
    if (lun_blocks <= 68u || first < 34u || first > last || last >= lun_blocks) {
        return false;
    }
    if (last > lun_blocks - 35u) {
        return false;
    }
    blocks = last - first + 1ULL;
    return blocks >= OPD_EFISP_MIN_BLOCKS && blocks <= OPD_EFISP_MAX_BLOCKS;
}

static inline bool opd_efisp_is_pe_mz(const uint8_t *blk0, size_t len) {
    return blk0 != NULL && len >= 2u && blk0[0] == 'M' && blk0[1] == 'Z';
}

static inline bool opd_efisp_mem_contains(const uint8_t *hay, size_t hlen,
                                          const char *needle, size_t nlen) {
    size_t i, j;
    if (!hay || !needle || nlen == 0u || hlen < nlen) {
        return false;
    }
    for (i = 0u; i <= hlen - nlen; ++i) {
        for (j = 0u; j < nlen; ++j) {
            if (hay[i + j] != (uint8_t)needle[j]) {
                break;
            }
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

static inline void opd_efisp_bds_scan_init(OpdEfispBdsScan *sc) {
    if (!sc) {
        return;
    }
    memset(sc, 0, sizeof(*sc));
}

/* Streaming BDS.efi capability scan (handles matches straddling chunk boundaries). */
static inline void opd_efisp_bds_scan_chunk(OpdEfispBdsScan *sc,
                                            const uint8_t *buf, size_t len,
                                            bool is_first_chunk) {
    uint8_t bridge[64];
    size_t keep;
    if (!sc || !buf || len == 0u) {
        return;
    }
    if (is_first_chunk) {
        sc->has_mz = opd_efisp_is_pe_mz(buf, len);
    }
    if (!sc->has_sfb1 && opd_efisp_mem_contains(buf, len, "SFB1", 4u)) {
        sc->has_sfb1 = true;
    }
    if (!sc->has_oneshot_0x3d && opd_efisp_mem_contains(buf, len, "sfb-oneshot", 11u)) {
        sc->has_oneshot_0x3d = true;
    }
    if (!sc->has_oneshot_0x3e && opd_efisp_mem_contains(buf, len, "0x3d,0x3e", 9u)) {
        sc->has_oneshot_0x3e = true;
    }
    if (sc->overlap_len > 0u) {
        size_t take = len < 32u ? len : 32u;
        size_t blen = (size_t)sc->overlap_len + take;
        memcpy(bridge, sc->overlap, sc->overlap_len);
        memcpy(bridge + sc->overlap_len, buf, take);
        if (!sc->has_sfb1 && opd_efisp_mem_contains(bridge, blen, "SFB1", 4u)) {
            sc->has_sfb1 = true;
        }
        if (!sc->has_oneshot_0x3d && opd_efisp_mem_contains(bridge, blen, "sfb-oneshot", 11u)) {
            sc->has_oneshot_0x3d = true;
        }
        if (!sc->has_oneshot_0x3e && opd_efisp_mem_contains(bridge, blen, "0x3d,0x3e", 9u)) {
            sc->has_oneshot_0x3e = true;
        }
    }
    keep = len < 32u ? len : 32u;
    if (keep < 32u && sc->overlap_len > 0u) {
        size_t prev_keep = (size_t)sc->overlap_len + keep > 32u
            ? 32u - keep
            : (size_t)sc->overlap_len;
        memmove(sc->overlap, sc->overlap + ((size_t)sc->overlap_len - prev_keep), prev_keep);
        memcpy(sc->overlap + prev_keep, buf, keep);
        sc->overlap_len = (uint32_t)(prev_keep + keep);
    } else {
        memcpy(sc->overlap, buf + (len - keep), keep);
        sc->overlap_len = (uint32_t)keep;
    }
}

static inline char opd_efisp_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static inline bool opd_efisp_str_contains_ci(const char *hay, const char *needle) {
    size_t i, j;
    if (!hay || !needle || !needle[0]) {
        return false;
    }
    for (i = 0u; hay[i] != '\0'; ++i) {
        for (j = 0u; needle[j] != '\0'; ++j) {
            if (hay[i + j] == '\0' ||
                opd_efisp_ascii_lower(hay[i + j]) != opd_efisp_ascii_lower(needle[j])) {
                break;
            }
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

/*
 * Parse and classify a 1024-byte SFB_STORE_DEFAULT slot (bytes [2048..3072) of tail sector).
 * Returns:
 *   - OPD_EFISP_SLOT_EMPTY   : all 0x00 or all 0xFF (unwritten flash)
 *   - OPD_EFISP_SLOT_ANDROID : valid SFB1 record targeting ABL_normal.efi or "Normal Boot"
 *   - OPD_EFISP_SLOT_MACOS   : valid SFB1 record targeting UniXNU.efi, BOOTAA64.EFI, or "macOS"
 *   - OPD_EFISP_SLOT_OTHER   : valid SFB1 record targeting another EFI loader
 *   - OPD_EFISP_SLOT_FOREIGN : non-empty bytes that are NOT a valid SFB1 record (refuse RMW!)
 */
static inline OpdEfispSlotKind opd_efisp_classify_slot0(const uint8_t slot[OPD_EFISP_SLOT_BYTES],
                                                        char *path_out, size_t path_cap) {
    bool all_zero = true;
    bool all_ff = true;
    size_t i;
    size_t len = 0u;
    size_t p1 = 0u, p2 = 0u, p3 = 0u;
    unsigned pipes = 0u;
    char path_buf[128];
    char desc_buf[64];
    size_t plen, dlen;

    if (path_out && path_cap > 0u) {
        path_out[0] = '\0';
    }
    if (!slot) {
        return OPD_EFISP_SLOT_FOREIGN;
    }
    for (i = 0u; i < OPD_EFISP_SLOT_BYTES; ++i) {
        if (slot[i] != 0x00u) all_zero = false;
        if (slot[i] != 0xffu) all_ff = false;
    }
    if (all_zero || all_ff) {
        return OPD_EFISP_SLOT_EMPTY;
    }

    /* SuperFbStore.c writes NUL-padded printable 7-bit ASCII starting with "SFB1|". */
    for (len = 0u; len < OPD_EFISP_SLOT_BYTES; ++len) {
        uint8_t c = slot[len];
        if (c == 0u) {
            break;
        }
        if (c < 0x20u || c > 0x7eu) {
            return OPD_EFISP_SLOT_FOREIGN;
        }
    }
    if (len < 7u || len >= OPD_EFISP_SLOT_BYTES) {
        return OPD_EFISP_SLOT_FOREIGN;
    }
    /* Verify trailing padding is NUL (SuperFbStore.c ZeroMems slot before CopyMem). */
    for (i = len; i < OPD_EFISP_SLOT_BYTES; ++i) {
        if (slot[i] != 0x00u) {
            return OPD_EFISP_SLOT_FOREIGN;
        }
    }
    if (slot[0] != 'S' || slot[1] != 'F' || slot[2] != 'B' || slot[3] != '1' || slot[4] != '|') {
        return OPD_EFISP_SLOT_FOREIGN;
    }

    for (i = 0u; i < len; ++i) {
        if (slot[i] == '|') {
            pipes++;
            if (pipes == 1u) p1 = i;
            else if (pipes == 2u) p2 = i;
            else if (pipes == 3u) p3 = i;
        }
    }
    if (pipes != 3u || p1 != 4u || p3 <= p2 + 1u) {
        return OPD_EFISP_SLOT_FOREIGN;
    }
    /* Path field (between p2 and p3) must start with '\' (SuperFbEntries.c requirement). */
    if (slot[p2 + 1u] != '\\') {
        return OPD_EFISP_SLOT_FOREIGN;
    }

    plen = p3 - (p2 + 1u);
    if (plen >= sizeof(path_buf)) {
        plen = sizeof(path_buf) - 1u;
    }
    memcpy(path_buf, slot + p2 + 1u, plen);
    path_buf[plen] = '\0';

    dlen = len - (p3 + 1u);
    if (dlen >= sizeof(desc_buf)) {
        dlen = sizeof(desc_buf) - 1u;
    }
    memcpy(desc_buf, slot + p3 + 1u, dlen);
    desc_buf[dlen] = '\0';

    if (path_out && path_cap > 0u) {
        size_t copy = plen < (path_cap - 1u) ? plen : (path_cap - 1u);
        memcpy(path_out, path_buf, copy);
        path_out[copy] = '\0';
    }

    if (opd_efisp_str_contains_ci(path_buf, "abl_normal.efi") ||
        opd_efisp_str_contains_ci(desc_buf, "normal boot")) {
        return OPD_EFISP_SLOT_ANDROID;
    }
    if (opd_efisp_str_contains_ci(path_buf, "unixnu.efi") ||
        opd_efisp_str_contains_ci(path_buf, "bootaa64.efi") ||
        opd_efisp_str_contains_ci(desc_buf, "macos")) {
        return OPD_EFISP_SLOT_MACOS;
    }
    return OPD_EFISP_SLOT_OTHER;
}

static inline const char *opd_efisp_slot_kind_name(OpdEfispSlotKind kind) {
    switch (kind) {
    case OPD_EFISP_SLOT_EMPTY:   return "empty";
    case OPD_EFISP_SLOT_ANDROID: return "android";
    case OPD_EFISP_SLOT_MACOS:   return "macos";
    case OPD_EFISP_SLOT_OTHER:   return "other";
    default:                     return "foreign";
    }
}

/*
 * Build a validated 4 KiB efisp tail sector by replacing ONLY slot 0 ([2048..3072)).
 * Strictly refuses to overwrite foreign (non-empty, non-SFB1) slot 0 contents,
 * and guarantees bytes [0..2048) and [3072..4096) are copied verbatim from orig_blk.
 */
static inline OpdEfispSwitchResult opd_efisp_patch_tail_sector(
    const uint8_t orig_blk[OPD_EFISP_BLOCK_SIZE],
    const char *record,
    uint8_t out_blk[OPD_EFISP_BLOCK_SIZE]) {
    size_t rlen;
    size_t i;
    OpdEfispSlotKind cur;
    OpdEfispSlotKind next_kind;
    uint8_t new_slot[OPD_EFISP_SLOT_BYTES];

    if (!orig_blk || !record || !out_blk) {
        return OPD_EFISP_SW_BADARG;
    }
    cur = opd_efisp_classify_slot0(orig_blk + OPD_EFISP_SLOT0_OFF, NULL, 0u);
    if (cur == OPD_EFISP_SLOT_FOREIGN) {
        return OPD_EFISP_SW_FOREIGN;
    }

    rlen = strlen(record);
    if (rlen < 7u || rlen >= OPD_EFISP_SLOT_BYTES) {
        return OPD_EFISP_SW_BADARG;
    }
    for (i = 0u; i < rlen; ++i) {
        uint8_t c = (uint8_t)record[i];
        if (c < 0x20u || c > 0x7eu) {
            return OPD_EFISP_SW_BADARG;
        }
    }

    memset(new_slot, 0, sizeof(new_slot));
    memcpy(new_slot, record, rlen);
    next_kind = opd_efisp_classify_slot0(new_slot, NULL, 0u);
    if (next_kind == OPD_EFISP_SLOT_EMPTY || next_kind == OPD_EFISP_SLOT_FOREIGN) {
        return OPD_EFISP_SW_BADARG;
    }

    if (out_blk != orig_blk) {
        memcpy(out_blk, orig_blk, OPD_EFISP_BLOCK_SIZE);
    }
    memcpy(out_blk + OPD_EFISP_SLOT0_OFF, new_slot, OPD_EFISP_SLOT_BYTES);
    return OPD_EFISP_SW_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_EFISP_SWITCH_H */
