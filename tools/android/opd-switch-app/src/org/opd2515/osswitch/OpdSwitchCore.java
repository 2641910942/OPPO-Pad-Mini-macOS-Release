// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-Android-dependency decision, JSON status parser, and safe command builder
// for the OPPO Pad Mini (OPD2515) Android Companion OS Switcher.
// Compiled and unit-tested directly on host JVM in Gate C (tests/OpdSwitchCoreHostTest.java).

package org.opd2515.osswitch;

import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

public final class OpdSwitchCore {
    public static final String ACTION_PROMPT_MACOS = "org.opd2515.osswitch.ACTION_PROMPT_MACOS";

    private static final Set<String> ALLOWED_ARGS = Collections.unmodifiableSet(new HashSet<>(Arrays.asList(
            "status", "--json", "to-macos", "to-gbl", "set-default",
            "android", "macos", "--dry-run", "--no-reboot"
    )));

    private OpdSwitchCore() {}

    public static final class Status {
        public final String model;
        public final boolean modelOk;
        public final String slot;
        public final String buildId;
        public final boolean isRoot;
        public final boolean efispOk;
        public final boolean bdsMz;
        public final boolean bdsSfb1;
        public final boolean bds0x3d;
        public final boolean bds0x3e;
        public final boolean lun0GptOk;
        public final boolean lun0Ef00;
        public final boolean p17Found;
        public final boolean p17Guid0700;
        public final boolean p17Fat32Ok;
        public final String curKind;
        public final String curRecord;
        public final boolean macosEfiOk;
        public final boolean androidEfiOk;
        public final boolean sdamOk;
        public final boolean sdamWrOk;
        public final boolean rebootDrvWrOk;
        public final boolean readyMacos;
        public final boolean readyAndroid;
        public final boolean readyGbl;
        public final String blockersMacos;

        public Status(
                String model, boolean modelOk, String slot, String buildId, boolean isRoot,
                boolean efispOk, boolean bdsMz, boolean bdsSfb1, boolean bds0x3d, boolean bds0x3e,
                boolean lun0GptOk, boolean lun0Ef00, boolean p17Found, boolean p17Guid0700,
                boolean p17Fat32Ok, String curKind, String curRecord,
                boolean macosEfiOk, boolean androidEfiOk,
                boolean sdamOk, boolean sdamWrOk, boolean rebootDrvWrOk,
                boolean readyMacos, boolean readyAndroid, boolean readyGbl,
                String blockersMacos
        ) {
            this.model = model;
            this.modelOk = modelOk;
            this.slot = slot;
            this.buildId = buildId;
            this.isRoot = isRoot;
            this.efispOk = efispOk;
            this.bdsMz = bdsMz;
            this.bdsSfb1 = bdsSfb1;
            this.bds0x3d = bds0x3d;
            this.bds0x3e = bds0x3e;
            this.lun0GptOk = lun0GptOk;
            this.lun0Ef00 = lun0Ef00;
            this.p17Found = p17Found;
            this.p17Guid0700 = p17Guid0700;
            this.p17Fat32Ok = p17Fat32Ok;
            this.curKind = curKind;
            this.curRecord = curRecord;
            this.macosEfiOk = macosEfiOk;
            this.androidEfiOk = androidEfiOk;
            this.sdamOk = sdamOk;
            this.sdamWrOk = sdamWrOk;
            this.rebootDrvWrOk = rebootDrvWrOk;
            this.readyMacos = readyMacos;
            this.readyAndroid = readyAndroid;
            this.readyGbl = readyGbl;
            this.blockersMacos = blockersMacos;
        }

