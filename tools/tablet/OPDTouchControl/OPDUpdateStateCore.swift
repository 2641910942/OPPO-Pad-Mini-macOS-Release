// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Swift UI State Machine for OPDTouchControl "系统更新" tab.
// Zero AppKit/SwiftUI dependencies so Gate C tests it directly on Mac host
// alongside tools/tablet/OPDUpdater/OPDUpdaterCore.swift.

import Foundation

public enum OPDUpdatePhase: Equatable, Sendable {
    case idle
    case checking
    case upToDate
    case available
    case blocked
    case staging(stage: String, message: String, fraction: Double, bytesDone: UInt64, bytesTotal: UInt64)
    case stagedReadyToReboot(release: String)
    case promoting
    case rollingBack
    case error(String)

    public var isBusy: Bool {
        switch self {
        case .checking, .staging, .promoting, .rollingBack:
            return true
        default:
            return false
        }
    }
}

public enum OPDUpdateBanner: Equatable, Sendable, Identifiable {
    case autoRollbackDetected(OPDRollbackRecord)
    case daemonNeedsUpgrade(currentVersion: String, targetVersion: String, reachable: Bool)
    case canaryReadyToPromote(release: String, gitSha: String)
    case stagedAwaitingReboot(release: String)

    public var id: String {
        switch self {
        case .autoRollbackDetected(let r): return "rollback:\(r.failedRelease):\(r.detectedAt)"
        case .daemonNeedsUpgrade(let cur, let tgt, let r): return "daemon:\(cur):\(tgt):\(r)"
        case .canaryReadyToPromote(let rel, _): return "promote:\(rel)"
        case .stagedAwaitingReboot(let rel): return "reboot:\(rel)"
        }
    }
}

public struct OPDBlockerCardModel: Equatable, Sendable, Identifiable {
    public var id: String
    public var code: OPDBlockerCode
    public var icon: String
    public var title: String
    public var detail: String
    public var remediation: String
    public var suggestsDiagExport: Bool

    public init(code: OPDBlockerCode, icon: String, title: String, detail: String, remediation: String, suggestsDiagExport: Bool) {
        self.id = "\(code.rawValue):\(title)"
        self.code = code
        self.icon = icon
        self.title = title
        self.detail = detail
        self.remediation = remediation
        self.suggestsDiagExport = suggestsDiagExport
    }
}

public enum OPDUpdatePrimaryAction: Equatable, Sendable {
    case checkNow
    case installUpdate(release: String, downloadBytes: UInt64, isLocal: Bool)
    case rebootToTryCanary(release: String)
    case blocked(reason: String)
    case busy(label: String)
}

public struct OPDUpdateUISnapshot: Equatable, Sendable {
    public var banners: [OPDUpdateBanner]
    public var primaryAction: OPDUpdatePrimaryAction
    public var blockerCards: [OPDBlockerCardModel]
    public var diffSummary: String
    public var slotBadgeText: String
    public var bootModeText: String
    public var daemonNeedsUpgrade: Bool
    public var canRunPrimaryInstall: Bool
    public var canInitBuilder: Bool
    public var canInstallOssOnly: Bool
    public var ossOnlyBytes: UInt64
}

public enum OPDUpdateUIStateMachine {
    // Keep the actual download plan available for explicit rebuilds.
    public static func displayAction(_ item: OPDDiffPlanItem, result: OPDCheckResult) -> String {
        guard item.action == "download", OPDGitMainHelper.isOnlineSource(result.source),
              !result.updateAvailable, result.blockers.isEmpty else { return item.action }
        return "not_required"
    }

    public static func formatBytes(_ bytes: UInt64) -> String {
        if bytes < 1024 { return "\(bytes) B" }
        let kb = Double(bytes) / 1024.0
        if kb < 1024.0 { return String(format: "%.1f KiB", kb) }
        let mb = kb / 1024.0
        if mb < 1024.0 { return String(format: "%.1f MiB", mb) }
        return String(format: "%.2f GiB", mb / 1024.0)
    }

