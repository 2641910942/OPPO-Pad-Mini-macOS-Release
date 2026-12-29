// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple HI-Aligned 4-Row Virtual Keyboard Layout Builder for OPD2515 (8.8" OLED).
//
// Orientation & Mode Separation:
//   - Portrait Docked (handheld 2-thumb): minimal 4-row layout — NO left Tab/CapsLock,
//     NO bottom 4 arrow keys, wide spacebar (~45%), spacious letter keys (>= 52 pt @ 2.5x).
//   - Landscape Comfort (default): removes redundant right Cmd and 4 arrow keys.
//   - Landscape Pro (desk/terminal): retains Tab, CapsLock, Ctrl/Opt/Cmd, and arrow cluster.
//   - Floating Mini: compact 4-row layout with prominent bottom Grabber capsule.
//   - Split Thumb: independently sized five- and six-key wings.
//
// STRICT VISUAL RULE: ZERO Emoji characters anywhere. Every icon is a native SF Symbol.

import Carbon
import CoreGraphics
import Foundation

enum OPDKeyboardLayer: Int {
    case letters = 0
    case numbers = 1
    case symbols = 2
}

enum OPDLandscapeLayoutStyle: Int, CaseIterable {
    case comfort = 0
    case pro = 1

    var label: String {
        switch self {
        case .comfort: return OPDL10n.s(en: "Comfortable", zh: "舒适")
        case .pro:     return OPDL10n.s(en: "Pro (including arrow keys)", zh: "Pro（含方向键）")
        }
    }
}

enum OPDShortcutBarPage: Int, CaseIterable {
    case quickType = 0
    case daily = 1
    case terminal = 2
    case functionKeys = 3
}

struct OPDKeyVariant: Equatable {
    let display: String
    let usage: UInt8
    let mods: UInt8
    let unicodeText: String?

    init(display: String, usage: UInt8, mods: UInt8, unicodeText: String? = nil) {
        self.display = display
        self.usage = usage
        self.mods = mods
        self.unicodeText = unicodeText
    }
}

enum OPDKeyRole: Equatable {
    case character(
        usage: UInt8,
        primaryShift: Bool,
        label: String,
        shiftedLabel: String?,
        flickLabel: String?,
        flickUsage: UInt8?,
        flickShift: Bool,
        variants: [OPDKeyVariant]
    )
    case modifier(bit: UInt8, symbol: String, compactLabel: String)
    case capsLock
    case backspace
    case forwardDelete
    case enter
    case tab
    case space
    case globe
    case emoji
    case dictation
    case japaneseMode(String)
    case kanaModifier
    case dismiss
    case layerSwitch(target: OPDKeyboardLayer, label: String)
    case arrow(usage: UInt8, symbol: String)
    case combo(mods: UInt8, usage: UInt8, symbol: String?, label: String)
    case shortcutPage(OPDShortcutBarPage)
    case quickTypeCandidate(index: Int, text: String)
    case comboDeck
    /// Shortcut bar special orb key: customizable HID key (default Right Command) or Globe.
    case fnKey
    /// Shortcut bar D-pad key: tap toggles floating D-pad island; press & drag moves cursor.
    case dpad
    /// Shortcut bar dedicated cursor trackpad key: press & drag immediately moves cursor.
    case cursorPad
    /// Shortcut bar edge cycle key: cycles bottom / left / top / right edge.
    case barEdgeCycle
    /// Shortcut bar keyboard key: tap=expand, swipe down=hide, swipe up=pin.
    case expandKeyboard
    case literalText(String)
    case spacer
}

enum OPDKeyStyle: Equatable {
    case standard
    case function
    case accent
    case shortcut
    case spacebar
}

struct OPDKeySpec: Identifiable, Equatable {
    let id: String
    let role: OPDKeyRole
    let style: OPDKeyStyle
    let weight: CGFloat
    let sfSymbol: String?
    let secondaryHint: String?

    init(
        id: String,
        role: OPDKeyRole,
        style: OPDKeyStyle = .standard,
        weight: CGFloat = 1.0,
        sfSymbol: String? = nil,
        secondaryHint: String? = nil
    ) {
        self.id = id
        self.role = role
        self.style = style
        self.weight = weight
        self.sfSymbol = sfSymbol
        self.secondaryHint = secondaryHint
    }
}

struct OPDCustomShortcut: Codable, Equatable, Identifiable {
    let id: String
    var label: String
    var symbol: String?
    var mods: UInt8
    var usage: UInt8

    static let presets: [OPDCustomShortcut] = [
        OPDCustomShortcut(id: "newtab",    label: OPDL10n.s(en: "New Tab", zh: "新标签"),  symbol: "plus.square",      mods: OPDHidMod.cmd,                    usage: 0x17),
        OPDCustomShortcut(id: "cmdpal",    label: OPDL10n.s(en: "Command Palette", zh: "命令板"),  symbol: "command.square",   mods: OPDHidMod.cmd | OPDHidMod.shift,  usage: 0x13),
        OPDCustomShortcut(id: "termback",  label: OPDL10n.s(en: "Switch Terminal", zh: "终端切换"), symbol: "apple.terminal",   mods: OPDHidMod.ctrl,                   usage: 0x35),
        OPDCustomShortcut(id: "reload",    label: OPDL10n.s(en: "Refresh", zh: "刷新"),    symbol: "arrow.clockwise",  mods: OPDHidMod.cmd,                    usage: 0x15),
        OPDCustomShortcut(id: "back",      label: OPDL10n.s(en: "Return", zh: "返回"),    symbol: "chevron.left",     mods: OPDHidMod.cmd,                    usage: 0x2F),
        OPDCustomShortcut(id: "forward",   label: OPDL10n.s(en: "Forward", zh: "前进"),    symbol: "chevron.right",    mods: OPDHidMod.cmd,                    usage: 0x30),
        OPDCustomShortcut(id: "quit",      label: OPDL10n.s(en: "Quit", zh: "退出"),    symbol: "power",            mods: OPDHidMod.cmd,                    usage: 0x14),
        OPDCustomShortcut(id: "shot4",     label: OPDL10n.s(en: "Screenshot", zh: "截屏"),    symbol: "camera.viewfinder",mods: OPDHidMod.cmd | OPDHidMod.shift,  usage: 0x21),
        OPDCustomShortcut(id: "forcequit", label: OPDL10n.s(en: "Force Quit", zh: "强制退出"), symbol: "xmark.octagon",    mods: OPDHidMod.cmd | OPDHidMod.opt,    usage: 0x29),
    ]

    static let defaultSlots: [OPDCustomShortcut] = [presets[0], presets[1], presets[2]]
}

// Standard USB HID Usage Page 0x07 modifier bits & key codes
enum OPDHidMod {
    static let ctrl:  UInt8 = 0x01
    static let shift: UInt8 = 0x02
    static let opt:   UInt8 = 0x04
    static let cmd:   UInt8 = 0x08
}

enum OPDHidKey {
    static let a: UInt8 = 0x04
    static let c: UInt8 = 0x06
    static let d: UInt8 = 0x07
    static let e: UInt8 = 0x08
    static let f: UInt8 = 0x09
    static let h: UInt8 = 0x0B
    static let k: UInt8 = 0x0E
    static let l: UInt8 = 0x0F
    static let m: UInt8 = 0x10
    static let n: UInt8 = 0x11
    static let p: UInt8 = 0x13
    static let q: UInt8 = 0x14
    static let r: UInt8 = 0x15
    static let s: UInt8 = 0x16
    static let t: UInt8 = 0x17
    static let v: UInt8 = 0x19
    static let w: UInt8 = 0x1A
    static let x: UInt8 = 0x1B
    static let z: UInt8 = 0x1D

    static let num1: UInt8 = 0x1E
    static let num2: UInt8 = 0x1F
    static let num3: UInt8 = 0x20
    static let num4: UInt8 = 0x21
    static let num5: UInt8 = 0x22
    static let num6: UInt8 = 0x23
    static let num7: UInt8 = 0x24
    static let num8: UInt8 = 0x25
    static let num9: UInt8 = 0x26
    static let num0: UInt8 = 0x27

    static let enter: UInt8 = 0x28
    static let escape: UInt8 = 0x29
    static let backspace: UInt8 = 0x2A
    static let tab: UInt8 = 0x2B
    static let space: UInt8 = 0x2C
    static let minus: UInt8 = 0x2D
    static let equal: UInt8 = 0x2E
    static let lBracket: UInt8 = 0x2F
    static let rBracket: UInt8 = 0x30
    static let backslash: UInt8 = 0x31
    static let semicolon: UInt8 = 0x33
    static let quote: UInt8 = 0x34
    static let grave: UInt8 = 0x35
    static let comma: UInt8 = 0x36
    static let period: UInt8 = 0x37
    static let slash: UInt8 = 0x38
    static let capsLock: UInt8 = 0x39

    static let f1: UInt8 = 0x3A
    static let home: UInt8 = 0x4A
    static let pageUp: UInt8 = 0x4B
    static let forwardDelete: UInt8 = 0x4C
    static let end: UInt8 = 0x4D
    static let pageDown: UInt8 = 0x4E
    static let rightArrow: UInt8 = 0x4F
    static let leftArrow: UInt8 = 0x50
    static let downArrow: UInt8 = 0x51
    static let upArrow: UInt8 = 0x52
}

// MARK: - Top Bar Action Model (Context-Pruned, 3–6 items for normal text)

enum OPDTopBarAction: Equatable {
    case combo(mods: UInt8, usage: UInt8)
    case literal(String)
    case pasteAndGo
    case clearField
    case quickType(index: Int, text: String)
    case openMoreMenu
    case spacer
}

struct OPDTopBarItem: Identifiable, Equatable {
    let id: String
    let label: String
    let symbol: String?
    let action: OPDTopBarAction
    let isEmphasized: Bool
    let isFlexible: Bool
    let minWidth: CGFloat

    init(
        id: String,
        label: String = "",
        symbol: String? = nil,
        action: OPDTopBarAction,
        isEmphasized: Bool = false,
        isFlexible: Bool = false,
        minWidth: CGFloat = 44.0
    ) {
        self.id = id
        self.label = label
        self.symbol = symbol
        self.action = action
        self.isEmphasized = isEmphasized
        self.isFlexible = isFlexible
        self.minWidth = minWidth
    }
}

