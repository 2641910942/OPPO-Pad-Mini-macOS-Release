// SPDX-License-Identifier: BSD-2-Clause-Patent
// The tablet's hardware settings: the page "性能与硬件" of the main window and the quick switches in the menu bar panel.
//
// Nothing here touches the hardware. The energy mode belongs to macOS (System Settings > Battery); everything else is a line in the settings file of
// opd-tuned (../opd-tuned/opd-settings.h), which sets it now and after every restart. Without opd-tuned the page offers 1-click install and stays disabled.

import AppKit
import SwiftUI
import notify

// MARK: - Store

@MainActor
final class OPDTuneStore: ObservableObject {
    static let shared = OPDTuneStore()

    enum EnergyMode: Int, CaseIterable, Identifiable {
        case saver = 1, stock = 0, free = 2
        var id: Int { rawValue }
        var title: String {
            switch self {
            case .saver: return OPDL10n.s(en: "Power Saver", zh: "省电")
            case .stock: return OPDL10n.s(en: "Stock", zh: "原厂")
            case .free:  return OPDL10n.s(en: "Full Speed", zh: "满血")
            }
        }
        var detail: String {
            switch self {
            case .saver:
                return OPDL10n.s(
                    en: "CPU capped around 1.9 GHz, GPU capped at 826 MHz, background tasks stay off prime cores. Lowest heat.",
                    zh: "处理器最高约 1.9 GHz，GPU 最高 826 MHz，后台程序不占大核。发热最低。"
                )
            case .stock:
                return OPDL10n.s(
                    en: "Matches stock Android: brief full speed, then settles to 2.2–2.4 GHz after ~0.5 s of sustained load; tapping the screen restores full speed immediately.",
                    zh: "和安卓一样：短时间全速，持续满载约半秒后回落到 2.2–2.4 GHz；点一下屏幕立刻恢复全速。"
                )
            case .free:
                return OPDL10n.s(
                    en: "Sustains full speed (up to 3.8 GHz), throttling only near 90 °C die temperature or chassis thermal limit. Faster, warmer, and uses more power.",
                    zh: "一直全速（最高 3.8 GHz），只在芯片接近 90 °C 或机身过热时才降。更快，也更热、更费电。"
                )
            }
        }
    }

    /// What the settings file may hold, with the value the driver starts with.
    typealias Key = OPDTuneKey

    @Published private(set) var values: [Key: Int] = [:]
    @Published private(set) var energyBattery: EnergyMode = .stock
    @Published private(set) var energyAdapter: EnergyMode = .stock
    @Published private(set) var onAdapter = false
    @Published private(set) var serviceInstalled = false
    @Published private(set) var installingService = false
    @Published private(set) var installError: String? = nil
    /// Modes need a kernel that has them (kern.opd2515.power_mode).
    @Published private(set) var modesAvailable = false

    /// What the chips do at this moment, for the first line of the page.
    @Published private(set) var live = ""

    private let bridge = OPDTelemetryBridge()
    private static let dir = "/Library/Application Support/org.unixnu.OPDTune"
    /// "install.sh remove" leaves the settings directory; the daemon is there as long as its launchd file is.
    private static func daemonInstalled() -> Bool {
        FileManager.default.fileExists(atPath: "/Library/LaunchDaemons/org.unixnu.opd-tuned.plist") && FileManager.default.isWritableFile(atPath: dir)
    }

    static func bundledDaemonPaths() -> (bin: String, installer: String)? {
        let base = Bundle.main.bundleURL
        let bin = base.appendingPathComponent("Contents/Helpers/opd-tuned").path
        let installer = base.appendingPathComponent("Contents/Resources/opd-tuned/install.sh").path
        let plist = base.appendingPathComponent("Contents/Resources/opd-tuned/org.unixnu.opd-tuned.plist").path
        let fm = FileManager.default
        guard fm.isExecutableFile(atPath: bin),
              fm.fileExists(atPath: installer),
              fm.fileExists(atPath: plist) else {
            return nil
        }
        return (bin, installer)
    }

    var canInstallBundledService: Bool {
        Self.bundledDaemonPaths() != nil
    }

    private var tokens: [Int32] = []