        public static Status parseJson(String raw) {
            Map<String, Object> map = parseFlatJsonObject(raw);
            if (map == null || !map.containsKey("model_ok") || !map.containsKey("ready_macos")) {
                return null;
            }
            return new Status(
                    asString(map, "model", ""),
                    asBool(map, "model_ok"),
                    asString(map, "slot", ""),
                    asString(map, "build_id", ""),
                    asBool(map, "is_root"),
                    asBool(map, "efisp_ok"),
                    asBool(map, "bds_mz"),
                    asBool(map, "bds_sfb1"),
                    asBool(map, "bds_0x3d"),
                    asBool(map, "bds_0x3e"),
                    asBool(map, "lun0_gpt_ok"),
                    asBool(map, "lun0_ef00"),
                    asBool(map, "p17_found"),
                    asBool(map, "p17_guid_0700"),
                    asBool(map, "p17_fat32_ok"),
                    asString(map, "cur_kind", ""),
                    asString(map, "cur_record", ""),
                    asBool(map, "macos_efi_ok"),
                    asBool(map, "android_efi_ok"),
                    asBool(map, "sdam_ok"),
                    asBool(map, "sdam_wr_ok"),
                    asBool(map, "reboot_drv_wr_ok"),
                    asBool(map, "ready_macos"),
                    asBool(map, "ready_android"),
                    asBool(map, "ready_gbl"),
                    asString(map, "blockers_macos", "")
            );
        }

        public boolean isP17Healthy() {
            return p17Found && p17Guid0700 && p17Fat32Ok;
        }

        public boolean isLun0Ef00Healthy() {
            return lun0GptOk && !lun0Ef00;
        }
    }

    public static String buildSuCommand(String scriptPath, String... args) {
        if (scriptPath == null || scriptPath.isEmpty() || scriptPath.charAt(0) != '/') {
            throw new IllegalArgumentException("scriptPath must be an absolute path");
        }
        if (scriptPath.contains("..")) {
            throw new IllegalArgumentException("scriptPath must not contain '..'");
        }
        for (int i = 0; i < scriptPath.length(); i++) {
            char c = scriptPath.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z')
                    || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9')
                    || c == '/' || c == '_' || c == '-' || c == '.';
            if (!ok) {
                throw new IllegalArgumentException("unsafe character in scriptPath: " + c);
            }
        }
        if (args == null || args.length == 0) {
            throw new IllegalArgumentException("at least one subcommand argument is required");
        }
        StringBuilder sb = new StringBuilder();
        sb.append("sh '").append(scriptPath).append("'");
        for (String a : args) {
            if (a == null || !ALLOWED_ARGS.contains(a)) {
                throw new IllegalArgumentException("disallowed argument: " + a);
            }
            sb.append(' ').append(a);
        }
        return sb.toString();
    }

    public static boolean isRootDenied(int exitCode, String stdout, String stderr) {
        String combined = ((stdout == null ? "" : stdout) + "\n" + (stderr == null ? "" : stderr)).toLowerCase(Locale.ROOT);
        if (combined.contains("permission denied")
                || combined.contains("not allowed")
                || combined.contains("su: not found")
                || combined.contains("inaccessible or not found")
                || combined.contains("root_required")
                || combined.contains("root privileges required")) {
            return true;
        }
        return exitCode == 13 || exitCode == 126 || exitCode == 127;
    }

    public static String formatBdsLabel(Status st) {
        if (st == null) return "未读取";
        if (st.bds0x3e) return "新版 BDS (SFB1 + 0x3d/0x3e)";
        if (st.bds0x3d) return "补丁 BDS (SFB1 + 0x3d)";
        if (st.bdsSfb1 && st.bdsMz) return "原版 BDS (SFB1 通用兼容)";
        return "未识别 / 异常";
    }

    public static String formatCurDefaultLabel(Status st) {
        if (st == null) return "未读取";
        switch (st.curKind) {
            case "macos": return "macOS";
            case "android": return "原厂 Android";
            case "empty": return "未设定（开机进 Boot Menu）";
            case "other": return "其他 EFI 项";
            case "foreign": return "异常异物数据（已拦截）";
            default: return st.curKind.isEmpty() ? "未知" : st.curKind;
        }
    }

