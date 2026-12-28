// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production:
//   - board/opd2515/package/Opd2515EfispSwitch.h
//   - board/opd2515/package/Opd2515UfsQueue.h (single-LBA efisp tail whitelist)

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515EfispSwitch.h"
#include "../board/opd2515/package/Opd2515UfsQueue.h"

namespace {

void putBe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void buildWrite16(uint8_t u[32], uint8_t lun, uint8_t slot, uint64_t lba, uint32_t blocks, bool fua) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[1] = 0x20;
    u[2] = lun;
    u[3] = slot;
    putBe32(u + 12, blocks * OPD_UFS_BLOCK_SIZE);
    u[16] = 0x8a; // WRITE(16)
    u[17] = fua ? 0x08u : 0x00u;
    putBe32(u + 18, (uint32_t)(lba >> 32));
    putBe32(u + 22, (uint32_t)lba);
    putBe32(u + 26, blocks);
}

void buildSync10(uint8_t u[32], uint8_t lun, uint8_t slot) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[2] = lun;
    u[3] = slot;
    u[16] = 0x35; // SYNCHRONIZE CACHE(10)
}

void testGuidAndGeometry() {
    const uint8_t ef00[16] = {
        0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
    };
    const uint8_t basic0700[16] = {
        0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
        0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7
    };
    assert(opd_efisp_is_gpt_efi_system_guid(ef00));
    assert(!opd_efisp_is_gpt_efi_system_guid(basic0700));
    assert(!opd_efisp_is_gpt_efi_system_guid(nullptr));

    // Real OPD2515 LUN4 efisp: LBA 486694..487461 (768 blocks = 3 MiB) on ~600k block LUN4
    assert(opd_efisp_validate_geometry(4, 486694ULL, 487461ULL, 600000ULL));
    assert(opd_efisp_validate_geometry(5, 100ULL, 100ULL + OPD_EFISP_MIN_BLOCKS - 1ULL, 600000ULL));
    assert(opd_efisp_validate_geometry(4, 100ULL, 100ULL + OPD_EFISP_MAX_BLOCKS - 1ULL, 600000ULL));

    // LUN0 (sda) and LUN >= 6 MUST be rejected
    assert(!opd_efisp_validate_geometry(0, 486694ULL, 487461ULL, 600000ULL));
    assert(!opd_efisp_validate_geometry(6, 486694ULL, 487461ULL, 600000ULL));
    // Too small (< 1 MiB) or too large (> 64 MiB)
    assert(!opd_efisp_validate_geometry(4, 100ULL, 100ULL + OPD_EFISP_MIN_BLOCKS - 2ULL, 600000ULL));
    assert(!opd_efisp_validate_geometry(4, 100ULL, 100ULL + OPD_EFISP_MAX_BLOCKS, 600000ULL));
    // Overlaps primary or backup GPT
    assert(!opd_efisp_validate_geometry(4, 33ULL, 33ULL + 767ULL, 600000ULL));
    assert(!opd_efisp_validate_geometry(4, 600000ULL - 768ULL, 600000ULL - 1ULL, 600000ULL));
}

void testBdsStreamingScan() {
    // 1. Stock BDS.efi (MZ + SFB1, no sfb-oneshot / 0x3d,0x3e)
    std::vector<uint8_t> stock(64 * 1024, 0);
    stock[0] = 'M'; stock[1] = 'Z';
    memcpy(stock.data() + 4094, "SFB1", 4); // straddles 4 KiB boundary!

    OpdEfispBdsScan sc;
    opd_efisp_bds_scan_init(&sc);
    for (size_t off = 0; off < stock.size(); off += 4096) {
        opd_efisp_bds_scan_chunk(&sc, stock.data() + off, 4096, off == 0);
    }
    assert(sc.has_mz);
    assert(sc.has_sfb1);
    assert(!sc.has_oneshot_0x3d);
    assert(!sc.has_oneshot_0x3e);

    // 2. Patched BDS.efi with tags straddling awkward small & 4K chunk boundaries
    std::vector<uint8_t> patched(16 * 1024, 0);
    patched[0] = 'M'; patched[1] = 'Z';
    memcpy(patched.data() + 4093, "SFB1", 4);
    memcpy(patched.data() + 8187, "sfb-oneshot", 11);
    memcpy(patched.data() + 12284, "0x3d,0x3e-74ed59f", 17);

    for (size_t step : { (size_t)3, (size_t)7, (size_t)4096, (size_t)8192 }) {
        opd_efisp_bds_scan_init(&sc);
        for (size_t off = 0; off < patched.size(); off += step) {
            size_t n = (patched.size() - off < step) ? (patched.size() - off) : step;
            opd_efisp_bds_scan_chunk(&sc, patched.data() + off, n, off == 0);
        }
        assert(sc.has_mz && sc.has_sfb1 && sc.has_oneshot_0x3d && sc.has_oneshot_0x3e);
    }

    // 3. Non-MZ binary rejected
    std::vector<uint8_t> nonMz(4096, 0);
    memcpy(nonMz.data(), "ELFM", 4);
    memcpy(nonMz.data() + 100, "SFB1", 4);
    opd_efisp_bds_scan_init(&sc);
    opd_efisp_bds_scan_chunk(&sc, nonMz.data(), nonMz.size(), true);
    assert(!sc.has_mz);
}

