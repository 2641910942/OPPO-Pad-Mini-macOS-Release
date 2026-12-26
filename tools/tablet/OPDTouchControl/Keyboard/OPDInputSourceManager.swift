// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS Carbon Text Input Source (TIS) manager for OPD2515 Virtual Keyboard.
// Zero polling: strictly driven by kTISNotifySelectedKeyboardInputSourceChanged,
// kTISNotifyEnabledKeyboardInputSourcesChanged, and global flagsChanged events.

import AppKit
import Carbon
import Combine
import Foundation
import IOKit.hidsystem

struct OPDInputSourceItem: Identifiable, Equatable {
    let id: String
    let localizedName: String
    let shortName: String
    let isChinese: Bool
    let isSelected: Bool
}

@MainActor
final class OPDInputSourceManager: ObservableObject {
    @Published private(set) var sources: [OPDInputSourceItem] = []
    @Published private(set) var currentSourceID: String = ""
    @Published private(set) var currentSourceName: String = "ABC"
    @Published private(set) var isChineseActive: Bool = false
    @Published private(set) var isCapsLockOn: Bool = false

    var onChange: (() -> Void)?
    private(set) var language: String?

    static func isSystemIME(_ id: String) -> Bool {
        id.hasPrefix("com.apple.inputmethod.")
    }

    var japaneseMode: OPDJapaneseMode { OPDJapaneseMode(sourceID: currentSourceID) }
    var inlineMode: OPDInlineConverter.Mode? {
        guard Self.isSystemIME(currentSourceID), AXIsProcessTrusted() else { return nil }
        if currentSourceID == "com.apple.inputmethod.SCIM.ITABC" { return .pinyin }
        switch japaneseMode {
        case .latin, .romaji: return .romaji
        case .hiragana: return .kana
        default: return nil
        }
    }

    var usesSystemCandidates: Bool { Self.isSystemIME(currentSourceID) && inlineMode == nil }
    var usesComposition: Bool { isChineseActive || Self.isSystemIME(currentSourceID) }

    private var flagsMonitor: Any?
    private var dncObservers: [NSObjectProtocol] = []
    private var globeHopGeneration: UInt64 = 0

    init() {
        refresh()
    }