    private init() {
        for name in ["com.apple.system.lowpowermode", "com.apple.system.highpowermode", "com.apple.system.powersources.source"] {
            var token: Int32 = 0
            if notify_register_dispatch(name, &token, DispatchQueue.main, { [weak self] _ in
                Task { @MainActor [weak self] in self?.refresh() }
            }) == NOTIFY_STATUS_OK { tokens.append(token) }
        }
        NotificationCenter.default.addObserver(forName: NSLocale.currentLocaleDidChangeNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.followClock() }
        }
        refresh()
        followClock()
    }

    /// How the user reads the time, for the clock on the dark screen: root's opd-tuned draws it and cannot know.
    private static var clockForm: [Key: Int] {
        let cycle = Locale.current.hourCycle
        return [.clock12: cycle == .oneToTwelve || cycle == .zeroToEleven ? 1 : 0, .clockChinese: Locale.preferredLanguages.first?.hasPrefix("zh") == true ? 1 : 0]
    }
    private func followClock() {
        if serviceInstalled && self[.screenAod] != 0 { set(Self.clockForm) }
    }

    var energyNow: EnergyMode { onAdapter ? energyAdapter : energyBattery }

    subscript(key: Key) -> Int { values[key] ?? key.stock }

    func refresh() {
        serviceInstalled = Self.daemonInstalled()
        if serviceInstalled { installError = nil }
        modesAvailable = bridge.readPowerMode() >= 0
        onAdapter = bridge.readOnAdapter()
        energyBattery = EnergyMode(rawValue: Int(bridge.readEnergyMode(forAdapter: false))) ?? .stock
        energyAdapter = EnergyMode(rawValue: Int(bridge.readEnergyMode(forAdapter: true))) ?? .stock
        let read = OPDTunePolicy.readSettingsFile(at: Self.dir + "/settings")
        if read != values { values = read }
    }

    func refreshLive() {
        if serviceInstalled != Self.daemonInstalled() { refresh() }
        bridge.sampleNowIncludeSubsystems(false)
        guard let now = bridge.latestSample, now.kernelAvailable else { return }
        let gpu = now.gpuBusyPct == 0 ? OPDL10n.s(en: "Idle", zh: "空闲") : "\(now.gpuMhz) MHz"
        live = OPDL10n.s(
            en: String(format: "Perf %.2f GHz · Prime %.2f GHz · GPU %@ · SoC %.0f °C · Battery %.0f °C", Double(now.cpuPerfMhz) / 1000, Double(now.cpuPrimeMhz) / 1000, gpu, now.tsensMaxC, now.batTempC),
            zh: String(format: "中核 %.2f GHz · 大核 %.2f GHz · GPU %@ · 芯片 %.0f °C · 电池 %.0f °C", Double(now.cpuPerfMhz) / 1000, Double(now.cpuPrimeMhz) / 1000, gpu, now.tsensMaxC, now.batTempC)
        )
    }

    private nonisolated static func runAdminInstall(appleScript: String) throws -> (status: Int32, stderr: String) {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        proc.arguments = ["-e", appleScript]
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe

        let group = DispatchGroup()
        let lock = NSLock()
        var stderrData = Data()

        try proc.run()
        group.enter()
        DispatchQueue.global(qos: .utility).async {
            _ = outPipe.fileHandleForReading.readDataToEndOfFile()
            group.leave()
        }
        group.enter()
        DispatchQueue.global(qos: .utility).async {
            let data = errPipe.fileHandleForReading.readDataToEndOfFile()
            lock.lock()
            stderrData = data
            lock.unlock()
            group.leave()
        }
        proc.waitUntilExit()
        group.wait()

        lock.lock()
        let errText = String(data: stderrData, encoding: .utf8) ?? ""
        lock.unlock()
        return (proc.terminationStatus, errText.trimmingCharacters(in: .whitespacesAndNewlines))
    }

    func installService() {
        guard !installingService else { return }
        guard let paths = Self.bundledDaemonPaths() else {
            installError = OPDL10n.s(
                en: "Built-in opd-tuned helper not found inside OPDTouchControl.app. Please update OPDTouchControl.app first.",
                zh: "未在应用包内找到内置 opd-tuned 组件，请先更新新版 OPDTouchControl.app。"
            )
            return
        }
        installingService = true
        installError = nil

        let escapedInstaller = paths.installer.replacingOccurrences(of: "'", with: "'\\''")
        let escapedBin = paths.bin.replacingOccurrences(of: "'", with: "'\\''")
        let shellCmd = "/bin/sh '\(escapedInstaller)' install '\(escapedBin)'"
        let appleScript = "do shell script \"\(shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        Task.detached(priority: .userInitiated) {
            do {
                let res = try Self.runAdminInstall(appleScript: appleScript)
                if res.status == 0 {
                    try? await Task.sleep(nanoseconds: 350_000_000)
                    await MainActor.run {
                        self.installingService = false
                        self.refresh()
                        self.refreshLive()
                        if !self.serviceInstalled {
                            self.installError = OPDL10n.s(
                                en: "Installer finished, but opd-tuned plist or settings directory is not writable.",
                                zh: "安装命令已返回，但未检测到生效的 opd-tuned 配置或可写目录。"
                            )
                        }
                    }
                } else {
                    let canceled = res.stderr.contains("(-128)") || res.stderr.localizedCaseInsensitiveContains("User canceled") || res.stderr.contains("用户已取消")
                    await MainActor.run {
                        self.installingService = false
                        self.installError = canceled
                            ? nil
                            : OPDL10n.s(en: "Failed to install opd-tuned: \(res.stderr)", zh: "安装 opd-tuned 失败：\(res.stderr)")
                        self.refresh()
                    }
                }
            } catch {
                await MainActor.run {
                    self.installingService = false
                    self.installError = OPDL10n.s(
                        en: "Failed to start privilege escalation installer: \(error.localizedDescription)",
                        zh: "启动提权安装失败：\(error.localizedDescription)"
                    )
                }
            }
        }
    }

    func set(_ key: Key, _ value: Int) {
        set(key == .screenAod && value != 0 ? [key: value].merging(Self.clockForm) { $1 } : [key: value])
    }

    func set(_ updates: [Key: Int]) {
        let next = OPDTunePolicy.applyUpdates(updates, to: values)
        guard next != values else { return }
        values = next
        write()
    }

    func resetAll() {
        values = [:]
        write()
        energyBattery = .stock
        sendEnergy(0x120)   // both in one: the state belongs to the name, a second one would replace the first
        energyAdapter = .stock
    }

    func setEnergy(_ mode: EnergyMode, adapter: Bool) {
        if adapter { energyAdapter = mode } else { energyBattery = mode }
        sendEnergy(UInt64(0x100 | (adapter ? 0x10 : 0) | mode.rawValue))
    }

    private func sendEnergy(_ state: UInt64) {
        var token: Int32 = 0
        guard notify_register_check("org.unixnu.opd.energy", &token) == NOTIFY_STATUS_OK else { return }
        notify_set_state(token, state)
        notify_post("org.unixnu.opd.energy")
        // The state must still be there when opd-tuned looks.
        DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
            notify_cancel(token)
            self?.refresh()
        }
    }

    private func write() {
        let text = OPDTunePolicy.serializeSettings(values)
        do {
            try text.write(toFile: Self.dir + "/settings", atomically: true, encoding: .utf8)
            notify_post("org.unixnu.opd.tune")
        } catch {
            refresh()   // show what is really in force
        }
    }
}