// Physical positions are stable across input sources. Carbon translates each
// position twice so a key's artwork and the HID report always use the same layer.
struct OPDSystemKeymap: Equatable {
    struct Key: Equatable {
        let usage: UInt8
        let plain: String
        let shifted: String

        var isLetterOrMark: Bool {
            plain.unicodeScalars.contains { CharacterSet.letters.contains($0) || CharacterSet.nonBaseCharacters.contains($0) }
        }
    }

    let rows: [[Key]]
    let isQWERTY: Bool
    let strokes: [String: OPDKeyVariant]

    // USB keyboard usage -> macOS virtual key, in physical row order.
    private static let positions: [[(UInt8, UInt16)]] = [
        [(0x35, 50), (0x1E, 18), (0x1F, 19), (0x20, 20), (0x21, 21), (0x22, 23), (0x23, 22),
         (0x24, 26), (0x25, 28), (0x26, 25), (0x27, 29), (0x2D, 27), (0x2E, 24)],
        [(0x14, 12), (0x1A, 13), (0x08, 14), (0x15, 15), (0x17, 17), (0x1C, 16), (0x18, 32),
         (0x0C, 34), (0x12, 31), (0x13, 35), (0x2F, 33), (0x30, 30), (0x31, 42)],
        [(0x04, 0), (0x16, 1), (0x07, 2), (0x09, 3), (0x0A, 5), (0x0B, 4),
         (0x0D, 38), (0x0E, 40), (0x0F, 37), (0x33, 41), (0x34, 39)],
        [(0x1D, 6), (0x1B, 7), (0x06, 8), (0x19, 9), (0x05, 11),
         (0x11, 45), (0x10, 46), (0x36, 43), (0x37, 47), (0x38, 44)]
    ]

    init?(source: TISInputSource) {
        guard let property = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) else { return nil }
        let data = Unmanaged<CFData>.fromOpaque(property).takeUnretainedValue()
        guard CFDataGetLength(data) >= MemoryLayout<UCKeyboardLayout>.size,
              let bytes = CFDataGetBytePtr(data) else { return nil }
        let layout = UnsafeRawPointer(bytes).assumingMemoryBound(to: UCKeyboardLayout.self)
        let keyboardType = UInt32(LMGetKbdType())
        func translate(_ key: UInt16, shift: Bool) -> String? {
            var deadState: UInt32 = 0
            var output = [UniChar](repeating: 0, count: 16)
            var length = 0
            let status = UCKeyTranslate(layout, key, UInt16(kUCKeyActionDisplay),
                                        shift ? UInt32(shiftKey >> 8) : 0, keyboardType,
                                        OptionBits(kUCKeyTranslateNoDeadKeysMask), &deadState,
                                        output.count, &length, &output)
            guard status == noErr, length > 0 else { return nil }
            let text = String(utf16CodeUnits: output, count: length)
            return text.rangeOfCharacter(from: .controlCharacters) == nil ? text : nil
        }

        rows = withExtendedLifetime(data) {
            Self.positions.map { row in
                row.compactMap { usage, code in
                    guard let plain = translate(code, shift: false) else { return nil }
                    return Key(usage: usage, plain: plain, shifted: translate(code, shift: true) ?? plain)
                }
            }
        }
        guard rows.dropFirst().allSatisfy({ !$0.isEmpty }) else { return nil }
        var map: [String: OPDKeyVariant] = [:]
        for key in rows.joined() {
            if map[key.shifted] == nil {
                map[key.shifted] = OPDKeyVariant(display: key.shifted, usage: key.usage, mods: OPDHidMod.shift)
            }
            map[key.plain] = OPDKeyVariant(display: key.plain, usage: key.usage, mods: 0)
        }
        strokes = map
        let letters = rows.dropFirst().map { $0.filter(\.isLetterOrMark).map(\.plain).joined() }
        isQWERTY = letters == ["qwertyuiop", "asdfghjkl", "zxcvbnm"]
            && !rows[0].contains(where: \.isLetterOrMark)
    }

    static func source(withID id: String) -> TISInputSource? {
        let filter = [kTISPropertyInputSourceID: id] as CFDictionary
        return (TISCreateInputSourceList(filter, true)?.takeRetainedValue() as? [TISInputSource])?.first
    }

    func localizedRows(_ base: [[OPDKeySpec]], compact: Bool) -> [[OPDKeySpec]] {
        var result = base
        let extras = rows[0].filter(\.isLetterOrMark)
        let hasNumberPlane = extras.count >= 3
        let originals = base.flatMap { $0 }
        var characters: [UInt8: OPDKeySpec] = [:]
        for key in originals {
            if case .character(let usage, _, _, _, _, _, _, _) = key.role { characters[usage] = key }
        }

        func spec(_ key: Key, guide: String?) -> OPDKeySpec {
            let stroke = guide.flatMap { strokes[$0] }
            let alternates = OPDIPadOSVariants.variants(for: key.plain).compactMap { value -> OPDKeyVariant? in
                guard value != key.plain else { return nil }
                return strokes[value] ?? OPDKeyVariant(display: value, usage: 0, mods: 0, unicodeText: value)
            }
            return OPDKeySpec(id: characters[key.usage]?.id ?? "hid_\(key.usage)", role: .character(
                usage: key.usage, primaryShift: false, label: key.plain, shiftedLabel: key.shifted,
                flickLabel: guide, flickUsage: guide == nil ? nil : (stroke?.usage ?? 0),
                flickShift: stroke?.mods == OPDHidMod.shift, variants: alternates))
        }

        // Keep the core positions even when a letter moves to punctuation (e.g. AZERTY).
        // Add script-bearing edge keys, and promote a populated digit row to a fourth row.
        for index in 0..<3 {
            let row = base[index]
            let positions = row.indices.filter { if case .character = row[$0].role { return true }; return false }
            guard let first = positions.first, let last = positions.last else { continue }
            let minimum = [10, 9, compact ? 7 : 9][index]
            var keys = rows[index + 1].enumerated().compactMap { offset, key in
                offset < minimum || key.isLetterOrMark || key.shifted.first?.isLetter == true ? key : nil
            }
            if index == 0 && !hasNumberPlane { keys += extras }
            let body = keys.enumerated().map { offset, key -> OPDKeySpec in
                var guide: String?
                if !compact && !hasNumberPlane && offset < positions.count,
                   case .character(_, _, _, _, let alt, _, _, _) = row[positions[offset]].role {
                    guide = alt
                }
                return spec(key, guide: guide)
            }
            result[index] = Array(row[..<first]) + body + Array(row.dropFirst(last + 1))
        }
        if hasNumberPlane {
            result.insert(rows[0].map { spec($0, guide: nil) }, at: 0)
        }
        return result
    }
}

// Kotoeri's "Roman" submode is Latin input. Romaji-to-kana conversion is a
// Japanese submode of the RomajiTyping input method.
enum OPDJapaneseMode: Equatable {
    case none, latin, romaji, hiragana, katakana

    static let kanaID = "com.apple.inputmethod.Kotoeri.KanaTyping.Japanese"

    init(sourceID: String) {
        guard sourceID.hasPrefix("com.apple.inputmethod.Kotoeri.") else {
            self = .none
            return
        }
        if sourceID.hasSuffix(".Roman") || sourceID.hasSuffix(".FullWidthRoman") {
            self = .latin
        } else if sourceID.hasPrefix(Self.kanaID) {
            self = sourceID.hasSuffix("Katakana") ? .katakana : .hiragana
        } else {
            self = .romaji
        }
    }

    var isKana: Bool { self == .hiragana || self == .katakana }
}

// The kana grid and flick directions are presentation choices. Resolve all strokes from the live input source.
enum OPDKana {
    static let docked = [
        "「わらやまはなたさかあ", "？をり　みひにちしきい", "！んるゆむふぬつすくう",
        "、ーれ　めへねてせけえ", "。小ろよもほのとそこお"
    ]
    static let floating = ["あかさ", "たなは", "まやら", "小わ、"]
    // Center, left, up, right, down.
    static let groups: [String: String] = [
        "あ": "あいうえお", "か": "かきくけこ", "さ": "さしすせそ", "た": "たちつてと",
        "な": "なにぬねの", "は": "はひふへほ", "ま": "まみむめも", "や": "や「ゆ」よ",
        "ら": "らりるれろ", "わ": "わをんー〜", "、": "、。？！・"
    ]
    static let small: [String: String] = [
        "あ": "ぁ", "い": "ぃ", "う": "ぅ", "え": "ぇ", "お": "ぉ",
        "つ": "っ", "や": "ゃ", "ゆ": "ゅ", "よ": "ょ"
    ]

    static func choice(base: String, dx: CGFloat, dy: CGFloat) -> String {
        guard let group = groups[base], hypot(dx, dy) >= 12 else { return base }
        let index = abs(dx) > abs(dy) ? (dx < 0 ? 1 : 3) : (dy < 0 ? 2 : 4)
        return String(group[group.index(group.startIndex, offsetBy: index)])
    }

    static func display(_ kana: String, katakana: Bool) -> String {
        guard katakana, let scalar = kana.unicodeScalars.first, (0x3041...0x3096).contains(scalar.value),
              let value = UnicodeScalar(scalar.value + 0x60) else { return kana }
        return String(value)
    }

    static func key(_ base: String, compact: Bool, smallMode: Bool, katakana: Bool, strokes: [String: OPDKeyVariant]) -> OPDKeySpec {
        let id = "kana_" + base
        if base == "小" { return OPDKeySpec(id: id, role: .kanaModifier) }
        let glyph = smallMode ? small[base] ?? base : base
        let stroke = strokes[glyph]
        var label = display(glyph, katakana: katakana)
        if base == "「" { label = "「」" }
        if base == "、" && compact { label = "、。?!" }
        var variants: [OPDKeyVariant] = []
        if base == "「" { variants = ["「", "」"].compactMap { strokes[$0] } }
        return OPDKeySpec(id: id, role: .character(
            usage: stroke?.usage ?? 0, primaryShift: stroke?.mods == OPDHidMod.shift,
            label: label, shiftedLabel: label, flickLabel: nil, flickUsage: nil, flickShift: false, variants: variants))
    }
}

