// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host JVM unit test for tools/android/opd-switch-app/src/org/opd2515/osswitch/OpdSwitchCore.java.

import org.opd2515.osswitch.OpdSwitchCore;

public final class OpdSwitchCoreHostTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static void testJsonParseAndStockBds() {
        String raw = "{\"model\":\"OPD2515\",\"model_ok\":1,\"slot\":\"_a\",\"build_id\":\"OPD2515_16.0.8.310(CN01)\","
                + "\"is_root\":1,\"efisp_dev\":\"/dev/block/by-name/efisp\",\"efisp_size\":3145728,\"efisp_blocks\":768,"
                + "\"efisp_tail_lba\":767,\"efisp_ok\":1,\"bds_mz\":1,\"bds_sfb1\":1,\"bds_0x3d\":0,\"bds_0x3e\":0,"
                + "\"lun0_gpt_ok\":1,\"lun0_ef00\":0,\"p17_found\":1,\"p17_guid_0700\":1,\"p17_fat32_ok\":1,"
                + "\"cur_kind\":\"android\",\"cur_record\":\"SFB1||\\\\efisp\\\\ABL_normal.efi|Normal Boot\","
                + "\"macos_efi_ok\":1,\"macos_record\":\"SFB1||\\\\efisp\\\\UniXNU.efi|macOS 27.3\","
                + "\"android_efi_ok\":1,\"android_record\":\"SFB1||\\\\efisp\\\\ABL_normal.efi|Normal Boot\","
                + "\"sdam_ok\":1,\"sdam_wr_ok\":1,\"reboot_drv_wr_ok\":1,\"sdam_7148_hex\":\"00\","
                + "\"ready_macos\":1,\"ready_android\":1,\"ready_gbl\":0,\"blockers_macos\":\"\"}";