// MARK: - Page

@available(macOS 26.0, *)
struct OPDTuneSettingsView: View {
    @ObservedObject private var tune = OPDTuneStore.shared
    @State private var hotKey: OPDTuneStore.Key?
    @State private var hotValue = 0

    /// Hotter than the stock system ever gets: only after the question.
    private func isHot(_ key: OPDTuneStore.Key, _ value: Int) -> Bool {
        OPDTunePolicy.isHot(key, value)
    }
    private func number(_ key: OPDTuneStore.Key) -> Binding<Int> {
        let current: () -> Int = { key == .cpuTemp ? OPDTunePolicy.effectiveCpuTemp(from: tune.values) : tune[key] }
        return Binding(get: current, set: {
            guard $0 != current() else { return }
            if isHot(key, $0) { hotValue = $0; hotKey = key } else { tune.set(key, $0) }
        })
    }
    private func energy(adapter: Bool) -> Binding<OPDTuneStore.EnergyMode> {
        Binding(get: { adapter ? tune.energyAdapter : tune.energyBattery }, set: { tune.setEnergy($0, adapter: adapter) })
    }
    private func choice(_ title: String, _ key: OPDTuneStore.Key, zero: String, _ values: [Int], _ name: @escaping (Int) -> String) -> some View {
        Picker(title, selection: number(key)) {
            Text(zero).tag(0)
            ForEach(values, id: \.self) { Text(name($0)).tag($0) }
        }
    }
    private func ghz(_ v: Int) -> String { String(format: "%.1f GHz", Double(v) / 1000) }
    private func mhz(_ v: Int) -> String { "\(v) MHz" }
    private func celsius(_ v: Int) -> String { "\(v) °C" }
    private func clockLight(_ v: Int) -> String {
        v == 1 ? OPDL10n.s(en: "Dim", zh: "暗") : v == 2 ? OPDL10n.s(en: "Bright", zh: "亮") : OPDL10n.s(en: "By ambient light", zh: "随环境光")
    }
    /// Minutes since midnight as a time of today. Both ends the same would mean all day.
    private func hour(_ key: OPDTuneStore.Key, not other: OPDTuneStore.Key) -> Binding<Date> {
        Binding(
            get: { Calendar.current.date(bySettingHour: tune[key] / 60, minute: tune[key] % 60, second: 0, of: Date()) ?? Date() },
            set: {
                let at = Calendar.current.dateComponents([.hour, .minute], from: $0)
                let minute = (at.hour ?? 0) * 60 + (at.minute ?? 0)
                if minute != tune[other] { tune.set(key, minute) }
            })
    }
    private func note(_ text: String) -> some View {
        Text(text).font(.caption).foregroundStyle(.secondary)
    }

