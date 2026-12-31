// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 26/27 Liquid Glass "系统更新" page inside OPDTouchControl.app.
// Pure grouped SwiftUI Form hosted in a single top-level NSHostingController (zero nesting).

import AppKit
import SwiftUI
import UniformTypeIdentifiers

@available(macOS 26.0, *)
struct OPDUpdateView: View {
    @ObservedObject var updateStore: OPDUpdateStore
    @ObservedObject var telemetry: OPDTelemetryStore

    @State private var isDropTargeted = false
    @State private var showDiffDetails = false
    @State private var uiLanguage: OPDLanguage = OPDL10n.language

    var body: some View {
        let snap = updateStore.uiSnapshot
        Form {
            // 1. Top Priority Status Banners (Auto-Rollback / Canary Promote / Awaiting Reboot)
            if !snap.banners.isEmpty {
                Section {
                    ForEach(snap.banners) { banner in
                        bannerView(banner)
                    }
                }
            }

            // 2. Interface Language
            Section(OPDL10n.s(en: "Language", zh: "语言")) {
                Picker(OPDL10n.s(en: "Interface Language", zh: "界面语言"), selection: $uiLanguage) {
                    ForEach(OPDLanguage.allCases) { lang in
                        Text(lang.title).tag(lang)
                    }
                }
                .pickerStyle(.segmented)
                .onChange(of: uiLanguage) { _, newValue in
                    OPDL10n.setLanguage(newValue)
                    OPDL10n.relaunchApp()
                }
                Text(OPDL10n.s(en: "Switching the language will automatically relaunch the app.",
                              zh: "切换语言后会自动重新启动应用以应用更改。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            // 3. Current System, Dual-Slot & Boot Guard Overview
            Section(OPDL10n.s(en: "Current system and dual slot status", zh: "当前系统与双槽位状态")) {
                LabeledContent(OPDL10n.s(en: "Current version", zh: "当前版本")) {
                    Text("\(updateStore.status.buildInfo.release) (\(updateStore.status.buildInfo.git))")
                        .font(.body.monospaced())
                }
                LabeledContent(OPDL10n.s(en: "Start mode", zh: "启动方式")) {
                    HStack(spacing: 6) {
                        Circle()
                            .fill(updateStore.status.buildInfo.boot == "esp" ? Color.green : Color.orange)
                            .frame(width: 8, height: 8)
                        Text(snap.bootModeText)
                    }
                }
                LabeledContent(OPDL10n.s(en: "Run slot", zh: "运行槽位")) {
                    Text(snap.slotBadgeText)
                        .foregroundStyle(updateStore.status.currentSlot == "next" ? .blue : .primary)
                }
                LabeledContent(OPDL10n.s(en: "Boot Guard protection", zh: "Boot Guard 保护")) {
                    let bg = updateStore.status.bootGuard
                    let txt = !bg.sdamOk
                        ? OPDL10n.s(en: "Not activated (RAMDisk / no SDAM)", zh: "未激活 (RAMDisk / 无 SDAM)")
                        : (bg.tripped ? OPDL10n.s(en: "Automatic fallback triggered (\(bg.fails) failures)", zh: "已触发自动回退 (\(bg.fails) 次失败)") : (bg.confirmed ? OPDL10n.s(en: "Health confirmed (fallback=\(updateStore.status.fallbackEntry))", zh: "健康已确认 (fallback=\(updateStore.status.fallbackEntry))") : OPDL10n.s(en: "Standby (max_failures=\(max(updateStore.status.maxFailures, 2)))", zh: "待命 (max_failures=\(max(updateStore.status.maxFailures, 2)))")))
                    Text(txt)
                        .foregroundStyle(bg.tripped ? .orange : (bg.confirmed ? .green : .secondary))
                }
                LabeledContent(OPDL10n.s(en: "Background update guard", zh: "后台更新守护")) {
                    HStack(spacing: 8) {
                        Text(updateStore.status.daemonReachable ? OPDL10n.s(en: "opd-updaterd online (password-free signature verification)", zh: "opd-updaterd 在线（免密签名校验）") : OPDL10n.s(en: "Not installed / not connected", zh: "未安装 / 未连接"))
                            .foregroundStyle(updateStore.status.daemonReachable ? .green : .orange)
                        if !updateStore.status.daemonReachable {
                            Button(OPDL10n.s(en: "Install now", zh: "一键安装")) {
                                updateStore.upgradeDaemon()
                            }
                            .controlSize(.small)
                            .disabled(updateStore.phase.isBusy)
                        }
                    }
                }

                HStack {
                    Button {
                        updateStore.checkForUpdates()
                    } label: {
                        Label(OPDL10n.s(en: "Check for updates", zh: "检查更新"), systemImage: "arrow.clockwise")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(updateStore.phase.isBusy)

                    if let ts = updateStore.lastCheckedAt {
                        Text(OPDL10n.s(en: "Last check: \(ts.formatted(date: .omitted, time: .shortened))", zh: "上次检查：\(ts.formatted(date: .omitted, time: .shortened))"))
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
            }

            // 3. Channel Selector (Stable Release vs Early-Adopter Git main)
            Section(OPDL10n.s(en: "Update channel", zh: "更新通道")) {
                Picker(OPDL10n.s(en: "Release channel", zh: "发布通道"), selection: $updateStore.channel) {
                    Text(OPDL10n.s(en: "Stable (Release)", zh: "稳定版 (Release)")).tag(OPDOtaChannel.stable)
                    Text(OPDL10n.s(en: "Early Adopter (Git main)", zh: "尝鲜版 (Git main)")).tag(OPDOtaChannel.prerelease)
                }
                .pickerStyle(.segmented)
                .disabled(updateStore.phase.isBusy)
                Text(updateStore.channel == .stable
                     ? OPDL10n.s(en: "Stable channel: github.com/\(OPDUpdaterConstants.githubRepo) Releases · Ed25519 signature verification and component-level SHA-256 diff.", zh: "稳定版：拉取官方 GitHub Releases 正式版 · 全量 Ed25519 验签与组件级 SHA-256 差分。")
                     : OPDL10n.s(en: "Early-Adopter channel: tracks live Git main commits via on-device dual-slot compilation into next slot; companion kits remain Team \(OPDUpdaterConstants.expectedTeamID)-signed.", zh: "尝鲜版：直接跟踪 GitHub `main` 最新提交并在本机双槽增量编译写入 next 槽位（带 Boot Guard 回滚保护）；随行套件仍严格校验官方签名（Team \(OPDUpdaterConstants.expectedTeamID)）。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            // 4. Progress / Error / Info Feedback
            if case .staging(let stage, let msg, let frac, let done, let total) = updateStore.phase {
                let secTitle: String = {
                    switch stage {
                    case "init_builder":
                        return OPDL10n.s(en: "Initializing on-device OTA build environment", zh: "正在初始化本机构建环境")
                    case "apple_cache":
                        return OPDL10n.s(en: "Fetching Apple KernelCache", zh: "正在拉取 Apple KernelCache")
                    case "daemon":
                        return OPDL10n.s(en: "Installing / upgrading background update service", zh: "正在安装 / 升级后台更新服务")
                    default:
                        return OPDL10n.s(en: "Writing to next slot", zh: "正在写入 next 槽位")
                    }
                }()
                Section(secTitle) {
                    VStack(alignment: .leading, spacing: 6) {
                        HStack {
                            Text(msg).font(.subheadline.weight(.medium))
                            Spacer()
                            Text("\(Int(frac * 100))%").monospacedDigit().foregroundStyle(.secondary)
                        }
                        ProgressView(value: frac)
                        if total > 0 {
                            Text("\(OPDUpdateUIStateMachine.formatBytes(done)) / \(OPDUpdateUIStateMachine.formatBytes(total))")
                                .font(.caption.monospacedDigit())
                                .foregroundStyle(.secondary)
                        } else if done > 0 {
                            Text(OPDL10n.s(en: "Downloaded \(OPDUpdateUIStateMachine.formatBytes(done))", zh: "已下载 \(OPDUpdateUIStateMachine.formatBytes(done))"))
                                .font(.caption.monospacedDigit())
                                .foregroundStyle(.secondary)
                        }
                    }
                    .padding(.vertical, 4)
                }
            } else if case .error(let errMsg) = updateStore.phase {
                Section {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: "xmark.octagon.fill")
                            .foregroundStyle(.red)
                            .font(.title3)
                        VStack(alignment: .leading, spacing: 4) {
                            Text(OPDL10n.s(en: "Operation failed", zh: "操作失败")).font(.subheadline.weight(.semibold))
                            Text(errMsg).font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer()
                        Button(OPDL10n.s(en: "Export diagnostic logs", zh: "导出诊断日志")) {
                            telemetry.requestExportSheet = true
                        }
                    }
                }
            }

            if let info = updateStore.infoMessage {
                Section {
                    Label(info, systemImage: "checkmark.circle.fill")
                        .foregroundStyle(.green)
                }
            }

            // 5. Discovered Release / Git main / Local Package Card & Differential Breakdown
            if let res = updateStore.checkResult {
                let cardTitle: String = {
                    if res.source == "github_releases" {
                        return OPDL10n.s(en: "Found stable release: \(res.manifest.release)", zh: "发现稳定版：\(res.manifest.release)")
                    } else if res.source == OPDGitMainHelper.sourceKind {
                        return OPDL10n.s(en: "Found early-adopter commit: \(res.manifest.release)", zh: "发现尝鲜版 (Git main)：\(res.manifest.release)")
                    } else {
                        return OPDL10n.s(en: "Local offline package: \(res.manifest.release)", zh: "本地离线包：\(res.manifest.release)")
                    }
                }()
                let badgeLabel: String = {
                    if res.signatureVerified {
                        return OPDL10n.s(en: "Ed25519 signature verification passed", zh: "Ed25519 签名验证通过")
                    } else if res.source == OPDGitMainHelper.sourceKind {
                        return OPDL10n.s(en: "Live Git main local build (companions verified Team \(OPDUpdaterConstants.expectedTeamID))", zh: "Git main 源码实时构建（随行套件验签 Team \(OPDUpdaterConstants.expectedTeamID)）")
                    } else {
                        return OPDL10n.s(en: "Local bare image (no online signature)", zh: "本地裸镜像（无在线签名）")
                    }
                }()
                let badgeIcon = res.signatureVerified ? "checkmark.seal.fill" : (res.source == OPDGitMainHelper.sourceKind ? "hammer.circle.fill" : "exclamationmark.shield.fill")
                let badgeColor: Color = res.signatureVerified ? .green : (res.source == OPDGitMainHelper.sourceKind ? .blue : .orange)
                Section(cardTitle) {
                    HStack(spacing: 8) {
                        Label(badgeLabel, systemImage: badgeIcon)
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(badgeColor)
                        Spacer()
                        if !res.manifest.gitSha.isEmpty {
                            Text("git \(res.manifest.gitSha)")
                                .font(.caption.monospaced())
                                .foregroundStyle(.secondary)
                        }
                    }

                    Text(snap.diffSummary)
                        .font(.callout)

                    DisclosureGroup(OPDL10n.s(en: "View component difference details (\(res.diffPlan.items.count) items)", zh: "查看组件差分明细（\(res.diffPlan.items.count) 项）"), isExpanded: $showDiffDetails) {
                        ForEach(res.diffPlan.items) { item in
                            let action = OPDUpdateUIStateMachine.displayAction(item, result: res)
                            HStack {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(item.id).font(.caption.monospaced())
                                    Text(item.espRelpath).font(.caption2).foregroundStyle(.secondary)
                                }
                                Spacer()
                                if item.size > 0 {
                                    Text(OPDUpdateUIStateMachine.formatBytes(item.size))
                                        .font(.caption.monospacedDigit())
                                        .foregroundStyle(.secondary)
                                }
                                Text(actionBadge(action))
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2)
                                    .background(actionColor(action).opacity(0.16), in: Capsule())
                                    .foregroundStyle(actionColor(action))
                            }
                        }
                    }

                    if !res.manifest.changelogMd.isEmpty {
                        VStack(alignment: .leading, spacing: 4) {
                            Text(OPDL10n.s(en: "Change log", zh: "更新日志")).font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                            Text(res.manifest.changelogMd)
                                .font(.callout)
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .padding(10)
                                .background(Color.secondary.opacity(0.08), in: RoundedRectangle(cornerRadius: 8))
                        }
                    }

                    HStack {
                        if case .installUpdate(let rel, let dlBytes, let isLocal) = snap.primaryAction {
                            Button {
                                updateStore.stageUpdate()
                            } label: {
                                let isSourceBuild = (res.manifest.sourceBuild != nil)
                                let isOssOnly = (res.manifest.otaMode == "oss_only" && !isSourceBuild)
                                let label: String = {
                                    if isLocal {
                                        return OPDL10n.s(en: "Write \(rel) to next slot", zh: "写入 \(rel) 到 next 槽位")
                                    } else if isSourceBuild {
                                        let sizeSuffix = dlBytes > 0 ? "（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）" : ""
                                        let enSizeSuffix = dlBytes > 0 ? " (\(OPDUpdateUIStateMachine.formatBytes(dlBytes)))" : ""
                                        return OPDL10n.s(en: "Download source, compile locally and write \(rel) to next slot\(enSizeSuffix)", zh: "下载源码并在本机编译写入 \(rel) 到 next 槽位\(sizeSuffix)")
                                    } else if isOssOnly {
                                        let zhSize = dlBytes > 0 ? "（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）" : ""
                                        let enSize = dlBytes > 0 ? " (\(OPDUpdateUIStateMachine.formatBytes(dlBytes)))" : ""
                                        return OPDL10n.s(en: "Update open source components \(rel)\(enSize)", zh: "更新开源组件 \(rel)\(zhSize)")
                                    } else {
                                        return OPDL10n.s(en: "Download and write \(rel) to next slot (\(OPDUpdateUIStateMachine.formatBytes(dlBytes)))", zh: "下载并写入 \(rel) 到 next 槽位（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）")
                                    }
                                }()
                                Label(label, systemImage: isSourceBuild ? "hammer.circle.fill" : "arrow.down.circle.fill")
                            }
                            .buttonStyle(.borderedProminent)
                            .disabled(updateStore.phase.isBusy || !snap.canRunPrimaryInstall)
                        } else if case .rebootToTryCanary = snap.primaryAction {
                            Button {
                                updateStore.rebootNow()
                            } label: {
                                Label(OPDL10n.s(en: "Reboot now to try the new version", zh: "立即重启试飞新版本"), systemImage: "restart.circle.fill")
                            }
                            .buttonStyle(.borderedProminent)
                        } else if case .upToDate = updateStore.phase {
                            Label(
                                res.source == OPDGitMainHelper.sourceKind
                                    ? OPDL10n.s(en: "Already on the latest Git main commit", zh: "当前已是最新尝鲜版 (Git main)")
                                    : OPDL10n.s(en: "It is currently the latest stable version", zh: "当前已是最新稳定版本"),
                                systemImage: "checkmark.circle.fill"
                            )
                                .foregroundStyle(.green)
                        } else if snap.canInitBuilder || snap.canInstallOssOnly {
                            if snap.canInitBuilder {
                                Button {
                                    updateStore.initBuilder()
                                } label: {
                                    Label(
                                        OPDL10n.s(en: "One-click initialize on-device build environment", zh: "一键初始化本机构建环境"),
                                        systemImage: "hammer.circle.fill"
                                    )
                                }
                                .buttonStyle(.borderedProminent)
                                .disabled(updateStore.phase.isBusy || snap.daemonNeedsUpgrade || !updateStore.status.daemonReachable)
                            }
                            if snap.canInstallOssOnly {
                                Button {
                                    updateStore.stageUpdate(ossOnly: true)
                                } label: {
                                    let zhSize = snap.ossOnlyBytes > 0 ? "（\(OPDUpdateUIStateMachine.formatBytes(snap.ossOnlyBytes))）" : ""
                                    let enSize = snap.ossOnlyBytes > 0 ? " (\(OPDUpdateUIStateMachine.formatBytes(snap.ossOnlyBytes)))" : ""
                                    Label(
                                        OPDL10n.s(en: "Update only open source companion suite \(res.manifest.release)\(enSize)", zh: "仅更新开源随行套件 \(res.manifest.release)\(zhSize)"),
                                        systemImage: "arrow.down.app.fill"
                                    )
                                }
                                .buttonStyle(.bordered)
                                .disabled(updateStore.phase.isBusy || snap.daemonNeedsUpgrade || !updateStore.status.daemonReachable)
                            }
                        }
                        if !updateStore.phase.isBusy && res.canRepairCompanions(on: updateStore.status) {
                            Button(OPDL10n.s(en: "Repair Installed Companions", zh: "修复已安装的随行套件")) {
                                updateStore.stageUpdate(ossOnly: true, repairCompanions: true)
                            }
                            .disabled(snap.daemonNeedsUpgrade || !updateStore.status.daemonReachable)
                        }
                        Spacer()
                    }
                }
            }

            // 6. Hard Gate Blockers & Clear Remediation Guidance
            if !snap.blockerCards.isEmpty {
                Section(OPDL10n.s(en: "Updates blocked by safety gates (\(snap.blockerCards.count) items)", zh: "更新已由安全门禁拦截（\(snap.blockerCards.count) 项）")) {
                    ForEach(snap.blockerCards) { card in
                        HStack(alignment: .top, spacing: 10) {
                            Image(systemName: card.icon)
                                .font(.title3)
                                .foregroundStyle(.orange)
                                .frame(width: 24)
                            VStack(alignment: .leading, spacing: 3) {
                                Text(card.title).font(.subheadline.weight(.semibold))
                                Text(card.detail).font(.caption).foregroundStyle(.secondary)
                                Text(OPDL10n.s(en: "Remediation: \(card.remediation)", zh: "处理建议：\(card.remediation)"))
                                    .font(.caption)
                                    .foregroundStyle(.primary)
                            }
                            Spacer()
                            if card.suggestsDiagExport {
                                Button(OPDL10n.s(en: "Export diagnostics", zh: "导出诊断")) {
                                    telemetry.requestExportSheet = true
                                }
                                .controlSize(.small)
                            }
                        }
                        .padding(.vertical, 2)
                    }
                }
            }

            // 7. Local Offline Package Drop Zone (.opdpkg / boot.img.zst)
            Section(OPDL10n.s(en: "Local offline package import (no network/group file)", zh: "本地离线包导入（无网 / 群文件）")) {
                VStack(spacing: 10) {
                    Image(systemName: isDropTargeted ? "tray.and.arrow.down.fill" : "shippingbox")
                        .font(.system(size: 26))
                        .foregroundStyle(isDropTargeted ? Color.accentColor : Color.secondary)
                    Text(OPDL10n.s(en: "Drag .opdpkg or boot.img.zst here", zh: "将 .opdpkg 或 boot.img.zst 拖入此处"))
                        .font(.subheadline.weight(.medium))
                    Text(OPDL10n.s(en: "Supports signed offline incremental packages (.opdpkg) and complete boot images (boot.img.zst), also protected by dual-slot and breaking-change gates.", zh: "支持已签名的离线增量包 (.opdpkg) 与完整启动镜像 (boot.img.zst)，同样受双槽位与破坏性门禁保护。"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .multilineTextAlignment(.center)
                    Button(OPDL10n.s(en: "Select local offline package…", zh: "选择本地离线包…")) {
                        pickLocalFile()
                    }
                    .disabled(updateStore.phase.isBusy)
                }
                .frame(maxWidth: .infinity)
                .padding(.vertical, 14)
                .background(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(
                            isDropTargeted ? Color.accentColor : Color.secondary.opacity(0.35),
                            style: StrokeStyle(lineWidth: 1.5, dash: [6, 4])
                        )
                        .background(
                            RoundedRectangle(cornerRadius: 12, style: .continuous)
                                .fill(isDropTargeted ? Color.accentColor.opacity(0.08) : Color.clear)
                        )
                )
                .onDrop(of: [UTType.fileURL], isTargeted: $isDropTargeted) { providers in
                    guard let first = providers.first else { return false }
                    _ = first.loadObject(ofClass: URL.self) { url, _ in
                        guard let url else { return }
                        Task { @MainActor in
                            updateStore.inspectLocalPackage(url: url)
                        }
                    }
                    return true
                }
            }
        }
        .formStyle(.grouped)
        .onAppear {
            updateStore.refreshStatus()
        }
    }

    @ViewBuilder
    private func bannerView(_ banner: OPDUpdateBanner) -> some View {
        switch banner {
        case .autoRollbackDetected(let rec):
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .font(.title2)
                        .foregroundStyle(.orange)
                    VStack(alignment: .leading, spacing: 3) {
                        Text(OPDL10n.s(en: "The last update (\(rec.failedRelease)) has been automatically rolled back to the stable version", zh: "上次更新 (\(rec.failedRelease)) 已自动回滚至稳定版"))
                            .font(.headline)
                        Text(rec.reason)
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
                HStack {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label(OPDL10n.s(en: "Export diagnostic logs (.zip) with one click", zh: "一键导出诊断日志 (.zip)"), systemImage: "doc.zipper")
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.orange)
                    Spacer()
                }
            }
            .padding(6)

        case .daemonNeedsUpgrade(let cur, let tgt, let reachable):
            HStack(spacing: 10) {
                Image(systemName: "wrench.and.screwdriver.fill")
                    .font(.title2)
                    .foregroundStyle(.orange)
                VStack(alignment: .leading, spacing: 2) {
                    Text(reachable
                         ? OPDL10n.s(en: "The background update service version is too old (currently v\(cur), v\(tgt) is required)", zh: "后台更新服务版本过旧（当前 v\(cur)，需 v\(tgt)）")
                         : OPDL10n.s(en: "Background update service is not installed yet (opd-updaterd v\(tgt) required)", zh: "后台更新服务尚未安装（需安装 opd-updaterd v\(tgt)）"))
                        .font(.subheadline.weight(.semibold))
                    Text(reachable
                         ? OPDL10n.s(en: "After updating OPDTouchControl.app, also upgrade the system daemon opd-updaterd before writing to p17 or performing an online upgrade.", zh: "更新 OPDTouchControl.app 后需同步升级系统守护进程 opd-updaterd，方可写入 p17 或执行在线升级。")
                         : OPDL10n.s(en: "First-time macOS setup requires installing the root daemon opd-updaterd once (1 admin password prompt) to enable password-free online OTA and p17 dual-slot writes.", zh: "初次安装 macOS 需先一键安装系统守护进程 opd-updaterd（仅需输入一次管理员密码），之后即可免密完成在线 OTA 与 p17 双槽更新。"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button(reachable
                       ? OPDL10n.s(en: "One-click upgrade of daemon process", zh: "一键升级守护进程")
                       : OPDL10n.s(en: "One-click install service", zh: "一键安装后台服务")) {
                    updateStore.upgradeDaemon()
                }
                .buttonStyle(.borderedProminent)
                .tint(.orange)
                .disabled(updateStore.phase.isBusy)
            }
            .padding(4)

        case .canaryReadyToPromote(let rel, let sha):
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "checkmark.shield.fill")
                        .font(.title2)
                        .foregroundStyle(.green)
                    VStack(alignment: .leading, spacing: 3) {
                        Text(OPDL10n.s(en: "New version \(rel) (\(sha)) Canary healthy; ready to promote to stable", zh: "新版本 \(rel) (\(sha)) 试飞健康，可升格为稳定版"))
                            .font(.headline)
                        Text(OPDL10n.s(en: "Currently running in next slot and passed Boot Guard desktop health confirmation. After the upgrade, the stable backup slot will be updated simultaneously.", zh: "当前正在 next 槽位运行且已通过 Boot Guard 桌面健康确认。升格后会同步更新 stable 备份槽位。"))
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
                HStack(spacing: 10) {
                    Button {
                        updateStore.promoteToStable()
                    } label: {
                        Label(OPDL10n.s(en: "Upgrade to stable version", zh: "升格为稳定版"), systemImage: "checkmark.circle.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.green)
                    .disabled(updateStore.phase.isBusy)

                    Button(role: .destructive) {
                        updateStore.rollbackToStable()
                    } label: {
                        Label(OPDL10n.s(en: "Roll back to old version", zh: "回退旧版"), systemImage: "arrow.uturn.backward")
                    }
                    .disabled(updateStore.phase.isBusy)
                    Spacer()
                }
            }
            .padding(6)

        case .stagedAwaitingReboot(let rel):
            HStack(spacing: 10) {
                Image(systemName: "restart.circle.fill")
                    .font(.title2)
                    .foregroundStyle(.blue)
                VStack(alignment: .leading, spacing: 2) {
                    Text(OPDL10n.s(en: "Ready: \(rel) has been written to the next slot", zh: "已就绪：\(rel) 已写入 next 槽位"))
                        .font(.subheadline.weight(.semibold))
                    Text(OPDL10n.s(en: "After restarting, the new kernel will be automatically tested and the accompanying package will be atomically switched by the early guard; if there is an abnormality, it will automatically fall back to stable.", zh: "重启后将自动试飞新内核并由早期守护完成随行套件原子切换；若异常则自动回退 stable。"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button(OPDL10n.s(en: "Restart now", zh: "立即重启")) {
                    updateStore.rebootNow()
                }
                .buttonStyle(.borderedProminent)
            }
            .padding(4)
        }
    }

    private func actionBadge(_ action: String) -> String {
        switch action {
        case "not_required":   return OPDL10n.s(en: "Not needed", zh: "无需下载")
        case "reuse_local":    return OPDL10n.s(en: "Reuse local", zh: "本地复用")
        case "skip_installed": return OPDL10n.s(en: "Already updated", zh: "已最新")
        default:               return OPDL10n.s(en: "Need to download", zh: "需下载")
        }
    }

    private func actionColor(_ action: String) -> Color {
        switch action {
        case "not_required": return .secondary
        case "reuse_local", "skip_installed": return .green
        default: return .blue
        }
    }

    private func pickLocalFile() {
        let panel = NSOpenPanel()
        panel.title = OPDL10n.s(en: "Select the local offline update package (.opdpkg / boot.img.zst)", zh: "选择本地离线更新包 (.opdpkg / boot.img.zst)")
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if panel.runModal() == .OK, let url = panel.url {
            updateStore.inspectLocalPackage(url: url)
        }
    }
}
