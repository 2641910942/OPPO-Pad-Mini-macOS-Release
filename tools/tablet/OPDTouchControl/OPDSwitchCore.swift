// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision & status parsing core for 0-button Android <-> macOS switching.
// Zero AppKit/SwiftUI dependency so Gate C Swift unit tests compile and verify
// every BDS.efi / efisp / LUN0-EF00 / legacy-kernel scenario directly.

import Foundation

public struct OPDSwitchStatus: Equatable {
    public var sysctlUnavailable: Bool = false
    public var probed: Bool = false
    public var efispReady: Bool = false
    public var lun: Int = 0
    public var tailLba: UInt64 = 0
    public var lun0Ef00Conflict: Bool = false
    public var bdsMz: Bool = false
    public var bdsSfb1: Bool = false
    public var bds0x3d: Bool = false
    public var bds0x3e: Bool = false
    public var curKind: String = "unknown"
    public var curPath: String = "-"

    public init(
        sysctlUnavailable: Bool = false,
        probed: Bool = false,
        efispReady: Bool = false,
        lun: Int = 0,
        tailLba: UInt64 = 0,
        lun0Ef00Conflict: Bool = false,
        bdsMz: Bool = false,
        bdsSfb1: Bool = false,
        bds0x3d: Bool = false,
        bds0x3e: Bool = false,
        curKind: String = "unknown",
        curPath: String = "-"
    ) {
        self.sysctlUnavailable = sysctlUnavailable
        self.probed = probed
        self.efispReady = efispReady
        self.lun = lun
        self.tailLba = tailLba
        self.lun0Ef00Conflict = lun0Ef00Conflict
        self.bdsMz = bdsMz
        self.bdsSfb1 = bdsSfb1
        self.bds0x3d = bds0x3d
        self.bds0x3e = bds0x3e
        self.curKind = curKind
        self.curPath = curPath
    }

    public static func parse(_ raw: String?) -> OPDSwitchStatus {
        guard let raw = raw?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else {
            return OPDSwitchStatus(sysctlUnavailable: true)
        }
        var st = OPDSwitchStatus()
        var matchedAny = false
        var head = raw
        if raw.hasPrefix("cur_path=") {
            head = ""
            st.curPath = String(raw.dropFirst("cur_path=".count))
        } else if let range = raw.range(of: " cur_path=") {
            head = String(raw[..<range.lowerBound])
            st.curPath = String(raw[range.upperBound...])
        }
        for token in head.split(whereSeparator: { $0 == " " || $0 == "\t" || $0 == "\r" || $0 == "\n" }) {
            guard let eq = token.firstIndex(of: "=") else { continue }
            let k = String(token[..<eq])
            let v = String(token[token.index(after: eq)...])
            switch k {
            case "probed": st.probed = (v == "1"); matchedAny = true
            case "efisp": st.efispReady = (v == "1"); matchedAny = true
            case "lun": st.lun = Int(v) ?? 0
            case "tail_lba": st.tailLba = UInt64(v) ?? 0
            case "lun0_ef00": st.lun0Ef00Conflict = (v == "1")
            case "bds_mz": st.bdsMz = (v == "1")
            case "bds_sfb1": st.bdsSfb1 = (v == "1")
            case "bds_0x3d": st.bds0x3d = (v == "1")
            case "bds_0x3e": st.bds0x3e = (v == "1")
            case "cur": st.curKind = v
            case "cur_path": st.curPath = v
            default: break
            }
        }
        if !matchedAny {
            st.sysctlUnavailable = true
        }
        return st
    }
}

public enum OPDSwitchMode: String, Equatable {
    case universalEfisp
    case alreadyAndroid
    case oneshot0x3e
    case oneshot0x3d
    case legacyKernel
    case blocked
}

public struct OPDSwitchDecision: Equatable {
    public let allowed: Bool
    public let sysctlValue: Int32
    public let mode: OPDSwitchMode
    public let titleEn: String
    public let titleZh: String
    public let detailEn: String
    public let detailZh: String
    public let confirmEn: String
    public let confirmZh: String

    public init(
        allowed: Bool,
        sysctlValue: Int32,
        mode: OPDSwitchMode,
        titleEn: String,
        titleZh: String,
        detailEn: String,
        detailZh: String,
        confirmEn: String = "",
        confirmZh: String = ""
    ) {
        self.allowed = allowed
        self.sysctlValue = sysctlValue
        self.mode = mode
        self.titleEn = titleEn
        self.titleZh = titleZh
        self.detailEn = detailEn
        self.detailZh = detailZh
        self.confirmEn = confirmEn
        self.confirmZh = confirmZh
    }
}