    var body: some View {
        Form {
            if !tune.serviceInstalled {
                Section {
                    HStack(alignment: .center, spacing: 12) {
                        Label(
                            OPDL10n.s(
                                en: "Background service opd-tuned is not installed; settings below are read-only.",
                                zh: "后台服务 opd-tuned 没有安装，下面的设置暂时不能修改。"
                            ),
                            systemImage: "exclamationmark.triangle"
                        )
                        .foregroundStyle(.orange)
                        Spacer(minLength: 8)
                        if tune.installingService {
                            ProgressView()
                                .controlSize(.small)
                        } else if tune.canInstallBundledService {
                            Button(OPDL10n.s(en: "Install Service", zh: "一键安装后台服务")) {
                                tune.installService()
                            }
                            .buttonStyle(.borderedProminent)
                            .tint(.orange)
                        }
                    }
                    if let err = tune.installError, !err.isEmpty {
                        Text(err)
                            .font(.caption)
                            .foregroundStyle(.red)
                    }
                }
            }

            Section(OPDL10n.s(en: "Performance Mode", zh: "性能模式")) {
                ForEach([false, true], id: \.self) { adapter in
                    Picker(adapter ? OPDL10n.s(en: "On Power Adapter", zh: "接电源时") : OPDL10n.s(en: "On Battery", zh: "用电池时"), selection: energy(adapter: adapter)) {
                        ForEach(OPDTuneStore.EnergyMode.allCases) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.segmented)
                }
                note(OPDL10n.s(en: "Current: \(tune.energyNow.title). \(tune.energyNow.detail)", zh: "现在：\(tune.energyNow.title)。\(tune.energyNow.detail)"))
                if !tune.live.isEmpty { note(tune.live).monospacedDigit() }
                note(OPDL10n.s(
                    en: "Shares the same switch as System Settings → Battery → Energy Mode: Low Power = Power Saver, Automatic = Stock, High Power = Full Speed. Chip thermal protection stays active in every mode.",
                    zh: "和「系统设置 → 电池 → 能耗模式」是同一个开关：低功耗 = 省电，自动 = 原厂，高性能 = 满血。每一档都保留芯片过热保护。"
                ))
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)

            Section(OPDL10n.s(en: "CPU Customization", zh: "处理器自定义")) {
                choice(OPDL10n.s(en: "Prime cores max clock (2 cores)", zh: "大核最高频率（2 个）"), .cpuMaxPrime, zero: OPDL10n.s(en: "Follow mode (3.80 GHz)", zh: "跟随模式（3.80 GHz）"), [3436, 3000, 2600, 2200, 1800, 1400], ghz)
                choice(OPDL10n.s(en: "Perf cores max clock (6 cores)", zh: "中核最高频率（6 个）"), .cpuMaxMiddle, zero: OPDL10n.s(en: "Follow mode (3.32 GHz)", zh: "跟随模式（3.32 GHz）"), [2900, 2600, 2300, 2000, 1700, 1400], ghz)
                choice(OPDL10n.s(en: "Screen-on minimum clock", zh: "亮屏时最低频率"), .cpuMin, zero: OPDL10n.s(en: "Auto", zh: "自动"), [1000, 1300, 1600, 2000, 2400], ghz)
                choice(OPDL10n.s(en: "Stock mode full-speed hold time", zh: "「原厂」档全速能保持多久"), .cpuHoldMs, zero: OPDL10n.s(en: "Same as Android (~0.5 s)", zh: "和安卓一样（约半秒）"), [5000, 30000, 60000, 180_000, 600_000]) {
                    $0 < 60000
                        ? OPDL10n.s(en: "\($0 / 1000) s", zh: "\($0 / 1000) 秒")
                        : OPDL10n.s(en: "\($0 / 60000) min", zh: "\($0 / 60000) 分钟")
                }
                choice(OPDL10n.s(en: "Stock mode post-hold clock", zh: "「原厂」档之后保持的频率"), .cpuHold, zero: OPDL10n.s(en: "Same as Android (2.2–2.4 GHz)", zh: "和安卓一样（2.2–2.4 GHz）"), [2000, 2600, 2900, 3200], ghz)
                choice(OPDL10n.s(en: "Ramp aggressiveness", zh: "升频积极度"), .cpuRamp, zero: OPDL10n.s(en: "Default", zh: "默认"), [110, 125, 160]) {
                    $0 == 110
                        ? OPDL10n.s(en: "Power Saver", zh: "省电")
                        : ($0 == 125 ? OPDL10n.s(en: "Smooth", zh: "平缓") : OPDL10n.s(en: "Aggressive", zh: "激进"))
                }
                choice(OPDL10n.s(en: "Background tasks max clock", zh: "后台任务最高频率"), .cpuBackground, zero: OPDL10n.s(en: "Default (1.8 GHz)", zh: "默认（1.8 GHz）"), [1200, 2400, 1]) {
                    $0 == 1 ? OPDL10n.s(en: "Unlimited", zh: "不限制") : ghz($0)
                }
                Toggle(OPDL10n.s(en: "Prefer prime cores for heavy apps", zh: "重负载程序优先用大核"), isOn: Binding(get: { tune[.cpuBusyMiddle] == 0 }, set: { tune.set(.cpuBusyMiddle, $0 ? 0 : 1) }))
                Toggle(OPDL10n.s(en: "Throttle by average die temperature", zh: "按平均温度控频"), isOn: Binding(get: { tune[.cpuAhead] == 1 }, set: { tune.set(.cpuAhead, $0 ? 1 : 0) }))
                Toggle(OPDL10n.s(en: "Allow higher clocks during screen-off work", zh: "息屏后干活不降到最低"), isOn: Binding(get: { tune[.cpuDark] == 1 }, set: { tune.set(.cpuDark, $0 ? 1 : 0) }))
                note(OPDL10n.s(
                    en: "Off: max 1.2 GHz with screen off. On: allows 2.0 / 2.5 GHz after 0.3 s sustained load, matching Android; battery impact not yet measured.",
                    zh: "关：息屏后最高 1.2 GHz。开：持续满载 0.3 秒后可到 2.0 / 2.5 GHz，和安卓息屏时一样；耗电还没有测过。"
                ))
                note(OPDL10n.s(
                    en: "Additional limits layered on top of the active performance mode; applied immediately.",
                    zh: "在当前性能模式之上再加的限制，立即生效。"
                ))
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)

            Section(OPDL10n.s(en: "Thermal Protection", zh: "温度保护")) {
                choice(OPDL10n.s(en: "Die throttle start temperature", zh: "开始降频的芯片温度"), .cpuTemp, zero: OPDL10n.s(en: "Follow mode (86 / Full Speed 93 °C)", zh: "跟随模式（86 / 满血 93 °C）"), OPDTunePolicy.cpuTempChoices(wall: tune[.cpuWall]), celsius)
                choice(OPDL10n.s(en: "Hardware die thermal wall", zh: "芯片硬件温度墙"), .cpuWall, zero: OPDL10n.s(en: "Stock (95 °C)", zh: "原厂（95 °C）"), [80, 85, 90, 100, 105], celsius)
                choice(OPDL10n.s(en: "Emergency shutdown temperature", zh: "过热关机温度"), .cpuOff, zero: OPDL10n.s(en: "Default (120 °C)", zh: "默认（120 °C）"), [110, 115, 125], celsius)
                if let stale = OPDTunePolicy.staleCpuTemp(from: tune.values) {
                    HStack(spacing: 8) {
                        note(OPDL10n.s(
                            en: "Saved cpu.temp = \(stale) °C is outside the kernel's allowed range (60–\(OPDTunePolicy.dieLimitMaxC(wall: tune[.cpuWall])) °C for the current wall) and is rejected or ignored.",
                            zh: "已保存的降频温度 \(stale) °C 超出内核允许范围（当前温度墙下为 60–\(OPDTunePolicy.dieLimitMaxC(wall: tune[.cpuWall])) °C），内核不会采纳。"
                        ))
                        Button(OPDL10n.s(en: "Clear", zh: "清除")) {
                            tune.set(.cpuTemp, 0)
                        }
                        .controlSize(.small)
                    }
                }
                note(OPDL10n.s(
                    en: "Stock: Android uses a 95 °C wall, and SoC firmware accepts at most 105 °C. Raise the hardware wall first to set throttle temperature above 93 °C.",
                    zh: "原厂：安卓用 95 °C 温度墙，芯片固件最高只接受 105 °C。先调高温度墙，降频温度才能超过 93 °C。"
                ))
                choice(OPDL10n.s(en: "Chassis thermal throttle delay", zh: "机身多热才降频"), .caseMore, zero: OPDL10n.s(en: "Follow mode (~39 / Full Speed 45 °C)", zh: "跟随模式（约 39 / 满血 45 °C 起）"), [1, 2, 3, 4, 5]) {
                    OPDL10n.s(en: "+\($0) °C later", zh: "再晚 \($0) °C")
                }
                if OPDTunePolicy.isEffectiveAboveStock(tune.values) {
                    Label(OPDL10n.s(en: "Running above stock thermal limits.", zh: "正在使用高于原厂的温度。"), systemImage: "exclamationmark.triangle").font(.caption).foregroundStyle(.orange)
                }
                note(OPDL10n.s(
                    en: "Chassis temperature affects CPU only and never relaxes charging current limits. Full Speed +5 °C delays throttling to ~50 °C (~11 °C above Stock).",
                    zh: "机身温度这一项只管处理器，不会放宽充电的限流。满血档再晚 5 °C，要到约 50 °C 才开始降频，比原厂档晚约 11 °C。"
                ))
                note(OPDL10n.s(
                    en: "Non-modifiable hardware safeguards: SoC cuts power at 130 °C; system shuts down if battery reaches 70 °C (checked every ~5 s while governor runs).",
                    zh: "不能修改：芯片传感器在 130 °C 切断电源；电池到 70 °C 时系统关机（调速程序运行时约每 5 秒检查一次）。"
                ))
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)
            .alert(OPDL10n.s(en: "Above Stock Thermal Limit", zh: "温度会高于原厂"), isPresented: Binding(get: { hotKey != nil }, set: { if !$0 { hotKey = nil } }), presenting: hotKey) { key in
                Button(OPDL10n.s(en: "I Understand, Continue", zh: "我了解风险，继续"), role: .destructive) { tune.set(key, hotValue) }
                Button(OPDL10n.s(en: "Cancel", zh: "取消"), role: .cancel) {}
            } message: { key in
                let base = OPDL10n.s(
                    en: "Recommended only with external cooling.\n\n· Chassis may become too hot to hold comfortably\n· Accelerated silicon & battery wear, risk of battery swelling\n· Sudden thermal shutdown can lose unsaved work\n\nAvoid sustained load while charging, covered, or unattended. You can reset to stock anytime here.",
                    zh: "只建议在有额外散热时使用。\n\n· 机身会烫到不能久握\n· 芯片和电池老化更快，电池可能鼓包\n· 突然关机会丢失没保存的内容\n\n不要在充电、盖着或无人看管时满载。随时可以在这里改回原厂值。"
                )
                guard key == .cpuWall else { return Text(base) }
                if let stale = OPDTunePolicy.staleCpuTemp(from: tune.values) {
                    return Text(base + OPDL10n.s(
                        en: "\n\nNote: your previously saved die throttle temperature (\(stale) °C) is currently inactive and will be cleared to Follow mode to prevent unexpected activation.",
                        zh: "\n\n说明：之前保存的降频温度（\(stale) °C）当前未生效，确认后会清除为跟随模式以免意外重新激活。"
                    ))
                }
                if tune[.cpuTemp] > OPDTunePolicy.dieLimitMaxC(wall: hotValue) {
                    return Text(base + OPDL10n.s(
                        en: "\n\nNote: your current die throttle temperature (\(tune[.cpuTemp]) °C) exceeds the new wall limit and will be reset to Follow mode.",
                        zh: "\n\n说明：当前的降频温度（\(tune[.cpuTemp]) °C）超过新温度墙上限，确认后会同时恢复为跟随模式。"
                    ))
                }
                return Text(base)
            }

            Section(OPDL10n.s(en: "Graphics & Memory", zh: "图形与内存")) {
                choice(OPDL10n.s(en: "GPU max clock", zh: "GPU 最高频率"), .gpuMax, zero: OPDL10n.s(en: "Unlimited (1225 MHz)", zh: "不限制（1225 MHz）"), [1150, 1075, 1025, 975, 925, 891, 826, 795, 732, 646, 500, 403], mhz)
                choice(OPDL10n.s(en: "GPU active min clock", zh: "GPU 工作时最低频率"), .gpuMin, zero: OPDL10n.s(en: "Auto", zh: "自动"), [403, 500, 646, 826, 975, 1225], mhz)
                choice(OPDL10n.s(en: "GPU throttle start temperature", zh: "GPU 开始降频的温度"), .gpuTemp, zero: OPDL10n.s(en: "Follow mode (86 / Full Speed 98 °C)", zh: "跟随模式（86 / 满血 98 °C）"), [65, 70, 75, 80, 86, 92, 98], celsius)
                choice(OPDL10n.s(en: "Memory clock during GPU load", zh: "GPU 工作时的内存频率"), .gpuMemory, zero: OPDL10n.s(en: "Follow mode (lower in Power Saver)", zh: "跟随模式（省电档低一些）"), [1, 2]) {
                    $0 == 1
                        ? OPDL10n.s(en: "Lower (~0.7 W saved at full load, ~1% slower)", zh: "低一些（满载省约 0.7 W，慢约 1 %）")
                        : OPDL10n.s(en: "Same as Android", zh: "和安卓一样")
                }
                Picker(OPDL10n.s(en: "Memory clock", zh: "内存频率"), selection: Binding(get: { tune[.memoryAuto] == 0 ? 2 : tune[.memoryHigh] }, set: {
                    tune.set([.memoryAuto: $0 == 2 ? 0 : 1, .memoryHigh: $0 == 1 ? 1 : 0])
                })) {
                    Text(OPDL10n.s(en: "Scale with load", zh: "随负载升降")).tag(0)
                    Text(OPDL10n.s(en: "Lock max while screen on", zh: "亮屏时锁最高")).tag(1)
                    Text(OPDL10n.s(en: "Lock min (power saver)", zh: "锁最低（省电）")).tag(2)
                }
            }
            .disabled(!tune.serviceInstalled)

            OPDHotspotSection()
            Section(OPDL10n.s(en: "Monitoring Apps", zh: "监测软件")) {
                Toggle(OPDL10n.s(en: "Let apps read temperature, current and voltage", zh: "让软件读到温度、电流和电压"), isOn: Binding(get: { tune[.sensorsSystem] == 1 }, set: { tune.set(.sensorsSystem, $0 ? 1 : 0) }))
                note(OPDL10n.s(
                    en: "Apps such as Stats see the CPU, GPU, battery and chassis sensors, as on a Mac. In Stats, turn on HID sensors and restart it. Nothing is measured for it: an app gets what the drivers know, at most once per second.",
                    zh: "Stats 等软件会看到处理器、GPU、电池和机身的传感器，和在 Mac 上一样。在 Stats 里要先打开 HID 传感器，再重启它。不会为此多测一次：软件来读时，给它驱动已有的数值，最多每秒更新一次。"
                ))
            }
            .disabled(!tune.serviceInstalled)

            Section(OPDL10n.s(en: "Touch", zh: "触控")) {
                Picker(OPDL10n.s(en: "Tap screen to wake", zh: "息屏点击唤醒"), selection: Binding(get: { tune[.touchWake] }, set: { tune.set(.touchWake, $0) })) {
                    Text(OPDL10n.s(en: "Off", zh: "关闭")).tag(0)
                    Text(OPDL10n.s(en: "Double-tap (default)", zh: "双击唤醒（默认）")).tag(1)
                    Text(OPDL10n.s(en: "Single-tap", zh: "单击唤醒")).tag(2)
                }
                note(OPDL10n.s(
                    en: "While the screen is off or the tablet is asleep, the touch chip waits for the chosen tap gesture (automatically suppressed when the magnetic cover is closed). You still have to unlock after waking.",
                    zh: "息屏和深度睡眠时，触控芯片仅等待选定的点击手势（合上磁吸保护套时自动屏蔽防误触）。唤醒后仍需解锁。"
                ))
            }
            .disabled(!tune.serviceInstalled)

            Section(OPDL10n.s(en: "Clock on the Dark Screen", zh: "息屏时钟")) {
                choice(OPDL10n.s(en: "Always-on display", zh: "息屏显示"), .screenAod, zero: OPDL10n.s(en: "Off", zh: "关闭"), [1, 2, 3], clockLight)
                note(OPDL10n.s(
                    en: "Shows the time and date after the screen turns off; uses more power. Not shown with the cover closed, with an external display connected, or below 10% battery without a charger. \"By ambient light\" picks dim or bright when the screen turns off and needs automatic brightness.",
                    zh: "熄屏后显示时间和日期，会多耗电。合上皮套、接着外接屏，或电量低于 10 % 又没接电源时不显示。「随环境光」在熄屏的那一刻选暗或亮，需要打开自动亮度。"
                ))
                Group {
                    Picker(OPDL10n.s(en: "Clock style", zh: "时钟样式"), selection: Binding(get: { tune[.screenAodStyle] == 2 ? 2 : 0 }, set: { tune.set(.screenAodStyle, $0) })) {
                        Text(OPDL10n.s(en: "One large line (like iPad)", zh: "一行大字（类似 iPad）")).tag(0)
                        Text(OPDL10n.s(en: "Hours above minutes (like Android)", zh: "时、分上下两行（类似安卓）")).tag(2)
                    }
                    Toggle(OPDL10n.s(en: "Keep showing during sleep (experimental)", zh: "睡眠时也显示（试验）"), isOn: Binding(
                        get: { tune[.screenAodSleep] == 1 }, set: { tune.set(.screenAodSleep, $0 ? 1 : 0) }))
                    note(OPDL10n.s(
                        en: "Off: the clock goes dark when the tablet falls asleep; on battery that is soon after the screen turns off. On: it stays until you wake the tablet and drains the battery noticeably faster.",
                        zh: "关：平板睡着后时钟就熄灭；用电池时，熄屏后不久就会睡着。开：一直显示到唤醒为止，耗电明显变快。"
                    ))
                    Toggle(OPDL10n.s(en: "Only at certain hours", zh: "只在部分时间显示"), isOn: Binding(
                        get: { tune[.screenAodFrom] != tune[.screenAodTo] },
                        set: { tune.set([.screenAodFrom: $0 ? 420 : 0, .screenAodTo: $0 ? 1380 : 0]) }))
                    if tune[.screenAodFrom] != tune[.screenAodTo] {
                        DatePicker(OPDL10n.s(en: "Show from", zh: "开始显示"), selection: hour(.screenAodFrom, not: .screenAodTo), displayedComponents: .hourAndMinute)
                        DatePicker(OPDL10n.s(en: "Hide from", zh: "停止显示"), selection: hour(.screenAodTo, not: .screenAodFrom), displayedComponents: .hourAndMinute)
                    }
                }
                .disabled(tune[.screenAod] == 0)
                note(OPDL10n.s(
                    en: "\"One large line\" shows the battery level only while charging or at 20% or less; \"Hours above minutes\" always shows it. If the screen turns off outside the chosen hours, the clock appears the next time it turns off within them.",
                    zh: "「一行大字」只在充电或电量不高于 20 % 时显示电量，「上下两行」一直显示。如果熄屏时不在所选时间内，要等到时间内再次熄屏才会出现时钟。"
                ))
            }
            .disabled(!tune.serviceInstalled)

            Section(OPDL10n.s(en: "Wi-Fi", zh: "Wi-Fi")) {
                Toggle(OPDL10n.s(en: "Stay connected when the router changes its channel", zh: "路由器换信道时保持连接"), isOn: Binding(get: { tune[.wifiFollow] == 1 }, set: { tune.set(.wifiFollow, $0 ? 1 : 0) }))
            }
            .disabled(!tune.serviceInstalled)

            Section {
                Button(OPDL10n.s(en: "Reset All to Stock Defaults", zh: "全部恢复原厂默认")) { tune.resetAll() }
                    .disabled(!tune.serviceInstalled)
            }
        }
        .formStyle(.grouped)
        .onAppear { tune.refresh(); tune.refreshLive(); OPDHotspotStore.shared.refresh() }
        .onDisappear { OPDHotspotStore.shared.forget() }
        .onReceive(Timer.publish(every: 1.5, on: .main, in: .common).autoconnect()) { _ in tune.refreshLive() }
    }
}