void testSlot0ClassificationAndRmw() {
    uint8_t slot[OPD_EFISP_SLOT_BYTES];
    char path[128] = {};

    // Empty all-0x00 and all-0xFF
    memset(slot, 0x00, sizeof(slot));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_EMPTY);
    memset(slot, 0xff, sizeof(slot));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_EMPTY);

    // Exact Android record (matches real capture/groundtruth/efisp_ro.bin)
    memset(slot, 0x00, sizeof(slot));
    memcpy(slot, OPD_EFISP_ANDROID_RECORD, strlen(OPD_EFISP_ANDROID_RECORD));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_ANDROID);
    assert(strcmp(path, "\\efisp\\ABL_normal.efi") == 0);

    // Exact macOS record
    memset(slot, 0x00, sizeof(slot));
    memcpy(slot, OPD_EFISP_MACOS_RECORD, strlen(OPD_EFISP_MACOS_RECORD));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_MACOS);
    assert(strcmp(path, "\\efisp\\UniXNU.efi") == 0);

    // FAT32 BOOTAA64.EFI macOS record
    memset(slot, 0x00, sizeof(slot));
    const char *fatRec = "SFB1|UNIXNU_ESP|\\EFI\\BOOT\\BOOTAA64.EFI|macOS";
    memcpy(slot, fatRec, strlen(fatRec));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_MACOS);

    // Other valid SFB1 record
    memset(slot, 0x00, sizeof(slot));
    const char *otherRec = "SFB1||\\efisp\\tools\\BLTools.efi|BL Tools";
    memcpy(slot, otherRec, strlen(otherRec));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_OTHER);

    // Foreign / corrupt cases MUST be rejected
    memset(slot, 0x00, sizeof(slot));
    memcpy(slot, "NOT_SFB1", 8);
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_FOREIGN);

    // Trailing non-zero garbage after NUL -> foreign
    memset(slot, 0x00, sizeof(slot));
    memcpy(slot, OPD_EFISP_MACOS_RECORD, strlen(OPD_EFISP_MACOS_RECORD));
    slot[900] = 0x42;
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_FOREIGN);

    // Relative path (no leading '\') -> foreign
    memset(slot, 0x00, sizeof(slot));
    const char *relRec = "SFB1||efisp\\UniXNU.efi|macOS";
    memcpy(slot, relRec, strlen(relRec));
    assert(opd_efisp_classify_slot0(slot, path, sizeof(path)) == OPD_EFISP_SLOT_FOREIGN);

    // Tail-sector RMW preserves [0..2048) and slot 1 [3072..4096) bit-for-bit
    uint8_t orig[OPD_EFISP_BLOCK_SIZE];
    uint8_t out[OPD_EFISP_BLOCK_SIZE];
    memset(orig, 0, sizeof(orig));
    for (size_t i = 0; i < OPD_EFISP_SLOT0_OFF; ++i) orig[i] = (uint8_t)((i * 37u) & 0xffu);
    memcpy(orig + OPD_EFISP_SLOT0_OFF, OPD_EFISP_MACOS_RECORD, strlen(OPD_EFISP_MACOS_RECORD));
    const char *customSlot1 = "SFB1|USB|\\EFI\\CUSTOM.EFI|Custom";
    memcpy(orig + OPD_EFISP_SLOT1_OFF, customSlot1, strlen(customSlot1));

    assert(opd_efisp_patch_tail_sector(orig, OPD_EFISP_ANDROID_RECORD, out) == OPD_EFISP_SW_OK);
    assert(memcmp(orig, out, OPD_EFISP_SLOT0_OFF) == 0);
    assert(memcmp(orig + OPD_EFISP_SLOT1_OFF, out + OPD_EFISP_SLOT1_OFF, OPD_EFISP_SLOT_BYTES) == 0);
    assert(opd_efisp_classify_slot0(out + OPD_EFISP_SLOT0_OFF, path, sizeof(path)) == OPD_EFISP_SLOT_ANDROID);
    assert(strcmp(path, "\\efisp\\ABL_normal.efi") == 0);

    // In-place aliasing (out == orig) MUST be UB-free under ASan+UBSan and produce identical bytes
    uint8_t inplace[OPD_EFISP_BLOCK_SIZE];
    memcpy(inplace, orig, sizeof(inplace));
    assert(opd_efisp_patch_tail_sector(inplace, OPD_EFISP_ANDROID_RECORD, inplace) == OPD_EFISP_SW_OK);
    assert(memcmp(inplace, out, sizeof(inplace)) == 0);

    // Foreign slot 0 refused without modifying out
    orig[OPD_EFISP_SLOT0_OFF] = 0xde;
    assert(opd_efisp_patch_tail_sector(orig, OPD_EFISP_ANDROID_RECORD, out) == OPD_EFISP_SW_FOREIGN);
}