    func start() {
        refresh()
        let dnc = DistributedNotificationCenter.default()
        let names = [
            Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            Notification.Name(kTISNotifyEnabledKeyboardInputSourcesChanged as String),
        ]
        for name in names {
            let obs = dnc.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.refresh()
                }
            }
            dncObservers.append(obs)
        }
        flagsMonitor = NSEvent.addGlobalMonitorForEvents(matching: .flagsChanged) { [weak self] ev in
            let caps = ev.modifierFlags.contains(.capsLock)
            Task { @MainActor [weak self] in
                guard let self, self.isCapsLockOn != caps else { return }
                self.isCapsLockOn = caps
                self.onChange?()
            }
        }
    }

    func stop() {
        let dnc = DistributedNotificationCenter.default()
        for obs in dncObservers { dnc.removeObserver(obs) }
        dncObservers.removeAll()
        if let m = flagsMonitor {
            NSEvent.removeMonitor(m)
            flagsMonitor = nil
        }
    }

    var isSecureEventInputEnabled: Bool {
        IsSecureEventInputEnabled()
    }

    // Secure fields suppress global flagsChanged events and mask CGEventSource flags.
    // Read just the Caps Lock indicator when the keyboard opens or the key is released.
    private func capsLockState() -> Bool {
        let flags = CGEventSource.flagsState(.hidSystemState).contains(.maskAlphaShift)
        guard isSecureEventInputEnabled else { return flags }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"))
        guard service != 0 else { return flags }
        defer { IOObjectRelease(service) }
        var connection: io_connect_t = 0
        guard IOServiceOpen(service, mach_task_self_, UInt32(kIOHIDParamConnectType), &connection) == KERN_SUCCESS else {
            return flags
        }
        defer { IOServiceClose(connection) }
        var locked = false
        guard IOHIDGetModifierLockState(connection, Int32(kIOHIDCapsLockState), &locked) == KERN_SUCCESS else {
            return flags
        }
        return locked
    }

    func refreshCapsLock() {
        let locked = capsLockState()
        guard locked != isCapsLockOn else { return }
        isCapsLockOn = locked
        onChange?()
    }

    private(set) var keymap: OPDSystemKeymap?

    // Keyboard Settings resolves input methods through IntlPreferences. Use the
    // mode first, then its parent when the mode only advertises the Roman fallback.
    private static let preview: NSView? = {
        guard let framework = Bundle(path: "/System/Library/PrivateFrameworks/IntlPreferences.framework"),
              framework.load(), let type = NSClassFromString("IPKeyboardLayoutWebView") as? NSView.Type else { return nil }
        return type.init(frame: .zero)
    }()

    private static func previewID(_ id: String, language: String?) -> String? {
        let selector = NSSelectorFromString("hasKeyboardLayoutIdentifierForInputSourceID:withOptionalInputSourceLanguageCode:")
        let getter = NSSelectorFromString("keyboardLayoutIdentifier")
        guard let view = preview, view.responds(to: selector), view.responds(to: getter),
              let implementation = view.method(for: selector) else { return nil }
        typealias Resolve = @convention(c) (AnyObject, Selector, NSString, NSString?) -> Bool
        let resolve = unsafeBitCast(implementation, to: Resolve.self)
        guard resolve(view, selector, id as NSString, language as NSString?) else { return nil }
        return view.perform(getter)?.takeUnretainedValue() as? String
    }

    private func resolveKeymap(_ source: TISInputSource) -> OPDSystemKeymap? {
        if japaneseMode == .latin {
            let ascii = TISCopyCurrentASCIICapableKeyboardLayoutInputSource()?.takeRetainedValue()
            return ascii.flatMap(OPDSystemKeymap.init(source:))
        }
        if let direct = OPDSystemKeymap(source: source) { return direct }
        if Self.isSystemIME(currentSourceID) {
            var id = Self.previewID(currentSourceID, language: language)
            if id == nil || id == "com.apple.keylayout.ABC",
               let parent = stringProperty(source, key: kTISPropertyBundleID), parent != currentSourceID,
               let inherited = Self.previewID(parent, language: language) {
                id = inherited
            }
            if let id, let resolved = OPDSystemKeymap.source(withID: id),
               let map = OPDSystemKeymap(source: resolved) { return map }
        }
        let layout = TISCopyInputMethodKeyboardLayoutOverride()?.takeRetainedValue()
            ?? TISCopyCurrentKeyboardLayoutInputSource()?.takeRetainedValue()
        return layout.flatMap(OPDSystemKeymap.init(source:))
    }

    func refresh() {
        let curRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
        let curID = curRef.flatMap { stringProperty($0, key: kTISPropertyInputSourceID) } ?? ""

        let filter: [CFString: Any] = [
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
            kTISPropertyInputSourceIsSelectCapable: kCFBooleanTrue as Any,
        ]
        var list: [OPDInputSourceItem] = []
        if let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource] {
            for src in rawList {
                guard let sid = stringProperty(src, key: kTISPropertyInputSourceID) else { continue }
                // Skip non-typing utility modes if any appear
                if sid.contains("PressAndHold") || sid.contains("CharacterPalette") { continue }
                let fullName = stringProperty(src, key: kTISPropertyLocalizedName) ?? sid
                let isZh = isChineseSource(id: sid, src: src)
                let item = OPDInputSourceItem(
                    id: sid,
                    localizedName: fullName,
                    shortName: makeShortName(id: sid, localized: fullName, isChinese: isZh),
                    isChinese: isZh,
                    isSelected: sid == curID
                )
                list.append(item)
            }
        }

        // Apple input modes publish their own candidate lists, even with OPD Rime installed.
        if list.contains(where: { $0.id.lowercased().contains("opdrime") }) {
            list.removeAll { $0.isChinese && !Self.isSystemIME($0.id) && !$0.id.lowercased().contains("opdrime") }
        }

        sources = list
        let sourceChanged = currentSourceID != curID
        currentSourceID = curID
        language = curRef.flatMap { source in
            guard let value = TISGetInputSourceProperty(source, kTISPropertyInputSourceLanguages) else { return nil }
            let languages = Unmanaged<CFArray>.fromOpaque(value).takeUnretainedValue() as? [String]
            return languages?.first
        }
        if sourceChanged || keymap == nil {
            keymap = curRef.flatMap(resolveKeymap)
        }
        if let active = list.first(where: { $0.isSelected }) {
            currentSourceName = active.shortName
            isChineseActive = active.isChinese
        } else if let curRef {
            let fullName = stringProperty(curRef, key: kTISPropertyLocalizedName) ?? "ABC"
            let isZh = isChineseSource(id: curID, src: curRef)
            currentSourceName = makeShortName(id: curID, localized: fullName, isChinese: isZh)
            isChineseActive = isZh
        }

        isCapsLockOn = capsLockState()
        onChange?()
    }

    /// Short press on Globe key: directly cycles Carbon TIS input source; falls back to
    /// HID Consumer 0x029D (Globe) when Secure Event Input blocks TIS selection.
    func cycleNextInputSource(hidFallback: @escaping () -> Void) {
        refresh()
        if isSecureEventInputEnabled || sources.count < 2 {
            hidFallback()
            return
        }
        let targetID: String
        if let idx = sources.firstIndex(where: { $0.id == currentSourceID }) {
            let nextIdx = (idx + 1) % sources.count
            targetID = sources[nextIdx].id
        } else if isChineseActive, let opd = sources.first(where: { $0.id.lowercased().contains("opdrime") }) {
            // User was on a filtered-out Chinese IME (e.g. picked from the macOS menu bar):
            // jump straight to OPD 拼音 on the first Globe tap.
            targetID = opd.id
        } else {
            targetID = sources[0].id
        }
        let targetIsChinese = sources.first(where: { $0.id == targetID })?.isChinese ?? false
        if targetIsChinese || Self.isSystemIME(targetID) {
            // On macOS 27, Carbon TISSelectInputSource from an LSUIElement background app can
            // update the menu bar without re-activating IMKInputController in the frontmost app.
            // Use the native HID Consumer Globe key (0x029D) so TextInputSwitcher/TSM cleanly
            // binds IMK in the current text client.
            switchViaGlobeTo(targetID: targetID, remainingHops: 4, hidGlobe: hidFallback)
            return
        }
        if !selectInputSource(id: targetID) {
            hidFallback()
        }
    }

    var isForeignChineseActive: Bool {
        isChineseActive && !Self.isSystemIME(currentSourceID)
            && !currentSourceID.lowercased().contains("opdrime")
            && sources.contains(where: { $0.id.lowercased().contains("opdrime") })
    }

    private(set) var isSwitchingViaGlobe: Bool = false

    func selectOPDPinyin(hidFallback: @escaping () -> Void) {
        guard let opd = sources.first(where: { $0.id.lowercased().contains("opdrime") }) else { return }
        switchViaGlobeTo(targetID: opd.id, remainingHops: 3, hidGlobe: hidFallback)
    }

    func switchViaGlobeTo(targetID: String, remainingHops: Int, hidGlobe: @escaping () -> Void) {
        guard targetID != currentSourceID else { return }
        globeHopGeneration &+= 1
        let gen = globeHopGeneration
        isSwitchingViaGlobe = true
        stepGlobeHop(targetID: targetID, remainingHops: max(remainingHops, sources.count), gen: gen, hidGlobe: hidGlobe)
    }

    private func stepGlobeHop(targetID: String, remainingHops: Int, gen: UInt64, hidGlobe: @escaping () -> Void) {
        guard globeHopGeneration == gen else { return }
        if remainingHops <= 0 {
            isSwitchingViaGlobe = false
            _ = selectInputSource(id: targetID)
            return
        }
        hidGlobe()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.30) { [weak self] in
            guard let self, self.globeHopGeneration == gen else { return }
            let curRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
            let curID = curRef.flatMap { self.stringProperty($0, key: kTISPropertyInputSourceID) } ?? ""
            if curID == targetID {
                self.isSwitchingViaGlobe = false
                self.refresh()
                return
            }
            self.stepGlobeHop(targetID: targetID, remainingHops: remainingHops - 1, gen: gen, hidGlobe: hidGlobe)
        }
    }

    @discardableResult
    func selectInputSource(id targetID: String) -> Bool {
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceID: targetID,
        ]
        guard let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource],
              let target = rawList.first else {
            return false
        }
        let status = TISSelectInputSource(target)
        if status == noErr {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.04) { [weak self] in
                self?.refresh()
            }
            return true
        }
        return false
    }

    private func stringProperty(_ src: TISInputSource, key: CFString) -> String? {
        guard let ptr = TISGetInputSourceProperty(src, key) else { return nil }
        return Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
    }

    private func isChineseSource(id: String, src: TISInputSource) -> Bool {
        let low = id.lowercased()
        if low.contains("opdrime") || low.contains("scim") || low.contains("tcim") || low.contains("pinyin") ||
           low.contains("wubi") || low.contains("shuangpin") || low.contains("chinese") || low.contains("rime") {
            return true
        }
        if let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceLanguages) {
            let langs = Unmanaged<CFArray>.fromOpaque(ptr).takeUnretainedValue() as? [String] ?? []
            if langs.contains(where: { $0.hasPrefix("zh") }) { return true }
        }
        return false
    }

    private func makeShortName(id: String, localized: String, isChinese: Bool) -> String {
        let low = id.lowercased()
        if low.contains("opdrime") { return OPDL10n.s(en: "OPD pinyin", zh: "OPD 拼音") }
        if low.contains("itabc") || low.contains("pinyin") { return OPDL10n.s(en: "Simplified Pinyin", zh: "简体拼音") }
        if low.contains("wubi") { return OPDL10n.s(en: "Wubi", zh: "五笔") }
        if low.hasSuffix(".abc") || localized == "ABC" { return "ABC" }
        if low.hasSuffix(".us") || localized == "U.S." { return "English" }
        if isChinese && localized.count > 8 { return OPDL10n.s(en: "Chinese", zh: "中文") }
        return localized
    }
}

