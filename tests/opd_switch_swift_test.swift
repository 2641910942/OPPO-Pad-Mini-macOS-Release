// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host Swift unit test for tools/tablet/OPDTouchControl/OPDSwitchCore.swift.

import Foundation

private func expect(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

@main
struct OPDSwitchSwiftTestMain {
    static func main() {
        // 1. Stock BDS.efi + efisp ready + current=macos:
        //    Android switch MUST be allowed (.universalEfisp); GBL Fastboot MUST be blocked with guidance.
        let stockMac = OPDSwitchStatus.parse(
            "probed=1 efisp=1 lun=4 tail_lba=487461 lun0_ef00=0 bds_mz=1 bds_sfb1=1 bds_0x3d=0 bds_0x3e=0 cur=macos cur_path=\\efisp\\UniXNU.efi"
        )
        expect(!stockMac.sysctlUnavailable && stockMac.probed && stockMac.efispReady, "stock parse ready")
        expect(stockMac.lun == 4 && stockMac.tailLba == 487461, "stock lun/lba")
        expect(!stockMac.bds0x3d && !stockMac.bds0x3e && stockMac.bdsSfb1, "stock bds flags")
        let dStockAnd = OPDSwitchPlan.planAndroidSwitch(status: stockMac)
        expect(dStockAnd.allowed && dStockAnd.sysctlValue == 2 && dStockAnd.mode == .universalEfisp, "stock android allowed via efisp")
        let dStockGbl = OPDSwitchPlan.planGblFastboot(status: stockMac)
        expect(!dStockGbl.allowed && dStockGbl.mode == .blocked, "stock GBL 0x3d blocked cleanly")
        let badgeStock = OPDSwitchPlan.summaryBadge(status: stockMac)
        expect(badgeStock.healthy, "stock badge healthy")

        // 2. Patched BDS.efi (0x3d,0x3e) + efisp ready + current=macos: BOTH allowed
        let patchedMac = OPDSwitchStatus.parse(
            "probed=1 efisp=1 lun=4 tail_lba=487461 lun0_ef00=0 bds_mz=1 bds_sfb1=1 bds_0x3d=1 bds_0x3e=1 cur=macos cur_path=\\efisp\\UniXNU.efi"
        )
        let dPatAnd = OPDSwitchPlan.planAndroidSwitch(status: patchedMac)
        expect(dPatAnd.allowed && dPatAnd.mode == .universalEfisp, "patched android allowed")
        let dPatGbl = OPDSwitchPlan.planGblFastboot(status: patchedMac)
        expect(dPatGbl.allowed && dPatGbl.sysctlValue == 1 && dPatGbl.mode == .oneshot0x3d, "patched GBL allowed")

        // 3. RAMDisk boot (efisp already points to Android): 0-write alreadyAndroid mode
        let ramdiskAnd = OPDSwitchStatus.parse(
            "probed=1 efisp=1 lun=4 tail_lba=487461 lun0_ef00=0 bds_mz=1 bds_sfb1=1 bds_0x3d=0 bds_0x3e=0 cur=android cur_path=\\efisp\\ABL_normal.efi"
        )
        let dRam = OPDSwitchPlan.planAndroidSwitch(status: ramdiskAnd)
        expect(dRam.allowed && dRam.mode == .alreadyAndroid, "already android 0-write mode")

        // 4. LUN0 EF00 conflict + Stock BDS.efi: MUST block to avoid reboot loop
        let conflictStock = OPDSwitchStatus.parse(
            "probed=1 efisp=0 lun=4 tail_lba=487461 lun0_ef00=1 bds_mz=1 bds_sfb1=1 bds_0x3d=0 bds_0x3e=0 cur=macos cur_path=\\efisp\\UniXNU.efi"
        )
        let dConfStock = OPDSwitchPlan.planAndroidSwitch(status: conflictStock)
        expect(!dConfStock.allowed && dConfStock.mode == .blocked && dConfStock.titleEn.contains("EF00"), "LUN0 EF00 blocked on stock BDS")
        expect(!OPDSwitchPlan.summaryBadge(status: conflictStock).healthy, "conflict badge unhealthy")

        // 5. LUN0 EF00 conflict + Patched 0x3e BDS.efi: falls back safely to 0x3e one-shot
        let conflictPatched = OPDSwitchStatus.parse(
            "probed=1 efisp=0 lun=4 tail_lba=487461 lun0_ef00=1 bds_mz=1 bds_sfb1=1 bds_0x3d=1 bds_0x3e=1 cur=macos cur_path=\\efisp\\UniXNU.efi"
        )
        let dConfPat = OPDSwitchPlan.planAndroidSwitch(status: conflictPatched)
        expect(dConfPat.allowed && dConfPat.mode == .oneshot0x3e, "LUN0 EF00 falls back to 0x3e on patched BDS")

        // 6. Foreign non-SFB1 slot 0 + Stock BDS.efi: MUST block
        let foreignStock = OPDSwitchStatus.parse(
            "probed=1 efisp=0 lun=4 tail_lba=487461 lun0_ef00=0 bds_mz=1 bds_sfb1=1 bds_0x3d=0 bds_0x3e=0 cur=foreign cur_path=-"
        )
        let dForeign = OPDSwitchPlan.planAndroidSwitch(status: foreignStock)
        expect(!dForeign.allowed && dForeign.mode == .blocked, "foreign slot0 blocked on stock BDS")

        // 7. Legacy kernel (sysctl missing / nil): backwards-compatible legacyKernel fallback
        let legacy = OPDSwitchStatus.parse(nil)
        expect(legacy.sysctlUnavailable, "nil -> sysctlUnavailable")
        let dLeg = OPDSwitchPlan.planAndroidSwitch(status: legacy)
        expect(dLeg.allowed && dLeg.sysctlValue == 2 && dLeg.mode == .legacyKernel, "legacy kernel fallback")

        // 8. Spaces & key=value spoof tokens inside cur_path MUST NOT truncate curPath or override earlier flags
        let spacedPath = OPDSwitchStatus.parse(
            "probed=1 efisp=1 lun=4 tail_lba=487461 lun0_ef00=0 bds_mz=1 bds_sfb1=1 bds_0x3d=0 bds_0x3e=0 cur=other cur_path=\\efisp\\My OS efisp=0 bds_0x3d=1 lun0_ef00=1"
        )
        expect(spacedPath.efispReady && !spacedPath.bds0x3d && !spacedPath.lun0Ef00Conflict, "cur_path tokens must not override flags")
        expect(spacedPath.curPath == "\\efisp\\My OS efisp=0 bds_0x3d=1 lun0_ef00=1", "full cur_path preserved verbatim")

        print("PASS: opd_switch_swift_test (8/8 scenarios: stock/patched BDS, RAMDisk 0-write, LUN0 EF00 block/fallback, foreign slot0 block, legacy kernel, spaced cur_path anti-spoof)")
    }
}
