// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 26/27 Liquid Glass "音效设置" tab for OPDTouchControl.
// Integrates OplusAudioX scene switching, real-time A/B bypass toggle, CoreAudio
// output route switching (OplusAudioX virtual speaker vs raw speaker), and
// read-only Smart PA kernel status into the OPD Control Center sidebar.

import AppKit
import Combine
import CoreAudio
import Darwin
import Foundation
import SwiftUI

// MARK: - Live CoreAudio & opd-audiox-ctl Bridge

private enum OPDAudioXSystemBridge {
    struct CommandOutcome {
        let ok: Bool
        let output: String
    }

    static func ctlBinaryURL() -> URL? {
        let candidates = [
            OPDAudioXConstants.ctlBinaryPath,
            "/opt/homebrew/bin/opd-audiox-ctl",
        ]
        for path in candidates where FileManager.default.isExecutableFile(atPath: path) {
            return URL(fileURLWithPath: path)
        }
        return nil
    }

    static func readStatusFile() -> OPDAudioXStatus? {
        guard let text = try? String(contentsOfFile: OPDAudioXConstants.statusFilePath, encoding: .utf8) else {
            return nil
        }
        return OPDAudioXStatus.parse(text)
    }

    static func readControlFile() -> OPDAudioXControlFile.State? {
        guard let text = try? String(contentsOfFile: OPDAudioXConstants.controlFilePath, encoding: .utf8) else {
            return nil
        }
        return OPDAudioXControlFile.parse(text)
    }

    static func runCtl(args: [String]) -> CommandOutcome {
        guard let url = ctlBinaryURL() else {
            return CommandOutcome(ok: false, output: "未找到 \(OPDAudioXConstants.ctlBinaryPath)")
        }
        let proc = Process()
        proc.executableURL = url
        proc.arguments = args
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        do {
            try proc.run()
            let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
            let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
            proc.waitUntilExit()
            let stdout = String(data: outData, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let stderr = String(data: errData, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let merged = stderr.isEmpty ? stdout : (stdout.isEmpty ? stderr : "\(stdout)\n\(stderr)")
            return CommandOutcome(ok: proc.terminationStatus == 0, output: merged)
        } catch {
            return CommandOutcome(ok: false, output: error.localizedDescription)
        }
    }

    static func currentDefaultOutputRoute() -> OPDAudioXOutputRoute {
        var devID = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devID)
        guard st == noErr, devID != kAudioObjectUnknown else {
            return .unknown
        }

        let uid = readCoreAudioStringProperty(deviceID: devID, selector: kAudioDevicePropertyDeviceUID)
        let name = readCoreAudioStringProperty(deviceID: devID, selector: kAudioObjectPropertyName)
        return OPDAudioXOutputRoute.classify(uid: uid, name: name)
    }

    private static func readCoreAudioStringProperty(deviceID: AudioDeviceID, selector: AudioObjectPropertySelector) -> String? {
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let st = AudioObjectGetPropertyData(deviceID, &addr, 0, nil, &size, &value)
        guard st == noErr, let cfStr = value?.takeRetainedValue() else {
            return nil
        }
        return cfStr as String
    }

    static func readSmartPAKernelStatus() -> OPDSmartPAKernelStatus {
        var en: Int32 = 0
        var enSize = MemoryLayout<Int32>.size
        guard sysctlbyname("kern.opd2515_smartpa", &en, &enSize, nil, 0) == 0 else {
            return OPDSmartPAKernelStatus.fromSysctl(enableValue: nil, statusText: nil)
        }

        var strLen: size_t = 0
        var statusStr: String? = nil
        if sysctlbyname("kern.opd2515_smartpa_status", nil, &strLen, nil, 0) == 0, strLen > 0, strLen < 4096 {
            var buf = [CChar](repeating: 0, count: strLen + 1)
            var outLen = strLen
            if sysctlbyname("kern.opd2515_smartpa_status", &buf, &outLen, nil, 0) == 0 {
                statusStr = String(cString: buf)
            }
        }
        return OPDSmartPAKernelStatus.fromSysctl(enableValue: en, statusText: statusStr)
    }
}

// MARK: - Observable Store

@available(macOS 26.0, *)
@MainActor
final class OPDAudioSettingsStore: ObservableObject {
    @Published private(set) var availability: OPDAudioXAvailability = .notInstalled
    @Published private(set) var ctlInstalled: Bool = false
    @Published private(set) var status: OPDAudioXStatus? = nil
    @Published private(set) var activeScene: OPDAudioXScene = .music
    @Published private(set) var bypass: Bool = false
    @Published private(set) var outputRoute: OPDAudioXOutputRoute = .unknown
    @Published private(set) var smartPA: OPDSmartPAKernelStatus = OPDSmartPAKernelStatus()
    @Published private(set) var isBusy: Bool = false
    @Published private(set) var feedbackMessage: String? = nil
    @Published private(set) var feedbackIsError: Bool = false