// Route dictation through the focused editor so macOS handles language,
// microphone access and the first-use confirmation in the right process.
enum OPDSystemDictation {
    static func pressMenuItem(pid: pid_t) -> Bool {
        guard AXIsProcessTrusted(), !IsSecureEventInputEnabled() else { return false }
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.12)
        func attribute(_ element: AXUIElement, _ name: String) -> CFTypeRef? {
            var value: CFTypeRef?
            AXUIElementCopyAttributeValue(element, name as CFString, &value)
            return value
        }
        func children(_ element: AXUIElement) -> [AXUIElement] {
            attribute(element, kAXChildrenAttribute) as? [AXUIElement] ?? []
        }
        guard let bar = attribute(app, kAXMenuBarAttribute), CFGetTypeID(bar) == AXUIElementGetTypeID() else { return false }
        let resources = Bundle(for: NSApplication.self)
        let edit = resources.localizedString(forKey: "Edit", value: nil, table: "InputManager")
        let commands = ["Start Dictation…", "Start Dictation", "Stop Dictation", "Cancel Dictation"]
        let titles = Set(commands + commands.map { resources.localizedString(forKey: $0, value: nil, table: "DictationManager") })
        for item in children(bar as! AXUIElement) {
            guard let name = attribute(item, kAXTitleAttribute) as? String, name == edit || name == "Edit",
                  let menu = children(item).first else { continue }
            for command in children(menu) {
                guard let title = attribute(command, kAXTitleAttribute) as? String, titles.contains(title),
                      !IsSecureEventInputEnabled(), !Task.isCancelled,
                      NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { continue }
                return AXUIElementPerformAction(command, kAXPressAction as CFString) == .success
            }
        }
        return false
    }

    @MainActor
    static func openSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.Keyboard-Settings.extension?Dictation") {
            NSWorkspace.shared.open(url)
        }
    }
}