public enum OPDSwitchPlan {
    public static func planAndroidSwitch(status: OPDSwitchStatus) -> OPDSwitchDecision {
        if status.sysctlUnavailable {
            return OPDSwitchDecision(
                allowed: true,
                sysctlValue: 2,
                mode: .legacyKernel,
                titleEn: "Reboot to stock Android?",
                titleZh: "重启到原厂 Android？",
                detailEn: "Will sync disk cache and trigger Android reboot (sdam@7148 = 0x3e). If your kernel or BDS.efi predates universal 0-button switching, hold Volume Up during reboot if needed.",
                detailZh: "将同步磁盘缓存并触发切换原厂 Android（sdam@7148 = 0x3e）。如当前内核或 BDS.efi 尚未升级到通用 0 按键版本，重启黑屏时可按住「音量上键」进入 Boot Menu。",
                confirmEn: "Switch to Android",
                confirmZh: "立即切回 Android"
            )
        }

        if status.efispReady {
            if status.curKind == "android" {
                return OPDSwitchDecision(
                    allowed: true,
                    sysctlValue: 2,
                    mode: .alreadyAndroid,
                    titleEn: "Switch to stock Android?",
                    titleZh: "切换到原厂 Android？",
                    detailEn: "BDS default is already Normal Boot (0 flash writes needed). Will sync disk cache and reboot directly into Android with 0 buttons.",
                    detailZh: "当前 BDS 默认项已是原厂 Android（无需写盘）。将同步磁盘缓存并 0 按键直接重启进入原厂 Android。",
                    confirmEn: "Switch to Android",
                    confirmZh: "立即切回 Android"
                )
            }
            return OPDSwitchDecision(
                allowed: true,
                sysctlValue: 2,
                mode: .universalEfisp,
                titleEn: "Switch to stock Android?",
                titleZh: "切换到原厂 Android？",
                detailEn: "Will sync disk cache, safely update the verified efisp default slot to Normal Boot (works on both stock and patched BDS.efi), and reboot directly into Android with 0 buttons. You can switch back to macOS anytime from Android using the OPD Switch KernelSU module or opd-switch.",
                detailZh: "将同步磁盘缓存，安全更新已校验的 efisp 默认启动槽为原厂 Android（同时兼容原版与新版 BDS.efi），随后 0 按键直接重启进入 Android。之后在 Android 端可通过 KernelSU 模块或 opd-switch 随时 0 按键切回 macOS。",
                confirmEn: "Switch to Android",
                confirmZh: "立即切回 Android"
            )
        }

        if status.bds0x3e {
            return OPDSwitchDecision(
                allowed: true,
                sysctlValue: 2,
                mode: .oneshot0x3e,
                titleEn: "Switch to stock Android?",
                titleZh: "切换到原厂 Android？",
                detailEn: "Will sync disk cache and write the one-shot Android flag (sdam@7148 = 0x3e), then reboot directly into Android with 0 buttons.",
                detailZh: "将同步磁盘缓存并写入一次性 Android 标记（sdam@7148 = 0x3e），随后 0 按键直接重启进入原厂 Android。",
                confirmEn: "Switch to Android",
                confirmZh: "立即切回 Android"
            )
        }

        if status.lun0Ef00Conflict {
            return OPDSwitchDecision(
                allowed: false,
                sysctlValue: 0,
                mode: .blocked,
                titleEn: "Cannot 0-button switch (LUN0 EF00 conflict)",
                titleZh: "已拦截 0 按键切换（LUN0 存在 EF00 冲突）",
                detailEn: "A partition on LUN0 (sda) has GPT type EF00, which hijacks SuperFb's efisp store, and your BDS.efi does not support 0x3e. Change p17 unixnu_esp GPT type to 0700 (Microsoft Basic Data) per docs/DUALBOOT_GUIDE.md, or hold Volume Up during reboot to open Boot Menu.",
                detailZh: "检测到 LUN0（sda）存在 GPT 类型误设为 EF00 的分区（会抢占 SuperFb 配置槽），且当前 BDS.efi 不支持 0x3e。为避免重启后仍回到 macOS 已自动拦截。请按 docs/DUALBOOT_GUIDE.md 将 p17 unixnu_esp 改为 0700，或在重启时按住「音量上键」打开 Boot Menu。"
            )
        }

        if status.probed && status.curKind == "foreign" {
            return OPDSwitchDecision(
                allowed: false,
                sysctlValue: 0,
                mode: .blocked,
                titleEn: "Cannot 0-button switch (unexpected efisp tail bytes)",
                titleZh: "已拦截 0 按键切换（efisp 尾槽数据异常）",
                detailEn: "The efisp tail default slot contains unrecognized non-SuperFb data and your BDS.efi does not support 0x3e. To protect the partition, automatic writing was refused. Hold Volume Up during reboot and pick Normal Boot once in Boot Menu to reinitialize the slot.",
                detailZh: "检测到 efisp 默认启动槽存在非 SuperFb 异物字节且当前 BDS.efi 不支持 0x3e。为保护分区已拒绝写入；请在重启时按住「音量上键」进入 Boot Menu 手动选择一次 Normal Boot 即可恢复。"
            )
        }

        return OPDSwitchDecision(
            allowed: false,
            sysctlValue: 0,
            mode: .blocked,
            titleEn: "0-button Android switch unavailable",
            titleZh: "暂不支持 0 按键切回 Android",
            detailEn: "Neither a verified EF00 efisp SuperFb store nor a 0x3e-capable BDS.efi was detected. To avoid rebooting back into macOS, automatic switch was refused. Hold Volume Up for 1 second during reboot to open Boot Menu.",
            detailZh: "未检测到可安全写入的 EF00 efisp SuperFb 存储槽，且当前 BDS.efi 不支持 0x3e。为避免重启后仍回到 macOS 已拦截；请在重启黑屏时按住「音量上键」1 秒进入 Boot Menu。"
        )
    }