    private let workQueue = DispatchQueue(label: "org.unixnu.opd.audiox", qos: .userInitiated)

    func refresh() {
        workQueue.async { [weak self] in
            let snap = Self.collectSnapshot()
            Task { @MainActor [weak self] in
                self?.apply(snapshot: snap)
            }
        }
    }

    func selectScene(_ scene: OPDAudioXScene) {
        let cmds = OPDAudioXCommandBuilder.forSceneSelection(scene, currentBypass: bypass)
        execute(
            commands: cmds,
            successMessage: "已切换到\(scene.title)（实时生效）"
        )
    }

    func setEffectEnabled(_ enabled: Bool) {
        let wantBypass = !enabled
        let cmds = OPDAudioXCommandBuilder.forBypass(wantBypass)
        execute(
            commands: cmds,
            successMessage: wantBypass ? "已开启旁路对比（关闭 OplusAudioX 音效）" : "已恢复 OplusAudioX 音效处理"
        )
    }

    func selectOutput(useAudioX: Bool) {
        let cmds = OPDAudioXCommandBuilder.forOutputRoute(useAudioX: useAudioX)
        execute(
            commands: cmds,
            successMessage: useAudioX ? "已切换到 OplusAudioX 虚拟扬声器" : "已切回原生直通扬声器"
        )
    }

    private struct Snapshot {
        let ctlInstalled: Bool
        let status: OPDAudioXStatus?
        let controlState: OPDAudioXControlFile.State?
        let route: OPDAudioXOutputRoute
        let smartPA: OPDSmartPAKernelStatus
    }

    private nonisolated static func collectSnapshot() -> Snapshot {
        let ctlInstalled = (OPDAudioXSystemBridge.ctlBinaryURL() != nil)
        var status = OPDAudioXSystemBridge.readStatusFile()
        if status == nil && ctlInstalled {
            let res = OPDAudioXSystemBridge.runCtl(args: ["status"])
            if res.ok {
                status = OPDAudioXStatus.parse(res.output)
            }
        }
        let controlState = OPDAudioXSystemBridge.readControlFile()
        let route = OPDAudioXSystemBridge.currentDefaultOutputRoute()
        let smartPA = OPDAudioXSystemBridge.readSmartPAKernelStatus()
        return Snapshot(
            ctlInstalled: ctlInstalled,
            status: status,
            controlState: controlState,
            route: route,
            smartPA: smartPA
        )
    }

    private func apply(snapshot: Snapshot) {
        self.ctlInstalled = snapshot.ctlInstalled
        self.status = snapshot.status
        self.availability = OPDAudioXAvailability.resolve(ctlInstalled: snapshot.ctlInstalled, status: snapshot.status)
        if let sc = snapshot.status?.scene ?? snapshot.controlState?.scene {
            self.activeScene = sc
        }
        if let st = snapshot.status {
            self.bypass = st.bypass
        } else if let ctrl = snapshot.controlState {
            self.bypass = ctrl.bypass
        }
        self.outputRoute = snapshot.route
        self.smartPA = snapshot.smartPA
    }