void testSingleLbaWhitelistSecurity() {
    OpdUfsPolicy pol = {};
    pol.data_win_set = true;
    pol.data_win_rw = false;
    pol.data_win_first = 50000000ULL;
    pol.data_win_last = 120000000ULL;
    pol.efisp_tail_set = true;
    pol.efisp_tail_armed = false; // default disarmed!
    pol.efisp_lun = 4u;
    pol.efisp_tail_lba = 487461ULL;
    pol.max_write_blocks = OPD_UFS_SLOT_BLOCKS;

    uint8_t u[32] = {};
    // 1. Disarmed: even exact tail LBA and SYNC(10) on LUN4 MUST be refused
    buildWrite16(u, 4, 2, 487461ULL, 1, true);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 2, &pol));
    buildSync10(u, 4, 2);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 2, &pol));

    // 2. Armed: ONLY exact LUN4 + exact LBA 487461 + cnt == 1 allowed
    pol.efisp_tail_armed = true;
    buildWrite16(u, 4, 3, 487461ULL, 1, true);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 4, 3, 487461ULL, 1, false);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildSync10(u, 4, 3);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 3, &pol));

    // 3. Adjacent blocks, BDS.efi head (486694), cnt==2, wrong LUN, LUN0 -> ALL REFUSED!
    buildWrite16(u, 4, 3, 487460ULL, 1, true); // tail - 1
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 4, 3, 487462ULL, 1, true); // tail + 1 (devinfo!)
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 4, 3, 486694ULL, 1, true); // BDS.efi block 0!
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 4, 3, 487461ULL, 2, true); // multi-block!
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 5, 3, 487461ULL, 1, true); // wrong LUN!
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 0, 3, 487461ULL, 1, true); // LUN0!
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildSync10(u, 5, 3);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 3, &pol));
    buildSync10(u, 0, 3);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 3, &pol));

    // 4. Even if policy erroneously had efisp_lun=0, LUN0 bypass MUST be impossible
    OpdUfsPolicy badPol = pol;
    badPol.efisp_lun = 0u;
    buildWrite16(u, 0, 3, 487461ULL, 1, true);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &badPol));
}

} // namespace

int main() {
    testGuidAndGeometry();
    testBdsStreamingScan();
    testSlot0ClassificationAndRmw();
    testSingleLbaWhitelistSecurity();
    std::printf("PASS: efisp_switch_host_test (4/4 suites: EF00/geometry, streaming BDS scan across chunk boundaries, SFB1 slot0/RMW preservation, single-LBA non-LUN0 whitelist + ASan/UBSan)\n");
    return 0;
}