    public static String formatP17Label(Status st) {
        if (st == null) return "未读取";
        if (st.isP17Healthy()) return "正常 (0700 FAT32)";
        if (st.p17Found && !st.p17Guid0700) return "类型错误（非 0700！）";
        if (st.p17Found) return "未格式化为 FAT32";
        return "未检测到（未部署脱线双系统）";
    }

    public static String formatEf00Label(Status st) {
        if (st == null) return "未读取";
        if (!st.lun0GptOk) return "LUN0 GPT 不可读";
        if (st.lun0Ef00) return "发现 EF00 冲突！需改为 0700";
        return "无冲突";
    }

    public static String formatBlockerExplanation(Status st, boolean rootDenied) {
        if (rootDenied) {
            return "未获取 Root 权限。请打开 KernelSU 管理器 → 超级用户（若列表未显示请下拉刷新），为「切换 macOS」开启超级用户权限后点击右上角刷新。";
        }
        if (st == null) {
            return "体检失败或未能解析设备状态，请查看下方日志。";
        }
        if (st.readyMacos) {
            return "";
        }
        String b = st.blockersMacos == null ? "" : st.blockersMacos;
        if (!st.isRoot || b.contains("root_required")) {
            return "当前未以 Root 权限运行。请在 KernelSU 管理器中为本应用授予 Root 权限后刷新。";
        }
        if (b.contains("unsupported_model")) {
            return "当前设备并非适配机型 OPD2515（" + st.model + "），已安全拦截。";
        }
        if (b.contains("lun0_ef00_conflict")) {
            return "检测到 LUN0（sda）存在 EF00 分区冲突，已拒绝写入 efisp。请按双系统教程将 p17 unixnu_esp 分区类型修正为 0700。";
        }
        if (b.contains("lun0_gpt_unreadable")) {
            return "无法校验 LUN0 GPT，按 fail-closed 原则已安全拒绝写入 efisp。";
        }
        if (b.contains("efisp_slot0_foreign")) {
            return "检测到 efisp 尾槽存在非 SuperFb 异物字节，已拒绝覆盖以保护引导存储。";
        }
        if (b.contains("p17_not_0700")) {
            return "p17 unixnu_esp 分区类型不是 0700，请先修正 GPT 类型后再使用 0 按键切换。";
        }
        if (b.contains("p17_unixnu_esp_missing") || b.contains("p17_unixnu_esp_not_fat32") || b.contains("unixnu_efi_missing")) {
            return "未检测到完整脱线双系统环境（需部署 p17 unixnu_esp FAT32 分区及 /mnt/vendor/persist/efisp/UniXNU.efi）。纯电脑线 RAMDisk 用户无法脱线直切。";
        }
        if (b.contains("qcom_reboot_reason_unbind_unwritable") || b.contains("sdam_unwritable_with_0x3e_bds")) {
            return "新版 0x3e BDS 需要内存态解绑 qcom-reboot-reason 并清理 sdam@7148，当前内核节点不可写，已拒绝重启以防弹回 Android。";
        }
        return "已安全拦截切换 macOS：" + (b.isEmpty() ? "未知阻塞项" : b);
    }

    // ---- Minimal RFC-8259 flat JSON object parser (no org.json dependency) ----

    public static Map<String, Object> parseFlatJsonObject(String raw) {
        if (raw == null) return null;
        int n = raw.length();
        int[] pos = new int[]{0};
        skipWs(raw, pos, n);
        if (pos[0] >= n || raw.charAt(pos[0]) != '{') return null;
        pos[0]++;
        Map<String, Object> out = new HashMap<>();
        skipWs(raw, pos, n);
        if (pos[0] < n && raw.charAt(pos[0]) == '}') {
            pos[0]++;
            skipWs(raw, pos, n);
            return pos[0] == n ? out : null;
        }
        while (pos[0] < n) {
            skipWs(raw, pos, n);
            String key = parseJsonString(raw, pos, n);
            if (key == null) return null;
            skipWs(raw, pos, n);
            if (pos[0] >= n || raw.charAt(pos[0]) != ':') return null;
            pos[0]++;
            skipWs(raw, pos, n);
            Object val = parseJsonScalar(raw, pos, n);
            if (val == PARSE_ERR) return null;
            out.put(key, val);
            skipWs(raw, pos, n);
            if (pos[0] >= n) return null;
            char ch = raw.charAt(pos[0]);
            if (ch == ',') {
                pos[0]++;
                continue;
            }
            if (ch == '}') {
                pos[0]++;
                skipWs(raw, pos, n);
                return pos[0] == n ? out : null;
            }
            return null;
        }
        return null;
    }