        OpdSwitchCore.Status st = OpdSwitchCore.Status.parseJson(raw);
        check(st != null, "valid stock JSON should parse");
        check("OPD2515".equals(st.model) && st.modelOk, "model");
        check("_a".equals(st.slot), "slot");
        check("SFB1||\\efisp\\ABL_normal.efi|Normal Boot".equals(st.curRecord), "escaped backslash unescaping");
        check(st.readyMacos && st.readyAndroid && !st.readyGbl, "stock BDS readiness flags");
        check(st.isP17Healthy() && st.isLun0Ef00Healthy(), "p17 & lun0 health");
        check(OpdSwitchCore.formatBdsLabel(st).contains("原版 BDS"), "stock BDS label");
        check(OpdSwitchCore.formatBlockerExplanation(st, false).isEmpty(), "no blocker when ready");
    }

    private static void testBlockersAndMaliciousJson() {
        // LUN0 EF00 conflict
        String ef00Json = "{\"model\":\"OPD2515\",\"model_ok\":1,\"is_root\":1,\"lun0_gpt_ok\":1,\"lun0_ef00\":1,"
                + "\"p17_found\":1,\"p17_guid_0700\":0,\"p17_fat32_ok\":1,\"ready_macos\":0,\"ready_android\":0,"
                + "\"ready_gbl\":0,\"blockers_macos\":\"lun0_ef00_conflict; p17_not_0700\"}";
        OpdSwitchCore.Status ef00 = OpdSwitchCore.Status.parseJson(ef00Json);
        check(ef00 != null && !ef00.readyMacos && !ef00.isP17Healthy() && !ef00.isLun0Ef00Healthy(), "EF00 flags");
        check(OpdSwitchCore.formatBlockerExplanation(ef00, false).contains("EF00"), "EF00 explanation");
        check(OpdSwitchCore.formatP17Label(ef00).contains("非 0700"), "p17 non-0700 label");

        // RAMDisk-only user missing p17/UniXNU.efi
        String ramJson = "{\"model\":\"OPD2515\",\"model_ok\":1,\"is_root\":1,\"lun0_gpt_ok\":1,\"lun0_ef00\":0,"
                + "\"p17_found\":0,\"p17_guid_0700\":0,\"p17_fat32_ok\":0,\"ready_macos\":0,\"ready_android\":1,"
                + "\"ready_gbl\":0,\"blockers_macos\":\"unixnu_efi_missing; p17_unixnu_esp_missing\"}";
        OpdSwitchCore.Status ram = OpdSwitchCore.Status.parseJson(ramJson);
        check(ram != null && !ram.readyMacos, "RAMDisk blocked");
        check(OpdSwitchCore.formatBlockerExplanation(ram, false).contains("RAMDisk"), "RAMDisk hint");

        // Root denied
        check(OpdSwitchCore.isRootDenied(13, "", "Permission denied"), "EACCES detected");
        check(OpdSwitchCore.isRootDenied(127, "", "su: not found"), "missing su detected");
        check(!OpdSwitchCore.isRootDenied(0, "{\"ok\":1}", ""), "rc=0 not denied");
        check(OpdSwitchCore.formatBlockerExplanation(null, true).contains("KernelSU"), "KernelSU grant hint");

        // Malformed / truncated / trailing garbage JSON rejected cleanly
        check(OpdSwitchCore.Status.parseJson(null) == null, "null rejected");
        check(OpdSwitchCore.Status.parseJson("") == null, "empty rejected");
        check(OpdSwitchCore.Status.parseJson("{\"model_ok\":1") == null, "truncated rejected");
        check(OpdSwitchCore.Status.parseJson("{\"model_ok\":1,\"ready_macos\":1} trailing") == null, "trailing rejected");
        check(OpdSwitchCore.Status.parseJson("{\"unrelated\":1}") == null, "missing sentinels rejected");
        check(OpdSwitchCore.Status.parseJson("{\"model_ok\":1,\"ready_macos\":1,\"cur_record\":\"bad\\x\"}") == null, "bad escape rejected");
    }

    private static void testSuCommandAllowlist() {
        String ok = OpdSwitchCore.buildSuCommand("/data/user/0/org.opd2515.osswitch/files/opd_switch_core.sh", "status", "--json");
        check("sh '/data/user/0/org.opd2515.osswitch/files/opd_switch_core.sh' status --json".equals(ok), "valid su cmd");

        String ok2 = OpdSwitchCore.buildSuCommand("/data/user/0/org.opd2515.osswitch/files/opd_switch_core.sh", "set-default", "macos");
        check(ok2.endsWith(" set-default macos"), "set-default cmd");

        // Reject shell injection in scriptPath or args
        String[][] badCases = new String[][]{
                {"relative/path.sh", "status"},
                {"/data/user/0/../evil.sh", "status"},
                {"/data/user/0/a;rm -rf /", "status"},
                {"/data/user/0/a'b.sh", "status"},
                {"/data/user/0/opd_switch_core.sh", "to-macos;id"},
                {"/data/user/0/opd_switch_core.sh", "$(reboot)"},
                {"/data/user/0/opd_switch_core.sh", "unknown-cmd"},
        };
        for (String[] c : badCases) {
            boolean threw = false;
            try {
                OpdSwitchCore.buildSuCommand(c[0], c[1]);
            } catch (IllegalArgumentException expected) {
                threw = true;
            }
            check(threw, "MUST reject unsafe input: " + c[0] + " / " + c[1]);
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 1 && "--parse-stdin".equals(args[0])) {
            String raw = new String(System.in.readAllBytes(), java.nio.charset.StandardCharsets.UTF_8).trim();
            OpdSwitchCore.Status st = OpdSwitchCore.Status.parseJson(raw);
            check(st != null, "schema parity: opd_switch_core.sh status --json failed to parse");
            check(st.modelOk && "OPD2515".equals(st.model), "schema parity: model");
            check(st.readyMacos && st.readyAndroid && !st.readyGbl, "schema parity: stock readiness");
            check("SFB1||\\efisp\\ABL_normal.efi|Normal Boot".equals(st.curRecord), "schema parity: cur_record");
            check(st.isP17Healthy() && st.isLun0Ef00Healthy(), "schema parity: p17/lun0 health");
            System.out.println("PASS: OpdSwitchCoreHostTest (--parse-stdin schema parity)");
            return;
        }
        testJsonParseAndStockBds();
        testBlockersAndMaliciousJson();
        testSuCommandAllowlist();
        System.out.println("PASS: OpdSwitchCoreHostTest (3/3 suites: RFC-8259 JSON/stock BDS, blockers/malformed JSON/root-denied, strict su command allowlist)");
    }
}