/// Curated key definition for the customizable zones of the shortcut bar.
struct OPDBarKeyPreset: Identifiable, Equatable {
    let id: String
    let title: String
    let display: String
    let sfSymbol: String?
    let spec: OPDKeySpec

    static func single(_ id: String, title: String, display: String, symbol: String? = nil, role: OPDKeyRole) -> OPDBarKeyPreset {
        OPDBarKeyPreset(id: id, title: title, display: display, sfSymbol: symbol,
                        spec: OPDKeySpec(id: id, role: role, weight: 1, sfSymbol: symbol))
    }

    static func combo(_ id: String, title: String, display: String, mods: UInt8, usage: UInt8, symbol: String? = nil) -> OPDBarKeyPreset {
        let label = symbol == nil ? display : ""
        return OPDBarKeyPreset(id: id, title: title, display: display, sfSymbol: symbol,
                               spec: OPDKeySpec(id: id, role: .combo(mods: mods, usage: usage, symbol: symbol, label: label),
                                                weight: 1, sfSymbol: symbol))
    }

    static var singleWhitelist: [OPDBarKeyPreset] {
        [
            .single("esc", title: OPDL10n.s(en: "Esc", zh: "退出 (Esc)"), display: "⎋", symbol: "escape",
                    role: .combo(mods: 0, usage: OPDHidKey.escape, symbol: "escape", label: "")),
            .single("tab", title: OPDL10n.s(en: "Tab", zh: "制表 (Tab)"), display: "⇥", symbol: "arrow.right.to.line",
                    role: .combo(mods: 0, usage: OPDHidKey.tab, symbol: "arrow.right.to.line", label: "")),
            .single("dpad", title: OPDL10n.s(en: "D-pad / Drag Cursor", zh: "方向键 / 拖动光标"), display: "D-pad", symbol: "dpad", role: .dpad),
            .single("cursor", title: OPDL10n.s(en: "Cursor Trackpad", zh: "独立光标拖动键"), display: "光标", symbol: "character.cursor.ibeam", role: .cursorPad),
            .single("bs", title: OPDL10n.s(en: "Backspace", zh: "退格"), display: "⌫", symbol: "delete.left", role: .backspace),
            .single("ret", title: OPDL10n.s(en: "Return", zh: "回车"), display: "⏎", symbol: "return", role: .enter),
            .single("slash", title: OPDL10n.s(en: "Slash (/)", zh: "斜杠 (/)"), display: "/", role: .literalText("/")),
            .single("at", title: OPDL10n.s(en: "At (@)", zh: "艾特 (@)"), display: "@", role: .literalText("@")),
            .single("space", title: OPDL10n.s(en: "Space", zh: "空格"), display: "␣", symbol: "space",
                    role: .combo(mods: 0, usage: OPDHidKey.space, symbol: "space", label: "")),
            .single("fdel", title: OPDL10n.s(en: "Forward Delete", zh: "前向删除"), display: "⌦", symbol: "delete.right",
                    role: .combo(mods: 0, usage: OPDHidKey.forwardDelete, symbol: "delete.right", label: "")),
        ]
    }

    static var comboWhitelist: [OPDBarKeyPreset] {
        [
            .combo("copy", title: OPDL10n.s(en: "Copy", zh: "复制"), display: "⌘C", mods: OPDHidMod.cmd, usage: OPDHidKey.c),
            .combo("paste", title: OPDL10n.s(en: "Paste", zh: "粘贴"), display: "⌘V", mods: OPDHidMod.cmd, usage: OPDHidKey.v),
            .combo("undo", title: OPDL10n.s(en: "Undo", zh: "撤销"), display: "⌘Z", mods: OPDHidMod.cmd, usage: OPDHidKey.z, symbol: "arrow.uturn.backward"),
            .combo("shifttab", title: OPDL10n.s(en: "Shift+Tab", zh: "切模式 (⇧⇥)"), display: "⇧⇥", mods: OPDHidMod.shift, usage: OPDHidKey.tab),
            .combo("ctrlc", title: OPDL10n.s(en: "Ctrl+C", zh: "终端中断 (⌃C)"), display: "⌃C", mods: OPDHidMod.ctrl, usage: OPDHidKey.c),
            .combo("redo", title: OPDL10n.s(en: "Redo", zh: "重做"), display: "⇧⌘Z", mods: OPDHidMod.cmd | OPDHidMod.shift, usage: OPDHidKey.z, symbol: "arrow.uturn.forward"),
            .combo("cut", title: OPDL10n.s(en: "Cut", zh: "剪切"), display: "⌘X", mods: OPDHidMod.cmd, usage: OPDHidKey.x),
            .combo("selectall", title: OPDL10n.s(en: "Select All", zh: "全选"), display: "⌘A", mods: OPDHidMod.cmd, usage: OPDHidKey.a),
            .combo("shiftret", title: OPDL10n.s(en: "Newline (⇧⏎)", zh: "换行 (⇧⏎)"), display: "⇧⏎", mods: OPDHidMod.shift, usage: OPDHidKey.enter),
            .combo("clear", title: OPDL10n.s(en: "Clear (⌘K)", zh: "清屏 (⌘K)"), display: "⌘K", mods: OPDHidMod.cmd, usage: OPDHidKey.k),
            .combo("shot4", title: OPDL10n.s(en: "Screenshot", zh: "区域截屏"), display: "⇧⌘4", mods: OPDHidMod.cmd | OPDHidMod.shift, usage: OPDHidKey.num4, symbol: "camera.viewfinder"),
            .combo("closetab", title: OPDL10n.s(en: "Close Tab", zh: "关标签"), display: "⌘W", mods: OPDHidMod.cmd, usage: OPDHidKey.w),
            .combo("newtab", title: OPDL10n.s(en: "New Tab", zh: "新标签"), display: "⌘T", mods: OPDHidMod.cmd, usage: OPDHidKey.t),
        ]
    }

    static let defaultSingleIDs: [String] = ["esc", "tab", "bs", "ret", "dpad"]
    static let defaultComboIDs: [String] = ["copy", "paste", "undo"]

    static func resolveSpecs(ids: [String], from whitelist: [OPDBarKeyPreset], fallback: [String]) -> [OPDKeySpec] {
        let map = Dictionary(uniqueKeysWithValues: whitelist.map { ($0.id, $0.spec) })
        let picked = ids.compactMap { map[$0] }
        if !picked.isEmpty { return picked }
        return fallback.compactMap { map[$0] }
    }
}

/// Customizable special orb key on the shortcut bar.
enum OPDBarSpecialKey: Int, CaseIterable {
    case rightCmd = 0x80
    case rightOpt = 0x40
    case rightCtrl = 0x10
    case f19 = 0x6E
    case f18 = 0x6D
    case globe = 0xFF

    var sfSymbol: String {
        switch self {
        case .rightCmd:  return "command"
        case .rightOpt:  return "option"
        case .rightCtrl: return "control"
        case .f19, .f18: return "f.cursive"
        case .globe:     return "globe"
        }
    }

    var shortLabel: String? {
        switch self {
        case .f19: return "F19"
        case .f18: return "F18"
        default:   return nil
        }
    }

    var calloutGlyph: String {
        switch self {
        case .rightCmd:  return "⌘"
        case .rightOpt:  return "⌥"
        case .rightCtrl: return "⌃"
        case .f19:       return "F19"
        case .f18:       return "F18"
        case .globe:     return "🌐"
        }
    }

    var label: String {
        switch self {
        case .rightCmd:  return OPDL10n.s(en: "Right Command (Default)", zh: "右 Command（默认）")
        case .rightOpt:  return OPDL10n.s(en: "Right Option", zh: "右 Option")
        case .rightCtrl: return OPDL10n.s(en: "Right Control", zh: "右 Control")
        case .f19:       return "F19"
        case .f18:       return "F18"
        case .globe:     return OPDL10n.s(en: "Switch Input Source", zh: "切换输入法")
        }
    }
}

/// Screen edge where the shortcut bar docks.
enum OPDBarEdge: Int, CaseIterable {
    case bottom = 0
    case left = 1
    case top = 2
    case right = 3

    var isVertical: Bool { self == .left || self == .right }
    var next: OPDBarEdge { OPDBarEdge(rawValue: (rawValue + 1) % 4) ?? .bottom }
    var symbol: String {
        switch self {
        case .bottom: return "rectangle.bottomthird.inset.filled"
        case .left:   return "rectangle.leftthird.inset.filled"
        case .top:    return "rectangle.topthird.inset.filled"
        case .right:  return "rectangle.rightthird.inset.filled"
        }
    }
    var label: String {
        switch self {
        case .bottom: return OPDL10n.s(en: "Bottom", zh: "底部")
        case .left:   return OPDL10n.s(en: "Left", zh: "左侧")
        case .top:    return OPDL10n.s(en: "Top", zh: "顶部")
        case .right:  return OPDL10n.s(en: "Right", zh: "右侧")
        }
    }
}

/// Geometry of the 3-island shortcut bar (leading orb + middle two-zone bar + trailing orb)
/// plus the independent floating D-pad island on the inward side of the bar.
struct OPDBarIslands {
    let leadingOrb: CGRect
    let main: CGRect
    let trailingOrb: CGRect
    let dpad: CGRect
    let separatorRect: CGRect
}

// iPad mini (24B8117). The 320 pt emulated plane sits inside a 7 pt popover inset.
enum OPDKeyboardGeometry {
    static let floatingSide: CGFloat = 334
    static let floatingBar: CGFloat = 56
    static let dockedBar: CGFloat = 54
    static let magneticMargin: CGFloat = 15

    /// Central gap used while the split keyboard is hosted in the native Aqua lock
    /// screen space. AX geometry of the system lock UI on a 1008 pt wide screen:
    /// secure field x 437...570, password-hint button x 589...619 (both 588.5...606.5
    /// from the top, i.e. inside the keyboard band). A 260 pt gap centered on the
    /// screen spans 374...634 and keeps both clear.
    static let lockScreenCenterGap: CGFloat = 260
    /// Zero on the desktop; set to `lockScreenCenterGap` only while the controller
    /// has moved the panel into the lock screen space. Every wing consumer (key
    /// mask, hit testing, backdrop cards, candidate strip, kernel hit rects) reads
    /// `wings(in:)`, so the clearance cannot drift between them.
    static var activeCenterGap: CGFloat = 0