    private func execute(commands: [[String]], successMessage: String) {
        guard !isBusy else { return }
        isBusy = true
        feedbackMessage = nil
        feedbackIsError = false

        workQueue.async { [weak self] in
            var failedMsg: String? = nil
            for args in commands {
                let res = OPDAudioXSystemBridge.runCtl(args: args)
                if !res.ok {
                    failedMsg = res.output.isEmpty ? "opd-audiox-ctl \(args.joined(separator: " ")) 执行失败" : res.output
                    break
                }
            }
            // Give opd-audioxd one poll tick to pick up /tmp/opd-audiox.conf and rewrite /tmp/opd-audiox.status
            usleep(180_000)
            let snap = Self.collectSnapshot()
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.apply(snapshot: snap)
                self.isBusy = false
                if let err = failedMsg {
                    self.feedbackIsError = true
                    self.feedbackMessage = err
                } else {
                    self.feedbackIsError = false
                    self.feedbackMessage = successMessage
                }
            }
        }
    }
}

// MARK: - SwiftUI Grouped Settings Page

@available(macOS 26.0, *)
struct OPDAudioSettingsView: View {
    @ObservedObject var audioStore: OPDAudioSettingsStore

    private var canControlDaemon: Bool {
        audioStore.ctlInstalled && !audioStore.isBusy
    }

    private var effectEnabledBinding: Binding<Bool> {
        Binding(
            get: { !audioStore.bypass },
            set: { audioStore.setEffectEnabled($0) }
        )
    }

    var body: some View {
        Form {
            statusSection
            effectAndRouteSection
            sceneSelectionSection
            if audioStore.smartPA.available {
                smartPASection
            }
        }
        .formStyle(.grouped)
        .onAppear {
            audioStore.refresh()
        }
    }