    public static func diffSummaryText(_ plan: OPDDiffPlan) -> String {
        let dlItems = plan.items.filter { $0.action == "download" }
        let hasUnsizedDownloads = plan.downloadBytes == 0 && !dlItems.isEmpty && dlItems.allSatisfy { $0.size == 0 }
        if hasUnsizedDownloads {
            let hasSource = dlItems.contains(where: { $0.kind == "source" })
            if hasSource {
                if plan.skippedCount > 0 {
                    return OPDL10n.s(
                        en: "Downloads Git main source archive for local build (\(plan.skippedCount) unchanged components skipped)",
                        zh: "将拉取 Git main 源码包并在本机增量编译（已跳过 \(plan.skippedCount) 项未变组件）"
                    )
                }
                return OPDL10n.s(
                    en: "Downloads Git main source archive and companion kits for local build (\(plan.items.count) items)",
                    zh: "将拉取 Git main 源码包与随行套件并在本机增量编译（共 \(plan.items.count) 项）"
                )
            }
            if plan.skippedCount > 0 {
                return OPDL10n.s(
                    en: "Downloads \(dlItems.count) open-source component(s) from Git main (\(plan.skippedCount) unchanged skipped)",
                    zh: "将从 Git main 拉取 \(dlItems.count) 项开源组件（已跳过 \(plan.skippedCount) 项未变组件）"
                )
            }
            return OPDL10n.s(
                en: "Downloads \(dlItems.count) open-source component(s) from Git main",
                zh: "将从 Git main 拉取 \(dlItems.count) 项开源组件"
            )
        }
        if dlItems.isEmpty && plan.downloadBytes == 0 && plan.reusedBytes == 0 {
            if plan.skippedCount > 0 {
                return OPDL10n.s(
                    en: "All components are consistent with local ones (\(plan.skippedCount) unchanged skipped, no download required)",
                    zh: "全部组件均与本地一致（已跳过 \(plan.skippedCount) 项未变组件，无需下载）"
                )
            }
            return OPDL10n.s(
                en: "All components are already up to date (no download required)",
                zh: "全部组件均已是最新（无需下载）"
            )
        }
        if plan.downloadBytes == 0 && plan.reusedBytes > 0 {
            return OPDL10n.s(en: "All \(plan.items.count) components are consistent with local ones (reusable \(formatBytes(plan.reusedBytes)), no need to download)", zh: "全部 \(plan.items.count) 个组件均与本地一致（可复用 \(formatBytes(plan.reusedBytes))，无需下载）")
        }
        if plan.reusedBytes > 0 {
            return OPDL10n.s(en: "The difference needs to be downloaded \(formatBytes(plan.downloadBytes)) (\(plan.skippedCount) unchanged components have been skipped, saving \(formatBytes(plan.reusedBytes)))", zh: "差分需下载 \(formatBytes(plan.downloadBytes))（已跳过 \(plan.skippedCount) 项未变组件，节省 \(formatBytes(plan.reusedBytes))）")
        }
        return OPDL10n.s(en: "Complete download size \(formatBytes(plan.downloadBytes)) (Total \(plan.items.count) items)", zh: "完整下载体积 \(formatBytes(plan.downloadBytes))（共 \(plan.items.count) 项）")
    }

    public static func isSupportedLocalPackageURL(_ url: URL) -> Bool {
        let lower = url.lastPathComponent.lowercased()
        return lower.hasSuffix(".opdpkg") ||
            lower.hasSuffix(".img.zst") ||
            lower.hasSuffix(".img") ||
            lower.hasSuffix(".tar.gz") ||
            lower.hasSuffix(".tgz")
    }