    // Three-island shortcut bar (compact Apple-native proportions matching Combo Deck).
    static let barThickness: CGFloat = 42
    static let barHeight: CGFloat = 42
    static let barCornerRadius: CGFloat = 21
    static let barIslandGap: CGFloat = 12
    static let barOrbSize: CGFloat = 42
    static let barMiniOrbSize: CGFloat = 48
    static let barMiniOrbEdgeMargin: CGFloat = 14
    /// Transparent outer padding around glass cards so NSGlassEffectView's specular rim & shadow never clip at window bounds.
    static let barGlassBleed: CGFloat = 6
    static let barMainPadX: CGFloat = 6
    static let barMainPadY: CGFloat = 4
    static let barMainKeyGap: CGFloat = 2
    static let barMainSepWidth: CGFloat = 9
    static let barDPadKeySize: CGFloat = 38
    static let barDPadKeyGap: CGFloat = 5
    static let barDPadPad: CGFloat = 6
    static let barDPadIslandGap: CGFloat = 8
    static let barDPadCornerRadius: CGFloat = 18
    static let barMaxWidth: CGFloat = 580
    static let barMaxVerticalHeight: CGFloat = 540
    static let barBottomInset: CGFloat = 8
    static var barDPadIslandSize: CGFloat { barDPadKeySize * 3 + barDPadKeyGap * 2 + barDPadPad * 2 }
    static var barDPadHeight: CGFloat { barThickness + barDPadIslandGap + barDPadIslandSize }

    static func barFrame(in screen: CGRect, edge: OPDBarEdge = .bottom, dpadExpanded: Bool = false,
                         miniOrb: Bool = false, swapOrbs: Bool = false) -> CGRect {
        let full = barFullFrame(in: screen, edge: edge, dpadExpanded: miniOrb ? false : dpadExpanded)
        guard miniOrb else { return full }
        // Anchor the 48x48 mini orb near the Special (Cmd) orb, respecting the bezel safety margin.
        let islands = barIslands(in: CGRect(origin: .zero, size: full.size), edge: edge, dpadExpanded: false, flipped: false)
        let localOrb = swapOrbs ? islands.leadingOrb : islands.trailingOrb
        let s = barMiniOrbSize
        let pad = barMiniOrbEdgeMargin
        let cx = full.minX + localOrb.midX
        let cy = full.minY + localOrb.midY
        let x = min(max(screen.minX + pad, cx - s / 2), screen.maxX - s - pad).rounded()
        let y = min(max(screen.minY + pad, cy - s / 2), screen.maxY - s - pad).rounded()
        return CGRect(x: x, y: y, width: s, height: s)
    }

    private static func barFullFrame(in screen: CGRect, edge: OPDBarEdge, dpadExpanded: Bool) -> CGRect {
        let inset = barBottomInset
        let span = (dpadExpanded ? barDPadHeight : barThickness).rounded()
        switch edge {
        case .bottom:
            let w = min(barMaxWidth, max(340, screen.width - 16)).rounded()
            return CGRect(x: (screen.midX - w / 2).rounded(),
                          y: (screen.minY + inset).rounded(),
                          width: w, height: span)
        case .top:
            let w = min(barMaxWidth, max(340, screen.width - 16)).rounded()
            return CGRect(x: (screen.midX - w / 2).rounded(),
                          y: (screen.maxY - inset - span).rounded(),
                          width: w, height: span)
        case .left:
            let h = min(barMaxVerticalHeight, max(380, screen.height - 16)).rounded()
            return CGRect(x: (screen.minX + inset).rounded(),
                          y: (screen.midY - h / 2).rounded(),
                          width: span, height: h)
        case .right:
            let h = min(barMaxVerticalHeight, max(380, screen.height - 16)).rounded()
            return CGRect(x: (screen.maxX - inset - span).rounded(),
                          y: (screen.midY - h / 2).rounded(),
                          width: span, height: h)
        }
    }

    static func barIslands(
        in bounds: CGRect,
        edge: OPDBarEdge = .bottom,
        dpadExpanded: Bool,
        flipped: Bool,
        singleCount: Int = 6,
        totalMiddleCount: Int = 11,
        dpadIndex: Int = 2
    ) -> OPDBarIslands {
        let dpadSize = barDPadIslandSize
        let count = CGFloat(max(1, totalMiddleCount))
        let hasSep = singleCount > 0 && singleCount < totalMiddleCount
        let sepW: CGFloat = hasSep ? barMainSepWidth : 0
        let gapCount = max(0, totalMiddleCount - 1 - (hasSep ? 1 : 0))
        let safeDPadIdx = min(max(0, dpadIndex), max(0, totalMiddleCount - 1))

        func offsetForIndex(_ idx: Int, keySpan: CGFloat) -> CGFloat {
            var off = barMainPadX
            for i in 0..<idx {
                off += keySpan + (hasSep && i == singleCount - 1 ? sepW : barMainKeyGap)
            }
            return off
        }

        if edge.isVertical {
            let barX: CGFloat = (edge == .left) ? bounds.minX : (bounds.maxX - barThickness)
            let topOrbY: CGFloat = flipped ? bounds.minY : (bounds.maxY - barOrbSize)
            let botOrbY: CGFloat = flipped ? (bounds.maxY - barOrbSize) : bounds.minY
            let leadingOrb = CGRect(x: barX, y: topOrbY, width: barThickness, height: barOrbSize)
            let trailingOrb = CGRect(x: barX, y: botOrbY, width: barThickness, height: barOrbSize)
            let mainY = flipped ? (leadingOrb.maxY + barIslandGap) : (trailingOrb.maxY + barIslandGap)
            let mainH = max(120, bounds.height - barOrbSize * 2 - barIslandGap * 2)
            let main = CGRect(x: barX, y: mainY, width: barThickness, height: mainH)

            let usable = main.height - barMainPadX * 2 - sepW - barMainKeyGap * CGFloat(gapCount)
            let keyH = max(18, usable / count)
            let sepRect: CGRect
            if hasSep {
                let sepOff = offsetForIndex(singleCount, keySpan: keyH) - sepW / 2
                let sepY = flipped ? (main.minY + sepOff) : (main.maxY - sepOff)
                sepRect = CGRect(x: main.midX - 8, y: (sepY - 0.5).rounded(), width: 16, height: 1)
            } else {
                sepRect = .zero
            }
            let dpadOff = offsetForIndex(safeDPadIdx, keySpan: keyH) + keyH / 2
            let dpadCenterY = flipped ? (main.minY + dpadOff) : (main.maxY - dpadOff)
            let dpadY = min(max(bounds.minY, (dpadCenterY - dpadSize / 2).rounded()), bounds.maxY - dpadSize)
            let dpadX = (edge == .left) ? (barX + barThickness + barDPadIslandGap) : (barX - barDPadIslandGap - dpadSize)
            let dpad = dpadExpanded ? CGRect(x: dpadX, y: dpadY, width: dpadSize, height: dpadSize) : .zero
            return OPDBarIslands(leadingOrb: leadingOrb, main: main, trailingOrb: trailingOrb, dpad: dpad, separatorRect: sepRect)
        } else {
            let atBottom = (edge == .bottom)
            let barY: CGFloat
            if flipped {
                barY = atBottom ? (bounds.maxY - barThickness) : bounds.minY
            } else {
                barY = atBottom ? bounds.minY : (bounds.maxY - barThickness)
            }
            let leadingOrb = CGRect(x: bounds.minX, y: barY, width: barOrbSize, height: barThickness)
            let trailingOrb = CGRect(x: bounds.maxX - barOrbSize, y: barY, width: barOrbSize, height: barThickness)
            let mainX = leadingOrb.maxX + barIslandGap
            let mainW = max(120, trailingOrb.minX - barIslandGap - mainX)
            let main = CGRect(x: mainX, y: barY, width: mainW, height: barThickness)

            let usable = main.width - barMainPadX * 2 - sepW - barMainKeyGap * CGFloat(gapCount)
            let keyW = max(18, usable / count)
            let sepRect: CGRect
            if hasSep {
                let sepX = main.minX + offsetForIndex(singleCount, keySpan: keyW) - sepW / 2
                sepRect = CGRect(x: (sepX - 0.5).rounded(), y: main.midY - 8, width: 1, height: 16)
            } else {
                sepRect = .zero
            }
            let dpadCenterX = main.minX + offsetForIndex(safeDPadIdx, keySpan: keyW) + keyW / 2
            let dpadX = min(max(bounds.minX, (dpadCenterX - dpadSize / 2).rounded()), bounds.maxX - dpadSize)
            let dpadY: CGFloat
            if flipped {
                dpadY = atBottom ? (barY - barDPadIslandGap - dpadSize) : (barY + barThickness + barDPadIslandGap)
            } else {
                dpadY = atBottom ? (barY + barThickness + barDPadIslandGap) : (barY - barDPadIslandGap - dpadSize)
            }
            let dpad = dpadExpanded ? CGRect(x: dpadX, y: dpadY, width: dpadSize, height: dpadSize) : .zero
            return OPDBarIslands(leadingOrb: leadingOrb, main: main, trailingOrb: trailingOrb, dpad: dpad, separatorRect: sepRect)
        }
    }

    // iPad mini (756 pt portrait) has 318 and 363 pt wings. On wider desktops
    // leave more of the middle free instead of stretching the thumb keys.
    static func wings(in frame: CGRect) -> (left: CGRect, right: CGRect) {
        let reference = min(frame.width, 1000)
        var left = (reference * 0.42).rounded()
        var right = (reference * 0.48).rounded()
        if activeCenterGap > 0, frame.width >= activeCenterGap + 200 {
            let half = (activeCenterGap / 2).rounded()
            left = max(0, (frame.midX - half - frame.minX).rounded())
            right = max(0, (frame.maxX - (frame.midX + half)).rounded())
        }
        return (CGRect(x: frame.minX, y: frame.minY, width: left, height: frame.height),
                CGRect(x: frame.maxX - right, y: frame.minY, width: right, height: frame.height))
    }

