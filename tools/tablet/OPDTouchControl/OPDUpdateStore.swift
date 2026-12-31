// SPDX-License-Identifier: BSD-2-Clause-Patent
// Observable store for OPDTouchControl "系统更新" tab.
// Communicates directly with root LaunchDaemon `opd-updaterd` over
// `/var/run/org.unixnu.opdupdater.sock` (peer-verified via Team ID NCZGHKR266,
// zero sudo popups), with automatic read-only CLI fallback for `status` / `check`.

import Combine
import Darwin
import Foundation

final class OPDUpdaterDaemonClient {
    static let sockPath = OPDUpdaterConstants.socketPath

    static func bundledCLIPath() -> String? {
        if let helper = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Helpers/opd-updater").path as String?,
           FileManager.default.isExecutableFile(atPath: helper) {
            return helper
        }
        let installed = "/Library/Application Support/org.unixnu.OPDUpdater/opd-updater"
        if FileManager.default.isExecutableFile(atPath: installed) { return installed }
        let usrLocal = "/usr/local/bin/opd-updater"
        if FileManager.default.isExecutableFile(atPath: usrLocal) { return usrLocal }
        return nil
    }

    static func sendStreaming(
        _ payload: [String: Any],
        timeoutSec: Int = 300,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) -> Data? {
        guard let jsonData = try? JSONSerialization.data(withJSONObject: payload),
              var jsonStr = String(data: jsonData, encoding: .utf8) else {
            return nil
        }
        jsonStr.append("\n")

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return nil }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = sockPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        if pathBytes.count > maxLen { return nil }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if rc != 0 { return nil }

        let sendBytes = Array(jsonStr.utf8)
        var off = 0
        while off < sendBytes.count {
            let w = sendBytes.withUnsafeBytes { raw in
                Darwin.write(fd, raw.baseAddress!.advanced(by: off), sendBytes.count - off)
            }
            if w <= 0 { return nil }
            off += w
        }

        var lineBuf = Data()
        var finalLine: Data? = nil
        var chunk = [UInt8](repeating: 0, count: 4096)
        let decoder = JSONDecoder()

        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n <= 0 { break }
            lineBuf.append(chunk, count: n)
            while let nl = lineBuf.firstIndex(of: UInt8(ascii: "\n")) {
                let line = Data(lineBuf[..<nl])
                lineBuf.removeSubrange(...nl)
                if line.isEmpty { continue }
                if let prog = try? decoder.decode(OPDProgressEvent.self, from: line), prog.type == "progress" {
                    onProgress?(prog)
                } else {
                    finalLine = line
                }
            }
        }
        if finalLine == nil && !lineBuf.isEmpty {
            finalLine = lineBuf
        }
        return finalLine
    }

    static func runCLI(_ args: [String]) -> Data? {
        guard let bin = bundledCLIPath() else { return nil }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: bin)
        proc.arguments = args
        let out = Pipe()
        proc.standardOutput = out
        proc.standardError = Pipe()
        do {
            try proc.run()
            let data = out.fileHandleForReading.readDataToEndOfFile()
            proc.waitUntilExit()
            return data.isEmpty ? nil : data
        } catch {
            return nil
        }
    }
}

@MainActor
final class OPDUpdateStore: ObservableObject {
    private static let channelKey = "OPDUpdateChannel"

    @Published var channel: OPDOtaChannel {
        didSet {
            UserDefaults.standard.set(channel.rawValue, forKey: Self.channelKey)
            let isStaged: Bool
            if case .stagedReadyToReboot = phase { isStaged = true } else { isStaged = false }
            if oldValue != channel && !phase.isBusy && !isStaged && localPackagePath == nil {
                checkResult = nil
                infoMessage = nil
                phase = .idle
            }
        }
    }
    @Published var status: OPDUpdaterStatus = OPDUpdaterStatus()
    @Published var checkResult: OPDCheckResult? = nil
    @Published var localPackagePath: String? = nil
    @Published var phase: OPDUpdatePhase = .idle
    @Published var lastCheckedAt: Date? = nil
    @Published var infoMessage: String? = nil
    private var activeOpToken: UInt64 = 0

    var uiSnapshot: OPDUpdateUISnapshot {
        OPDUpdateUIStateMachine.deriveSnapshot(status: status, checkResult: checkResult, phase: phase)
    }