    public static func planGblFastboot(status: OPDSwitchStatus) -> OPDSwitchDecision {
        if !status.sysctlUnavailable && status.probed && status.bdsMz && !status.bds0x3d {
            return OPDSwitchDecision(
                allowed: false,
                sysctlValue: 0,
                mode: .blocked,
                titleEn: "Stock BDS.efi does not support 0-button GBL Fastboot",
                titleZh: "原版 BDS.efi 不支持 0 按键直进 GBL Fastboot",
                detailEn: "Your device runs stock BDS.efi without the 0x3d one-shot patch. Seamless 0-button Android <-> macOS switching still works normally. To enter GBL Fastboot, power off/restart and hold Volume Up for 1 second to open Boot Menu -> Enter Fastboot.",
                detailZh: "检测到当前设备运行原版 BDS.efi（不含 0x3d 补丁）。日常 Android ↔ macOS 0 按键互切不受影响；如需进入 GBL Fastboot，请在重启/开机时按住「音量上键」1 秒打开 Boot Menu → 选择 Enter Fastboot。"
            )
        }
        return OPDSwitchDecision(
            allowed: true,
            sysctlValue: 1,
            mode: .oneshot0x3d,
            titleEn: "Reboot to GBL Fastboot?",
            titleZh: "重启到 GBL Fastboot？",
            detailEn: "Will sync the disk cache and write a one-time GBL tag (sdam@7148 = 0x3d), then reboot into GBL Fastboot. The next normal restart will automatically restore the default system.",
            detailZh: "将同步磁盘缓存并写入一次性 GBL 标记（sdam@7148 = 0x3d），随后 0 按键重启进入 GBL Fastboot。下次正常重启会自动恢复默认系统。",
            confirmEn: "Reboot to GBL",
            confirmZh: "重启到 GBL"
        )
    }

    public static func summaryBadge(status: OPDSwitchStatus) -> (en: String, zh: String, healthy: Bool) {
        if status.sysctlUnavailable {
            return (
                en: "Legacy kernel (0x3e fallback)",
                zh: "旧版内核（仅 0x3e 兼容路径）",
                healthy: true
            )
        }
        if status.efispReady {
            let bdsTag = status.bds0x3e ? "efisp + 0x3e" : "efisp (stock BDS.efi)"
            return (
                en: "0-button Android <-> macOS ready (\(bdsTag))",
                zh: "0 按键 Android ↔ macOS 已就绪（\(status.bds0x3e ? "efisp + 0x3e" : "原版 BDS.efi 通用兼容")）",
                healthy: true
            )
        }
        if status.bds0x3e {
            return (
                en: "0-button Android ready (0x3e one-shot)",
                zh: "0 按键切 Android 已就绪（0x3e 一次性路径）",
                healthy: true
            )
        }
        if status.lun0Ef00Conflict {
            return (
                en: "Blocked: LUN0 EF00 conflict (fix p17 to 0700)",
                zh: "已拦截：LUN0 存在 EF00 冲突（需将 p17 改为 0700）",
                healthy: false
            )
        }
        return (
            en: "Manual Boot Menu required (Vol+)",
            zh: "需开机按住音量上键进 Boot Menu",
            healthy: false
        )
    }
}