    static func floatingSize(in screen: CGRect) -> CGSize {
        let side = min(floatingSide, screen.width, screen.height)
        return CGSize(width: side, height: side)
    }

    static func dockedHeight(in screen: CGRect) -> CGFloat {
        // TUIKeyplane class 2 + assistant and safe area. Keep the desktop usable at high HiDPI.
        let reference: CGFloat = screen.height >= screen.width ? 258 + 82 : 343 + 82
        return min(reference, screen.height * (screen.height >= screen.width ? 0.38 : 0.50))
    }

    static func inDockingRegion(_ frame: CGRect, screen: CGRect) -> Bool {
        abs(frame.midX - screen.midX) <= screen.width / 6 && frame.minY <= screen.minY + 30
    }

    static func floatingFrame(_ frame: CGRect, in screen: CGRect, snap: Bool) -> CGRect {
        var result = frame
        let left = screen.minX
        let right = max(left, screen.maxX - frame.width)
        let margin = snap ? magneticMargin : 0
        if frame.minX <= left + margin {
            result.origin.x = left
        } else if frame.minX >= right - margin {
            result.origin.x = right
        }
        result.origin.y = max(screen.minY, min(frame.minY, screen.maxY - frame.height))
        return result
    }

    static func gestureProgress(scale: CGFloat, fromFloating: Bool, dockedWidth: CGFloat) -> CGFloat {
        let ratio = max(1.01, dockedWidth / floatingSide)
        let endScale = fromFloating ? ratio : 1 / ratio
        let progress = (scale - 1) / (endScale - 1)
        return fromFloating ? min(1.1, max(0, progress)) : min(1, max(-0.1, progress))
    }

    // TextInputUI 24B8117 uses different timelines for the keyplane, transition
    // rows and secondary labels. All three are measured from floating to full.
    static func keyplaneProgress(_ full: CGFloat) -> CGFloat {
        min(1, max(0, full <= 0.5 ? (full - 0.3) / 0.4 : full))
    }

    static func rowProgress(_ full: CGFloat) -> CGFloat {
        min(1, max(0, (full - 0.4) / 0.35))
    }

    // UIKit projects both position and transform at 0.995 per millisecond.
    static func projected(_ value: CGFloat, velocity: CGFloat) -> CGFloat {
        value + velocity * 0.995 / (1000 * (1 - 0.995))
    }
}

enum OPDKeyboardLayoutBuilder {
    /// Context-pruned top bar items (rendered independently by OPDTopBarView).
    static func topBarItems(
        context: OPDInputContextKind,
        isChinese: Bool,
        quickTypeCandidates: [String],
        compact: Bool,
        highlightUndo: Bool = false
    ) -> [OPDTopBarItem] {
        switch context {
        case .password:
            // Strictly hide ALL predictions & candidates in password fields!
            return [
                OPDTopBarItem(id: "pw_spacer_l", action: .spacer, isFlexible: true, minWidth: 8),
                OPDTopBarItem(id: "pw_paste", label: OPDL10n.s(en: "Paste", zh: "粘贴"), symbol: "doc.on.clipboard", action: .combo(mods: OPDHidMod.cmd, usage: OPDHidKey.v), minWidth: 64),
                OPDTopBarItem(id: "pw_clear", label: OPDL10n.s(en: "Clear", zh: "清空"), symbol: "xmark.circle", action: .clearField, minWidth: 64),
                OPDTopBarItem(id: "pw_spacer_r", action: .spacer, isFlexible: true, minWidth: 8),
            ]

        case .url:
            // Suppress Chinese/QuickType suggestions in URL bars; surface URL helpers
            var items: [OPDTopBarItem] = [
                OPDTopBarItem(id: "url_com", label: ".com", action: .literal(".com"), minWidth: 48),
                OPDTopBarItem(id: "url_sl",  label: "/",    action: .literal("/"),    minWidth: 44),
                OPDTopBarItem(id: "url_col", label: ":",    action: .literal(":"),    minWidth: 44),
                OPDTopBarItem(id: "url_sp",  action: .spacer, isFlexible: true, minWidth: 8),
                OPDTopBarItem(id: "url_pg",  label: compact ? OPDL10n.s(en: "Go", zh: "前往") : OPDL10n.s(en: "Paste and Go", zh: "粘贴并前往"), symbol: "arrow.right.circle", action: .pasteAndGo, isEmphasized: true, minWidth: compact ? 58 : 96),
            ]
            if !compact {
                items.append(OPDTopBarItem(id: "more", symbol: "ellipsis", action: .openMoreMenu, minWidth: 44))
            }
            return items

        case .email:
            var items: [OPDTopBarItem] = [
                OPDTopBarItem(id: "em_at",  label: "@",    action: .literal("@"),    minWidth: 44),
                OPDTopBarItem(id: "em_com", label: ".com", action: .literal(".com"), minWidth: 48),
                OPDTopBarItem(id: "em_dot", label: ".",    action: .literal("."),    minWidth: 44),
                OPDTopBarItem(id: "em_sp",  action: .spacer, isFlexible: true, minWidth: 8),
                OPDTopBarItem(id: "em_paste", label: OPDL10n.s(en: "Paste", zh: "粘贴"), symbol: "doc.on.clipboard", action: .combo(mods: OPDHidMod.cmd, usage: OPDHidKey.v), minWidth: 56),
            ]
            if !compact {
                items.append(OPDTopBarItem(id: "more", symbol: "ellipsis", action: .openMoreMenu, minWidth: 44))
            }
            return items

        case .terminal:
            // Terminal / code editor strip (zero autocorrect)
            var items: [OPDTopBarItem] = [
                OPDTopBarItem(id: "tm_esc", label: "Esc", action: .combo(mods: 0, usage: OPDHidKey.escape), minWidth: compact ? 38 : 44),
                OPDTopBarItem(id: "tm_tab", label: "Tab", action: .combo(mods: 0, usage: OPDHidKey.tab),    minWidth: compact ? 38 : 44),
                OPDTopBarItem(id: "tm_cc",  label: "⌃C",  action: .combo(mods: OPDHidMod.ctrl, usage: OPDHidKey.c), minWidth: compact ? 36 : 44),
                OPDTopBarItem(id: "tm_cd",  label: "⌃D",  action: .combo(mods: OPDHidMod.ctrl, usage: OPDHidKey.d), minWidth: compact ? 36 : 44),
                OPDTopBarItem(id: "tm_cr",  label: "⌃R",  action: .combo(mods: OPDHidMod.ctrl, usage: OPDHidKey.r), minWidth: compact ? 36 : 44),
            ]
            if !compact {
                items += [
                    OPDTopBarItem(id: "tm_pipe",  label: "|", action: .literal("|"), minWidth: 44),
                    OPDTopBarItem(id: "tm_minus", label: "-", action: .literal("-"), minWidth: 44),
                    OPDTopBarItem(id: "tm_tilde", label: "~", action: .literal("~"), minWidth: 44),
                    OPDTopBarItem(id: "tm_sp", action: .spacer, isFlexible: true, minWidth: 4),
                ]
            }
            items.append(OPDTopBarItem(id: "more", symbol: "ellipsis", action: .openMoreMenu, minWidth: compact ? 36 : 44))
            return items

        case .normal, .messaging, .search:
            var items: [OPDTopBarItem] = [
                OPDTopBarItem(
                    id: "tb_undo",
                    label: (highlightUndo && !compact) ? OPDL10n.s(en: "Undo", zh: "撤销") : "",
                    symbol: "arrow.uturn.backward",
                    action: .combo(mods: OPDHidMod.cmd, usage: OPDHidKey.z),
                    isEmphasized: highlightUndo,
                    minWidth: highlightUndo ? (compact ? 44 : 66) : 44
                ),
            ]
            if !compact {
                items.append(OPDTopBarItem(
                    id: "tb_redo",
                    symbol: "arrow.uturn.forward",
                    action: .combo(mods: OPDHidMod.cmd | OPDHidMod.shift, usage: OPDHidKey.z),
                    minWidth: 44
                ))
            }

            let showQT = !isChinese && !quickTypeCandidates.isEmpty
            if compact && showQT { items.removeAll() }
            if showQT {
                for (idx, cand) in quickTypeCandidates.prefix(3).enumerated() {
                    let display = (idx == 0 && quickTypeCandidates.count > 1) ? "\"\(cand)\"" : cand
                    items.append(OPDTopBarItem(
                        id: "qt_\(idx)",
                        label: display,
                        action: .quickType(index: idx, text: cand),
                        isFlexible: true,
                        minWidth: 48
                    ))
                }
            } else {
                items.append(OPDTopBarItem(id: "tb_sp", action: .spacer, isFlexible: true, minWidth: 16))
            }

            if context == .search && !compact {
                items.append(OPDTopBarItem(id: "tb_clear", symbol: "xmark.circle", action: .clearField, minWidth: 44))
            }
            if compact && showQT { return items }
            items.insert(OPDTopBarItem(
                id: "tb_paste",
                label: compact ? "" : OPDL10n.s(en: "Paste", zh: "粘贴"),
                symbol: "doc.on.clipboard",
                action: .combo(mods: OPDHidMod.cmd, usage: OPDHidKey.v),
                minWidth: 44
            ), at: compact ? 1 : 2)
            items.append(OPDTopBarItem(id: "more", symbol: "ellipsis", action: .openMoreMenu, minWidth: 44))
            return items
        }
    }