    init() {
        if let saved = UserDefaults.standard.string(forKey: Self.channelKey),
           let ch = OPDOtaChannel(rawValue: saved) {
            self.channel = ch
        } else {
            self.channel = .stable
        }
    }

    func refreshStatus() {
        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "status"], timeoutSec: 15)
                ?? OPDUpdaterDaemonClient.runCLI(["status", "--json"])
            guard let data,
                  let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
                  env.ok, let st = env.data else {
                return
            }
            await MainActor.run {
                self.status = st
            }
        }
    }

    func checkForUpdates(preserveInfoMessage: Bool = false) {
        guard !phase.isBusy else { return }
        localPackagePath = nil
        if !preserveInfoMessage {
            infoMessage = nil
        }
        phase = .checking
        let ch = channel.rawValue
        let daemonUpToDate = status.daemonReachable &&
            OPDSemVer.compare(status.updaterVersion, OPDUpdaterConstants.updaterVersion) >= 0

        Task.detached(priority: .userInitiated) {
            let data: Data?
            if daemonUpToDate {
                data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "channel": ch], timeoutSec: 45)
                    ?? OPDUpdaterDaemonClient.runCLI(["check", "--channel", ch, "--json"])
            } else {
                // Outdated daemon (e.g. v1.0.0) cannot parse schema v2 manifests; use bundled v2.0.0 CLI for read-only check.
                data = OPDUpdaterDaemonClient.runCLI(["check", "--channel", ch, "--json"])
                    ?? OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "channel": ch], timeoutSec: 45)
            }
            await self.handleCheckResponse(data)
        }
    }

    func upgradeDaemon() {
        guard !phase.isBusy else { return }
        guard let bin = OPDUpdaterDaemonClient.bundledCLIPath() else {
            phase = .error(OPDL10n.s(en: "Built-in opd-updater executable not found", zh: "未找到内置 opd-updater 可执行文件"))
            return
        }
        infoMessage = nil
        phase = .staging(stage: "daemon", message: OPDL10n.s(en: "Upgrading background update service opd-updaterd…", zh: "正在升级后台更新服务 opd-updaterd…"), fraction: 0.3, bytesDone: 0, bytesTotal: 0)
        let appPath = Bundle.main.bundlePath
        let escapedBin = bin.replacingOccurrences(of: "'", with: "'\\''")
        let escapedApp = appPath.replacingOccurrences(of: "'", with: "'\\''")
        let shellCmd = "'\(escapedBin)' install-daemon --app '\(escapedApp)' --json"
        let appleScript = "do shell script \"\(shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        Task.detached(priority: .userInitiated) {
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", appleScript]
            let errPipe = Pipe()
            proc.standardOutput = Pipe()
            proc.standardError = errPipe
            do {
                try proc.run()
                proc.waitUntilExit()
                if proc.terminationStatus == 0 {
                    try? await Task.sleep(nanoseconds: 500_000_000)
                    await MainActor.run {
                        self.phase = .idle
                        self.infoMessage = OPDL10n.s(en: "The background update service was upgraded to opd-updaterd v\(OPDUpdaterConstants.updaterVersion).", zh: "后台更新服务已升级至 opd-updaterd v\(OPDUpdaterConstants.updaterVersion)。")
                        self.refreshStatus()
                    }
                } else {
                    let errStr = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                    await MainActor.run {
                        self.phase = .error(OPDL10n.s(en: "Failed to upgrade background service: \(errStr.trimmingCharacters(in: .whitespacesAndNewlines))", zh: "升级后台服务失败：\(errStr.trimmingCharacters(in: .whitespacesAndNewlines))"))
                    }
                }
            } catch {
                await MainActor.run {
                    self.phase = .error(OPDL10n.s(en: "Failed to start privilege escalation installation: \(error.localizedDescription)", zh: "启动提权安装失败：\(error.localizedDescription)"))
                }
            }
        }
    }

    func inspectLocalPackage(url: URL) {
        guard !phase.isBusy else { return }
        guard OPDUpdateUIStateMachine.isSupportedLocalPackageURL(url) else {
            phase = .error(OPDL10n.s(en: "Unsupported offline package format: \(url.lastPathComponent) (please drag in .opdpkg, boot.img.zst or boot.img)", zh: "不支持的离线包格式：\(url.lastPathComponent)（请拖入 .opdpkg、boot.img.zst 或 boot.img）"))
            return
        }
        localPackagePath = url.path
        infoMessage = nil
        phase = .checking
        let path = url.path

        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "localPath": path], timeoutSec: 90)
                ?? OPDUpdaterDaemonClient.runCLI(["check", "--local", path, "--json"])
            await self.handleCheckResponse(data)
        }
    }

    private func handleCheckResponse(_ data: Data?) async {
        guard let data else {
            await MainActor.run {
                self.phase = .error(OPDL10n.s(en: "Unable to connect to opd-updaterd or local opd-updater engine", zh: "无法连接 opd-updaterd 或本地 opd-updater 引擎"))
            }
            return
        }
        if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDCheckResult>.self, from: data),
           env.ok, let res = env.data {
            await MainActor.run {
                self.checkResult = res
                self.lastCheckedAt = Date()
                if !res.blockers.isEmpty {
                    self.phase = .blocked
                } else if res.updateAvailable || !OPDGitMainHelper.isOnlineSource(res.source) {
                    self.phase = .available
                } else {
                    self.phase = .upToDate
                }
            }
        } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
            await MainActor.run {
                self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Check for updates failed", zh: "检查更新失败"))
            }
        } else {
            await MainActor.run {
                self.phase = .error(OPDL10n.s(en: "Invalid response from update engine", zh: "更新引擎返回格式异常"))
            }
        }
    }

    func stageUpdate(ossOnly: Bool = false, repairCompanions: Bool = false) {
        guard !phase.isBusy, let res = checkResult else { return }
        if !ossOnly && !res.canInstall { return }
        infoMessage = nil
        let initTotal = ossOnly ? res.manifest.companions.reduce(0) { $0 &+ $1.size } : res.diffPlan.downloadBytes
        phase = .staging(stage: "init", message: ossOnly ? OPDL10n.s(en: "Getting ready to update the open source companion suite…", zh: "准备更新开源随行套件…") : OPDL10n.s(en: "Preparing for update tasks…", zh: "准备更新任务…"), fraction: 0.02, bytesDone: 0, bytesTotal: initTotal)

        let reqChannel = OPDOtaChannel(rawValue: res.manifest.channel)?.rawValue ?? channel.rawValue
        var req: [String: Any] = ["cmd": "stage-next", "channel": reqChannel]
        if ossOnly {
            req["ossOnly"] = true
            if repairCompanions { req["repairCompanions"] = true }
        }
        if let lp = localPackagePath, !lp.isEmpty, !ossOnly {
            req["localPath"] = lp
        } else {
            req["release"] = res.releaseTag
        }
        let targetRel = res.manifest.release
        let isOssOnlyNoKernel = ossOnly || (res.manifest.otaMode == "oss_only" && res.manifest.sourceBuild == nil && !res.manifest.components.contains(where: { $0.espRelpath.contains("kernel-next.macho") }))
        activeOpToken &+= 1
        let token = activeOpToken

        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(req, timeoutSec: 3600) { ev in
                Task { @MainActor in
                    guard self.activeOpToken == token, self.phase.isBusy else { return }
                    self.phase = .staging(
                        stage: ev.stage,
                        message: ev.message,
                        fraction: ev.fraction,
                        bytesDone: ev.bytesDone,
                        bytesTotal: ev.bytesTotal
                    )
                }
            }
            guard let data else {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(OPDL10n.s(en: "The background service opd-updaterd did not respond (writing to p17 requires the root daemon)", zh: "后台服务 opd-updaterd 未响应（写入 p17 需通过 root 守护进程）"))
                }
                return
            }
            if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
               env.ok, let st = env.data {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.status = st
                    if isOssOnlyNoKernel {
                        self.phase = .upToDate
                        self.infoMessage = repairCompanions
                            ? OPDL10n.s(en: "Verified and repaired installed companions.", zh: "已校验并修复已安装的随行套件。")
                            : OPDL10n.s(en: "Open source components (EFI / Companion Kit) have been updated with SHA-256 verification and security.", zh: "开源组件（EFI / 随行套件）已完成 SHA-256 校验与安全更新。")
                    } else {
                        self.phase = .stagedReadyToReboot(release: targetRel)
                        self.infoMessage = OPDL10n.s(en: "The next slot has been written safely and passed SHA-256 and fsck_msdos verification. p17 has been automatically locked back to read-only.", zh: "已安全写入 next 槽位并通过 SHA-256 与 fsck_msdos 校验，p17 已自动回锁只读。")
                    }
                }
            } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Failed to write to next slot", zh: "写入 next 槽位失败"))
                }
            } else {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(OPDL10n.s(en: "Unexpected response during write", zh: "写入阶段返回异常"))
                }
            }
        }
    }

    func initBuilder() {
        guard !phase.isBusy else { return }
        infoMessage = nil
        activeOpToken &+= 1
        let token = activeOpToken
        phase = .staging(
            stage: "init_builder",
            message: OPDL10n.s(en: "Initializing self-contained on-device OTA build environment (first time takes a few minutes)…", zh: "正在初始化免 Xcode 本机构建环境（首次需数分钟，请保持联网）…"),
            fraction: 0.02,
            bytesDone: 0,
            bytesTotal: 0
        )
        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "init-builder"], timeoutSec: 3600) { ev in
                Task { @MainActor in
                    guard self.activeOpToken == token, self.phase.isBusy else { return }
                    self.phase = .staging(
                        stage: ev.stage,
                        message: ev.message,
                        fraction: ev.fraction,
                        bytesDone: ev.bytesDone,
                        bytesTotal: ev.bytesTotal
                    )
                }
            }
            guard let data else {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(OPDL10n.s(en: "Background service opd-updaterd did not respond. Please install or upgrade opd-updaterd first.", zh: "后台服务 opd-updaterd 未响应，请先点击上方一键安装/升级后台更新服务。"))
                }
                return
            }
            if let env = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data), env.ok {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .idle
                    self.infoMessage = OPDL10n.s(en: "Local OTA build environment initialized and ready for online updates.", zh: "本机 OTA 构建环境已初始化就绪，现可直接安装在线更新。")
                    self.checkForUpdates(preserveInfoMessage: true)
                }
            } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Failed to initialize build environment", zh: "初始化本机构建环境失败"))
                }
            } else {
                await MainActor.run {
                    self.activeOpToken &+= 1
                    self.phase = .error(OPDL10n.s(en: "Unexpected response while initializing build environment", zh: "初始化本机构建环境返回异常"))
                }
            }
        }
    }

    func promoteToStable() {
        guard !phase.isBusy else { return }
        phase = .promoting
        infoMessage = nil
        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "promote-stable"], timeoutSec: 180)
            await MainActor.run {
                guard let data else {
                    self.phase = .error(OPDL10n.s(en: "Background service opd-updaterd is not responding", zh: "后台服务 opd-updaterd 未响应"))
                    return
                }
                if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
                   env.ok, let st = env.data {
                    self.status = st
                    self.phase = .idle
                    self.infoMessage = OPDL10n.s(en: "Successfully upgraded \(st.buildInfo.release) to stable slot.", zh: "已成功将 \(st.buildInfo.release) 升格为稳定槽位 (stable)。")
                } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Upgrade failed", zh: "升格失败"))
                } else {
                    self.phase = .error(OPDL10n.s(en: "Failed to upgrade stable slot", zh: "升格稳定槽位失败"))
                }
            }
        }
    }

    func rollbackToStable() {
        guard !phase.isBusy else { return }
        phase = .rollingBack
        infoMessage = nil
        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "rollback"], timeoutSec: 60)
            await MainActor.run {
                guard let data else {
                    self.phase = .error(OPDL10n.s(en: "Background service opd-updaterd is not responding", zh: "后台服务 opd-updaterd 未响应"))
                    return
                }
                if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
                   env.ok, let st = env.data {
                    self.status = st
                    self.phase = .idle
                    self.infoMessage = OPDL10n.s(en: "Default boot entry switched back to the stable slot (macos-stable); restart to return to the previous version.", zh: "已将默认启动项切回稳定槽位 (macos-stable)，重启后即可回到旧版。")
                } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Rollback failed", zh: "回退失败"))
                } else {
                    self.phase = .error(OPDL10n.s(en: "Failed to switch back to stable slot", zh: "切回稳定槽位失败"))
                }
            }
        }
    }

    func rebootNow() {
        Task.detached(priority: .userInitiated) {
            _ = OPDUpdaterDaemonClient.sendStreaming(["cmd": "reboot"], timeoutSec: 10)
        }
    }
}
