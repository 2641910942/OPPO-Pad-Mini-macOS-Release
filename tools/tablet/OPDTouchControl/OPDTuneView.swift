// SPDX-License-Identifier: BSD-2-Clause-Patent
// The tablet's hardware settings: the page "性能与硬件" of the main window and the quick switches in the menu bar panel.
//
// Nothing here touches the hardware. The energy mode belongs to macOS (System Settings > Battery); everything else is a line in the settings file of
// opd-tuned (../opd-tuned/opd-settings.h), which sets it now and after every restart. Without opd-tuned the page says so and stays grey.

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
            case .saver: return "省电"
            case .stock: return "原厂"
            case .free:  return "满血"
            }
        }
        var detail: String {
            switch self {
            case .saver: return "处理器最高约 1.9 GHz，GPU 最高 826 MHz，后台程序不占大核。发热最低。"
            case .stock: return "和安卓一样：短时间全速，持续满载约半秒后回落到 2.2–2.4 GHz；点一下屏幕立刻恢复全速。"
            case .free:  return "一直全速（最高 3.8 GHz），只在芯片接近 90 °C 或机身过热时才降。更快，也更热、更费电。"
            }
        }
    }

    /// What the settings file may hold, with the value the driver starts with.
    enum Key: String, CaseIterable {
        case cpuMaxMiddle = "cpu.max0", cpuMaxPrime = "cpu.max1", cpuMin = "cpu.min", cpuHold = "cpu.hold", cpuHoldMs = "cpu.holdms"
        case cpuWall = "cpu.wall", cpuTemp = "cpu.temp", cpuOff = "cpu.off", cpuAhead = "cpu.ahead", caseMore = "case.more", cpuRamp = "cpu.ramp", cpuBackground = "cpu.bg", cpuBusyMiddle = "cpu.busymid", cpuDark = "cpu.dark"
        case gpuMax = "gpu.max", gpuMin = "gpu.min", gpuTemp = "gpu.temp", gpuMemory = "gpu.mem", memoryAuto = "memory.auto", memoryHigh = "memory.high"

        var stock: Int {
            switch self {
            case .memoryAuto, .cpuAhead, .cpuDark: return 1
            default: return 0
            }
        }
    }

    @Published private(set) var values: [Key: Int] = [:]
    @Published private(set) var energyBattery: EnergyMode = .stock
    @Published private(set) var energyAdapter: EnergyMode = .stock
    @Published private(set) var onAdapter = false
    @Published private(set) var serviceInstalled = false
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
    private var tokens: [Int32] = []

    private init() {
        for name in ["com.apple.system.lowpowermode", "com.apple.system.highpowermode", "com.apple.system.powersources.source"] {
            var token: Int32 = 0
            if notify_register_dispatch(name, &token, DispatchQueue.main, { [weak self] _ in
                Task { @MainActor [weak self] in self?.refresh() }
            }) == NOTIFY_STATUS_OK { tokens.append(token) }
        }
        refresh()
    }

    var energyNow: EnergyMode { onAdapter ? energyAdapter : energyBattery }

    subscript(key: Key) -> Int { values[key] ?? key.stock }

    func refresh() {
        serviceInstalled = Self.daemonInstalled()
        modesAvailable = bridge.readPowerMode() >= 0
        onAdapter = bridge.readOnAdapter()
        energyBattery = EnergyMode(rawValue: Int(bridge.readEnergyMode(forAdapter: false))) ?? .stock
        energyAdapter = EnergyMode(rawValue: Int(bridge.readEnergyMode(forAdapter: true))) ?? .stock
        var read: [Key: Int] = [:]
        if let text = try? String(contentsOfFile: Self.dir + "/settings", encoding: .utf8) {
            for line in text.split(separator: "\n") {
                let word = line.split(separator: " ")
                if word.count == 2, let key = Key(rawValue: String(word[0])), let value = Int(word[1]) { read[key] = value }
            }
        }
        if read != values { values = read }
    }

    func refreshLive() {
        if serviceInstalled != Self.daemonInstalled() { refresh() }
        bridge.sampleNowIncludeSubsystems(false)
        guard let now = bridge.latestSample, now.kernelAvailable else { return }
        let gpu = now.gpuBusyPct == 0 ? "空闲" : "\(now.gpuMhz) MHz"
        live = String(format: "中核 %.2f GHz · 大核 %.2f GHz · GPU %@ · 芯片 %.0f °C · 电池 %.0f °C", Double(now.cpuPerfMhz) / 1000, Double(now.cpuPrimeMhz) / 1000, gpu,
                      now.tsensMaxC, now.batTempC)
    }

    func set(_ key: Key, _ value: Int) {
        guard self[key] != value else { return }
        values[key] = value == key.stock ? nil : value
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
        let text = Key.allCases.compactMap { key in values[key].map { "\(key.rawValue) \($0)\n" } }.joined()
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
        switch key {
        case .cpuWall: return value > 95
        case .cpuTemp: return value > 93
        case .gpuTemp: return value > 90   // where Android's GPU slows itself down
        case .cpuOff:  return value > 120
        case .caseMore: return value > 0
        default: return false
        }
    }
    private func number(_ key: OPDTuneStore.Key) -> Binding<Int> {
        Binding(get: { tune[key] }, set: {
            guard $0 != tune[key] else { return }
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
    /// The driver takes no higher value: the last step down comes before the limiter in hardware.
    private func dieLimit(_ wall: Int) -> Int { wall >= 97 ? wall - 4 : 93 }
    private func note(_ text: String) -> some View {
        Text(text).font(.caption).foregroundStyle(.secondary)
    }

    var body: some View {
        Form {
            if !tune.serviceInstalled {
                Section {
                    Label("后台服务 opd-tuned 没有安装，下面的设置暂时不能修改。", systemImage: "exclamationmark.triangle")
                        .foregroundStyle(.orange)
                }
            }

            Section("性能模式") {
                ForEach([false, true], id: \.self) { adapter in
                    Picker(adapter ? "接电源时" : "用电池时", selection: energy(adapter: adapter)) {
                        ForEach(OPDTuneStore.EnergyMode.allCases) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.segmented)
                }
                note("现在：\(tune.energyNow.title)。\(tune.energyNow.detail)")
                if !tune.live.isEmpty { note(tune.live).monospacedDigit() }
                note("和「系统设置 → 电池 → 能耗模式」是同一个开关：低功耗 = 省电，自动 = 原厂，高性能 = 满血。每一档都保留芯片过热保护。")
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)

            Section("处理器自定义") {
                choice("大核最高频率（2 个）", .cpuMaxPrime, zero: "跟随模式（3.80 GHz）", [3436, 3000, 2600, 2200, 1800, 1400], ghz)
                choice("中核最高频率（6 个）", .cpuMaxMiddle, zero: "跟随模式（3.32 GHz）", [2900, 2600, 2300, 2000, 1700, 1400], ghz)
                choice("亮屏时最低频率", .cpuMin, zero: "自动", [1000, 1300, 1600, 2000, 2400], ghz)
                choice("「原厂」档全速能保持多久", .cpuHoldMs, zero: "和安卓一样（约半秒）", [5000, 30000, 60000, 180_000, 600_000]) { $0 < 60000 ? "\($0 / 1000) 秒" : "\($0 / 60000) 分钟" }
                choice("「原厂」档之后保持的频率", .cpuHold, zero: "和安卓一样（2.2–2.4 GHz）", [2000, 2600, 2900, 3200], ghz)
                choice("升频积极度", .cpuRamp, zero: "默认", [110, 125, 160]) { $0 == 110 ? "省电" : $0 == 125 ? "平缓" : "激进" }
                choice("后台任务最高频率", .cpuBackground, zero: "默认（1.8 GHz）", [1200, 2400, 1]) { $0 == 1 ? "不限制" : ghz($0) }
                Toggle("重负载程序优先用大核", isOn: Binding(get: { tune[.cpuBusyMiddle] == 0 }, set: { tune.set(.cpuBusyMiddle, $0 ? 0 : 1) }))
                Toggle("按平均温度控频", isOn: Binding(get: { tune[.cpuAhead] == 1 }, set: { tune.set(.cpuAhead, $0 ? 1 : 0) }))
                Toggle("息屏后干活不降到最低", isOn: Binding(get: { tune[.cpuDark] == 1 }, set: { tune.set(.cpuDark, $0 ? 1 : 0) }))
                note("关：息屏后最高 1.2 GHz。开：持续满载 0.3 秒后可到 2.0 / 2.5 GHz，和安卓息屏时一样；耗电还没有测过。")
                note("在当前性能模式之上再加的限制，立即生效。")
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)

            Section("温度保护") {
                choice("开始降频的芯片温度", .cpuTemp, zero: "跟随模式（86 / 满血 93 °C）", [65, 70, 75, 80, 86, 90, 93, 96, 101].filter { $0 <= dieLimit(tune[.cpuWall]) }, celsius)
                choice("芯片硬件温度墙", .cpuWall, zero: "原厂（95 °C）", [80, 85, 90, 100, 105], celsius)
                choice("过热关机温度", .cpuOff, zero: "默认（120 °C）", [110, 115, 125], celsius)
                note("原厂：安卓用 95 °C 温度墙，芯片固件最高只接受 105 °C。先调高温度墙，降频温度才能超过 93 °C。")
                choice("机身多热才降频", .caseMore, zero: "跟随模式（约 39 / 满血 45 °C 起）", [1, 2, 3, 4, 5]) { "再晚 \($0) °C" }
                if isHot(.cpuWall, tune[.cpuWall]) || isHot(.cpuTemp, tune[.cpuTemp]) || isHot(.gpuTemp, tune[.gpuTemp]) || isHot(.cpuOff, tune[.cpuOff]) || isHot(.caseMore, tune[.caseMore]) {
                    Label("正在使用高于原厂的温度。", systemImage: "exclamationmark.triangle").font(.caption).foregroundStyle(.orange)
                }
                note("机身温度这一项只管处理器，不会放宽充电的限流。满血档再晚 5 °C，要到约 50 °C 才开始降频，比原厂档晚约 11 °C。")
                note("不能修改：芯片传感器在 130 °C 切断电源；电池到 70 °C 时系统关机（调速程序运行时约每 5 秒检查一次）。")
            }
            .disabled(!tune.serviceInstalled || !tune.modesAvailable)
            .alert("温度会高于原厂", isPresented: Binding(get: { hotKey != nil }, set: { if !$0 { hotKey = nil } }), presenting: hotKey) { key in
                Button("我了解风险，继续", role: .destructive) { tune.set(key, hotValue) }
                Button("取消", role: .cancel) {}
            } message: { _ in
                Text("只建议在有额外散热时使用。\n\n· 机身会烫到不能久握\n· 芯片和电池老化更快，电池可能鼓包\n· 突然关机会丢失没保存的内容\n\n不要在充电、盖着或无人看管时满载。随时可以在这里改回原厂值。")
            }

            Section("图形与内存") {
                choice("GPU 最高频率", .gpuMax, zero: "不限制（1225 MHz）", [1150, 1075, 1025, 975, 925, 891, 826, 795, 732, 646, 500, 403], mhz)
                choice("GPU 工作时最低频率", .gpuMin, zero: "自动", [403, 500, 646, 826, 975, 1225], mhz)
                choice("GPU 开始降频的温度", .gpuTemp, zero: "跟随模式（86 / 满血 98 °C）", [65, 70, 75, 80, 86, 92, 98], celsius)
                choice("GPU 工作时的内存频率", .gpuMemory, zero: "跟随模式（省电档低一些）", [1, 2]) { $0 == 1 ? "低一些（满载省约 0.7 W，慢约 1 %）" : "和安卓一样" }
                Picker("内存频率", selection: Binding(get: { tune[.memoryAuto] == 0 ? 2 : tune[.memoryHigh] }, set: {
                    tune.set(.memoryAuto, $0 == 2 ? 0 : 1)
                    tune.set(.memoryHigh, $0 == 1 ? 1 : 0)
                })) {
                    Text("随负载升降").tag(0)
                    Text("亮屏时锁最高").tag(1)
                    Text("锁最低（省电）").tag(2)
                }
            }
            .disabled(!tune.serviceInstalled)

            Section {
                Button("全部恢复原厂默认") { tune.resetAll() }
                    .disabled(!tune.serviceInstalled)
            }
        }
        .formStyle(.grouped)
        .onAppear { tune.refresh(); tune.refreshLive() }
        .onReceive(Timer.publish(every: 1.5, on: .main, in: .common).autoconnect()) { _ in tune.refreshLive() }
    }
}

// MARK: - Quick switches of the menu bar panel

@available(macOS 26.0, *)
struct OPDTuneQuickCard: View {
    @ObservedObject private var tune = OPDTuneStore.shared
    let tint: Color

    var body: some View {
        VStack(spacing: 6) {
            row("性能", symbol: "speedometer", note: tune.onAdapter ? "接电源" : "用电池", choices: OPDTuneStore.EnergyMode.allCases.map { ($0.title, $0.rawValue) },
                current: tune.energyNow.rawValue, usable: tune.serviceInstalled && tune.modesAvailable) {
                if let mode = OPDTuneStore.EnergyMode(rawValue: $0) { tune.setEnergy(mode, adapter: tune.onAdapter) }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(tint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .onAppear { tune.refresh() }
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