    /// Shortcut bar keyplane: two-zone middle island (single keys | combo keys + fixed tools)
    /// flanked by the fixed Keyboard orb and customizable Special orb.
    static func shortcutBarRows(
        dpadExpanded: Bool,
        singleIDs: [String] = OPDBarKeyPreset.defaultSingleIDs,
        comboIDs: [String] = OPDBarKeyPreset.defaultComboIDs,
        specialKey: OPDBarSpecialKey = .rightCmd,
        swapOrbs: Bool = false
    ) -> (leading: OPDKeySpec, singles: [OPDKeySpec], combos: [OPDKeySpec], trailing: OPDKeySpec, dpadRows: [[OPDKeySpec]]) {
        let kbdOrb = OPDKeySpec(id: "kbd", role: .expandKeyboard, weight: 1, sfSymbol: "keyboard")
        let specialOrb = OPDKeySpec(id: "fn", role: .fnKey, style: .standard, weight: 1, sfSymbol: specialKey.sfSymbol)
        let leading = swapOrbs ? specialOrb : kbdOrb
        let trailing = swapOrbs ? kbdOrb : specialOrb

        let singles = OPDBarKeyPreset.resolveSpecs(ids: singleIDs, from: OPDBarKeyPreset.singleWhitelist,
                                                   fallback: OPDBarKeyPreset.defaultSingleIDs)
        var combos = OPDBarKeyPreset.resolveSpecs(ids: comboIDs, from: OPDBarKeyPreset.comboWhitelist,
                                                  fallback: OPDBarKeyPreset.defaultComboIDs)
        combos.append(OPDKeySpec(id: "edge", role: .barEdgeCycle, weight: 1, sfSymbol: "rectangle.bottomthird.inset.filled"))
        combos.append(OPDKeySpec(id: "more", role: .comboDeck, weight: 1, sfSymbol: "ellipsis"))

        guard dpadExpanded else { return (leading, singles, combos, trailing, []) }
        func arrow(_ id: String, _ usage: UInt8, _ symbol: String) -> OPDKeySpec {
            OPDKeySpec(id: id, role: .arrow(usage: usage, symbol: symbol), weight: 1, sfSymbol: symbol)
        }
        let up = arrow("dp_up", OPDHidKey.upArrow, "arrow.up")
        let left = arrow("dp_left", OPDHidKey.leftArrow, "arrow.left")
        let down = arrow("dp_down", OPDHidKey.downArrow, "arrow.down")
        let right = arrow("dp_right", OPDHidKey.rightArrow, "arrow.right")
        let ok = OPDKeySpec(id: "dp_ok", role: .enter, weight: 1, sfSymbol: "return")
        return (leading, singles, combos, trailing, [[up], [left, ok, right], [down]])
    }

    /// Build the 4 main keyboard rows (below the independent OPDTopBarView).
    static func mainRows(
        layer: OPDKeyboardLayer,
        isChinese: Bool,
        compact: Bool,
        isSplit: Bool = false,
        isPortrait: Bool = true,
        landscapeStyle: OPDLandscapeLayoutStyle = .comfort,
        contextKind: OPDInputContextKind = .normal,
        keymap: OPDSystemKeymap? = nil
    ) -> [[OPDKeySpec]] {
        if compact && layer != .letters {
            return floatingSymbols(layer: layer, isChinese: isChinese, context: contextKind)
        }
        let showDesktopSideKeys = !compact && !isPortrait && !isSplit && (landscapeStyle == .pro)
        let showArrowCluster = !compact && !isPortrait && !isSplit && (landscapeStyle == .pro)
        var baseRows: [[OPDKeySpec]]
        switch layer {
        case .letters:
            baseRows = letterRows(isChinese: isChinese, compact: compact, showSideKeys: showDesktopSideKeys, showArrows: showArrowCluster, isPortrait: isPortrait, contextKind: contextKind)
        case .numbers:
            baseRows = numberRows(isChinese: isChinese, compact: compact, showSideKeys: showDesktopSideKeys, showArrows: showArrowCluster, isPortrait: isPortrait, contextKind: contextKind)
        case .symbols:
            baseRows = symbolRows(isChinese: isChinese, compact: compact, showSideKeys: showDesktopSideKeys, showArrows: showArrowCluster, isPortrait: isPortrait, contextKind: contextKind)
        }
        if layer == .letters, let keymap, !keymap.isQWERTY {
            baseRows = keymap.localizedRows(baseRows, compact: compact)
        }
        guard isSplit && !compact else { return baseRows }
        return baseRows.enumerated().map { (rIdx, row) in
            let filtered = row.filter { $0.role != .spacer }
            var left: [OPDKeySpec] = []
            var right: [OPDKeySpec] = []
            if let spaceIdx = filtered.firstIndex(where: { $0.role == .space }) {
                left = Array(filtered.prefix(spaceIdx)) + [OPDKeySpec(id: "space_l", role: .space, style: .spacebar, weight: 2.3)]
                right = [OPDKeySpec(id: "space_r", role: .space, style: .spacebar, weight: 2.3)] + Array(filtered.suffix(from: min(filtered.count, spaceIdx + 1)))
            } else {
                let splitIdx = max(1, filtered.count / 2)
                left = Array(filtered.prefix(splitIdx))
                right = Array(filtered.suffix(filtered.count - splitIdx))
            }
            let separator = OPDKeySpec(id: "split_gap_\(rIdx)", role: .spacer)
            return left + [separator] + right
        }
    }

    static func returnKey(contextKind: OPDInputContextKind, compact: Bool, weight: CGFloat) -> OPDKeySpec {
        let label: String?
        switch contextKind {
        case .url, .search, .messaging:
            label = compact ? nil : contextKind.returnKeyLabel
        case .normal, .terminal, .password, .email:
            label = nil
        }
        return OPDKeySpec(
            id: "ret",
            role: .enter,
            style: contextKind == .normal || contextKind == .terminal ? .standard : .accent,
            weight: weight,
            sfSymbol: contextKind.returnKeySymbol,
            secondaryHint: label
        )
    }

    private static func letterRows(
        isChinese: Bool,
        compact: Bool,
        showSideKeys: Bool,
        showArrows: Bool,
        isPortrait: Bool,
        contextKind: OPDInputContextKind
    ) -> [[OPDKeySpec]] {
        let delete = OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: showSideKeys ? 1.45 : 1.24,
                                sfSymbol: "delete.left")
        let r1: [OPDKeySpec] = (showSideKeys ? [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ] : []) + [
            flick("q", 0x14, "q", "Q", "1", OPDHidKey.num1, false, [v("1", OPDHidKey.num1, 0), v("`", OPDHidKey.grave, 0)]),
            flick("w", 0x1A, "w", "W", "2", OPDHidKey.num2, false),
            flick("e", 0x08, "e", "E", "3", OPDHidKey.num3, false, [v("3", OPDHidKey.num3, 0), v("=", OPDHidKey.equal, 0)]),
            flick("r", 0x15, "r", "R", "4", OPDHidKey.num4, false),
            flick("t", 0x17, "t", "T", "5", OPDHidKey.num5, false),
            flick("y", 0x1C, "y", "Y", "6", OPDHidKey.num6, false),
            flick("u", 0x18, "u", "U", "7", OPDHidKey.num7, false),
            flick("i", 0x0C, "i", "I", "8", OPDHidKey.num8, false),
            flick("o", 0x12, "o", "O", "9", OPDHidKey.num9, false),
            flick("p", 0x13, "p", "P", "0", OPDHidKey.num0, false),
        ] + (compact ? [] : [delete])

        let r2Lead: [OPDKeySpec]
        if showSideKeys {
            r2Lead = [OPDKeySpec(id: "caps", role: .capsLock, style: .function, weight: 1.55, sfSymbol: "capslock")]
        } else {
            r2Lead = []
        }
        let r2: [OPDKeySpec] = r2Lead + [
            flick("a", 0x04, "a", "A", "@", OPDHidKey.num2, true),
            flick("s", 0x16, "s", "S", "#", OPDHidKey.num3, true),
            flick("d", 0x07, "d", "D", isChinese ? "¥" : "$", isChinese ? 0 : OPDHidKey.num4, !isChinese),
            flick("f", 0x09, "f", "F", isChinese ? "/" : "&", isChinese ? OPDHidKey.slash : OPDHidKey.num7, !isChinese),
            flick("g", 0x0A, "g", "G", isChinese ? "（" : "*", isChinese ? OPDHidKey.num9 : OPDHidKey.num8, true),
            flick("h", 0x0B, "h", "H", isChinese ? "）" : "(", isChinese ? OPDHidKey.num0 : OPDHidKey.num9, true,
                  [v("(", OPDHidKey.num9, OPDHidMod.shift), v("[", OPDHidKey.lBracket, 0), v("{", OPDHidKey.lBracket, OPDHidMod.shift)]),
            flick("j", 0x0D, "j", "J", isChinese ? "“" : ")", isChinese ? 0 : OPDHidKey.num0, !isChinese,
                  [v(")", OPDHidKey.num0, OPDHidMod.shift), v("]", OPDHidKey.rBracket, 0), v("}", OPDHidKey.rBracket, OPDHidMod.shift)]),
            flick("k", 0x0E, "k", "K", isChinese ? "”" : "'", isChinese ? 0 : OPDHidKey.quote, false),
            flick("l", 0x0F, "l", "L", isChinese ? "'" : "\"", OPDHidKey.quote, !isChinese),
        ] + (compact ? [] : [returnKey(contextKind: contextKind, compact: false, weight: showSideKeys ? 1.65 : 1.98)])