// MARK: - Quick switches of the menu bar panel

@available(macOS 26.0, *)
struct OPDTuneQuickCard: View {
    @ObservedObject private var tune = OPDTuneStore.shared
    @ObservedObject private var hotspot = OPDHotspotStore.shared
    let tint: Color

    var body: some View {
        VStack(spacing: 6) {
            row(OPDL10n.s(en: "Power", zh: "性能"), symbol: "speedometer", note: tune.onAdapter ? OPDL10n.s(en: "Adapter", zh: "接电源") : OPDL10n.s(en: "Battery", zh: "用电池"), choices: OPDTuneStore.EnergyMode.allCases.map { ($0.title, $0.rawValue) },
                current: tune.energyNow.rawValue, usable: tune.serviceInstalled && tune.modesAvailable) {
                if let mode = OPDTuneStore.EnergyMode(rawValue: $0) { tune.setEnergy(mode, adapter: tune.onAdapter) }
            }
            if hotspot.installed {
                row(OPDL10n.s(en: "Hotspot", zh: "热点"), symbol: "personalhotspot", note: hotspot.hint, choices: [(OPDL10n.s(en: "Off", zh: "关"), 0), (OPDL10n.s(en: "On", zh: "开"), 1)],
                    current: hotspot.status.on ? 1 : 0, usable: !hotspot.busy) { hotspot.turn($0 == 1) }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(tint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .onAppear { tune.refresh(); hotspot.refresh() }
    }

    private func row(_ title: String, symbol: String, note: String?, choices: [(String, Int)], current: Int, usable: Bool,
                     pick: @escaping (Int) -> Void) -> some View {
        HStack(spacing: 6) {
            Image(systemName: symbol)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(.white.opacity(0.85))
                .frame(width: 16)
            Text(title)
                .font(.system(size: 10.5, weight: .semibold))
                .foregroundStyle(.white.opacity(0.92))
            if let note {
                Text(note)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.62))
            }
            Spacer(minLength: 4)
            HStack(spacing: 3) {
                ForEach(choices, id: \.1) { choice in
                    let selected = choice.1 == current
                    Button { pick(choice.1) } label: {
                        Text(choice.0)
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(selected ? 1 : 0.8))
                            .frame(minWidth: 40, minHeight: 24)
                            .background(selected ? Color.accentColor.opacity(0.9) : Color.white.opacity(0.14), in: Capsule())
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                }
            }
            .disabled(!usable)
            .opacity(usable ? 1 : 0.45)
        }
    }
}
