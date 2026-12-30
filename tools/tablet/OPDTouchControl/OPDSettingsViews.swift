// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.4: Native macOS 27 grouped Form settings pages (migrated from bloated popover):
//   1. OPDTouchSettingsView
//   2. OPDKeyboardSettingsView
//   3. OPDDisplaySensorsSettingsView (with integrated HiDPI scale switcher)
//   4. OPDPowerSystemSettingsView (charge limit, unlock/autologin, menu bar metrics, dual-OS reboot)

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - 1. Touch & Gestures

@available(macOS 26.0, *)
struct OPDTouchSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Interactive Mode", zh: "交互模式")) {
                Picker(OPDL10n.s(en: "Current mode", zh: "当前模式"), selection: Binding(
                    get: { store.mode },
                    set: { store.selectMode($0) }
                )) {
                    Text(OPDL10n.s(en: "Direct touch mode (native multipoint)", zh: "直触模式（原生多点）")).tag(UInt32(1))
                    Text(OPDL10n.s(en: "Virtual trackpad (multi-finger pointer)", zh: "虚拟触控板（多指指针）")).tag(UInt32(4))
                    Text(OPDL10n.s(en: "Absolute Mouse (Compatibility Mode)", zh: "绝对鼠标（兼容模式）")).tag(UInt32(2))
                }
                .pickerStyle(.segmented)
            }

            OPDSelectionSettings(enhancements: store.selectionBar)
            Section(OPDL10n.s(en: "Pointer and Scroll Speed", zh: "指针与滚动速度")) {
                HStack {
                    Text(OPDL10n.s(en: "Tracking Speed", zh: "跟踪速度"))
                    Slider(value: $store.trackingScale, in: 0.0...3.0) { _ in
                        store.bridge.setTrackingScaleValue(store.trackingScale)
                    }
                    .onChange(of: store.trackingScale) { _, v in
                        store.bridge.setTrackingScaleValue(v)
                    }
                    Text(String(format: "%.2fx", store.gainMultiplier))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
                HStack {
                    Text(OPDL10n.s(en: "Scroll Speed", zh: "滚动速度"))
                    Slider(value: $store.scrollScale, in: 0.0...1.0)
                        .onChange(of: store.scrollScale) { _, v in
                            store.bridge.setScrollScaleValue(v)
                        }
                    Text(store.scrollScale < 0.25 ? OPDL10n.s(en: "Fine", zh: "细腻") : (store.scrollScale < 0.65 ? OPDL10n.s(en: "Medium", zh: "适中") : OPDL10n.s(en: "Fast", zh: "快速")))
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
            }

            OPDWindowLayoutSettings(enhancements: store.windowLayout)
            Section(OPDL10n.s(en: "Basic Touch", zh: "基础触控开关")) {
                Toggle(OPDL10n.s(en: "Natural Scrolling", zh: "自然滚动"), isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                HStack {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(OPDL10n.s(en: "Tap to Click (Left Click)", zh: "轻点点按（左键）"))
                        Text(OPDL10n.s(en: "Virtual trackpad has no physical click switch; always enabled to prevent click lockout", zh: "虚拟触控板无物理按压微动，始终开启以防无法点击"))
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Text(OPDL10n.s(en: "Always On", zh: "始终开启"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Toggle(OPDL10n.s(en: "Two-finger right click", zh: "双指右键"), isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle(OPDL10n.s(en: "Double click drag", zh: "双击拖移"), isOn: Binding(get: { store.tapDrag }, set: { store.bridge.setTapDragValue($0) }))
            }

            Section(OPDL10n.s(en: "Drag & Click Assist", zh: "拖移与辅助点按")) {
                Toggle(OPDL10n.s(en: "Drag with three fingers (the Mission Control automatically gives way to four fingers)", zh: "三指拖移（调度中心自动让位四指）"), isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle(OPDL10n.s(en: "Double click drag lock (420ms relay)", zh: "双击拖移锁定（420ms 接力）"), isOn: Binding(get: { store.dragLock }, set: { store.bridge.setDragLockValue($0) }))
                Toggle(OPDL10n.s(en: "Three-finger tap to search (dictionary/preview)", zh: "三指轻点查询（词典 / 预览）"), isOn: Binding(get: { store.threeFingerLookup }, set: { store.bridge.setThreeFingerLookupValue($0) }))
                Picker(OPDL10n.s(en: "Right click on corner", zh: "角落点按右键"), selection: Binding(
                    get: { store.cornerSecondaryClick },
                    set: { store.bridge.setCornerSecondaryClickValue($0) }
                )) {
                    Text(OPDL10n.s(en: "Off", zh: "关")).tag(UInt8(0))
                    Text(OPDL10n.s(en: "Bottom Left", zh: "左下角")).tag(UInt8(1))
                    Text(OPDL10n.s(en: "Bottom Right", zh: "右下角")).tag(UInt8(2))
                }
            }

            Section(OPDL10n.s(en: "Zoom & Navigation", zh: "缩放与页面导航")) {
                Toggle(OPDL10n.s(en: "Two-finger pinch to zoom (Cmd +/-)", zh: "双指捏合缩放（Cmd +/-）"), isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle(OPDL10n.s(en: "Swipe forward/backward with two fingers", zh: "双指轻扫前进 / 后退"), isOn: Binding(get: { store.swipeNav }, set: { store.bridge.setSwipeNavValue($0) }))
                Toggle(OPDL10n.s(en: "Double-tap smart zoom with two fingers", zh: "双指轻点两下智能缩放"), isOn: Binding(get: { store.smartZoom }, set: { store.bridge.setSmartZoomValue($0) }))
                Toggle(OPDL10n.s(en: "Two-finger inertial scrolling", zh: "双指惯性滚动"), isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section(OPDL10n.s(en: "System Gestures", zh: "系统多指手势")) {
                Toggle(OPDL10n.s(en: "Swipe left with two fingers on the right edge · Notification Center", zh: "右边缘双指左滑 · 通知中心"), isOn: Binding(get: { store.rightEdgeNotif }, set: { store.bridge.setRightEdgeNotifValue($0) }))
                Toggle(OPDL10n.s(en: "Four to five fingers spread/pinch · Desktop/launch pad", zh: "四~五指张开/捏合 · 桌面/启动台"), isOn: Binding(get: { store.showDesktopPinch }, set: { store.bridge.setShowDesktopPinchValue($0) }))
                Toggle(OPDL10n.s(en: "Touchpad with three fingers up and down·Scheduling center", zh: "触控板三指上下 · 调度中心"), isOn: Binding(get: { store.threeFingerVert }, set: { store.bridge.setThreeFingerVertValue($0) }))
                Toggle(OPDL10n.s(en: "Use about three fingers on the trackpad to switch spaces", zh: "触控板三指左右 · 切换空间"), isOn: Binding(get: { store.threeFingerHoriz }, set: { store.bridge.setThreeFingerHorizValue($0) }))
                Toggle(OPDL10n.s(en: "Touchpad with four fingers up and down·Scheduling center", zh: "触控板四指上下 · 调度中心"), isOn: Binding(get: { store.fourFingerVert }, set: { store.bridge.setFourFingerVertValue($0) }))
                Toggle(OPDL10n.s(en: "Four fingers on the trackpad · Switch space", zh: "触控板四指左右 · 切换空间"), isOn: Binding(get: { store.fourFingerHoriz }, set: { store.bridge.setFourFingerHorizValue($0) }))
            }

            Section(OPDL10n.s(en: "Mode Switch & Palm Rejection", zh: "模式切换与防误触")) {
                Toggle(OPDL10n.s(en: "Four-finger gesture switching direct touch/trackpad", zh: "四指手势切换 直触 / 触控板"), isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
                Picker(OPDL10n.s(en: "Four-finger switching trigger mode", zh: "四指切换触发方式"), selection: Binding(
                    get: { store.fourFingerSingleTapToggle },
                    set: { store.bridge.setFourFingerSingleTapToggleValue($0) }
                )) {
                    Text(OPDL10n.s(en: "Double-click", zh: "双击")).tag(false)
                    Text(OPDL10n.s(en: "tap", zh: "轻点")).tag(true)
                }
                .pickerStyle(.segmented)
                Toggle(OPDL10n.s(en: "Anti-accidental touch on left and right edges", zh: "左右边缘防误触"), isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle(OPDL10n.s(en: "Direct touch and long press right button for fine point assistance (520ms)", zh: "直触长按右键精点辅助（520ms）"), isOn: $kbd.precisionLongPressRightClick)
            }

            Section {
                HStack {
                    Button(OPDL10n.s(en: "Open system touchpad settings…", zh: "打开系统触控板设置…")) {
                        store.openNativeTrackpadSettings()
                    }
                    Spacer()
                    Button(OPDL10n.s(en: "Restore Defaults", zh: "恢复默认设置"), role: .destructive) {
                        store.bridge.resetDefaults()
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct OPDKeyboardSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Status", zh: "状态")) {
                HStack {
                    Label(kbd.isVisible ? OPDL10n.s(en: "Virtual keyboard is visible", zh: "虚拟键盘当前已显示") : OPDL10n.s(en: "Virtual keyboard is hidden", zh: "虚拟键盘已收起"),
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? OPDL10n.s(en: "Hide Keyboard", zh: "收起键盘") : OPDL10n.s(en: "Show Keyboard", zh: "呼出键盘")) {
                        kbd.toggle()
                    }
                }
                if store.hasExternalHardwareKeyboard {
                    Label(OPDL10n.s(en: "External hardware keyboard detected", zh: "检测到外接物理键盘在线"), systemImage: "keyboard.badge.ellipsis")
                        .foregroundStyle(.secondary)
                }
            }

            Section(OPDL10n.s(en: "Appearance & Layout", zh: "外观与形态")) {
                Picker(OPDL10n.s(en: "Keyboard appearance", zh: "键盘外观"), selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker(OPDL10n.s(en: "Default Keyboard Layout", zh: "默认键盘形态"), selection: Binding(
                    get: { kbd.defaultMode },
                    set: { kbd.setDefaultMode($0) }
                )) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker(OPDL10n.s(en: "Landscape layout", zh: "横屏布局"), selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)
            }

            Section(OPDL10n.s(en: "Input & Auto-Popup", zh: "输入与弹出行为")) {
                Toggle(OPDL10n.s(en: "Keystroke sound effects", zh: "按键敲击音效"), isOn: $kbd.keySoundEnabled)
                Toggle(OPDL10n.s(en: "QuickType Candidate Prediction Column (English)", zh: "QuickType 候选预测栏（英文）"), isOn: $kbd.quickTypeEnabled)
                Toggle(OPDL10n.s(en: "QuickPath glide input (experimental)", zh: "QuickPath 滑行输入（实验性）"), isOn: $kbd.quickPathEnabled)
                Toggle(OPDL10n.s(en: "Dynamic adjacent hot zone offset (experimental)", zh: "动态相邻热区偏移（实验性）"), isOn: $kbd.dynamicHitBiasEnabled)
                Toggle(OPDL10n.s(en: "Show edge capsule", zh: "屏幕边缘呼出胶囊"), isOn: $kbd.showEdgeCapsule)
                Toggle(OPDL10n.s(en: "Auto-show keyboard on text focus (Accessibility)", zh: "输入框自动弹出（设备控制权限）"), isOn: $kbd.autoPopupEnabled)
                Toggle(OPDL10n.s(en: "Double-click the focused input box to bring up the keyboard", zh: "双击已聚焦输入框呼出键盘"), isOn: $kbd.doubleTapToShowEnabled)
                Toggle(OPDL10n.s(en: "Silence keys when external keyboard is connected", zh: "外接物理键盘时自动静默"), isOn: $kbd.silenceOnExternalKeyboard)

                let trusted = AXIsProcessTrusted()
                HStack {
                    Label(trusted ? OPDL10n.s(en: "Accessibility authorized · Auto-show ready", zh: "设备控制已授权 · 自动弹出就绪") : OPDL10n.s(en: "Auto-show requires \"Accessibility\" permission", zh: "自动弹出需开启「设备控制和数据访问」"),
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button(OPDL10n.s(en: "Authorize…", zh: "去授权…")) {
                            store.openAccessibilitySettings()
                        }
                    }
                }
            }

            Section(OPDL10n.s(en: "Custom shortcut key combination (3 slots)", zh: "自定义快捷组合键（3 槽）")) {
                ForEach(0..<min(kbd.customShortcuts.count, 3), id: \.self) { idx in
                    let slot = kbd.customShortcuts[idx]
                    HStack {
                        Text(OPDL10n.s(en: "Slot \(idx + 1)", zh: "槽位 \(idx + 1)"))
                        Spacer()
                        Button {
                            let presets = OPDCustomShortcut.presets
                            let curIdx = presets.firstIndex(where: { $0.id == slot.id }) ?? 0
                            var next = kbd.customShortcuts
                            next[idx] = presets[(curIdx + 1) % presets.count]
                            kbd.customShortcuts = next
                        } label: {
                            HStack(spacing: 4) {
                                if let sym = slot.symbol {
                                    Image(systemName: sym)
                                }
                                Text(slot.label)
                            }
                        }
                    }
                }
            }

            Section(OPDL10n.s(en: "Shortcut Bar", zh: "悬浮快捷条")) {
                Picker(OPDL10n.s(en: "Dock Edge", zh: "停靠位置"), selection: $kbd.barEdge) {
                    ForEach(OPDBarEdge.allCases, id: \.rawValue) { edge in
                        Label(edge.label, systemImage: edge.symbol).tag(edge)
                    }
                }
                Picker(OPDL10n.s(en: "Special Orb Key", zh: "特殊圆钮按键"), selection: $kbd.barSpecialKey) {
                    ForEach(OPDBarSpecialKey.allCases, id: \.rawValue) { key in
                        Label(key.label, systemImage: key.sfSymbol).tag(key)
                    }
                }
                Toggle(OPDL10n.s(en: "Swap Keyboard & Special Orbs", zh: "交换键盘圆钮与特殊圆钮位置"), isOn: $kbd.barSwapOrbs)
                Toggle(OPDL10n.s(en: "Collapsing the keyboard returns to the shortcut bar", zh: "收起键盘时回到快捷条"), isOn: $kbd.collapseToBar)

                DisclosureGroup(OPDL10n.s(en: "Single-Key Zone (\(kbd.barSingleKeyIDs.count))", zh: "单键区（\(kbd.barSingleKeyIDs.count) 项）")) {
                    barZoneEditor(
                        selectedIDs: $kbd.barSingleKeyIDs,
                        whitelist: OPDBarKeyPreset.singleWhitelist,
                        minCount: 1
                    )
                }

                DisclosureGroup(OPDL10n.s(en: "Combo-Key Zone (\(kbd.barComboKeyIDs.count))", zh: "组合键区（\(kbd.barComboKeyIDs.count) 项）")) {
                    barZoneEditor(
                        selectedIDs: $kbd.barComboKeyIDs,
                        whitelist: OPDBarKeyPreset.comboWhitelist,
                        minCount: 0
                    )
                }

                Button(OPDL10n.s(en: "Restore Shortcut Bar Defaults", zh: "恢复快捷条默认设置")) {
                    kbd.resetShortcutBarDefaults()
                }
            }
        }
        .formStyle(.grouped)
    }

    @ViewBuilder
    private func barZoneEditor(selectedIDs: Binding<[String]>, whitelist: [OPDBarKeyPreset], minCount: Int) -> some View {
        let map = Dictionary(uniqueKeysWithValues: whitelist.map { ($0.id, $0) })
        let active = selectedIDs.wrappedValue.compactMap { map[$0] }
        let available = whitelist.filter { !selectedIDs.wrappedValue.contains($0.id) }

        ForEach(Array(active.enumerated()), id: \.element.id) { idx, preset in
            HStack(spacing: 8) {
                if let sym = preset.sfSymbol {
                    Image(systemName: sym).frame(width: 18)
                } else {
                    Text(preset.display)
                        .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                        .frame(width: 24)
                }
                Text(preset.title)
                Spacer()
                Button {
                    guard idx > 0 else { return }
                    var next = selectedIDs.wrappedValue
                    next.swapAt(idx, idx - 1)
                    selectedIDs.wrappedValue = next
                } label: {
                    Image(systemName: "chevron.up")
                }
                .buttonStyle(.borderless)
                .disabled(idx == 0)

                Button {
                    guard idx + 1 < active.count else { return }
                    var next = selectedIDs.wrappedValue
                    next.swapAt(idx, idx + 1)
                    selectedIDs.wrappedValue = next
                } label: {
                    Image(systemName: "chevron.down")
                }
                .buttonStyle(.borderless)
                .disabled(idx + 1 >= active.count)

                Button {
                    guard selectedIDs.wrappedValue.count > minCount else { return }
                    selectedIDs.wrappedValue.removeAll { $0 == preset.id }
                } label: {
                    Image(systemName: "minus.circle")
                        .foregroundStyle(.secondary)
                }
                .buttonStyle(.borderless)
                .disabled(selectedIDs.wrappedValue.count <= minCount)
            }
        }

        if !available.isEmpty {
            Menu {
                ForEach(available) { preset in
                    Button {
                        if let dpIdx = selectedIDs.wrappedValue.lastIndex(of: "dpad"), dpIdx == selectedIDs.wrappedValue.count - 1 {
                            selectedIDs.wrappedValue.insert(preset.id, at: dpIdx)
                        } else {
                            selectedIDs.wrappedValue.append(preset.id)
                        }
                    } label: {
                        if let sym = preset.sfSymbol {
                            Label(preset.title, systemImage: sym)
                        } else {
                            Text("\(preset.display)  \(preset.title)")
                        }
                    }
                }
            } label: {
                Label(OPDL10n.s(en: "Add Key…", zh: "添加按键…"), systemImage: "plus.circle")
            }
        }
    }
}

// MARK: - 3. Display & Sensors

extension Notification.Name {
    static let opdRefreshIdleDisplay = Notification.Name("org.unixnu.OPDTouchControl.refreshIdleDisplay")
}

@available(macOS 26.0, *)
private struct OPDIdleDisplaySection: View {
    @State private var mode: Int?
    @State private var busy = false
    @State private var refreshPending = false
    @State private var feedback: String?

    var body: some View {
        Section("显示休眠") {
            Toggle("闲置自动息屏（跟随系统锁定屏幕）", isOn: Binding(
                get: { mode == 2 },
                set: { update(enabled: $0) }
            ))
            .disabled(busy || mode == nil)

            Text("默认关闭。开启后，屏幕会按「系统设置 → 锁定屏幕」设定的时间进入 OLED 5-lane ULPS 息屏。远控或视频播放要求保持亮屏、外接显示器或使用摄像头时会自动延后。按电源键即可唤醒。")
                .font(.caption)
                .foregroundStyle(.secondary)
            if mode == 1 {
                Text("当前为观察模式，只记录闲置事件，不会自动息屏。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            if let feedback {
                HStack {
                    Text(feedback).font(.caption).foregroundStyle(.red)
                    Spacer()
                    Button("重新读取") { update() }.disabled(busy)
                }
            }
        }
        .onAppear { update() }
        .onReceive(NotificationCenter.default.publisher(for: .opdRefreshIdleDisplay)) { _ in
            if busy { refreshPending = true } else { update() }
        }
    }

    private func update(enabled: Bool? = nil) {
        guard !busy else { return }
        let previous = mode
        if let enabled { mode = enabled ? 2 : 0 }
        busy = true
        feedback = nil
        Task.detached(priority: .userInitiated) {
            let request: [String: Any] = enabled.map {
                ["cmd": "set_idle_display_enable", "enabled": $0]
            } ?? ["cmd": "status"]
            let reply = OPDUnlockDaemonClient.send(request)
            let actual = reply?["idleDisplayMode"] as? Int
            let ready = reply?["ok"] as? Bool == true &&
                reply?["idleDisplayAvailable"] as? Bool != false
            let error = reply?["error"] as? String
            await MainActor.run {
                busy = false
                defer {
                    if refreshPending {
                        refreshPending = false
                        update()
                    }
                }
                guard ready, let actual, (0...2).contains(actual),
                      enabled == nil || actual == (enabled == true ? 2 : 0) else {
                    mode = previous
                    switch error {
                    case "unauthorized": feedback = OPDL10n.idleDisplayUnauthorized
                    case "idle_display_save_failed": feedback = "无法保存息屏偏好，已恢复原设置。"
                    case "idle_display_restore_pending": feedback = "无法保存息屏偏好，正在重试恢复原设置。请稍后重新读取。"
                    case "idle_display_write_failed": feedback = "无法更改内核息屏设置，请稍后重试。"
                    default: feedback = enabled == nil ? "无法读取息屏状态，请检查 OPD 解锁服务和内核版本。"
                                                       : "未能确认更改，请重新读取息屏状态。"
                    }
                    return
                }
                mode = actual
            }
        }
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDAutoSleepController: ObservableObject {
    static let shared = OPDAutoSleepController()
    @Published var installed = false
    @Published var busy = false
    @Published var feedback: String?

    private static let plistPath = "/Library/LaunchDaemons/org.unixnu.opd-sleepd.plist"
    private static let binPath = "/usr/local/libexec/opd-sleepd"

    private static func isRegularFile(_ url: URL) -> Bool {
        guard let vals = try? url.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey]) else { return false }
        return vals.isRegularFile == true && vals.isSymbolicLink == false
    }

    private static func bundledPaths() -> (bin: String, installer: String)? {
        guard let valid = OPDSleepdBundleValidator.validateAppBundle(Bundle.main.bundleURL) else {
            return nil
        }
        let bin = valid.binary.path
        let installer = valid.installer.path
        guard !bin.contains(where: { $0.isNewline }), !installer.contains(where: { $0.isNewline }) else {
            return nil
        }
        return (bin, installer)
    }

    func refresh() {
        let fm = FileManager.default
        let binURL = URL(fileURLWithPath: Self.binPath)
        let nowInstalled = fm.fileExists(atPath: Self.plistPath) &&
            Self.isRegularFile(binURL) &&
            fm.isExecutableFile(atPath: Self.binPath)
        if nowInstalled != installed && !busy {
            feedback = nil
        }
        installed = nowInstalled
    }

    func runAction(install: Bool) {
        guard !busy else { return }
        guard let paths = Self.bundledPaths() else {
            feedback = OPDL10n.s(
                en: "Built-in opd-sleepd helper not found inside OPDTouchControl.app. Please update OPDTouchControl.app first.",
                zh: "未在应用包内找到内置 opd-sleepd 组件，请先更新新版 OPDTouchControl.app。"
            )
            return
        }
        busy = true
        feedback = nil
        let escInst = paths.installer.replacingOccurrences(of: "'", with: "'\\''")
        let escBin = paths.bin.replacingOccurrences(of: "'", with: "'\\''")
        let cmd = install ? "/bin/sh '\(escInst)' install '\(escBin)'" : "/bin/sh '\(escInst)' remove"
        let script = "do shell script \"\(cmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        Task.detached(priority: .userInitiated) {
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", script]
            let errPipe = Pipe()
            proc.standardOutput = FileHandle.nullDevice
            proc.standardError = errPipe
            do {
                try proc.run()
                let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
                proc.waitUntilExit()
                let errText = String(data: errData, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                await MainActor.run {
                    self.busy = false
                    self.refresh()
                    if proc.terminationStatus != 0 {
                        let canceled = errText.contains("(-128)") || errText.localizedCaseInsensitiveContains("User canceled") || errText.contains("用户已取消")
                        self.feedback = canceled ? nil : OPDL10n.s(
                            en: "Failed to update opd-sleepd: \(errText)",
                            zh: "更新 opd-sleepd 失败：\(errText)"
                        )
                    } else if self.installed != install {
                        self.feedback = OPDL10n.s(
                            en: "Installer returned, but opd-sleepd state did not change as expected.",
                            zh: "安装脚本已返回，但未检测到 opd-sleepd 状态按预期更新。"
                        )
                    }
                }
            } catch {
                await MainActor.run {
                    self.busy = false
                    self.refresh()
                    self.feedback = OPDL10n.s(
                        en: "Failed to start privilege escalation: \(error.localizedDescription)",
                        zh: "启动提权失败：\(error.localizedDescription)"
                    )
                }
            }
        }
    }
}

@available(macOS 26.0, *)
private struct OPDAutoSleepSection: View {
    @ObservedObject private var controller = OPDAutoSleepController.shared

    var body: some View {
        Section(OPDL10n.s(en: "Automatic Deep Sleep (opd-sleepd)", zh: "自动深睡（opd-sleepd）")) {
            HStack {
                Label(
                    controller.installed
                        ? OPDL10n.s(en: "Enabled — replaces caffeinate, sleeps 10 s after screen-off on battery", zh: "已启用 — 已替换 caffeinate，电池模式下息屏 10 秒后自动深睡")
                        : OPDL10n.s(en: "Not installed — caffeinate currently keeps the tablet awake", zh: "未安装 — 当前仍由 caffeinate 阻止系统自动深睡"),
                    systemImage: controller.installed ? "moon.zzz.fill" : "cup.and.saucer.fill"
                )
                .font(.caption)
                .foregroundStyle(controller.installed ? .green : .secondary)
                Spacer()
                if controller.installed {
                    Button(OPDL10n.s(en: "Restore Awake (caffeinate)", zh: "恢复常亮（caffeinate）")) {
                        controller.runAction(install: false)
                    }
                    .disabled(controller.busy)
                } else {
                    Button(OPDL10n.s(en: "Enable Automatic Deep Sleep", zh: "启用自动深睡")) {
                        controller.runAction(install: true)
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(controller.busy)
                }
            }
            Text(OPDL10n.s(
                en: "When enabled, opd-sleepd replaces org.unixnu.desktop-awake (caffeinate) and puts the tablet into hardware deep sleep after the screen turns off, unless audio, downloads, or a USB device keeps it busy.",
                zh: "启用后将由 opd-sleepd 接管并停用 org.unixnu.desktop-awake（caffeinate）；息屏后若无音乐播放、下载任务或外接 USB 设备，系统会自动进入硬件深睡，按电源键即可唤醒。"
            ))
            .font(.caption)
            .foregroundStyle(.secondary)
            if let feedback = controller.feedback {
                Text(feedback)
                    .font(.caption)
                    .foregroundStyle(.red)
            }
        }
        .onAppear { controller.refresh() }
    }
}

@available(macOS 26.0, *)
private struct OPDProMotionSection: View {
    @ObservedObject private var tune = OPDTuneStore.shared
    @State private var selectedMode: Int = 1
    @State private var kernelSupported: Bool = false
    @State private var statusLine: String = ""
    @State private var persistenceNote: String? = nil

    var body: some View {
        Section(OPDL10n.s(en: "ProMotion Adaptive Refresh", zh: "自适应刷新率（ProMotion）")) {
            Picker(OPDL10n.s(en: "Adaptive policy", zh: "智能调频模式"), selection: Binding(
                get: { selectedMode },
                set: { applyMode($0) }
            )) {
                Text(OPDL10n.s(en: "Off", zh: "关闭")).tag(0)
                Text(OPDL10n.s(en: "Balanced", zh: "智能均衡")).tag(1)
                Text(OPDL10n.s(en: "Power Saver", zh: "省电优先")).tag(2)
                Text(OPDL10n.s(en: "Reading", zh: "阅读极致")).tag(3)
            }
            .pickerStyle(.segmented)

            Text(modeDescription(selectedMode))
                .font(.caption)
                .foregroundStyle(.secondary)

            HStack {
                Text(statusLine.isEmpty
                     ? OPDL10n.s(en: "Strictly bounded by System Settings refresh rate; zero-flicker kernel switching.", zh: "严格以「系统设置 → 显示器」刷新率为上限，内核透明切频、零闪屏。")
                     : statusLine)
                    .font(.caption)
                    .foregroundStyle(kernelSupported ? Color.secondary : Color.orange)
                Spacer()
                Button(OPDL10n.s(en: "Refresh", zh: "刷新状态")) {
                    refreshFromKernel()
                }
                .controlSize(.small)
            }

            if let persistenceNote {
                Text(persistenceNote)
                    .font(.caption2)
                    .foregroundStyle(.orange)
            }
        }
        .onAppear {
            tune.refresh()
            refreshFromKernel()
        }
        .task {
            // Auto-refresh live panel Hz every 1 s while this tab is visible (cancelled automatically on leave)
            // so hands-off 120 Hz -> 60 Hz drops can be observed without touching the screen.
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(1))
                guard !Task.isCancelled else { break }
                refreshFromKernel()
            }
        }
    }

    private func modeDescription(_ mode: Int) -> String {
        switch mode {
        case 0:
            return OPDL10n.s(
                en: "Fixed at System Settings refresh rate with no idle transfer reduction.",
                zh: "固定按系统设置刷新率持续传输，关闭静止降频与低速传输。"
            )
        case 1:
            return OPDL10n.s(
                en: "Default: drops panel to 60 Hz after 1.5 s still, slows GRAM transfer to 10 Hz after 250 ms, and paces untouched background animations to 30 fps after 3 s without input (instant wake on touch/input; 60 fps floor during video/audio playback).",
                zh: "默认推荐：静止 250 ms 将画面传输降至 10 Hz，1.5 秒无动画将面板降至 60 Hz，3 秒无输入将后台静默动画步调降至 30 fps（触控/键鼠 0 延迟恢复上限，音视频播放自动保底 60 fps）。"
            )
        case 2:
            return OPDL10n.s(
                en: "Battery Saver: 60 Hz idle panel (when ceiling > 60 Hz) + 5 Hz still GRAM transfer + 30 fps idle compositor pacing (instant ceiling wake on touch/input; 60 fps floor during video/audio playback).",
                zh: "省电优先：静止 1.5 秒面板降至 60 Hz（上限 > 60 Hz 时）+ 5 Hz 静止传输 + 800 ms 无输入降至 30 fps 合成步调（触控/键鼠 0 延迟恢复上限，音视频播放自动保底 60 fps），60 Hz 上限下也能显著省电。"
            )
        default:
            return OPDL10n.s(
                en: "Reading Ultra Saver: 60 Hz idle panel (when ceiling > 60 Hz) + 2 Hz still GRAM transfer + 24 fps idle pacing for static documents/code reading (instant wake on input; 60 fps floor during video/audio playback).",
                zh: "阅读极致：静止面板降至 60 Hz（上限 > 60 Hz 时）+ 2 Hz 静止传输 + 24 fps 空闲步调，适合静态看文档/代码阅读（触控/键鼠瞬间恢复上限，音视频播放自动保底 60 fps）。"
            )
        }
    }

    private func applyMode(_ mode: Int) {
        selectedMode = mode
        persistenceNote = nil
        if tune.serviceInstalled {
            // Single-writer path: persist via opd-tuned, which writes kern.opd2515.disp_promotion immediately.
            tune.set(.dispPromotion, mode)
        } else {
            var v = Int32(mode)
            let rc = sysctlbyname("kern.opd2515.disp_promotion", nil, nil, &v, MemoryLayout<Int32>.size)
            if rc == 0 {
                kernelSupported = true
                persistenceNote = OPDL10n.s(
                    en: "Applied for this boot only (install opd-tuned in Performance & Hardware to persist across reboots).",
                    zh: "仅本次开机生效（在「性能与硬件」启用 opd-tuned 后可开机持久保存）。"
                )
            } else {
                let err = errno
                kernelSupported = false
                persistenceNote = OPDL10n.s(
                    en: "Failed to apply (errno=\(err)) and opd-tuned is not installed.",
                    zh: "应用失败（errno=\(err)），且未安装 opd-tuned 服务，未能保存偏好。"
                )
            }
        }
        Task {
            try? await Task.sleep(for: .milliseconds(80))
            refreshFromKernel()
        }
    }

    private func refreshFromKernel() {
        var cur: Int32 = 1
        var sz = MemoryLayout<Int32>.size
        if sysctlbyname("kern.opd2515.disp_promotion", &cur, &sz, nil, 0) == 0 {
            kernelSupported = true
            selectedMode = max(0, min(3, Int(cur)))
            var buf = [CChar](repeating: 0, count: 256)
            var bsz = buf.count
            if sysctlbyname("kern.opd2515.disp_promotion_status", &buf, &bsz, nil, 0) == 0 {
                let raw = String(cString: buf)
                statusLine = OPDTunePolicy.formatProMotionStatus(raw, zh: OPDL10n.isChinese)
            } else {
                statusLine = ""
            }
        } else {
            kernelSupported = false
            let saved = tune.values[.dispPromotion]
            selectedMode = (saved != nil && (0...3).contains(saved!)) ? saved! : 1
            if tune.serviceInstalled {
                statusLine = OPDL10n.s(
                    en: "Current kernel lacks ProMotion sysctl; preference will take effect after rebooting into a ProMotion kernel.",
                    zh: "当前内核尚未加载 ProMotion 接口，偏好已提交至 opd-tuned，重启进入新版内核后自动生效。"
                )
            } else {
                statusLine = OPDL10n.s(
                    en: "Current kernel lacks ProMotion sysctl and opd-tuned is not installed (cannot persist preference).",
                    zh: "当前内核尚未加载 ProMotion 接口，且未安装 opd-tuned 服务（无法保存偏好）。"
                )
            }
        }
    }
}

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var scaleStatus: String = ""

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Screen Rotation", zh: "屏幕旋转")) {
                Picker(OPDL10n.s(en: "Manual rotation angle", zh: "手动旋转角度"), selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text(OPDL10n.s(en: "0° Portrait", zh: "0° 竖屏")).tag(Int32(0))
                    Text(OPDL10n.s(en: "90° Landscape", zh: "90° 横屏")).tag(Int32(90))
                    Text(OPDL10n.s(en: "180° Upside Down", zh: "180° 倒置")).tag(Int32(180))
                    Text(OPDL10n.s(en: "270° Reverse Landscape", zh: "270° 反向")).tag(Int32(270))
                }
                .pickerStyle(.segmented)

                Toggle(OPDL10n.s(en: "Auto-rotate by IMU", zh: "IMU 重力自动旋转"), isOn: Binding(get: { store.autoRotateEnable }, set: { store.bridge.setAutoRotateEnableValue($0) }))
                Toggle(OPDL10n.s(en: "Orientation lock", zh: "方向锁定"), isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle(OPDL10n.s(en: "Dynamic volume keys (follow orientation)", zh: "动态音量键（随方向自动对齐）"), isOn: Binding(get: { store.dynamicVolumeKeys }, set: { store.bridge.setDynamicVolumeKeysValue($0) }))
                Toggle(OPDL10n.s(en: "Rotation fade animation", zh: "旋转过渡动画（淡入淡出）"), isOn: Binding(get: { store.rotationAnimation }, set: { store.bridge.setRotationAnimationValue($0) }))
                Toggle(OPDL10n.s(en: "Show rotation HUD banner", zh: "旋转时显示方向提示弹窗"), isOn: Binding(get: { store.rotationHUD }, set: { store.bridge.setRotationHUDValue($0) }))
                Toggle(OPDL10n.s(en: "Fit window to orientation after rotation", zh: "旋转后自动适应窗口大小"), isOn: $store.autoResizeWindowOnRotation)

                if store.hasExternalDisplay {
                    HStack {
                        Label(
                            store.externalDisplayRotationDeg == 0
                                ? OPDL10n.s(en: "External display orientation: 0° (landscape, isolated from tablet IMU)", zh: "外接显示器方向：0°（标准横屏，不受平板重力旋转影响）")
                                : OPDL10n.s(en: "External display is at \(store.externalDisplayRotationDeg)° (differs from landscape)", zh: "外接显示器当前为 \(store.externalDisplayRotationDeg)°（与标准横屏不一致）"),
                            systemImage: store.externalDisplayRotationDeg == 0 ? "display" : "exclamationmark.triangle"
                        )
                        .font(.caption)
                        .foregroundStyle(store.externalDisplayRotationDeg == 0 ? Color.secondary : Color.orange)
                        Spacer()
                        Button(OPDL10n.s(en: "Reset External to 0°", zh: "重置外接屏为 0°")) {
                            store.bridge.resetExternalDisplaysToUpright()
                        }
                        .disabled(store.externalDisplayRotationDeg == 0)
                    }
                }
            }

            Section(OPDL10n.s(en: "HiDPI Scaling (8.8\" 1680×2520)", zh: "HiDPI 缩放倍率（8.8\" 1680×2520）")) {
                HStack(spacing: 10) {
                    Button(OPDL10n.s(en: "2.0× More Space", zh: "2.0× 更多空间")) { applyHiDpiScale(2.0) }
                    Button(OPDL10n.s(en: "2.5× Recommended", zh: "2.5× 推荐甜点")) { applyHiDpiScale(2.5) }
                    Button(OPDL10n.s(en: "2.625× Larger Text", zh: "2.625× 更大字体")) { applyHiDpiScale(2.625) }
                }
                if !scaleStatus.isEmpty {
                    Text(scaleStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            OPDProMotionSection()

            Section(OPDL10n.s(en: "Ambient Light and Hall Sensors", zh: "环境光与霍尔传感器")) {
                Toggle(OPDL10n.s(en: "TCS3720 auto-brightness", zh: "tcs3720 自动亮度"), isOn: Binding(
                    get: { telemetry.alsEnable },
                    set: { telemetry.setAlsEnable($0) }
                ))
                Toggle(OPDL10n.s(en: "Hall sensor screen-off with flip case", zh: "霍尔磁吸皮套合盖息屏"), isOn: Binding(
                    get: { telemetry.hallEnable },
                    set: { telemetry.setHallEnable($0) }
                ))
            }

            OPDIdleDisplaySection()
            OPDAutoSleepSection()
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            refreshScaleStatus()
        }
    }

    private func refreshScaleStatus() {
        let d = CGDirectDisplayID(store.bridge.builtinDisplayID)
        guard let cur = CGDisplayCopyDisplayMode(d) else { return }
        let w = cur.width, h = cur.height
        let eff = w > 0 ? 1680.0 / Double(min(w, h)) : 0
        scaleStatus = String(format: OPDL10n.s(en: "Current: %zux%zu pt @ %.0f Hz (valid %.2f×)", zh: "当前：%zux%zu pt @ %.0f Hz（有效 %.2f×）"), w, h, cur.refreshRate, eff)
    }

    private func applyHiDpiScale(_ factor: Double) {
        let d = CGDirectDisplayID(store.bridge.builtinDisplayID)
        guard let cur = CGDisplayCopyDisplayMode(d) else { return }
        let (tw, th) = OPDDisplayScaleCore.targetLogicalSize(
            factor: factor,
            landscape: cur.width > cur.height
        )
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode] else { return }
        let candidates = modes.map {
            OPDDisplayModeCandidate(
                width: $0.width,
                height: $0.height,
                pixelWidth: $0.pixelWidth,
                refreshRate: $0.refreshRate
            )
        }
        guard let bestIndex = OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: candidates,
            targetWidth: tw,
            targetHeight: th,
            preferredRefreshRate: cur.refreshRate
        ) else {
            scaleStatus = OPDL10n.s(en: "\(tw)×\(th) HiDPI mode not found", zh: "未找到 \(tw)×\(th) HiDPI 模式")
            return
        }
        let best = modes[bestIndex]
        var cfg: CGDisplayConfigRef?
        let beginErr = CGBeginDisplayConfiguration(&cfg)
        guard beginErr == .success, let cfg else {
            scaleStatus = "切换失败 err=\(beginErr.rawValue)"
            return
        }
        let cfgErr = CGConfigureDisplayWithDisplayMode(cfg, d, best, nil)
        guard cfgErr == .success else {
            CGCancelDisplayConfiguration(cfg)
            scaleStatus = "切换失败 err=\(cfgErr.rawValue)"
            return
        }
        let err = CGCompleteDisplayConfiguration(cfg, .permanently)
        if err == .success {
            refreshScaleStatus()
        } else {
            scaleStatus = OPDL10n.s(en: "Switching failed err=\(err.rawValue)", zh: "切换失败 err=\(err.rawValue)")
        }
    }
}

// MARK: - 3b. Face & Touch Unlock

@available(macOS 26.0, *)
struct OPDUnlockMainSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @State private var unlockExpanded = true

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Face Unlock, 120Hz Curtain & Touch Passcode", zh: "面容解锁、120Hz 锁屏帷幕与触控密码")) {
                OPDUnlockControlCard(
                    unlockStore: store.unlockStore,
                    expanded: $unlockExpanded,
                    onDismissPanel: {},
                    onRequestKeyboard: { explicit in
                        if explicit {
                            kbd.toggle()
                        } else if !kbd.isVisible && !(kbd.silenceOnExternalKeyboard && store.hasExternalHardwareKeyboard) {
                            kbd.show(animated: true)
                        }
                    }
                )
                .background(Color.black.opacity(0.62), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                .environment(\.colorScheme, .dark)
                .padding(.vertical, 4)
            }

            Section(OPDL10n.s(en: "Cold-Boot Auto-Login", zh: "冷开机自动登录")) {
                HStack {
                    Text(OPDL10n.s(en: "Cold-boot auto-login (opd-unlockd)", zh: "冷开机自动登录（opd-unlockd）"))
                    Spacer()
                    Text(store.unlockStore.autoLoginEnabled ? OPDL10n.s(en: "Enabled", zh: "已开启") : OPDL10n.s(en: "Disabled", zh: "未开启"))
                        .foregroundStyle(store.unlockStore.autoLoginEnabled ? .green : .secondary)
                }
                Text(OPDL10n.s(en: "To modify cold start automatic login, please execute `sudo opd-unlock-ctl autologin on|off` in the terminal.", zh: "修改冷启自动登录请在终端执行 `sudo opd-unlock-ctl autologin on|off`。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            store.unlockStore.refresh()
        }
    }
}

// MARK: - 4. Power & System

@available(macOS 26.0, *)
struct OPDPowerSystemSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var switchStatus = OPDSwitchStatus()

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Battery Health & Charge Limit", zh: "电池健康与限充")) {
                Toggle(OPDL10n.s(en: "Enable charge limit (hysteresis)", zh: "启用充电上限滞回保护"), isOn: Binding(
                    get: { telemetry.chargeLimitOn },
                    set: { telemetry.setChargeLimit(enabled: $0) }
                ))
                HStack {
                    Text(OPDL10n.s(en: "Charge limit", zh: "充电上限阈值"))
                    Slider(
                        value: Binding(
                            get: { Double(telemetry.chargeLimitPct) },
                            set: { telemetry.chargeLimitPct = Int($0.rounded()) }
                        ),
                        in: 60...95,
                        step: 5
                    ) { editing in
                        if !editing && telemetry.chargeLimitOn {
                            telemetry.setChargeLimit(enabled: true, pct: telemetry.chargeLimitPct)
                        }
                    }
                    .disabled(!telemetry.chargeLimitOn)
                    Text("\(telemetry.chargeLimitPct)%")
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 40, alignment: .trailing)
                }
            }

            Section(OPDL10n.s(en: "USB-C Peripherals & OTG", zh: "USB-C 外设与 OTG 连接")) {
                Toggle(OPDL10n.s(en: "Enable USB-C OTG connection", zh: "启用 USB-C OTG 连接"), isOn: Binding(
                    get: { telemetry.usbStatus.isEnabled },
                    set: { telemetry.setUsbOtgEnabled($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text(telemetry.usbStatus.detailStatusText)
                    .font(.caption)
                    .foregroundStyle(telemetry.usbStatus.hostActive ? .green : .secondary)

                Toggle(OPDL10n.s(en: "Automatically shut down if no peripherals are idle for 10 minutes (original factory policy)", zh: "无外设闲置 10 分钟自动关闭（原厂策略）"), isOn: Binding(
                    get: { telemetry.usbIdleAutoOff },
                    set: { telemetry.setUsbIdleAutoOff($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Toggle(OPDL10n.s(en: "Automatically enable OTG after logging in", zh: "登录后自动启用 OTG"), isOn: $telemetry.usbAutoEnableOnLogin)
                    .disabled(!telemetry.usbStatus.available)

                Picker(OPDL10n.s(en: "5V reverse power current limit", zh: "5V 反向供电限流"), selection: Binding(
                    get: { telemetry.usbVbusMaPreset },
                    set: { telemetry.setUsbVbusMaPreset($0) }
                )) {
                    Text(OPDL10n.s(en: "500 mA (recommended · keyboard/mouse/hub)", zh: "500 mA（推荐 · 键鼠/Hub）")).tag(500)
                    Text(OPDL10n.s(en: "1000 mA (high-power peripherals)", zh: "1000 mA（大功率外设）")).tag(1000)
                }
                .disabled(!telemetry.usbStatus.available)

                Toggle(OPDL10n.s(en: "Enable USB 3.x High-Speed Mode (Experimental)", zh: "启用 USB 3.x 高速模式（实验性）"), isOn: Binding(
                    get: { telemetry.usbPreferUsb3 },
                    set: { telemetry.setUsbPreferUsb3($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text(OPDL10n.s(en: "Refer to the original ColorOS policy: keep zero writes during cold start, use with keyboard, mouse or docking station plugged in for any length of time; automatically clamp 500 mA at low temperatures <10°C, automatically fuse at low power <15%, overtemperature or high discharge current; automatically maintain serial port and en1 network card mode when connected to a computer (DFP).", zh: "参考原厂 ColorOS 策略：冷启保持零写入，插着键鼠或扩展坞使用不限时长；低温 <10°C 自动钳位 500 mA，低电 <15%、超温或高放电电流自动熔断；连接电脑（DFP）时自动保持串口与 en1 网卡模式。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section(OPDL10n.s(en: "Menu Bar Status", zh: "菜单栏状态指示")) {
                Toggle(OPDL10n.s(en: "Show power & shell temperature in menu bar", zh: "菜单栏显示精简功耗与壳体温度"), isOn: $telemetry.showMenuBarMetrics)
                Text(OPDL10n.s(en: "Shows simplified power and chassis shell temperature in the menu bar (samples every 3 s, paused when idle/locked).", zh: "开启后在菜单栏显示功耗与壳体温度，按 3 秒低频采样并在息屏/锁屏时自动暂停。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section(OPDL10n.s(en: "Diagnostics & Black Box Logs", zh: "诊断与黑匣子日志")) {
                Toggle(OPDL10n.s(en: "Enable lightweight background black-box recording", zh: "启用后台轻量黑匣子记录"), isOn: $telemetry.blackBoxEnabled)
                Text(OPDL10n.s(en: "When the window is closed, the frequency is reduced to 10 seconds of sampling (the screen is automatically paused, which does not affect the standby power consumption). The telemetry and kernel logs of the last three startups are retained in the ~/Library/Logs/OPD2515 ring (the upper limit is about 5 MiB), and the scene is automatically frozen when an SMMU failure or new crash is detected.", zh: "窗口关闭时降频至 10 秒采样（息屏自动暂停，不影响待机功耗），在 ~/Library/Logs/OPD2515 环形保留最近 3 次启动的遥测与内核日志（上限约 5 MiB），并在检测到 SMMU 故障或新崩溃时自动冻存现场。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                HStack(spacing: 12) {
                    Text(telemetry.recorderStatus.klogAvailable ? OPDL10n.s(en: "Kernel klog: ready", zh: "内核 klog：已就绪") : OPDL10n.s(en: "Kernel klog: unavailable", zh: "内核 klog：当前内核未暴露"))
                        .font(.caption)
                        .foregroundStyle(telemetry.recorderStatus.klogAvailable ? .green : .orange)
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(telemetry.recorderStatus.hasPreviousBoot ? OPDL10n.s(en: "Previous boot log available", zh: "含上次启动日志") : OPDL10n.s(en: "No previous boot log", zh: "无上次启动日志"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    if telemetry.recorderStatus.autoEventCount > 0 {
                        Text("·")
                            .foregroundStyle(.secondary)
                        Text(OPDL10n.s(en: "Automatically freeze \(telemetry.recorderStatus.autoEventCount) copies", zh: "自动冻存 \(telemetry.recorderStatus.autoEventCount) 份"))
                            .font(.caption)
                            .foregroundStyle(.orange)
                    }
                }
                HStack(spacing: 10) {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label(OPDL10n.s(en: "Export diagnostic log package…", zh: "导出诊断日志包…"), systemImage: "doc.zipper")
                    }
                    Button {
                        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
                    } label: {
                        Label(OPDL10n.s(en: "Open log directory", zh: "打开日志目录"), systemImage: "folder")
                    }
                }
            }

            Section(OPDL10n.s(en: "Face & Touch Unlock", zh: "面容与触控解锁")) {
                HStack {
                    Label(OPDL10n.s(en: "Face Unlock, 120Hz Curtain & PIN/Pattern", zh: "面容解锁、120Hz 锁屏帷幕与 PIN / 手势"), systemImage: "faceid")
                    Spacer()
                    Button(OPDL10n.s(en: "Open Settings…", zh: "前往设置…")) {
                        OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenWindow", object: "unlock")
                    }
                }
            }

            Section(OPDL10n.s(en: "Setup Guide", zh: "初次使用引导")) {
                HStack {
                    Label(OPDL10n.s(en: "OPPO Pad companion guide", zh: "OPPO Pad 随行生态引导"), systemImage: "sparkles")
                    Spacer()
                    Button(OPDL10n.s(en: "Open Guide…", zh: "重新体验…")) {
                        OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenOnboarding", object: nil)
                    }
                }
            }

            Section(OPDL10n.s(en: "Switch OS / Restart", zh: "双系统 0 按键互切")) {
                let badge = OPDSwitchPlan.summaryBadge(status: switchStatus)
                HStack(spacing: 8) {
                    Image(systemName: badge.healthy ? "checkmark.shield.fill" : "exclamationmark.triangle.fill")
                        .foregroundStyle(badge.healthy ? .green : .orange)
                    Text(OPDL10n.s(en: badge.en, zh: badge.zh))
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                HStack(spacing: 12) {
                    Button {
                        store.confirmAndReboot(toGbl: false)
                    } label: {
                        Label(OPDL10n.s(en: "Reboot to Android", zh: "重启到 Android"), systemImage: "arrow.triangle.2.circlepath")
                    }
                    Button {
                        store.confirmAndReboot(toGbl: true)
                    } label: {
                        Label("GBL Fastboot", systemImage: "bolt.horizontal.circle")
                    }
                }
                Text(OPDL10n.s(en: "A secondary confirmation window will pop up and Darwin.sync() will be executed first.", zh: "均会弹出二次确认窗口并先执行 Darwin.sync()。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            switchStatus = store.readSwitchStatus()
            telemetry.refreshSwitchesFromKernel()
            telemetry.refreshRecorderStatus()
            store.unlockStore.refresh()
        }
    }
}