    public static func mapBlocker(_ b: OPDGateBlocker) -> OPDBlockerCardModel {
        let icon: String
        let diag: Bool
        switch b.code {
        case .ramdiskBoot:
            icon = "cable.connector.horizontal"
            diag = false
        case .espNotFound:
            icon = "externaldrive.badge.xmark"
            diag = true
        case .missingFirmware:
            icon = "cpu.fill"
            diag = true
        case .efiVersionTooOld:
            icon = "memorychip"
            diag = false
        case .rootVrootMismatch, .breakingLevelUnsupported:
            icon = "lock.shield"
            diag = false
        case .abiEpochMismatch, .updaterTooOld, .schemaUnsupported:
            icon = "exclamationmark.octagon.fill"
            diag = false
        case .invalidSignature:
            icon = "xmark.seal.fill"
            diag = true
        case .noNextCanaryConfirmed:
            icon = "checkmark.shield"
            diag = false
        case .builderNotReady:
            icon = "hammer.circle.fill"
            diag = false
        }
        return OPDBlockerCardModel(
            code: b.code,
            icon: icon,
            title: b.title,
            detail: b.detail,
            remediation: b.remediation,
            suggestsDiagExport: diag
        )
    }

    public static func deriveSnapshot(
        status: OPDUpdaterStatus,
        checkResult: OPDCheckResult?,
        phase: OPDUpdatePhase
    ) -> OPDUpdateUISnapshot {
        var banners: [OPDUpdateBanner] = []

        // 1. Highest priority: Boot Guard automatic rollback warning (orange)
        if let rb = status.lastRollback {
            banners.append(.autoRollbackDetected(rb))
        }

        // 1.5. Missing or outdated root LaunchDaemon (fresh install has daemonReachable == false;
        // older upgrade has updaterVersion < current). Only show the missing-daemon banner once
        // real system status has been probed (non-empty raw buildInfo) so blank initial states stay quiet.
        let daemonNotInstalled = !status.daemonReachable && !status.buildInfo.raw.isEmpty
        let daemonOutdated = status.daemonReachable &&
            OPDSemVer.compare(status.updaterVersion, OPDUpdaterConstants.updaterVersion) < 0
        let daemonNeedsAction = daemonNotInstalled || daemonOutdated
        if daemonNeedsAction {
            banners.append(.daemonNeedsUpgrade(
                currentVersion: daemonNotInstalled ? "" : status.updaterVersion,
                targetVersion: OPDUpdaterConstants.updaterVersion,
                reachable: status.daemonReachable
            ))
        }

        // 2. Canary healthy on next slot -> promote/rollback banner (green)
        if status.canPromoteStable {
            banners.append(.canaryReadyToPromote(release: status.buildInfo.release, gitSha: status.buildInfo.git))
        }

        // 3. Staged next awaiting reboot
        if case .stagedReadyToReboot(let rel) = phase {
            banners.append(.stagedAwaitingReboot(release: rel))
        } else if status.buildInfo.boot == "esp" && status.defaultEntry == "macos-next" && status.currentSlot != "next" {
            let rel = status.pendingCommit?.release ?? OPDL10n.s(en: "new next-slot version", zh: "next 新版本")
            banners.append(.stagedAwaitingReboot(release: rel))
        }

        let blockerCards = (checkResult?.blockers ?? []).map(mapBlocker)
        let isOnlineUpToDate: Bool = {
            if case .upToDate = phase { return true }
            if let res = checkResult, OPDGitMainHelper.isOnlineSource(res.source), !res.updateAvailable, res.blockers.isEmpty {
                return true
            }
            return false
        }()
        let diffSummary: String = {
            if isOnlineUpToDate {
                return OPDL10n.s(en: "Already up to date (no download required)", zh: "当前已是最新版本（无需下载）")
            }
            return checkResult.map { diffSummaryText($0.diffPlan) } ?? ""
        }()

        let primary: OPDUpdatePrimaryAction
        switch phase {
        case .checking:
            primary = .busy(label: OPDL10n.s(en: "Checking for updates…", zh: "正在检查更新…"))
        case .staging(_, let msg, _, _, _):
            primary = .busy(label: msg)
        case .promoting:
            primary = .busy(label: OPDL10n.s(en: "Being upgraded to a stable slot...", zh: "正在升格为稳定槽位…"))
        case .rollingBack:
            primary = .busy(label: OPDL10n.s(en: "Switching back to stable slot...", zh: "正在切回稳定槽位…"))
        case .stagedReadyToReboot(let rel):
            primary = .rebootToTryCanary(release: rel)
        default:
            if let res = checkResult {
                let isOnline = OPDGitMainHelper.isOnlineSource(res.source)
                if !res.blockers.isEmpty {
                    primary = .blocked(reason: res.blockers[0].title)
                } else if res.updateAvailable || !isOnline {
                    primary = .installUpdate(
                        release: res.manifest.release,
                        downloadBytes: res.diffPlan.downloadBytes,
                        isLocal: !isOnline
                    )
                } else {
                    primary = .checkNow
                }
            } else {
                primary = .checkNow
            }
        }

        let slotBadge: String
        switch status.currentSlot {
        case "stable":  slotBadge = OPDL10n.s(en: "Stable slot (stable)", zh: "稳定槽位 (stable)")
        case "next":    slotBadge = status.bootGuard.confirmed ? OPDL10n.s(en: "Canary slot (next · Verified stable)", zh: "试飞槽位 (next · 已验稳)") : OPDL10n.s(en: "Canary slot (next · Confirming)", zh: "试飞槽位 (next · 确认中)")
        case "ramdisk": slotBadge = OPDL10n.s(en: "RAMDisk", zh: "联机内存盘 (RAMDisk)")
        default:        slotBadge = OPDL10n.s(en: "Unknown slot", zh: "未知槽位")
        }

        let bootMode = (status.buildInfo.boot == "esp")
            ? OPDL10n.s(en: "Offline dual system (p17 unixnu_esp)", zh: "脱线双系统 (p17 unixnu_esp)")
            : OPDL10n.s(en: "Computer connection fastboot RAMDisk", zh: "电脑联机 fastboot RAMDisk")

        let canInitBuilder: Bool = {
            guard let res = checkResult, !res.blockers.isEmpty else { return false }
            guard res.blockers.contains(where: { $0.code == .builderNotReady }) else { return false }
            let initResolvable: Set<OPDBlockerCode> = [.builderNotReady]
            return res.blockers.allSatisfy { initResolvable.contains($0.code) }
        }()

        let ossFallbackAllowedCodes: Set<OPDBlockerCode> = [.builderNotReady, .ramdiskBoot, .espNotFound, .efiVersionTooOld]
        var canInstallOssOnly = false
        var ossOnlyBytes: UInt64 = 0
        if let res = checkResult,
           !res.blockers.isEmpty,
           (res.source == "github_releases" && res.signatureVerified) || res.source == OPDGitMainHelper.sourceKind,
           !res.manifest.companions.isEmpty,
           res.blockers.allSatisfy({ ossFallbackAllowedCodes.contains($0.code) }) {
            canInstallOssOnly = true
            ossOnlyBytes = res.manifest.companions.reduce(0) { $0 &+ $1.size }
        }

        let canRunPrimaryInstall: Bool = {
            guard status.daemonReachable else { return false }
            if let res = checkResult, daemonNeedsAction,
               OPDSemVer.compare(status.updaterVersion, res.manifest.minUpdaterVersion) < 0 {
                return false
            }
            return true
        }()

        return OPDUpdateUISnapshot(
            banners: banners,
            primaryAction: primary,
            blockerCards: blockerCards,
            diffSummary: diffSummary,
            slotBadgeText: slotBadge,
            bootModeText: bootMode,
            daemonNeedsUpgrade: daemonNeedsAction,
            canRunPrimaryInstall: canRunPrimaryInstall,
            canInitBuilder: canInitBuilder,
            canInstallOssOnly: canInstallOssOnly,
            ossOnlyBytes: ossOnlyBytes
        )
    }
}