    private var statusSection: some View {
        Section("OplusAudioX 运行状态") {
            HStack(spacing: 10) {
                Circle()
                    .fill(statusDotColor)
                    .frame(width: 9, height: 9)
                Text(audioStore.availability.summaryLabel)
                    .fontWeight(.medium)
                if let st = audioStore.status, st.alive {
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(st.ioRunning ? "播放中" : "空闲（0% 占用）")
                        .foregroundStyle(st.ioRunning ? .green : .secondary)
                }
                Spacer()
                Button {
                    audioStore.refresh()
                } label: {
                    Label("刷新", systemImage: "arrow.clockwise")
                }
                .disabled(audioStore.isBusy)
            }

            if let st = audioStore.status, st.alive {
                HStack {
                    Text("当前生效模式")
                    Spacer()
                    Text(audioStore.bypass ? "已旁路（关闭音效）" : (st.scene?.title ?? audioStore.activeScene.title))
                        .foregroundStyle(audioStore.bypass ? .orange : .primary)
                }
                if let lvl = st.volLevel {
                    HStack {
                        Text("动态音量档位")
                        Spacer()
                        Text("lvl\(lvl)")
                            .monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
                if !st.version.isEmpty {
                    HStack {
                        Text("DSP 算法版本")
                        Spacer()
                        Text(st.version)
                            .monospaced()
                            .foregroundStyle(.secondary)
                    }
                }
            } else if audioStore.availability == .notInstalled {
                Text("未检测到 `/usr/local/bin/opd-audiox-ctl`。请先在宿主机提取本机原厂 OplusAudioX 文件（`bash scripts/extract_vendor_fw.sh --audiox`），并在平板构建安装 `tools/tablet/OPDAudioX`。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else {
                Text("已检测到 `opd-audiox-ctl`，但 `opd-audioxd` 服务当前未回报在线状态。请检查 `/tmp/opd-audioxd.log` 或重新执行 `tools/tablet/OPDAudioX/install.sh`。")
                    .font(.caption)
                    .foregroundStyle(.orange)
            }

            if let msg = audioStore.feedbackMessage, !msg.isEmpty {
                Label(msg, systemImage: audioStore.feedbackIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                    .font(.caption)
                    .foregroundStyle(audioStore.feedbackIsError ? .orange : .green)
            }
        }
    }

    private var effectAndRouteSection: some View {
        Section("音效开关与输出设备") {
            Toggle("启用 OplusAudioX 音效处理", isOn: effectEnabledBinding)
                .disabled(!canControlDaemon)

            Text(audioStore.bypass
                 ? "当前处于旁路对比（Bypass ON）：音频经虚拟设备透明直通，便于实时 A/B 对比开启前后的听感差异。"
                 : "实时生效，无需停止播放。关闭开关可立即切入旁路直通进行 A/B 听感对比。")
                .font(.caption)
                .foregroundStyle(.secondary)

            HStack {
                Text("当前系统默认输出")
                Spacer()
                Text(audioStore.outputRoute.displayName)
                    .foregroundStyle(audioStore.outputRoute.isAudioX ? .green : .secondary)
            }

            HStack(spacing: 10) {
                Button {
                    audioStore.selectOutput(useAudioX: true)
                } label: {
                    Label("OplusAudioX 虚拟扬声器", systemImage: "hifispeaker.2.fill")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent)
                .tint(audioStore.outputRoute.isAudioX ? .accentColor : .secondary.opacity(0.35))
                .disabled(!canControlDaemon)

                Button {
                    audioStore.selectOutput(useAudioX: false)
                } label: {
                    Label("原生直通扬声器", systemImage: "speaker.wave.2")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.bordered)
                .disabled(!canControlDaemon)
            }

            if case .other(let devName) = audioStore.outputRoute {
                Text("当前默认输出为外部设备「\(devName)」。点击上方按钮可一键切回平板扬声器链路。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else if audioStore.outputRoute.isRawSpeaker {
                Text("当前系统音频走原生直通扬声器（已停用 AudioX 虚拟设备），点击上方「OplusAudioX 虚拟扬声器」可立即启用音效链路。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private var sceneSelectionSection: some View {
        Section("音效模式（实时切换）") {
            ForEach(OPDAudioXScene.allCases) { scene in
                let isSelected = (audioStore.activeScene == scene && !audioStore.bypass)
                Button {
                    audioStore.selectScene(scene)
                } label: {
                    HStack(spacing: 12) {
                        Image(systemName: scene.symbol)
                            .font(.system(size: 15, weight: .medium))
                            .foregroundStyle(isSelected ? Color.accentColor : Color.secondary)
                            .frame(width: 22)

                        VStack(alignment: .leading, spacing: 2) {
                            Text(scene.title)
                                .foregroundStyle(.primary)
                                .fontWeight(isSelected ? .semibold : .regular)
                            Text(scene.subtitle)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }

                        Spacer()

                        if isSelected {
                            Image(systemName: "checkmark.circle.fill")
                                .foregroundStyle(Color.accentColor)
                        }
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .disabled(!canControlDaemon)
            }

            Text("点选任意模式将立即生效并自动关闭旁路状态，无需停止当前播放的音乐或视频。")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }

    private var smartPASection: some View {
        Section("底层功放链路（只读）") {
            HStack {
                Text("TFA9866 功放模式")
                Spacer()
                Text(audioStore.smartPA.modeLabel)
                    .foregroundStyle(audioStore.smartPA.enabled ? .green : .secondary)
            }
            if !audioStore.smartPA.rawSummary.isEmpty {
                Text(audioStore.smartPA.rawSummary)
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
            }
        }
    }

    private var statusDotColor: Color {
        switch audioStore.availability {
        case .ready:         return audioStore.bypass ? .orange : .green
        case .daemonStopped: return .orange
        case .notInstalled:  return .secondary
        }
    }
}