// IMK presents its candidate bar as an AX list in the client application's window tree.
// Keep the original elements for AXPress, including duplicate strings and non-visible rows.
actor OPDSystemCandidates {
    private struct List {
        let window: AXUIElement
        let element: AXUIElement
    }

    private var owner: pid_t = 0
    private var list: List?
    private var buttons: [AXUIElement] = []
    private var titles: [String] = []
    private var generation: UInt64 = 0
    private var originalPosition: CGPoint?
    private var parkedPosition: CGPoint?
    private static let pageSize = 24

    nonisolated private func attribute(_ element: AXUIElement, _ key: String) -> CFTypeRef? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, key as CFString, &value) == .success else { return nil }
        return value
    }

    nonisolated private func title(_ element: AXUIElement) -> String? {
        if let text = attribute(element, kAXTitleAttribute) as? String, !text.isEmpty { return text }
        return attribute(element, kAXDescriptionAttribute) as? String
    }

    private func candidateList(in window: AXUIElement) -> List? {
        guard attribute(window, kAXSubroleAttribute) as? String == kAXDialogSubrole,
              let children = attribute(window, kAXChildrenAttribute) as? [AXUIElement],
              let element = children.first(where: {
                  attribute($0, kAXIdentifierAttribute) as? String == "InputMethodCandidateList"
              }) else { return nil }
        return List(window: window, element: element)
    }

    private func candidateList(pid: pid_t) -> List? {
        guard pid > 0, AXIsProcessTrusted(), !IsSecureEventInputEnabled() else { return nil }
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.06)
        guard let windows = attribute(app, kAXWindowsAttribute) as? [AXUIElement] else { return nil }
        for window in windows {
            guard !Task.isCancelled else { return nil }
            if let current = candidateList(in: window) { return current }
        }
        return nil
    }

    private func adopt(_ current: List, pid: pid_t) {
        if let list, owner == pid, CFEqual(list.window, current.window) {
            if !CFEqual(list.element, current.element) {
                self.list = current
                buttons = []
                titles = []
                generation &+= 1
            }
            return
        }
        clear()
        owner = pid
        list = current
    }

    // IMK moves the same panel back to the insertion point on subsequent
    // keystrokes. Reposition it before fetching any candidate strings.
    func windowChanged(_ element: AXUIElement, layout: Bool, pid: pid_t, behind rect: CGRect) {
        guard !Task.isCancelled, !IsSecureEventInputEnabled(),
              NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
        if let list, owner == pid {
            if CFEqual(list.window, element) {
                park(list, behind: rect)
                return
            }
            if layout && CFEqual(list.element, element), let target = parkedPosition {
                // IMK sends the layout change before resetting the origin. Put the
                // move on the client queue immediately, without an AX frame read.
                _ = move(list.window, to: target)
                return
            }
        }
        let window: AXUIElement
        if layout {
            guard attribute(element, kAXIdentifierAttribute) as? String == "InputMethodCandidateList",
                  let ref = attribute(element, kAXWindowAttribute), CFGetTypeID(ref) == AXUIElementGetTypeID() else { return }
            window = ref as! AXUIElement
        } else {
            window = element
        }
        if let current = candidateList(in: window) {
            adopt(current, pid: pid)
            park(current, behind: rect)
        }
    }

    private func point(_ window: AXUIElement) -> CGPoint? {
        guard let value = attribute(window, kAXPositionAttribute), CFGetTypeID(value) == AXValueGetTypeID() else { return nil }
        var point = CGPoint.zero
        return AXValueGetValue(value as! AXValue, .cgPoint, &point) ? point : nil
    }

    private func move(_ window: AXUIElement, to position: CGPoint) -> Bool {
        var position = position
        guard let value = AXValueCreate(.cgPoint, &position) else { return false }
        return AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, value) == .success
    }

    // AXSize is read-only for IMK's panel. If it exceeds the floating keyboard,
    // park it beyond the display union while the inline list owns presentation.
    private func park(_ list: List, behind rect: CGRect) {
        guard !rect.isEmpty else { restorePosition(); return }
        let keys = [kAXPositionAttribute, kAXSizeAttribute] as CFArray
        var values: CFArray?
        guard AXUIElementCopyMultipleAttributeValues(list.window, keys, [], &values) == .success,
              let pair = values as? [AXValue], pair.count == 2,
              CFGetTypeID(pair[0]) == AXValueGetTypeID(), CFGetTypeID(pair[1]) == AXValueGetTypeID() else { return }
        var current = CGPoint.zero
        var size = CGSize.zero
        guard AXValueGetValue(pair[0], .cgPoint, &current), AXValueGetValue(pair[1], .cgSize, &size),
              size.width > 0, size.height > 0 else { return }
        let target: CGPoint
        if size.width <= rect.width - 12 && size.height <= rect.height - 12 {
            target = CGPoint(x: (rect.midX - size.width / 2).rounded(), y: (rect.midY - size.height / 2).rounded())
        } else {
            var displays = [CGDirectDisplayID](repeating: 0, count: 32)
            var count: UInt32 = 0
            guard CGGetActiveDisplayList(UInt32(displays.count), &displays, &count) == .success else { return }
            let rightEdge = displays.prefix(Int(count)).reduce(rect.maxX) { max($0, CGDisplayBounds($1).maxX) }
            target = CGPoint(x: rightEdge + 32, y: rect.minY)
        }
        guard current != target, !Task.isCancelled, move(list.window, to: target) else { return }
        if current != parkedPosition { originalPosition = current }
        parkedPosition = target
    }

    private func restorePosition() {
        if let list, let originalPosition, let parkedPosition, point(list.window) == parkedPosition {
            _ = move(list.window, to: originalPosition)
        }
        originalPosition = nil
        parkedPosition = nil
    }

    func clear() {
        restorePosition()
        list = nil
        buttons = []
        titles = []
        owner = 0
        generation &+= 1
    }

    // Each title is a cross-process call. Yield the window actor while reading
    // them, so a large candidate page cannot hold up an IMK movement notification.
    nonisolated private func readTitles(_ rows: [AXUIElement]) async -> [String]? {
        var words: [String] = []
        for row in rows {
            guard !Task.isCancelled, let text = title(row), !text.isEmpty else { return nil }
            words.append(text)
        }
        return words
    }

    func snapshot(pid: pid_t, behind rect: CGRect, more: Bool = false) async -> OPDCandidateSnapshot {
        guard let current = candidateList(pid: pid), !Task.isCancelled else {
            if !Task.isCancelled { clear() }
            return .empty
        }
        adopt(current, pid: pid)
        park(current, behind: rect)
        var count = 0
        let key = kAXChildrenAttribute as CFString
        let limit = max(Self.pageSize, buttons.count + (more ? Self.pageSize : 0))
        var elements: CFArray?
        guard AXUIElementGetAttributeValueCount(current.element, key, &count) == .success, count > 0,
              AXUIElementCopyAttributeValues(current.element, key, 0, min(count, limit), &elements) == .success,
              let rows = elements as? [AXUIElement], !rows.isEmpty else {
            clear()
            return .empty
        }
        let previous = generation
        let words = await readTitles(rows)
        guard generation == previous, owner == pid, !Task.isCancelled else { return .empty }
        guard let words, !IsSecureEventInputEnabled() else {
            clear()
            return .empty
        }
        let selection = (attribute(current.element, kAXSelectedChildrenAttribute) as? [AXUIElement])?.first
        let index = selection.flatMap { selected in rows.firstIndex { CFEqual($0, selected) } } ?? -1
        if titles != words { generation &+= 1 }
        buttons = rows
        titles = words
        return OPDCandidateSnapshot(isComposing: true, candidates: words, highlightedIndex: index,
                                    page: (words.count - 1) / Self.pageSize, isLastPage: words.count >= count,
                                    generation: generation)
    }

    func select(index: Int, generation expected: UInt64, pid: pid_t) -> Bool {
        guard owner == pid, expected == generation, buttons.indices.contains(index), let list,
              let current = candidateList(pid: pid), CFEqual(current.element, list.element) else { return false }
        var result: CFArray?
        guard AXUIElementCopyAttributeValues(current.element, kAXChildrenAttribute as CFString, index, 1, &result) == .success,
              let row = (result as? [AXUIElement])?.first, CFEqual(row, buttons[index]),
              title(row) == titles[index],
              !IsSecureEventInputEnabled(), !Task.isCancelled else { return false }
        return AXUIElementPerformAction(row, kAXPressAction as CFString) == .success
    }
}