    private static final Object PARSE_ERR = new Object();

    private static void skipWs(String s, int[] pos, int n) {
        while (pos[0] < n) {
            char c = s.charAt(pos[0]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                pos[0]++;
            } else {
                break;
            }
        }
    }

    private static String parseJsonString(String s, int[] pos, int n) {
        if (pos[0] >= n || s.charAt(pos[0]) != '"') return null;
        pos[0]++;
        StringBuilder sb = new StringBuilder();
        while (pos[0] < n) {
            char c = s.charAt(pos[0]++);
            if (c == '"') return sb.toString();
            if (c < 0x20) return null;
            if (c == '\\') {
                if (pos[0] >= n) return null;
                char esc = s.charAt(pos[0]++);
                switch (esc) {
                    case '"': sb.append('"'); break;
                    case '\\': sb.append('\\'); break;
                    case '/': sb.append('/'); break;
                    case 'b': sb.append('\b'); break;
                    case 'f': sb.append('\f'); break;
                    case 'n': sb.append('\n'); break;
                    case 'r': sb.append('\r'); break;
                    case 't': sb.append('\t'); break;
                    case 'u':
                        if (pos[0] + 4 > n) return null;
                        int code = 0;
                        for (int k = 0; k < 4; k++) {
                            int d = Character.digit(s.charAt(pos[0] + k), 16);
                            if (d < 0) return null;
                            code = (code << 4) | d;
                        }
                        pos[0] += 4;
                        sb.append((char) code);
                        break;
                    default:
                        return null;
                }
            } else {
                sb.append(c);
            }
        }
        return null;
    }

    private static Object parseJsonScalar(String s, int[] pos, int n) {
        if (pos[0] >= n) return PARSE_ERR;
        char c = s.charAt(pos[0]);
        if (c == '"') {
            String str = parseJsonString(s, pos, n);
            return str == null ? PARSE_ERR : str;
        }
        if (c == 't' && s.startsWith("true", pos[0])) {
            pos[0] += 4;
            return Boolean.TRUE;
        }
        if (c == 'f' && s.startsWith("false", pos[0])) {
            pos[0] += 5;
            return Boolean.FALSE;
        }
        if (c == 'n' && s.startsWith("null", pos[0])) {
            pos[0] += 4;
            return null;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            int start = pos[0];
            if (c == '-') pos[0]++;
            int digits = 0;
            while (pos[0] < n && s.charAt(pos[0]) >= '0' && s.charAt(pos[0]) <= '9') {
                pos[0]++;
                digits++;
            }
            if (digits == 0) return PARSE_ERR;
            try {
                return Long.parseLong(s.substring(start, pos[0]));
            } catch (NumberFormatException e) {
                return PARSE_ERR;
            }
        }
        return PARSE_ERR;
    }

    private static String asString(Map<String, Object> m, String key, String def) {
        Object v = m.get(key);
        return v instanceof String ? (String) v : def;
    }

    private static boolean asBool(Map<String, Object> m, String key) {
        Object v = m.get(key);
        if (v instanceof Boolean) return (Boolean) v;
        if (v instanceof Number) return ((Number) v).longValue() != 0L;
        if (v instanceof String) return "1".equals(v) || "true".equalsIgnoreCase((String) v);
        return false;
    }
}