        let commaLbl = isChinese ? "，" : ","
        let dotLbl   = isChinese ? "。" : "."
        let exclamLbl = isChinese ? "！" : "!"
        let questLbl  = isChinese ? "？" : "?"

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "lshift", role: .modifier(bit: OPDHidMod.shift, symbol: "shift", compactLabel: "⇧"), style: .function, weight: showSideKeys ? 1.45 : 1, sfSymbol: "shift"),
            flick("z", 0x1D, "z", "Z", "%", OPDHidKey.num5, true),
            flick("x", 0x1B, "x", "X", "-", OPDHidKey.minus, false),
            flick("c", 0x06, "c", "C", isChinese ? "~" : "+", isChinese ? OPDHidKey.grave : OPDHidKey.equal, true),
            flick("v", 0x19, "v", "V", isChinese ? "…" : "=", isChinese ? 0 : OPDHidKey.equal, false),
            flick("b", 0x05, "b", "B", isChinese ? "、" : "/", OPDHidKey.slash, false),
            flick("n", 0x11, "n", "N", isChinese ? "；" : ";", OPDHidKey.semicolon, false),
            flick("m", 0x10, "m", "M", isChinese ? "：" : ":", OPDHidKey.semicolon, true),
        ]
        if !compact {
            r3 += [
                OPDKeySpec(id: "comma", role: .character(usage: OPDHidKey.comma, primaryShift: false, label: commaLbl, shiftedLabel: isChinese ? "《" : "<", flickLabel: exclamLbl, flickUsage: OPDHidKey.num1, flickShift: true, variants: [
                    v(commaLbl, OPDHidKey.comma, 0),
                    v(isChinese ? "《" : "<", OPDHidKey.comma, OPDHidMod.shift),
                    v(exclamLbl, OPDHidKey.num1, OPDHidMod.shift),
                    v(isChinese ? "；" : ";", OPDHidKey.semicolon, 0),
                ]), weight: 1),
                OPDKeySpec(id: "dot", role: .character(usage: OPDHidKey.period, primaryShift: false, label: dotLbl, shiftedLabel: isChinese ? "》" : ">", flickLabel: questLbl, flickUsage: OPDHidKey.slash, flickShift: true, variants: [
                    v(dotLbl, OPDHidKey.period, 0),
                    v(isChinese ? "》" : ">", OPDHidKey.period, OPDHidMod.shift),
                    v(questLbl, OPDHidKey.slash, OPDHidMod.shift),
                    v(isChinese ? "：" : ":", OPDHidKey.semicolon, OPDHidMod.shift),
                ]), weight: 1),
            ]
        }
        r3.append(compact ? delete : OPDKeySpec(id: "rshift",
            role: .modifier(bit: OPDHidMod.shift, symbol: "shift", compactLabel: "⇧"),
            style: .function, weight: showSideKeys ? 1.45 : 1.24, sfSymbol: "shift"))

        let r4 = bottomRow(layer: .letters, compact: compact, isPortrait: isPortrait, showArrows: showArrows, showDesktopMods: !isPortrait && !compact, contextKind: contextKind)
        return [r1, r2, r3, r4]
    }

    private static func floatingSymbols(
        layer: OPDKeyboardLayer, isChinese: Bool, context: OPDInputContextKind
    ) -> [[OPDKeySpec]] {
        let numbers = layer == .numbers
        let first: [OPDKeySpec]
        let second: [OPDKeySpec]
        if numbers {
            first = Array("1234567890").enumerated().map { index, digit in
                sym(String(digit), OPDHidKey.num1 + UInt8(index), false, String(digit))
            }
            second = [
                sym("minus", OPDHidKey.minus, false, "-"), sym("slash", OPDHidKey.slash, false, "/"),
                sym("colon", OPDHidKey.semicolon, true, isChinese ? "：" : ":"),
                sym("semi", OPDHidKey.semicolon, false, isChinese ? "；" : ";"),
                sym("lparen", OPDHidKey.num9, true, isChinese ? "（" : "("),
                sym("rparen", OPDHidKey.num0, true, isChinese ? "）" : ")"),
                sym("dollar", OPDHidKey.num4, true, isChinese ? "¥" : "$"),
                sym("amp", OPDHidKey.num7, true, "&"), sym("at", OPDHidKey.num2, true, "@"),
                sym("dquote", OPDHidKey.quote, true, "\""),
            ]
        } else {
            first = [
                sym("lb", OPDHidKey.lBracket, false, "["), sym("rb", OPDHidKey.rBracket, false, "]"),
                sym("lc", OPDHidKey.lBracket, true, "{"), sym("rc", OPDHidKey.rBracket, true, "}"),
                sym("hash", OPDHidKey.num3, true, "#"), sym("pct", OPDHidKey.num5, true, "%"),
                sym("caret", OPDHidKey.num6, true, "^"), sym("star", OPDHidKey.num8, true, "*"),
                sym("plus", OPDHidKey.equal, true, "+"), sym("eq", OPDHidKey.equal, false, "="),
            ]
            second = [
                sym("under", OPDHidKey.minus, true, "_"), sym("bsl", OPDHidKey.backslash, false, "\\"),
                sym("pipe", OPDHidKey.backslash, true, "|"), sym("tilde", OPDHidKey.grave, true, "~"),
                sym("lt", OPDHidKey.comma, true, "<"), sym("gt", OPDHidKey.period, true, ">"),
            ] + ["€", "£", "¥", "•"].map { OPDKeySpec(id: $0, role: .literalText($0)) }
        }
        let third = [
            OPDKeySpec(id: "sym_sw2", role: .layerSwitch(target: numbers ? .symbols : .numbers,
                                                          label: numbers ? "#+=" : "123"), style: .function),
            sym("dot", OPDHidKey.period, false, isChinese ? "。" : "."),
            sym("comma", OPDHidKey.comma, false, isChinese ? "，" : ","),
            sym("quest", OPDHidKey.slash, true, isChinese ? "？" : "?"),
            sym("bang", OPDHidKey.num1, true, isChinese ? "！" : "!"),
            sym("quote", OPDHidKey.quote, false, "'"),
            OPDKeySpec(id: "bs", role: .backspace, style: .function, sfSymbol: "delete.left"),
        ]
        return [first, second, third, floatingBottomRow(layer: layer, context: context)]
    }

    private static func floatingBottomRow(layer: OPDKeyboardLayer, context: OPDInputContextKind) -> [OPDKeySpec] {
        let letters = layer == .letters
        return [
            OPDKeySpec(id: "layer_l", role: .layerSwitch(target: letters ? .numbers : .letters,
                                                        label: letters ? "123" : "ABC"), style: .function),
            OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: 2.08),
            returnKey(contextKind: context, compact: true, weight: 1),
        ]
    }

    // Secondary glyphs use a separate HID mapping. A zero usage denotes literal Unicode.
    private static let alternateSymbols: [String: (String, UInt8, Bool)] = [
        "at": ("€", 0, false), "hash": ("£", 0, false), "dollar": ("¥", 0, false),
        "amp": ("_", OPDHidKey.minus, true), "star": ("^", OPDHidKey.num6, true),
        "lparen": ("[", OPDHidKey.lBracket, false), "rparen": ("]", OPDHidKey.rBracket, false),
        "quote": ("{", OPDHidKey.lBracket, true), "dquote": ("}", OPDHidKey.rBracket, true),
        "pct": ("§", 0, false), "minus": ("|", OPDHidKey.backslash, true),
        "plus": ("~", OPDHidKey.grave, true), "eq": ("…", 0, false),
        "slash": ("\\", OPDHidKey.backslash, false), "semi": ("<", OPDHidKey.comma, true),
        "colon": (">", OPDHidKey.period, true),
    ]

    static func romajiRows(_ rows: [[OPDKeySpec]], compact: Bool) -> [[OPDKeySpec]] {
        let guides: [String: (String, UInt8, Bool)] = [
            "d": ("¥", 0, false), "f": ("-", OPDHidKey.minus, false),
            "k": ("「", OPDHidKey.lBracket, false), "l": ("」", OPDHidKey.rBracket, false),
            "x": ("%", OPDHidKey.num5, true), "c": ("〜", 0, false), "v": ("…", 0, false)
        ]
        let longVowel = sym("jp_long", OPDHidKey.minus, false, "ー")
        var result = rows.map { row in
            row.map { spec -> OPDKeySpec in
                switch spec.id {
                case "rshift": return longVowel
                case "comma": return flick("comma", OPDHidKey.comma, "、", "、", "!", OPDHidKey.num1, true)
                case "dot": return flick("dot", OPDHidKey.period, "。", "。", "?", OPDHidKey.slash, true)
                case "layer_r": return OPDKeySpec(id: "jp_abc", role: .japaneseMode("ABC"), weight: spec.weight)
                default:
                    guard let alt = guides[spec.id],
                          case .character(let usage, _, let label, _, _, _, _, let variants) = spec.role else { return spec }
                    return flick(spec.id, usage, label, label.uppercased(), alt.0, alt.1, alt.2, variants)
                }
            }
        }
        if compact { result[1].append(longVowel) }
        return result
    }

    private static func numberRows(
        isChinese: Bool,
        compact: Bool,
        showSideKeys: Bool,
        showArrows: Bool,
        isPortrait: Bool,
        contextKind: OPDInputContextKind
    ) -> [[OPDKeySpec]] {
        let r1: [OPDKeySpec] = (showSideKeys ? [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ] : []) + [
            sym("1", OPDHidKey.num1, false, "1"),
            sym("2", OPDHidKey.num2, false, "2"),
            sym("3", OPDHidKey.num3, false, "3"),
            sym("4", OPDHidKey.num4, false, "4"),
            sym("5", OPDHidKey.num5, false, "5"),
            sym("6", OPDHidKey.num6, false, "6"),
            sym("7", OPDHidKey.num7, false, "7"),
            sym("8", OPDHidKey.num8, false, "8"),
            sym("9", OPDHidKey.num9, false, "9"),
            sym("0", OPDHidKey.num0, false, "0"),
        ] + [
            OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: 1.24, sfSymbol: "delete.left"),
        ]

        let r2: [OPDKeySpec] = (showSideKeys ? [
            OPDKeySpec(id: "sym_sw1", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: 1.55),
        ] : []) + [
            sym("at",     OPDHidKey.num2,      true,  "@"),
            sym("hash",   OPDHidKey.num3,      true,  "#"),
            sym("dollar", OPDHidKey.num4,      true,  isChinese ? "¥" : "$"),
            sym("amp",    OPDHidKey.num7,      true,  "&"),
            sym("star",   OPDHidKey.num8,      true,  "*"),
            sym("lparen", OPDHidKey.num9,      true,  isChinese ? "（" : "("),
            sym("rparen", OPDHidKey.num0,      true,  isChinese ? "）" : ")"),
            sym("quote",  OPDHidKey.quote,     false, "'"),
            sym("dquote", OPDHidKey.quote,     true,  isChinese ? "“”" : "\""),
        ] + [
            returnKey(contextKind: contextKind, compact: compact, weight: showSideKeys ? 1.65 : 1.98),
        ]

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "sym_sw2", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: 1),
            sym("pct",   OPDHidKey.num5,      true,  "%"),
            sym("minus", OPDHidKey.minus,     false, "-"),
            sym("plus",  OPDHidKey.equal,     true,  "+"),
            sym("eq",    OPDHidKey.equal,     false, "="),
            sym("slash", OPDHidKey.slash,     false, isChinese ? "、" : "/"),
            sym("semi",  OPDHidKey.semicolon, false, isChinese ? "；" : ";"),
            sym("colon", OPDHidKey.semicolon, true,  isChinese ? "：" : ":"),
        ]
        if !compact {
            r3 += [
                flick("comma", OPDHidKey.comma, isChinese ? "，" : ",", "<", "!", OPDHidKey.num1, true),
                flick("dot", OPDHidKey.period, isChinese ? "。" : ".", ">", "?", OPDHidKey.slash, true),
            ]
        }
        r3.append(OPDKeySpec(id: "sym_sw3", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: 1.24))

        return [r1, r2, r3, bottomRow(layer: .numbers, compact: compact, isPortrait: isPortrait, showArrows: showArrows, showDesktopMods: !isPortrait && !compact, contextKind: contextKind)]
    }

    private static func symbolRows(
        isChinese: Bool,
        compact: Bool,
        showSideKeys: Bool,
        showArrows: Bool,
        isPortrait: Bool,
        contextKind: OPDInputContextKind
    ) -> [[OPDKeySpec]] {
        let r1: [OPDKeySpec] = (showSideKeys ? [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ] : []) + [
            sym("lb",    OPDHidKey.lBracket,  false, isChinese ? "【" : "["),
            sym("rb",    OPDHidKey.rBracket,  false, isChinese ? "】" : "]"),
            sym("lbr",   OPDHidKey.lBracket,  true,  "{"),
            sym("rbr",   OPDHidKey.rBracket,  true,  "}"),
            sym("hash2", OPDHidKey.num3,      true,  "#"),
            sym("pct2",  OPDHidKey.num5,      true,  "%"),
            sym("caret", OPDHidKey.num6,      true,  "^"),
            sym("star2", OPDHidKey.num8,      true,  "*"),
            sym("plus2", OPDHidKey.equal,     true,  "+"),
            sym("eq2",   OPDHidKey.equal,     false, "="),
        ] + [
            OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: compact ? 1.35 : 1.35, sfSymbol: "delete.left"),
        ]

        let r2: [OPDKeySpec] = (showSideKeys ? [
            OPDKeySpec(id: "num_sw1", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: 1.55),
        ] : []) + [
            sym("under", OPDHidKey.minus,     true,  "_"),
            sym("bsl",   OPDHidKey.backslash, false, "\\"),
            sym("pipe",  OPDHidKey.backslash, true,  "|"),
            sym("tilde", OPDHidKey.grave,     true,  "~"),
            sym("lt",    OPDHidKey.comma,     true,  isChinese ? "《" : "<"),
            sym("gt",    OPDHidKey.period,    true,  isChinese ? "》" : ">"),
            sym("grave", OPDHidKey.grave,     false, "`"),
            sym("dot2",  OPDHidKey.period,    false, isChinese ? "。" : "."),
            sym("cma2",  OPDHidKey.comma,     false, isChinese ? "，" : ","),
        ] + [
            returnKey(contextKind: contextKind, compact: compact, weight: compact ? 1.45 : 1.65),
        ]

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "num_sw2", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: compact ? 1.30 : 1.30),
            sym("s_bang", OPDHidKey.num1,      true,  isChinese ? "！" : "!"),
            sym("s_qst",  OPDHidKey.slash,     true,  isChinese ? "？" : "?"),
            sym("s_at",   OPDHidKey.num2,      true,  "@"),
            sym("s_dlr",  OPDHidKey.num4,      true,  "$"),
            sym("s_amp",  OPDHidKey.num7,      true,  "&"),
            sym("s_qt",   OPDHidKey.quote,     false, "'"),
            sym("s_dqt",  OPDHidKey.quote,     true,  "\""),
        ]
        if !compact {
            r3 += [
                sym("s_sl",  OPDHidKey.slash,     false, "/"),
                sym("s_col", OPDHidKey.semicolon, true,  ":"),
            ]
        }
        r3.append(OPDKeySpec(id: "num_sw3", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: compact ? 1.30 : 1.30))

        return [r1, r2, r3, bottomRow(layer: .symbols, compact: compact, isPortrait: isPortrait, showArrows: showArrows, showDesktopMods: !isPortrait && !compact, contextKind: contextKind)]
    }

    private static func bottomRow(
        layer: OPDKeyboardLayer,
        compact: Bool,
        isPortrait: Bool,
        showArrows: Bool,
        showDesktopMods: Bool,
        contextKind: OPDInputContextKind
    ) -> [OPDKeySpec] {
        let swTarget: OPDKeyboardLayer = (layer == .letters) ? .numbers : .letters
        let swLabel = (layer == .letters) ? ".?123" : "ABC"

        if compact { return floatingBottomRow(layer: layer, context: contextKind) }

        if isPortrait || !showArrows {
            let mode = OPDKeyRole.layerSwitch(target: swTarget, label: layer == .letters ? "123" : "ABC")
            var row = [
                OPDKeySpec(id: "globe", role: .globe, style: .function, sfSymbol: "globe"),
                OPDKeySpec(id: "layer_l", role: mode, style: .function),
            ]
            if contextKind == .password || contextKind == .terminal {
                row.append(OPDKeySpec(id: "cmd_l", role: .modifier(bit: OPDHidMod.cmd, symbol: "command", compactLabel: "⌘"),
                                      style: .function, sfSymbol: "command"))
            } else {
                row.append(OPDKeySpec(id: "dictation", role: .dictation, style: .function, sfSymbol: "mic"))
            }
            row.append(OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: contextKind == .url ? 4.8 : 5.8))
            if contextKind == .url {
                row.append(OPDKeySpec(id: "url_sl", role: .literalText("/"), style: .function))
            } else if layer != .letters {
                row.append(OPDKeySpec(id: "undo", role: .combo(mods: OPDHidMod.cmd, usage: OPDHidKey.z,
                                      symbol: "arrow.uturn.backward", label: ""), style: .function, sfSymbol: "arrow.uturn.backward"))
            }
            let endWeight: CGFloat = layer == .letters ? 1.6 : 1
            row.append(OPDKeySpec(id: "layer_r", role: mode, style: .function, weight: endWeight))
            row.append(OPDKeySpec(id: "dismiss", role: .dismiss, style: .function, weight: endWeight,
                                  sfSymbol: "keyboard.chevron.compact.down"))
            return row
        }

        // Landscape (Comfort vs Pro)
        var row: [OPDKeySpec] = [
            OPDKeySpec(id: "layer_l", role: .layerSwitch(target: swTarget, label: swLabel), style: .function, weight: 1.18),
            OPDKeySpec(id: "globe",   role: .globe, style: .function, weight: 0.98, sfSymbol: "globe"),
            OPDKeySpec(id: "emoji",   role: .emoji, style: .function, weight: 0.92, sfSymbol: "face.smiling"),
        ]
        if showDesktopMods {
            row += [
                OPDKeySpec(id: "ctrl_l", role: .modifier(bit: OPDHidMod.ctrl, symbol: "control", compactLabel: "⌃"), style: .function, weight: 0.88, sfSymbol: "control"),
                OPDKeySpec(id: "opt_l",  role: .modifier(bit: OPDHidMod.opt,  symbol: "option",  compactLabel: "⌥"), style: .function, weight: 0.88, sfSymbol: "option"),
                OPDKeySpec(id: "cmd_l",  role: .modifier(bit: OPDHidMod.cmd,  symbol: "command", compactLabel: "⌘"), style: .function, weight: 0.96, sfSymbol: "command"),
            ]
        }
        row.append(OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: showArrows ? 4.40 : 6.20))
        if showArrows {
            row += [
                OPDKeySpec(id: "arr_l", role: .arrow(usage: OPDHidKey.leftArrow,  symbol: "arrow.left"),  style: .function, weight: 0.82, sfSymbol: "arrow.left"),
                OPDKeySpec(id: "arr_u", role: .arrow(usage: OPDHidKey.upArrow,    symbol: "arrow.up"),    style: .function, weight: 0.82, sfSymbol: "arrow.up"),
                OPDKeySpec(id: "arr_d", role: .arrow(usage: OPDHidKey.downArrow,  symbol: "arrow.down"),  style: .function, weight: 0.82, sfSymbol: "arrow.down"),
                OPDKeySpec(id: "arr_r", role: .arrow(usage: OPDHidKey.rightArrow, symbol: "arrow.right"), style: .function, weight: 0.82, sfSymbol: "arrow.right"),
            ]
        }
        row.append(OPDKeySpec(id: "dismiss", role: .dismiss, style: .function, weight: 1.15, sfSymbol: "keyboard.chevron.compact.down"))
        return row
    }

    private static func mergedIPadVariants(for keyLabel: String, explicit: [OPDKeyVariant]) -> [OPDKeyVariant] {
        var out = explicit
        var seen = Set(explicit.map { $0.display })
        for sym in OPDIPadOSVariants.variants(for: keyLabel) {
            if seen.insert(sym).inserted {
                out.append(OPDKeyVariant(display: sym, usage: 0, mods: 0, unicodeText: sym))
            }
        }
        return Array(out.prefix(10))
    }

    private static func flick(
        _ id: String,
        _ usage: UInt8,
        _ lower: String,
        _ upper: String,
        _ flickLbl: String,
        _ flickUsage: UInt8,
        _ flickShift: Bool,
        _ variants: [OPDKeyVariant] = []
    ) -> OPDKeySpec {
        let allVars = mergedIPadVariants(for: lower, explicit: variants)
        return OPDKeySpec(
            id: id,
            role: .character(
                usage: usage,
                primaryShift: false,
                label: lower,
                shiftedLabel: upper,
                flickLabel: flickLbl,
                flickUsage: flickUsage,
                flickShift: flickShift,
                variants: allVars
            ),
            style: .standard,
            weight: 1.0
        )
    }

    private static func sym(
        _ id: String,
        _ usage: UInt8,
        _ shift: Bool,
        _ label: String
    ) -> OPDKeySpec {
        let alternate = alternateSymbols[id]
        return OPDKeySpec(
            id: id,
            role: .character(
                usage: usage,
                primaryShift: shift,
                label: label,
                shiftedLabel: label,
                flickLabel: alternate?.0,
                flickUsage: alternate?.1,
                flickShift: alternate?.2 ?? false,
                variants: []
            ),
            style: .standard,
            weight: 1.0
        )
    }

    private static func v(_ display: String, _ usage: UInt8, _ mods: UInt8) -> OPDKeyVariant {
        OPDKeyVariant(display: display, usage: usage, mods: mods)
    }
}
