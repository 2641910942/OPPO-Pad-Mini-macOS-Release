// SPDX-License-Identifier: BSD-2-Clause-Patent
// Non-Activating 1:1 iPadOS 26/27 Liquid Glass Virtual Keyboard Panel,
// Floating Mini Mode, Adaptive Light/Dark Appearance, Carbon TIS Globe Picker,
// Extended Variant Bubble, and Optional Edge Trigger Capsule.
//
// STRICT VISUAL RULE: 100% macOS native SF Symbols — ZERO Emoji characters.

import AppKit
import Combine
import CoreGraphics
import Foundation
import QuartzCore
import SwiftUI

/// Lightweight stdout telemetry logger (flushed immediately into /tmp/opd-touch-ui.log).
func opdKbdPerfLog(_ msg: String) {
    let ts = String(format: "%.3f", CACurrentMediaTime())
    fputs("[\(ts)] \(msg)\n", stdout)
    fflush(stdout)
}

// -----------------------------------------------------------------------------
// Stage 1 (P0): Zero-Allocation Pre-Warmed CoreGraphics Variants Bar
// Replaces destructive NSHostingView(.glassEffect) recreation on every 40 pt scrub!
// -----------------------------------------------------------------------------
final class OPDVariantsBarView: NSView {
    var variants: [OPDKeyVariant] = [] { didSet { needsDisplay = true } }
    var selectedIndex: Int = 0 { didSet { if oldValue != selectedIndex { needsDisplay = true } } }
    var isDark: Bool = true { didSet { if oldValue != isDark { needsDisplay = true } } }

    override var isFlipped: Bool { true }
    override var isOpaque: Bool { false }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        let card = bounds.insetBy(dx: 4, dy: 4)
        let bgPath = NSBezierPath(roundedRect: card, xRadius: 14, yRadius: 14)
        (isDark ? NSColor(calibratedWhite: 0.16, alpha: 0.94) : NSColor(calibratedWhite: 0.97, alpha: 0.96)).setFill()
        bgPath.fill()
        (isDark ? NSColor.white.withAlphaComponent(0.24) : NSColor.black.withAlphaComponent(0.14)).setStroke()
        bgPath.lineWidth = 0.8
        bgPath.stroke()

        let cellW: CGFloat = 38.0
        let cellH: CGFloat = card.height - 10.0
        let startX: CGFloat = card.minX + 6.0
        let cellY: CGFloat = card.minY + 5.0
        let font = NSFont.systemFont(ofSize: 20, weight: .medium)

        for (idx, v) in variants.enumerated() {
            let r = NSRect(x: startX + CGFloat(idx) * cellW, y: cellY, width: cellW - 2, height: cellH)
            let isSel = (idx == selectedIndex)
            if isSel {
                let sp = NSBezierPath(roundedRect: r, xRadius: 9, yRadius: 9)
                NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.96).setFill()
                sp.fill()
            }
            let fg: NSColor = isSel ? .white : (isDark ? .white : NSColor(calibratedWhite: 0.1, alpha: 0.96))
            let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: fg]
            let label = v.display as NSString
            let sz = label.size(withAttributes: attrs)
            label.draw(at: NSPoint(x: round(r.midX - sz.width * 0.5), y: round(r.midY - sz.height * 0.5)), withAttributes: attrs)
        }
    }
}

// -----------------------------------------------------------------------------
// Ultra-Fast GPU-Composited Key Callout Overlay (iPadOS Magnified Preview)
// - Layer-hosting root NSView (0 backing store on full overlay panel!)
// - Single reused GPU CALayer with explicit shadowPath (NO CPU NSShadow blur!)
// - Cached glyph CGImages + fixed-frame overlay panel (0 _windowMoved IPC per tap!)
// -----------------------------------------------------------------------------
@MainActor
final class OPDKeyCalloutOverlayView: NSView {
    private static let noImplicitActions: [String: CAAction] = [
        "position": NSNull(),
        "bounds": NSNull(),
        "contents": NSNull(),
        "contentsScale": NSNull(),
        "hidden": NSNull(),
        "shadowColor": NSNull(),
        "shadowOpacity": NSNull(),
        "shadowPath": NSNull(),
    ]
    private static let nativeBgraBitmapInfo: UInt32 =
        CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue

    private let rootLayer = CALayer()
    private let bubbleLayer = CALayer()
    private var glyphCache: [String: CGImage] = [:]
    private var lastIsDark: Bool?

    override var isFlipped: Bool { false }
    override var isOpaque: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        rootLayer.actions = Self.noImplicitActions
        rootLayer.backgroundColor = nil
        rootLayer.isOpaque = false
        layer = rootLayer
        wantsLayer = true

        bubbleLayer.actions = Self.noImplicitActions
        bubbleLayer.isHidden = true
        bubbleLayer.contentsGravity = .resize
        bubbleLayer.shadowColor = CGColor(gray: 0.0, alpha: 1.0)
        bubbleLayer.shadowOffset = CGSize(width: 0, height: -2.0)
        bubbleLayer.shadowRadius = 6.0
        rootLayer.addSublayer(bubbleLayer)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    func setDark(_ isDark: Bool) {
        guard lastIsDark != isDark else { return }
        lastIsDark = isDark
        glyphCache.removeAll(keepingCapacity: true)
    }

    func show(text: String, isFlick: Bool, isDark: Bool, localRect: NSRect) {
        setDark(isDark)
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        let cardRect = NSRect(x: 5, y: 5, width: max(1, localRect.width - 10), height: max(1, localRect.height - 10))
        let img = cachedBubbleImage(text: text, isFlick: isFlick, isDark: isDark, size: localRect.size, cardRect: cardRect, scale: scale)

        // Update directly without CATransaction.begin()/commit() so callout + key highlight
        // coalesce into the RunLoop's single vsync-aligned CA commit!
        bubbleLayer.frame = localRect
        bubbleLayer.contentsScale = scale
        if (bubbleLayer.contents as AnyObject?) !== (img as AnyObject?) {
            bubbleLayer.contents = img
        }
        bubbleLayer.shadowOpacity = isDark ? 0.45 : 0.24
        bubbleLayer.shadowPath = CGPath(roundedRect: cardRect, cornerWidth: 12.0, cornerHeight: 12.0, transform: nil)
        if bubbleLayer.isHidden { bubbleLayer.isHidden = false }
    }

    func hide() {
        guard !bubbleLayer.isHidden else { return }
        bubbleLayer.isHidden = true
    }

    private func cachedBubbleImage(
        text: String,
        isFlick: Bool,
        isDark: Bool,
        size: NSSize,
        cardRect: NSRect,
        scale: CGFloat
    ) -> CGImage? {
        let key = "\(text)|\(isFlick ? 1 : 0)|\(isDark ? 1 : 0)|\(Int(round(size.width)))x\(Int(round(size.height)))@\(Int((scale * 10).rounded()))"
        if let hit = glyphCache[key] { return hit }
        let pxW = max(1, Int(round(size.width * scale)))
        let pxH = max(1, Int(round(size.height * scale)))
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: pxW,
                height: pxH,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: Self.nativeBgraBitmapInfo
              ) else { return nil }

        ctx.scaleBy(x: scale, y: scale)
        ctx.translateBy(x: 0, y: size.height)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)

        let corner: CGFloat = 12.0
        let path = NSBezierPath(roundedRect: cardRect, xRadius: corner, yRadius: corner)
        let fill: NSColor
        if isFlick {
            fill = NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.96)
        } else if isDark {
            fill = NSColor(calibratedWhite: 0.24, alpha: 0.97)
        } else {
            fill = NSColor(calibratedWhite: 0.99, alpha: 0.98)
        }
        fill.setFill()
        path.fill()

        let rim = isFlick
            ? NSColor.white.withAlphaComponent(0.45)
            : (isDark ? NSColor.white.withAlphaComponent(0.32) : NSColor.black.withAlphaComponent(0.14))
        rim.setStroke()
        path.lineWidth = 0.8
        path.stroke()

        let fg: NSColor = (isFlick || isDark) ? .white : NSColor(calibratedWhite: 0.08, alpha: 0.98)
        let fontSize: CGFloat = text.count > 1 ? 20.0 : 28.0
        let font = NSFont.systemFont(ofSize: fontSize, weight: isFlick ? .semibold : .regular)
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: fg]
        let sz = (text as NSString).size(withAttributes: attrs)
        let pt = NSPoint(x: round(cardRect.midX - sz.width * 0.5), y: round(cardRect.midY - sz.height * 0.5))
        (text as NSString).draw(at: pt, withAttributes: attrs)

        NSGraphicsContext.restoreGraphicsState()
        guard let img = ctx.makeImage() else { return nil }
        if glyphCache.count >= 96 {
            glyphCache.removeAll(keepingCapacity: true)
        }
        glyphCache[key] = img
        return img
    }
}

enum OPDKeyboardThemeMode: Int, CaseIterable {
    case system = 0
    case light = 1
    case dark = 2

    var label: String {
        switch self {
        case .system: return OPDL10n.s(en: "Automatic", zh: "自动")
        case .light:  return OPDL10n.s(en: "Light", zh: "浅色")
        case .dark:   return OPDL10n.s(en: "Dark", zh: "深色")
        }
    }

    var symbol: String {
        switch self {
        case .system: return "circle.lefthalf.filled"
        case .light:  return "sun.max.fill"
        case .dark:   return "moon.fill"
        }
    }
}

// -----------------------------------------------------------------------------
// Strictly Non-Activating Transparent Floating Panel (NEVER steals key focus!)
// -----------------------------------------------------------------------------
final class OPDNonActivatingPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
    var debugEventLogging: Bool = false

    override func sendEvent(_ event: NSEvent) {
        if debugEventLogging {
            let t = event.type
            if t == .directTouch || t == .leftMouseDown || t == .leftMouseUp || t == .gesture || t == .beginGesture || t == .endGesture {
                let nTouches = (t == .directTouch || t == .gesture) ? event.allTouches().count : 0
                opdKbdPerfLog(String(format: "[kbd-evt] type=%lu touches=%d pt=(%.1f,%.1f)",
                                     t.rawValue, nTouches, event.locationInWindow.x, event.locationInWindow.y))
            }
        }
        super.sendEvent(event)
    }
}

// -----------------------------------------------------------------------------
// Adaptive material behind the keyplane and candidate bar.
// -----------------------------------------------------------------------------
@MainActor
final class OPDKeyboardBackdropView: NSView {
    // AppKit owns the effect view's backing layer. Put the color wash above the blur.
    private final class Card: NSVisualEffectView {
        let wash = NSView()
    }

    private let cards = [Card(), Card()]
    private let glassCards: [NSGlassEffectView] = [
        NSGlassEffectView(), NSGlassEffectView(), NSGlassEffectView(), NSGlassEffectView()
    ]
    private var isSplit = false
    private var isBar = false
    private var isBarMiniOrb = false
    private var barEdge: OPDBarEdge = .bottom
    private var barSwapOrbs = false
    private var barSingleCount = 5
    private var barTotalMiddleCount = 10
    private var barDPadIndex = 2
    private var isDPadExpanded = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        for card in cards {
            card.blendingMode = .behindWindow
            card.material = .hudWindow
            card.state = .active
            card.wantsLayer = true
            card.layer?.cornerCurve = .continuous
            card.layer?.masksToBounds = true
            card.wash.wantsLayer = true
            card.wash.layer?.cornerCurve = .continuous
            card.wash.layer?.borderWidth = 0.5
            card.wash.autoresizingMask = [.width, .height]
            card.addSubview(card.wash)
            addSubview(card)
        }
        cards[1].isHidden = true
        for glass in glassCards {
            glass.style = .regular
            glass.isHidden = true
            if #available(macOS 27.0, *) {
                glass.effectIsInteractive = true
            }
            addSubview(glass)
        }
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    func configure(isDark: Bool, isFloating: Bool, cornerRadius: CGFloat, isSplit: Bool,
                   isBar: Bool = false, isBarMiniOrb: Bool = false, barEdge: OPDBarEdge = .bottom,
                   barSwapOrbs: Bool = false, barSingleCount: Int = 5, barTotalMiddleCount: Int = 10,
                   barDPadIndex: Int = 2, isDPadExpanded: Bool = false) {
        self.isSplit = isSplit
        self.isBar = isBar
        self.isBarMiniOrb = isBarMiniOrb
        self.barEdge = barEdge
        self.barSwapOrbs = barSwapOrbs
        self.barSingleCount = barSingleCount
        self.barTotalMiddleCount = barTotalMiddleCount
        self.barDPadIndex = barDPadIndex
        self.isDPadExpanded = isDPadExpanded
        let palette = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
        let tint = palette.backdropTint
        // The HUD material contributes its own neutral veil (roughly 40...173 in sRGB).
        // Compensate before compositing so the keycaps inherit the host's hue.
        let opaque = NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency
        let transmission = opaque ? 0 : (1 - tint.a) * 255 / 133
        let alpha = 1 - transmission
        func channel(_ value: CGFloat) -> CGFloat {
            (value * tint.a - transmission * 40 / 255) / alpha
        }
        for card in cards {
            card.appearance = NSAppearance(named: .darkAqua)
            card.layer?.cornerRadius = cornerRadius
            card.wash.layer?.cornerRadius = cornerRadius
            card.wash.layer?.backgroundColor = CGColor(srgbRed: channel(tint.r), green: channel(tint.g),
                                                        blue: channel(tint.b), alpha: alpha)
            card.wash.layer?.borderColor = CGColor(gray: 1, alpha: isDark ? 0.10 : 0.38)
        }
        if isBar {
            cards[0].isHidden = true
            cards[1].isHidden = true
            let barAppearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
            // Adaptive Liquid Glass: .regular on light surfaces (avoids .clear's dark refractive edge on white Settings),
            // .clear on dark surfaces for crystal-clear Dock refraction.
            let orbRadius: CGFloat = isBarMiniOrb ? (OPDKeyboardGeometry.barMiniOrbSize / 2) : OPDKeyboardGeometry.barCornerRadius
            for (idx, glass) in glassCards.enumerated() {
                glass.appearance = barAppearance
                glass.style = (opaque || !isDark) ? .regular : .clear
                glass.cornerRadius = (idx == 3) ? OPDKeyboardGeometry.barDPadCornerRadius : orbRadius
                glass.tintColor = nil
            }
            if isBarMiniOrb {
                glassCards[0].isHidden = false
                glassCards[1].isHidden = true
                glassCards[2].isHidden = true
                glassCards[3].isHidden = true
            } else {
                glassCards[0].isHidden = false
                glassCards[1].isHidden = false
                glassCards[2].isHidden = false
                glassCards[3].isHidden = !isDPadExpanded
            }
        } else {
            cards[0].isHidden = false
            cards[1].isHidden = !isSplit
            for glass in glassCards { glass.isHidden = true }
        }
        needsLayout = true
    }

    override func layout() {
        super.layout()
        if isBar {
            let content = bounds.insetBy(dx: OPDKeyboardGeometry.barGlassBleed, dy: OPDKeyboardGeometry.barGlassBleed)
            if isBarMiniOrb {
                glassCards[0].frame = content
            } else {
                let islands = OPDKeyboardGeometry.barIslands(
                    in: content, edge: barEdge, dpadExpanded: isDPadExpanded, flipped: false,
                    singleCount: barSingleCount, totalMiddleCount: barTotalMiddleCount, dpadIndex: barDPadIndex
                )
                glassCards[0].frame = islands.leadingOrb
                glassCards[1].frame = islands.main
                glassCards[2].frame = islands.trailingOrb
                glassCards[3].frame = islands.dpad
            }
        } else {
            let wings = OPDKeyboardGeometry.wings(in: bounds)
            cards[0].frame = isSplit ? wings.left : bounds
            cards[1].frame = wings.right
        }
    }
}

// -----------------------------------------------------------------------------
// Non-Activating Liquid Glass Popover (Globe IME Picker / Dock-Float Menu / Variants)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
private struct OPDGlobePickerView: View {
    let sources: [OPDInputSourceItem]
    let isDark: Bool
    let onSelect: (String) -> Void

    var body: some View {
        let tint = isDark ? Color.black.opacity(0.36) : Color.white.opacity(0.72)
        VStack(alignment: .leading, spacing: 3) {
            ForEach(sources) { src in
                Button {
                    onSelect(src.id)
                } label: {
                    HStack(spacing: 8) {
                        Image(systemName: src.isSelected ? "checkmark" : "globe")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(src.isSelected ? Color(red: 0.04, green: 0.52, blue: 1.0) : (isDark ? .white.opacity(0.65) : .black.opacity(0.55)))
                            .frame(width: 14)
                        Text(src.localizedName)
                            .font(.system(size: 12.5, weight: src.isSelected ? .semibold : .regular))
                            .foregroundStyle(isDark ? .white : Color(white: 0.10))
                            .lineLimit(1)
                        Spacer(minLength: 4)
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(
                        src.isSelected
                            ? Color(red: 0.04, green: 0.52, blue: 1.0).opacity(isDark ? 0.24 : 0.14)
                            : Color.clear,
                        in: RoundedRectangle(cornerRadius: 8, style: .continuous)
                    )
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
        }
        .padding(7)
        .frame(minWidth: 168)
        .glassEffect(.regular.tint(tint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
        .padding(6)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }
}

// -----------------------------------------------------------------------------
// Remote-Desktop Style macOS Desktop Combo Deck Popover (Non-Activating Liquid Glass)
// One-tap macOS Window / Mission Control / Edit / System / Terminal shortcuts!
// -----------------------------------------------------------------------------
private struct OPDComboDeckItem: Identifiable {
    let id: String
    let keys: String
    let title: String
    let mods: UInt8
    let usage: UInt8
}

@available(macOS 26.0, *)
private struct OPDComboDeckPopoverView: View {
    let isDark: Bool
    let onFire: (UInt8, UInt8) -> Void
    let onClose: () -> Void

    private static let sections: [(title: String, icon: String, items: [OPDComboDeckItem])] = [
        (OPDL10n.s(en: "Windows and multitasking", zh: "窗口与多任务"), "macwindow.on.rectangle", [
            .init(id: "w_tab",   keys: "⌘Tab",  title: OPDL10n.s(en: "Switch Apps", zh: "切应用"),   mods: OPDHidMod.cmd,                  usage: OPDHidKey.tab),
            .init(id: "w_win",   keys: "⌘`",    title: OPDL10n.s(en: "Switch Window", zh: "切同窗"),   mods: OPDHidMod.cmd,                  usage: OPDHidKey.grave),
            .init(id: "w_mc",    keys: "⌃↑",    title: OPDL10n.s(en: "Mission Control", zh: "调度中心"), mods: OPDHidMod.ctrl,                 usage: OPDHidKey.upArrow),
            .init(id: "w_full",  keys: "⌃⌘F",   title: OPDL10n.s(en: "Full Screen", zh: "全屏"),     mods: OPDHidMod.ctrl | OPDHidMod.cmd, usage: OPDHidKey.f),
            .init(id: "w_left",  keys: "⌃←",    title: OPDL10n.s(en: "Previous Desktop", zh: "左桌面"),   mods: OPDHidMod.ctrl,                 usage: OPDHidKey.leftArrow),
            .init(id: "w_right", keys: "⌃→",    title: OPDL10n.s(en: "Next Desktop", zh: "右桌面"),   mods: OPDHidMod.ctrl,                 usage: OPDHidKey.rightArrow),
            .init(id: "w_hide",  keys: "⌘H",    title: OPDL10n.s(en: "Hide", zh: "隐藏"),     mods: OPDHidMod.cmd,                  usage: OPDHidKey.h),
            .init(id: "w_min",   keys: "⌘M",    title: OPDL10n.s(en: "Minimize", zh: "最小化"),   mods: OPDHidMod.cmd,                  usage: OPDHidKey.m),
            .init(id: "w_close", keys: "⌘W",    title: OPDL10n.s(en: "Close Tab", zh: "关标签"),   mods: OPDHidMod.cmd,                  usage: OPDHidKey.w),
            .init(id: "w_quit",  keys: "⌘Q",    title: OPDL10n.s(en: "Quit App", zh: "退出应用"), mods: OPDHidMod.cmd,                  usage: OPDHidKey.q),
            .init(id: "w_newt",  keys: "⌘T",    title: OPDL10n.s(en: "New Tab", zh: "新标签"),   mods: OPDHidMod.cmd,                  usage: OPDHidKey.t),
            .init(id: "w_neww",  keys: "⌘N",    title: OPDL10n.s(en: "New Window", zh: "新建窗口"), mods: OPDHidMod.cmd,                  usage: OPDHidKey.n),
        ]),
        (OPDL10n.s(en: "Editing and Development", zh: "编辑与开发"), "slider.horizontal.3", [
            .init(id: "e_copy",  keys: "⌘C",    title: OPDL10n.s(en: "Copy", zh: "复制"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.c),
            .init(id: "e_paste", keys: "⌘V",    title: OPDL10n.s(en: "Paste", zh: "粘贴"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.v),
            .init(id: "e_plain", keys: "⌥⇧⌘V",  title: OPDL10n.s(en: "Plain Text", zh: "纯文本"),   mods: OPDHidMod.opt | OPDHidMod.shift | OPDHidMod.cmd, usage: OPDHidKey.v),
            .init(id: "e_cut",   keys: "⌘X",    title: OPDL10n.s(en: "Cut", zh: "剪切"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.x),
            .init(id: "e_all",   keys: "⌘A",    title: OPDL10n.s(en: "Select All", zh: "全选"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.a),
            .init(id: "e_undo",  keys: "⌘Z",    title: OPDL10n.s(en: "Undo", zh: "撤销"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.z),
            .init(id: "e_redo",  keys: "⇧⌘Z",   title: OPDL10n.s(en: "Redo", zh: "重做"),     mods: OPDHidMod.shift | OPDHidMod.cmd,                 usage: OPDHidKey.z),
            .init(id: "e_find",  keys: "⌘F",    title: OPDL10n.s(en: "Find", zh: "查找"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.f),
            .init(id: "e_save",  keys: "⌘S",    title: OPDL10n.s(en: "Save", zh: "保存"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.s),
            .init(id: "e_rel",   keys: "⌘R",    title: OPDL10n.s(en: "Refresh", zh: "刷新"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.r),
            .init(id: "e_pal",   keys: "⇧⌘P",   title: OPDL10n.s(en: "Command Palette", zh: "命令板"),   mods: OPDHidMod.shift | OPDHidMod.cmd,                 usage: OPDHidKey.p),
            .init(id: "e_pref",  keys: "⌘,",    title: OPDL10n.s(en: "Settings", zh: "设置"),     mods: OPDHidMod.cmd,                                   usage: OPDHidKey.comma),
        ]),
        (OPDL10n.s(en: "System and Terminal", zh: "系统与终端"), "terminal", [
            .init(id: "s_spot",  keys: "⌘Space", title: OPDL10n.s(en: "Spotlight Search", zh: "聚焦搜索"), mods: OPDHidMod.cmd,                  usage: OPDHidKey.space),
            .init(id: "s_shot4", keys: "⇧⌘4",    title: OPDL10n.s(en: "Screenshot Selection", zh: "区域截屏"), mods: OPDHidMod.shift | OPDHidMod.cmd,usage: OPDHidKey.num4),
            .init(id: "s_shot5", keys: "⇧⌘5",    title: OPDL10n.s(en: "Screenshot Toolbar", zh: "录屏工具"), mods: OPDHidMod.shift | OPDHidMod.cmd,usage: OPDHidKey.num5),
            .init(id: "s_fq",    keys: "⌥⌘Esc",  title: OPDL10n.s(en: "Force Quit", zh: "强制退出"), mods: OPDHidMod.opt | OPDHidMod.cmd,  usage: OPDHidKey.escape),
            .init(id: "s_dock",  keys: "⌥⌘D",    title: OPDL10n.s(en: "Dock", zh: "程序坞"),   mods: OPDHidMod.opt | OPDHidMod.cmd,  usage: OPDHidKey.d),
            .init(id: "s_lock",  keys: "⌃⌘Q",    title: OPDL10n.s(en: "Lock screen now", zh: "立即锁屏"), mods: OPDHidMod.ctrl | OPDHidMod.cmd, usage: OPDHidKey.q),
            .init(id: "s_cc",    keys: "⌃C",     title: OPDL10n.s(en: "Interrupt (Ctrl+C)", zh: "终端中断"), mods: OPDHidMod.ctrl,                 usage: OPDHidKey.c),
            .init(id: "s_cd",    keys: "⌃D",     title: OPDL10n.s(en: "EOF (Ctrl+D)", zh: "EOF 退出"), mods: OPDHidMod.ctrl,                 usage: OPDHidKey.d),
            .init(id: "s_ck",    keys: "⌘K",     title: OPDL10n.s(en: "Clear Screen", zh: "清屏"),     mods: OPDHidMod.cmd,                  usage: OPDHidKey.k),
            .init(id: "s_tterm", keys: "⌃`",     title: OPDL10n.s(en: "Switch Terminal", zh: "切终端"),   mods: OPDHidMod.ctrl,                 usage: OPDHidKey.grave),
            .init(id: "s_fdel",  keys: "Del",    title: OPDL10n.s(en: "Forward Delete", zh: "前向删"),   mods: 0,                              usage: OPDHidKey.forwardDelete),
            .init(id: "s_esc",   keys: "Esc",    title: OPDL10n.s(en: "Esc / Cancel", zh: "退出/取消"), mods: 0,                             usage: OPDHidKey.escape),
        ]),
    ]

    private let columns = Array(repeating: GridItem(.flexible(), spacing: 6), count: 4)

    var body: some View {
        let tint = isDark ? Color.black.opacity(0.42) : Color.white.opacity(0.84)
        let fg: Color = isDark ? .white : Color(white: 0.10)
        let subFg: Color = isDark ? .white.opacity(0.66) : Color(white: 0.36)
        let tileBg: Color = isDark ? Color.white.opacity(0.14) : Color.black.opacity(0.06)

        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Image(systemName: "command.square.fill")
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(Color(red: 0.04, green: 0.52, blue: 1.0))
                Text(OPDL10n.s(en: "Commonly used key combinations on macOS desktop", zh: "macOS 桌面常用组合键"))
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(fg)
                Spacer()
                Button(action: onClose) {
                    Image(systemName: "xmark.circle.fill")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(subFg)
                }
                .buttonStyle(.plain)
            }

            ForEach(Array(Self.sections.enumerated()), id: \.offset) { _, sec in
                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 4) {
                        Image(systemName: sec.icon)
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundStyle(subFg)
                        Text(sec.title)
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(subFg)
                    }
                    LazyVGrid(columns: columns, spacing: 4) {
                        ForEach(sec.items) { item in
                            Button {
                                onFire(item.mods, item.usage)
                            } label: {
                                VStack(spacing: 1) {
                                    Text(item.keys)
                                        .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                                        .foregroundStyle(fg)
                                        .lineLimit(1)
                                    Text(item.title)
                                        .font(.system(size: 9.5, weight: .medium))
                                        .foregroundStyle(subFg)
                                        .lineLimit(1)
                                }
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 4)
                                .padding(.horizontal, 3)
                                .background(tileBg, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                                .contentShape(Rectangle())
                            }
                            .buttonStyle(.plain)
                        }
                    }
                }
            }
        }
        .padding(11)
        .frame(width: 424)
        .glassEffect(.regular.tint(tint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .padding(6)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }
}

@available(macOS 26.0, *)
private struct OPDDockFloatMenuView: View {
    let currentMode: OPDKeyboardPresentationMode
    let isDark: Bool
    /// Lock screen only offers split + floating; the full-width docked keyboard is excluded.
    let lockScreenOnly: Bool
    let onChoose: (OPDKeyboardPresentationMode) -> Void
    let onDismiss: () -> Void

    var body: some View {
        let tint = isDark ? Color.black.opacity(0.36) : Color.white.opacity(0.72)
        VStack(alignment: .leading, spacing: 3) {
            if !lockScreenOnly {
                menuRow(icon: "rectangle.bottomhalf.inset.filled", title: OPDL10n.s(en: "Docked Bottom Full Width", zh: "停靠底部全宽"), selected: currentMode == .docked) {
                    onChoose(.docked)
                }
            }
            menuRow(icon: "macwindow.on.rectangle", title: OPDL10n.s(en: "Floating mini keyboard", zh: "悬浮迷你键盘"), selected: currentMode == .floating) {
                onChoose(.floating)
            }
            menuRow(icon: "rectangle.split.2x1", title: OPDL10n.s(en: "Split Thumb Keyboard", zh: "分裂拇指键盘"), selected: currentMode == .split) {
                onChoose(.split)
            }
            if !lockScreenOnly {
                menuRow(icon: "capsule", title: OPDL10n.s(en: "Shortcut bar", zh: "快捷条"), selected: currentMode == .bar) {
                    onChoose(.bar)
                }
            }
            menuRow(icon: "keyboard.chevron.compact.down", title: OPDL10n.s(en: "Hide Keyboard", zh: "收起键盘"), selected: false) {
                onDismiss()
            }
        }
        .padding(7)
        .frame(width: 224)
        .glassEffect(.regular.tint(tint), in: RoundedRectangle(cornerRadius: 26, style: .continuous))
        .padding(6)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }

    private func menuRow(icon: String, title: String, selected: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 8) {
                Image(systemName: "checkmark")
                    .opacity(selected ? 1 : 0)
                    .frame(width: 16)
                Image(systemName: icon).frame(width: 22)
                Text(title)
                Spacer(minLength: 0)
            }
            .font(.system(size: 15, weight: .regular))
            .foregroundStyle(isDark ? Color.white : .black)
            .padding(.horizontal, 10)
            .frame(height: 38)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }
}

@available(macOS 26.0, *)
private struct OPDVariantsBubbleView: View {
    let variants: [OPDKeyVariant]
    let selectedIndex: Int
    let isDark: Bool

    var body: some View {
        let tint = isDark ? Color.black.opacity(0.40) : Color.white.opacity(0.84)
        HStack(spacing: 4) {
            ForEach(Array(variants.enumerated()), id: \.offset) { idx, item in
                let sel = (idx == selectedIndex)
                Text(item.display)
                    .font(.system(size: 17, weight: sel ? .semibold : .regular))
                    .foregroundStyle(sel ? .white : (isDark ? .white : Color(white: 0.10)))
                    .frame(width: 34, height: 36)
                    .background(
                        sel ? Color(red: 0.04, green: 0.52, blue: 1.0) : Color.clear,
                        in: RoundedRectangle(cornerRadius: 8, style: .continuous)
                    )
            }
        }
        .padding(5)
        .glassEffect(.regular.tint(tint), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
        .padding(5)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }
}

// -----------------------------------------------------------------------------
// Optional Draggable Floating Edge Trigger Capsule (Zero-TCC Layer 0 Entry)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
private struct OPDEdgeCapsuleView: View {
    let isKeyboardVisible: Bool
    let isDark: Bool

    var body: some View {
        let tint = isDark ? Color.black.opacity(0.28) : Color.white.opacity(0.55)
        ZStack {
            Circle()
                .fill(isKeyboardVisible ? Color(red: 0.04, green: 0.52, blue: 1.0).opacity(0.88) : Color.clear)
                .frame(width: 38, height: 38)
            Image(systemName: isKeyboardVisible ? "keyboard.chevron.compact.down" : "keyboard")
                .font(.system(size: 16, weight: .semibold))
                .foregroundStyle(isKeyboardVisible ? .white : (isDark ? .white.opacity(0.92) : Color(white: 0.12)))
        }
        .frame(width: 38, height: 38)
        .glassEffect(.clear.tint(tint).interactive(), in: .circle)
        .padding(5)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDCapsuleDirectTouchGR: NSGestureRecognizer {
    weak var capsuleView: OPDEdgeCapsuleDragView?

    init(capsuleView: OPDEdgeCapsuleDragView) {
        self.capsuleView = capsuleView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func touchesBegan(with event: NSEvent) {
        guard let v = capsuleView, let t = event.touches(matching: .began, in: v).first else { return }
        v.handleDirectDown(localPt: t.location(in: v))
        if state == .possible { state = .began }
    }

    override func touchesMoved(with event: NSEvent) {
        guard let v = capsuleView, let t = event.touches(matching: .moved, in: v).first else { return }
        v.handleDirectMove(localPt: t.location(in: v))
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = capsuleView else { return }
        v.handleDirectUp(cancelled: false)
        state = .ended
    }

    override func touchesCancelled(with event: NSEvent) {
        guard let v = capsuleView else { return }
        v.handleDirectUp(cancelled: true)
        state = .cancelled
    }
}

@available(macOS 26.0, *)
final class OPDEdgeCapsuleDragView: NSView {
    var onTap: (() -> Void)?
    var onDragDelta: ((NSPoint, Bool) -> Void)?
    private var downScreenPt: NSPoint = .zero
    private var lastScreenPt: NSPoint = .zero
    private var moved: Bool = false
    private var lastDirectTouchTime: CFTimeInterval = 0

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        allowedTouchTypes = [.direct]
        addGestureRecognizer(OPDCapsuleDirectTouchGR(capsuleView: self))
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private func screenPt(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return NSEvent.mouseLocation }
        return win.convertPoint(toScreen: convert(pt, to: nil))
    }

    func handleDirectDown(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        downScreenPt = screenPt(forLocal: localPt)
        lastScreenPt = downScreenPt
        moved = false
    }

    func handleDirectMove(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        let cur = screenPt(forLocal: localPt)
        if hypot(cur.x - downScreenPt.x, cur.y - downScreenPt.y) > 7 {
            moved = true
        }
        if moved {
            onDragDelta?(NSPoint(x: cur.x - lastScreenPt.x, y: cur.y - lastScreenPt.y), false)
            lastScreenPt = cur
        }
    }

    func handleDirectUp(cancelled: Bool) {
        lastDirectTouchTime = CACurrentMediaTime()
        if cancelled {
            moved = false
            return
        }
        if moved {
            onDragDelta?(.zero, true)
        } else {
            onTap?()
        }
        moved = false
    }

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        downScreenPt = NSEvent.mouseLocation
        lastScreenPt = downScreenPt
        moved = false
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        let cur = NSEvent.mouseLocation
        if hypot(cur.x - downScreenPt.x, cur.y - downScreenPt.y) > 7 {
            moved = true
        }
        if moved {
            onDragDelta?(NSPoint(x: cur.x - lastScreenPt.x, y: cur.y - lastScreenPt.y), false)
            lastScreenPt = cur
        }
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        if moved {
            onDragDelta?(.zero, true)
        } else {
            onTap?()
        }
    }
}

// -----------------------------------------------------------------------------
// Touch T2: Direct-Touch Precision Long-Press Right-Click Assist (iPadOS Context Menu)
// Stationary hold >= 520 ms (drift <= 8 pt) in Direct Touch mode outside the keyboard
// emits a visual ring pulse + native CGEvent right-click for non-touch macOS/Electron apps.
// Zero polling, zero CPU overhead when idle.
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
@MainActor
final class OPDPrecisionLongPressAssist {
    var isEnabled: Bool = true {
        didSet { updateMonitors() }
    }
    weak var bridge: OPDTouchBridge?
    var shouldIgnoreScreenPoint: ((NSPoint) -> Bool)?

    private var downMonitor: Any?
    private var dragMonitor: Any?
    private var upMonitor: Any?
    private var holdWork: DispatchWorkItem?
    private var downPt: NSPoint = .zero
    private var active: Bool = false
    private var ringPanel: OPDNonActivatingPanel?

    func start() { updateMonitors() }

    func stop() {
        cancelHold()
        if let m = downMonitor { NSEvent.removeMonitor(m); downMonitor = nil }
        if let m = dragMonitor { NSEvent.removeMonitor(m); dragMonitor = nil }
        if let m = upMonitor   { NSEvent.removeMonitor(m); upMonitor = nil }
        ringPanel?.orderOut(nil)
        ringPanel = nil
    }

    private func updateMonitors() {
        guard isEnabled else {
            stop()
            return
        }
        guard downMonitor == nil else { return }
        downMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] _ in
            Task { @MainActor [weak self] in self?.handleDown() }
        }
        dragMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDragged]) { [weak self] _ in
            Task { @MainActor [weak self] in self?.handleMove() }
        }
        upMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] _ in
            Task { @MainActor [weak self] in self?.cancelHold() }
        }
    }

    private func handleDown() {
        cancelHold()
        // Only activate in Direct Touch mode (mode == 1) and outside our own keyboard/popovers
        guard isEnabled, (bridge?.mode ?? 1) == 1 else { return }
        let pt = NSEvent.mouseLocation
        if shouldIgnoreScreenPoint?(pt) == true { return }
        downPt = pt
        active = true
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.fireLongPressRightClick()
            }
        }
        holdWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.52, execute: work)
    }

    private func handleMove() {
        guard active else { return }
        let cur = NSEvent.mouseLocation
        if hypot(cur.x - downPt.x, cur.y - downPt.y) > 8.0 {
            cancelHold()
        }
    }

    private func cancelHold() {
        active = false
        holdWork?.cancel()
        holdWork = nil
    }

    private func fireLongPressRightClick() {
        guard active else { return }
        active = false
        holdWork = nil
        let pt = NSEvent.mouseLocation
        guard hypot(pt.x - downPt.x, pt.y - downPt.y) <= 8.0 else { return }
        guard let scr = NSScreen.main ?? NSScreen.screens.first else { return }
        // Convert AppKit bottom-left screen point to CGEvent top-left display point
        let cgPt = CGPoint(x: pt.x, y: scr.frame.maxY - pt.y)
        showPulseRing(atScreenPoint: pt)
        if let src = CGEventSource(stateID: .hidSystemState) {
            let rDown = CGEvent(mouseEventSource: src, mouseType: .rightMouseDown, mouseCursorPosition: cgPt, mouseButton: .right)
            let rUp   = CGEvent(mouseEventSource: src, mouseType: .rightMouseUp, mouseCursorPosition: cgPt, mouseButton: .right)
            rDown?.post(tap: .cghidEventTap)
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.015) {
                rUp?.post(tap: .cghidEventTap)
            }
        }
    }

    private func showPulseRing(atScreenPoint pt: NSPoint) {
        let sz: CGFloat = 44
        if ringPanel == nil {
            let p = OPDNonActivatingPanel(
                contentRect: NSRect(x: 0, y: 0, width: sz, height: sz),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false
            p.ignoresMouseEvents = true
            p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 3)
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
            let v = NSView(frame: NSRect(x: 0, y: 0, width: sz, height: sz))
            v.wantsLayer = true
            let circle = CAShapeLayer()
            circle.path = CGPath(ellipseIn: CGRect(x: 6, y: 6, width: sz - 12, height: sz - 12), transform: nil)
            circle.fillColor = NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.18).cgColor
            circle.strokeColor = NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.90).cgColor
            circle.lineWidth = 2.0
            v.layer?.addSublayer(circle)
            p.contentView = v
            ringPanel = p
        }
        guard let p = ringPanel else { return }
        p.setFrameOrigin(NSPoint(x: round(pt.x - sz * 0.5), y: round(pt.y - sz * 0.5)))
        p.alphaValue = 1.0
        p.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.24
            p.animator().alphaValue = 0.0
        }, completionHandler: { [weak p] in
            Task { @MainActor in p?.orderOut(nil) }
        })
    }
}

// -----------------------------------------------------------------------------
// Interactive floating transition. The live input view stays at its original
// screen coordinates until release. Only this non-interactive overlay moves.
// -----------------------------------------------------------------------------
@MainActor
private final class OPDKeyboardMorph: NSView {
    private let surface = CALayer()
    private let keys: OPDKeyplaneTransition
    private let bar: OPDTopBarView
    private let smallSize: CGSize
    private let fullSize: CGSize
    private var link: CADisplayLink?
    private var current: CGFloat
    private var target: CGFloat
    private var lastPlane: CGFloat = -1
    private var plane: CGFloat
    private var planeVelocity: CGFloat = 0
    private var velocity: CGFloat = 0
    private var lastTime: CFTimeInterval = 0
    private var completion: (() -> Void)?
    var smallCenter: CGPoint
    let fullCenter: CGPoint

    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    init?(stage: NSView, small: CGRect, full: CGRect, fromFloating: Bool,
          keyboard: OPDMultiTouchKeyView, toolbar: OPDTopBarView) {
        let otherSize = fromFloating ? full.size : small.size
        let otherBar = fromFloating ? OPDKeyboardGeometry.dockedBar : OPDKeyboardGeometry.floatingBar
        let other = keyboard.transitionEndpoint(size: CGSize(width: otherSize.width, height: otherSize.height - otherBar),
                                                floating: !fromFloating)
        guard let source = keyboard.transitionPlane(), let destination = other.transitionPlane() else { return nil }
        keys = OPDKeyplaneTransition(small: fromFloating ? source : destination,
                                    full: fromFloating ? destination : source)
        smallCenter = CGPoint(x: small.midX, y: small.midY)
        fullCenter = CGPoint(x: full.midX, y: full.midY)
        smallSize = small.size
        fullSize = full.size
        current = fromFloating ? 0 : 1
        plane = current
        target = current
        bar = OPDTopBarView(frame: CGRect(origin: .zero, size: toolbar.bounds.size))
        super.init(frame: stage.bounds)
        wantsLayer = true
        let dark = keyboard.isDarkAppearance
        let tint = OPDKeyboardPalette.resolve(isDark: dark, isFloating: false).backdropTint
        surface.backgroundColor = CGColor(srgbRed: tint.r, green: tint.g, blue: tint.b, alpha: 0.97)
        surface.cornerCurve = .continuous
        surface.masksToBounds = true
        surface.addSublayer(keys.layer)
        layer?.addSublayer(surface)
        bar.isDarkAppearance = dark
        bar.isChineseActive = toolbar.isChineseActive
        bar.contextKind = toolbar.contextKind
        bar.quickTypeCandidates = toolbar.quickTypeCandidates
        bar.candidateState = toolbar.candidateState
        bar.isFloating = fromFloating
        addSubview(bar)
        stage.addSubview(self)
        drawProgress()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    func move(to progress: CGFloat, completion: (() -> Void)? = nil) {
        target = progress
        self.completion = completion
        if link == nil {
            let display = displayLink(target: self, selector: #selector(tick(_:)))
            if let fps = window?.screen?.maximumFramesPerSecond, fps > 60 {
                let maximum = Float(fps)
                display.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: maximum, preferred: maximum)
            }
            lastTime = CACurrentMediaTime()
            display.add(to: .main, forMode: .common)
            link = display
        }
        if link?.isPaused == true {
            lastTime = CACurrentMediaTime()
            link?.isPaused = false
        }
    }

    func stop() {
        link?.invalidate()
        link = nil
        completion = nil
        removeFromSuperview()
    }

    @objc private func tick(_ display: CADisplayLink) {
        let now = display.targetTimestamp
        let dt = min(0.033, max(0, now - lastTime))
        lastTime = now
        let tracking = completion == nil
        // Closed-form spring step preserves velocity when the gesture reverses.
        let frequency = 2 * CGFloat.pi / (tracking ? 0.12 : 0.20)
        let decay = frequency * (tracking ? 1 : 0.9)
        let omega = sqrt(max(0, frequency * frequency - decay * decay))
        let envelope = exp(-decay * dt)
        let c = cos(omega * dt)
        let s = omega == 0 ? dt : sin(omega * dt) / omega
        func advance(_ value: inout CGFloat, _ speed: inout CGFloat, to goal: CGFloat) {
            let distance = value - goal
            value = goal + envelope * (distance * c + (speed + decay * distance) * s)
            speed = envelope * (speed * c - (decay * speed + frequency * frequency * distance) * s)
        }
        // Spring the sampled width, not the spring's output: otherwise the
        // 30% knee abruptly multiplies velocity by 2.5 during a quick release.
        let planeTarget = OPDKeyboardGeometry.keyplaneProgress(target)
        advance(&current, &velocity, to: target)
        advance(&plane, &planeVelocity, to: planeTarget)
        let settled = abs(current - target) < 0.0004 && abs(velocity) < 0.015 &&
            abs(plane - planeTarget) < 0.0004 && abs(planeVelocity) < 0.015
        if settled {
            current = target
            velocity = 0
            plane = planeTarget
            planeVelocity = 0
            display.isPaused = true
        }
        drawProgress()
        if settled { completion?() }
    }

    private func drawProgress() {
        let progress = min(1, max(0, current))
        let plane = min(1, max(0, self.plane))
        let width = smallSize.width + (fullSize.width - smallSize.width) * plane
        let height = smallSize.height + (fullSize.height - smallSize.height) * plane
        let x = smallCenter.x + (fullCenter.x - smallCenter.x) * progress
        let y = smallCenter.y + (fullCenter.y - smallCenter.y) * progress
        let origin = window?.frame.origin ?? .zero
        let left = min(max(0, x - origin.x - width / 2), bounds.width - width)
        let top = min(max(0, bounds.height - (y - origin.y) - height / 2), bounds.height - height)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        surface.position = CGPoint(x: left + width / 2, y: top + height / 2)
        bar.setFrameOrigin(CGPoint(x: left, y: top))
        guard plane != lastPlane else {
            CATransaction.commit()
            return
        }
        lastPlane = plane
        surface.bounds.size = CGSize(width: width, height: height)
        surface.cornerRadius = 27 + plane
        let barHeight = OPDKeyboardGeometry.floatingBar + (OPDKeyboardGeometry.dockedBar - OPDKeyboardGeometry.floatingBar) * plane
        let size = CGSize(width: width, height: height - barHeight)
        keys.layer.position = CGPoint(x: width / 2, y: barHeight + size.height / 2)
        keys.update(size: size, progress: progress)
        // Hysteresis prevents repeatedly swapping toolbars near the crossover.
        if progress < 0.4 { bar.isFloating = true }
        if progress > 0.5 { bar.isFloating = false }
        let toolbarHeight = bar.isFloating ? OPDKeyboardGeometry.floatingBar : OPDKeyboardGeometry.dockedBar
        bar.setFrameSize(CGSize(width: width.rounded(), height: toolbarHeight))
        CATransaction.commit()
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDKeyboardController: ObservableObject, OPDKeyboardViewDelegate, OPDTopBarDelegate {
    private static let prefKeyTheme       = "KbdThemeMode"
    private static let prefKeyFloat       = "KbdFloatingMode"
    private static let prefKeyLandscape   = "KbdLandscapeLayoutStyle"
    private static let prefKeyCapsule     = "KbdShowEdgeCapsule"
    private static let prefKeyAutoPopup   = "KbdAutoPopupEnabled"
    private static let prefKeyDoubleTap   = "KbdDoubleTapToShowEnabled"
    private static let prefKeyExtSilence  = "KbdSilenceOnExternalKeyboard"
    private static let prefKeyCustomSlots = "KbdCustomShortcuts"
    private static let prefKeySound       = "KbdKeySoundEnabled"
    private static let prefKeyQuickType   = "KbdQuickTypeEnabled"
    private static let prefKeyQuickPath   = "KbdQuickPathEnabled"
    private static let prefKeyHitBias     = "KbdDynamicHitBiasEnabled"
    private static let prefKeyLongPress   = "TouchPrecisionLongPressRightClick"
    private static let prefKeyFnHoldUsage = "KbdFnHoldUsage"
    private static let prefKeyCollapseToBar = "KbdCollapseToBar"
    private static let prefKeyDefaultMode = "KbdDefaultMode"
    private static let prefKeyBarEdge = "KbdBarEdge"
    private static let prefKeyBarSingleKeys = "KbdBarSingleKeys"
    private static let prefKeyBarComboKeys = "KbdBarComboKeys"
    private static let prefKeyBarSwapOrbs = "KbdBarSwapOrbs"

    /// Login-window sessions run as root (`geteuid() < 500`). They host the keyboard in the
    /// native lock space and must never auto-summon it — only the 48 pt toggle may expand it.
    static var isLoginWindowSession: Bool { geteuid() < 500 }

    @Published private(set) var isVisible: Bool = false
    @Published var presentationMode: OPDKeyboardPresentationMode = .docked {
        didSet {
            guard oldValue != presentationMode else { return }
            // Lock screen only supports split and floating. A docked or shortcut-bar preference
            // (persisted or requested remotely) falls back to split. Assigning
            // `presentationMode` here would NOT re-run this didSet (Swift does
            // not re-enter a property observer from within itself), so the sync
            // below must run for the fallback mode in this same pass.
            let sanitized = OPDKeyboardModeState.sanitized(presentationMode, isLockScreen: nativeLockSpaceActive)
            if sanitized != presentationMode {
                presentationMode = sanitized
            }
            if !isSyncingModeState && !suppressPresentationModePersistence && !nativeLockSpaceActive {
                if isPinchMorphing {
                    modeState.applyPinchMorph(presentationMode, isLockScreen: false)
                } else {
                    modeState.selectTransient(presentationMode, isLockScreen: false)
                }
            }
            finishTransition()
            dismissPopover()
            // Lock-screen layout choices are temporary: the desktop preference is
            // restored on unlock and must never be overwritten from the lock screen.
            if !suppressPresentationModePersistence && !nativeLockSpaceActive {
                UserDefaults.standard.set(presentationMode.rawValue, forKey: Self.prefKeyFloat)
            }
            let floating = (presentationMode == .floating)
            let isBar = (presentationMode == .bar)
            if isBar {
                isDPadExpanded = false
                isBarMiniOrb = false
                setCandidateGridExpanded(false)
            } else {
                isBarMiniOrb = false
            }
            if isVisible, morph == nil, candidateGridView.isHidden, !nativeLockSpaceActive,
               oldValue != .split, presentationMode != .split,
               oldValue != .bar, presentationMode != .bar,
               !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
                beginMorph(fromFloating: oldValue == .floating, source: panel.frame, target: computeTargetFrame())
            }
            keyView.isCompactFloating = floating
            keyView.isSplitLayout = (presentationMode == .split)
            keyView.isShortcutBar = isBar
            topBarView.isFloating = floating
            candidateGridView.isFloating = floating
            if nativeLockSpaceActive {
                applyLockScreenClearance(presentationMode == .split)
            }
            updateBackdrop()
            if isVisible {
                relayoutPanel(animated: !nativeLockSpaceActive)
                sendIMEKeyboardState()
                refreshSystemCandidates()
            }
        }
    }
    @Published var landscapeLayoutStyle: OPDLandscapeLayoutStyle = .comfort {
        didSet {
            UserDefaults.standard.set(landscapeLayoutStyle.rawValue, forKey: Self.prefKeyLandscape)
            keyView.landscapeStyle = landscapeLayoutStyle
        }
    }
    @Published var themeMode: OPDKeyboardThemeMode = .system {
        didSet {
            UserDefaults.standard.set(themeMode.rawValue, forKey: Self.prefKeyTheme)
            applyEffectiveAppearance()
        }
    }
    @Published var showEdgeCapsule: Bool = false {
        didSet {
            UserDefaults.standard.set(showEdgeCapsule, forKey: Self.prefKeyCapsule)
            updateEdgeCapsuleVisibility()
        }
    }
    @Published var autoPopupEnabled: Bool = true {
        didSet {
            // Root login-window host never persists or honours auto-summon; the value is
            // forced off in loadPreferences()/handleRemoteCommand() instead of here
            // (self-assignment inside didSet would recurse on @Published).
            if OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: Self.isLoginWindowSession) {
                UserDefaults.standard.set(autoPopupEnabled, forKey: Self.prefKeyAutoPopup)
            }
            onAutoPopupSettingChanged?(autoPopupEnabled)
        }
    }
    @Published var doubleTapToShowEnabled: Bool = true {
        didSet {
            if OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: Self.isLoginWindowSession) {
                UserDefaults.standard.set(doubleTapToShowEnabled, forKey: Self.prefKeyDoubleTap)
            }
        }
    }
    @Published var silenceOnExternalKeyboard: Bool = true {
        didSet {
            UserDefaults.standard.set(silenceOnExternalKeyboard, forKey: Self.prefKeyExtSilence)
        }
    }
    @Published var keySoundEnabled: Bool = true {
        didSet {
            UserDefaults.standard.set(keySoundEnabled, forKey: Self.prefKeySound)
            keyView.keySoundEnabled = keySoundEnabled
        }
    }
    @Published var quickTypeEnabled: Bool = true {
        didSet {
            UserDefaults.standard.set(quickTypeEnabled, forKey: Self.prefKeyQuickType)
            if !quickTypeEnabled {
                quickType.clear()
            }
        }
    }
    @Published var quickPathEnabled: Bool = false {
        didSet {
            UserDefaults.standard.set(quickPathEnabled, forKey: Self.prefKeyQuickPath)
            keyView.quickPathEnabled = quickPathEnabled
        }
    }
    @Published var dynamicHitBiasEnabled: Bool = false {
        didSet {
            UserDefaults.standard.set(dynamicHitBiasEnabled, forKey: Self.prefKeyHitBias)
            keyView.enableDynamicHitBias = dynamicHitBiasEnabled
        }
    }
    @Published var precisionLongPressRightClick: Bool = true {
        didSet {
            UserDefaults.standard.set(precisionLongPressRightClick, forKey: Self.prefKeyLongPress)
            precisionAssist.isEnabled = precisionLongPressRightClick
        }
    }
    @Published var customShortcuts: [OPDCustomShortcut] = OPDCustomShortcut.defaultSlots {
        didSet {
            if let data = try? JSONEncoder().encode(customShortcuts) {
                UserDefaults.standard.set(data, forKey: Self.prefKeyCustomSlots)
            }
        }
    }
    /// Special orb key mapping (default: Right Command).
    @Published var barSpecialKey: OPDBarSpecialKey = .rightCmd {
        didSet {
            UserDefaults.standard.set(barSpecialKey.rawValue, forKey: Self.prefKeyFnHoldUsage)
            keyView.barSpecialKey = barSpecialKey
        }
    }
    /// Swap the Keyboard orb and Special orb positions.
    @Published var barSwapOrbs: Bool = false {
        didSet {
            guard oldValue != barSwapOrbs else { return }
            UserDefaults.standard.set(barSwapOrbs, forKey: Self.prefKeyBarSwapOrbs)
            keyView.barSwapOrbs = barSwapOrbs
            updateBackdrop()
        }
    }
    /// Single-key zone items (ordered IDs from OPDBarKeyPreset.singleWhitelist).
    @Published var barSingleKeyIDs: [String] = OPDBarKeyPreset.defaultSingleIDs {
        didSet {
            guard oldValue != barSingleKeyIDs else { return }
            UserDefaults.standard.set(barSingleKeyIDs, forKey: Self.prefKeyBarSingleKeys)
            keyView.barSingleKeyIDs = barSingleKeyIDs
            updateBackdrop()
        }
    }
    /// Combo-key zone items (ordered IDs from OPDBarKeyPreset.comboWhitelist).
    @Published var barComboKeyIDs: [String] = OPDBarKeyPreset.defaultComboIDs {
        didSet {
            guard oldValue != barComboKeyIDs else { return }
            UserDefaults.standard.set(barComboKeyIDs, forKey: Self.prefKeyBarComboKeys)
            keyView.barComboKeyIDs = barComboKeyIDs
            updateBackdrop()
        }
    }

    func resetShortcutBarDefaults() {
        barSpecialKey = .rightCmd
        barSwapOrbs = false
        barSingleKeyIDs = OPDBarKeyPreset.defaultSingleIDs
        barComboKeyIDs = OPDBarKeyPreset.defaultComboIDs
        barEdge = .bottom
    }

    /// Collapsing the full keyboard returns to the shortcut bar instead of hiding everything.
    @Published var collapseToBar: Bool = true {
        didSet { UserDefaults.standard.set(collapseToBar, forKey: Self.prefKeyCollapseToBar) }
    }
    /// The form every fresh popup starts in (defaults to .docked for full compatibility with existing users).
    @Published var defaultMode: OPDKeyboardPresentationMode = .docked {
        didSet {
            if !suppressPresentationModePersistence && !nativeLockSpaceActive && !Self.isLoginWindowSession {
                UserDefaults.standard.set(defaultMode.rawValue, forKey: Self.prefKeyDefaultMode)
            }
            if !isSyncingModeState {
                modeState.selectDefault(defaultMode, isLockScreen: nativeLockSpaceActive)
                if presentationMode != modeState.presentationMode {
                    isSyncingModeState = true
                    presentationMode = modeState.presentationMode
                    isSyncingModeState = false
                }
            }
        }
    }
    /// Single-source-of-truth state machine for presentation mode / shortcut-bar expansion transitions.
    private var modeState = OPDKeyboardModeState()
    private var isSyncingModeState: Bool = false
    private var isPinchMorphing: Bool = false

    /// Edge of the screen where the shortcut bar docks (bottom / left / top / right).
    @Published var barEdge: OPDBarEdge = .bottom {
        didSet {
            guard oldValue != barEdge else { return }
            UserDefaults.standard.set(barEdge.rawValue, forKey: Self.prefKeyBarEdge)
            keyView.barEdge = barEdge
            updateBackdrop()
            if isVisible, presentationMode == .bar { relayoutPanel(animated: true) }
        }
    }

    /// Explicit form choice from Settings or the form menu: always applies immediately even if defaultMode already matched.
    /// On the lock screen, layout changes are temporary and do not overwrite the desktop default.
    func setDefaultMode(_ mode: OPDKeyboardPresentationMode) {
        modeState.selectDefault(mode, isLockScreen: nativeLockSpaceActive)
        isSyncingModeState = true
        if !nativeLockSpaceActive {
            defaultMode = modeState.defaultMode
        }
        presentationMode = modeState.presentationMode
        isSyncingModeState = false
    }

    /// Explicit mode selection from CLI remote commands (`"docked"`, `"floating"`, `"split"`, `"bar"`):
    /// preserves the caller's chosen mode on a subsequent `show()` from hidden without overwriting `defaultMode`.
    private func selectTransientMode(_ mode: OPDKeyboardPresentationMode) {
        modeState.selectTransient(mode, isLockScreen: nativeLockSpaceActive)
        isSyncingModeState = true
        presentationMode = modeState.presentationMode
        isSyncingModeState = false
    }

    let inputSources = OPDInputSourceManager()
    weak var bridge: OPDTouchBridge?
    weak var focusMonitor: OPDFocusMonitor?
    var onAutoPopupSettingChanged: ((Bool) -> Void)?
    var onManualDismiss: (() -> Void)?
    var onVisibilityChanged: ((Bool) -> Void)?

    private let normalPanel: OPDNonActivatingPanel
    private var panel: NSWindow
    private var lockSpace: OPDLockScreenSpaceController?
    private var nativeLockWindow: NSWindow?
    private var nativeLockSpaceActive = false
    /// True while the keyboard is hosted in the native Aqua lock-screen space.
    var isInNativeLockScreen: Bool { nativeLockSpaceActive }
    private var lockKeyboardAttached = false
    private var lockToggleWindow: NSWindow?
    private var lockToggleHost: NSHostingView<OPDEdgeCapsuleView>?
    private var lockPreviousPresentationMode: OPDKeyboardPresentationMode?
    private var suppressPresentationModePersistence = false
    private let containerView: NSView
    private let backdropView: OPDKeyboardBackdropView
    private let topBarView: OPDTopBarView
    private let keyView: OPDMultiTouchKeyView
    private let candidateGridView: OPDCandidateGridView
    private let calloutPanel: OPDNonActivatingPanel
    private let calloutOverlay: OPDKeyCalloutOverlayView
    private let quickType = OPDQuickTypeEngine()
    private let systemCandidates = OPDSystemCandidates()
    private let inlineConverter = OPDInlineConverter()
    private var inlineBuffer = ""
    private var inlineChoices: [OPDInlineConverter.Choice] = []
    private var pendingAcceptance: OPDInlineConverter.Acceptance?
    private var inlineGeneration: UInt64 = 0
    private var inlineOwner: pid_t?
    private var candidateTask: Task<Void, Never>?
    private var candidateObserver: AXObserver?
    private var observedClient: pid_t?
    private var windowTask: Task<Void, Never>?
    private var frontAppObserver: NSObjectProtocol?
    private var lastSourceID = ""
    private let precisionAssist = OPDPrecisionLongPressAssist()
    private var imeIPC: OPDDatagramEndpoint?
    private var lastIMEPongTime: CFTimeInterval = 0
    private var isCandidateGridExpanded: Bool = false
    /// Shortcut bar: independent floating D-pad island expanded above the D-pad key.
    private var isDPadExpanded: Bool = false {
        didSet {
            keyView.isDPadExpanded = isDPadExpanded
            updateBackdrop()
        }
    }
    /// Shortcut bar pinned mode (swipe up on keyboard orb): blocks auto-hide until swiped down.
    private var isBarPinned: Bool = false {
        didSet { keyView.isBarPinned = isBarPinned }
    }
    /// Shortcut bar collapsed into a single floating Special (Cmd) orb, like iOS AssistiveTouch.
    private var isBarMiniOrb: Bool = false {
        didSet {
            keyView.isBarMiniOrb = isBarMiniOrb
            updateBackdrop()
        }
    }
    private var undoHighlightWork: DispatchWorkItem?
    private var popoverPanel: NSWindow?
    private var popoverLockAttached = false
    private var popoverGlobalMonitor: Any?
    private var variantsPanel: OPDNonActivatingPanel?
    private var edgeCapsulePanel: OPDNonActivatingPanel?
    private var edgeCapsuleHost: NSHostingView<OPDEdgeCapsuleView>?
    private var miniOrbDropZonePanel: OPDNonActivatingPanel?
    private var miniOrbHintPanel: OPDNonActivatingPanel?
    private var miniOrbHintWork: DispatchWorkItem?
    private var didShowMiniOrbHint = false

    private var floatingOrigin: NSPoint?
    private var miniOrbOrigin: NSPoint?
    private var transitionFrame: CGRect?
    private var morph: OPDKeyboardMorph?
    private var transitionGeneration = 0
    private struct PinchTracking {
        let source: CGRect
        let startTime: CFTimeInterval
        var sampleTime: CFTimeInterval
        var scale: CGFloat = 1
        var velocity: CGFloat = 0
        var frame: CGRect
    }
    private var pinch: PinchTracking?
    private var dragVelocity = CGPoint.zero
    private var lastDragTime: CFTimeInterval = 0
    private var customCapsuleOrigin: NSPoint?
    private var lastRectSyncTime: CFTimeInterval = 0
    private var effectiveDark: Bool = true
    private var lastAppliedDark: Bool?
    private var lastBackdropDark: Bool?
    private var lastBackdropFloating: Bool?
    private var lastBackdropRadius: CGFloat = -1
    private var lastBackdropSplit: Bool?
    private var lastBackdropBar: Bool?
    private var lastBackdropBarMiniOrb: Bool?
    private var lastBackdropBarEdge: OPDBarEdge?
    private var lastBackdropBarSwap: Bool?
    private var lastBackdropBarSig: String = ""
    private var lastBackdropDPad: Bool?
    private var didWarmUp: Bool = false
    private var visibilityGeneration: UInt64 = 0
    private var observers: [NSObjectProtocol] = []
    private var dncObservers: [NSObjectProtocol] = []

    var isTypingRecently: Bool { keyView.isTypingRecently }
    var isComposing: Bool { topBarView.candidateState.isComposing }

    /// Clears active Rime composition & candidate bar when the user taps outside the keyboard
    /// panel (e.g. blank area inside TextEdit) without changing the focused AXTextArea.
    func clearCompositionOnExternalTap() {
        guard topBarView.candidateState.isComposing || !topBarView.candidateState.candidates.isEmpty else { return }
        imeIPC?.send(.clearComposition)
        clearSystemCandidates()
        handleCandidateSnapshot(.empty)
        setCandidateGridExpanded(false)
    }

    private static var keyboardBaseLevel: NSWindow.Level {
        // Match macOS Accessibility Keyboard level (1500) so the keyboard & fallback edge
        // capsule ALWAYS float cleanly above SecurityAgent password sheets and Spotlight.
        NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)))
    }

    init(bridge: OPDTouchBridge) {
        self.bridge = bridge

        let baseLevel = Self.keyboardBaseLevel
        let initRect = NSRect(x: 0, y: 0, width: 656, height: 300)
        let normalPanel = OPDNonActivatingPanel(
            contentRect: initRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        self.normalPanel = normalPanel
        self.panel = normalPanel
        normalPanel.isOpaque = false
        normalPanel.backgroundColor = .clear
        normalPanel.hasShadow = false
        normalPanel.isFloatingPanel = true
        normalPanel.hidesOnDeactivate = false
        normalPanel.canBecomeVisibleWithoutLogin = true
        normalPanel.level = baseLevel
        normalPanel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]

        backdropView = OPDKeyboardBackdropView(frame: initRect)

        topBarView = OPDTopBarView(frame: .zero)
        keyView = OPDMultiTouchKeyView(frame: initRect)
        candidateGridView = OPDCandidateGridView(frame: .zero)
        candidateGridView.isHidden = true

        let container = NSView(frame: initRect)
        container.wantsLayer = true
        container.layer?.backgroundColor = NSColor.clear.cgColor
        containerView = container
        backdropView.frame = container.bounds
        backdropView.autoresizingMask = [.width, .height]
        container.addSubview(backdropView)
        container.addSubview(topBarView)
        container.addSubview(keyView)
        container.addSubview(candidateGridView)
        let stage = NSView(frame: initRect)
        stage.wantsLayer = true
        stage.addSubview(container)
        panel.contentView = stage

        // Pre-warmed fixed-frame Key Callout overlay panel (ignoresMouseEvents, 0 backing store on root,
        // repositioned ONLY when keyboard panel shows/resizes/drags — ZERO _windowMoved IPC per tap!)
        let calloutRect = NSRect(x: 0, y: 0, width: initRect.width, height: initRect.height + 28)
        calloutPanel = OPDNonActivatingPanel(
            contentRect: calloutRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        calloutPanel.isOpaque = false
        calloutPanel.backgroundColor = .clear
        calloutPanel.hasShadow = false
        calloutPanel.ignoresMouseEvents = true
        calloutPanel.canBecomeVisibleWithoutLogin = true
        calloutPanel.level = NSWindow.Level(rawValue: baseLevel.rawValue + 2)
        calloutPanel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        calloutOverlay = OPDKeyCalloutOverlayView(frame: calloutRect)
        calloutOverlay.autoresizingMask = [.width, .height]
        calloutPanel.contentView = calloutOverlay

        loadPreferences()
        let floating = (presentationMode == .floating)
        keyView.bridge = bridge
        keyView.delegate = self
        keyView.isCompactFloating = floating
        keyView.isSplitLayout = (presentationMode == .split)
        keyView.isShortcutBar = (presentationMode == .bar)
        keyView.barEdge = barEdge
        keyView.barSpecialKey = barSpecialKey
        keyView.barSwapOrbs = barSwapOrbs
        keyView.barSingleKeyIDs = barSingleKeyIDs
        keyView.barComboKeyIDs = barComboKeyIDs
        keyView.landscapeStyle = landscapeLayoutStyle
        keyView.keySoundEnabled = keySoundEnabled
        keyView.quickPathEnabled = quickPathEnabled
        keyView.enableDynamicHitBias = dynamicHitBiasEnabled
        topBarView.delegate = self
        topBarView.isFloating = floating
        candidateGridView.delegate = self
        candidateGridView.isFloating = floating
        layoutContainerSubviews(in: container.bounds.size)
        applyEffectiveAppearance(force: true)
    }

    private func topBarHeight(floating: Bool) -> CGFloat {
        floating ? OPDKeyboardGeometry.floatingBar : OPDKeyboardGeometry.dockedBar
    }

    /// Widens (or restores) the split gap so the native Aqua lock screen's password
    /// field and hint button stay visible, then rebuilds every wing-dependent layer.
    private func applyLockScreenClearance(_ active: Bool) {
        let gap: CGFloat = active ? OPDKeyboardGeometry.lockScreenCenterGap : 0
        guard OPDKeyboardGeometry.activeCenterGap != gap else { return }
        OPDKeyboardGeometry.activeCenterGap = gap
        layoutContainerSubviews(in: panel.frame.size)
        topBarView.rebuildItems()
        backdropView.needsLayout = true
        keyView.rebuildLayout()
    }

    private func layoutContainerSubviews(in size: NSSize) {
        containerView.frame.size = size
        // Shortcut bar: the key view is the whole panel (real keycaps, no top bar).
        let isBar = (presentationMode == .bar)
        let tbH = isBar ? 0 : topBarHeight(floating: presentationMode == .floating)
        let kvH = isBar ? size.height : max(20, size.height - tbH)
        // AppKit container is non-flipped (y=0 at bottom): topBar sits at the TOP!
        backdropView.frame = NSRect(origin: .zero, size: size)
        topBarView.frame = NSRect(x: 0, y: kvH, width: size.width, height: max(tbH, 1))
        topBarView.isHidden = isBar
        keyView.frame = NSRect(x: 0, y: 0, width: size.width, height: kvH)
        let split = presentationMode == .split
        topBarView.isSplitLayout = split
        candidateGridView.isSplitLayout = split
        candidateGridView.frame = split ? OPDKeyboardGeometry.wings(in: backdropView.bounds).right : keyView.frame
        keyView.isHidden = isCandidateGridExpanded && !split
        keyView.rightWingCovered = isCandidateGridExpanded && split
        if isBar { candidateGridView.isHidden = true }
    }

    private func syncCalloutPanelFrame(for panelFrame: NSRect) {
        let scr = NSScreen.main ?? NSScreen.screens.first
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let extraTop: CGFloat = 28.0
        let x = round(max(sf.minX, panelFrame.minX - 12.0))
        let maxX = round(min(sf.maxX, panelFrame.maxX + 12.0))
        let w = max(64.0, maxX - x)
        let y = round(panelFrame.minY)
        let maxY = round(min(sf.maxY, panelFrame.maxY + extraTop))
        let h = max(64.0, maxY - y)
        let target = NSRect(x: x, y: y, width: w, height: h)
        if calloutPanel.frame != target {
            calloutPanel.setFrame(target, display: false)
        }
    }

    func start() {
        keyView.onJapaneseMode = { [weak self] wantsLatin in
            guard let self, self.keyView.inputContextKind != .password, !self.inputSources.isSecureEventInputEnabled else { return }
            let sources = self.inputSources.sources
            let target = sources.first {
                let mode = OPDJapaneseMode(sourceID: $0.id)
                return wantsLatin ? mode == .latin : mode == .hiragana || mode == .romaji
            }
            guard let id = target?.id ?? sources.first(where: { $0.id == "com.apple.keylayout.ABC" })?.id else { return }
            self.switchKeyboardSource(id)
        }
        keyView.composeInline = { [weak self] action in self?.handleInline(action) ?? false }
        keyView.onCapsLockRelease = { [weak self] in
            // Let the system process key-up before sampling the lock indicator.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [weak self] in
                self?.inputSources.refreshCapsLock()
            }
        }
        keyView.onKeySent = { [weak self] in
            self?.refreshSystemCandidates()
        }
        frontAppObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main
        ) { [weak self] _ in
            Task { @MainActor in
                guard let self, self.isVisible else { return }
                self.quickType.clear()
                self.keyView.clearTypedContext()
                self.clearSystemCandidates()
                self.refreshSystemCandidates()
            }
        }
        quickType.onCandidatesUpdated = { [weak self] cands in
            guard let self else { return }
            let allowed = self.isVisible && !self.inputSources.usesComposition &&
                self.keyView.inputContextKind != .password && !self.inputSources.isSecureEventInputEnabled &&
                !self.nativeLockSpaceActive
            self.topBarView.quickTypeCandidates = allowed ? cands : []
        }
        focusMonitor?.onFocusedElementChanged = { [weak self] ctxKind in
            guard let self else { return }
            self.keyView.clearTypedContext()
            self.keyView.clearOneShotModifiers()
            self.quickType.clear()
            self.topBarView.quickTypeCandidates = []
            self.imeIPC?.send(.clearComposition)
            self.clearSystemCandidates()
            self.handleCandidateSnapshot(.empty)
            self.setCandidateGridExpanded(false)
            self.applyContextKind(ctxKind)
        }
        precisionAssist.bridge = bridge
        precisionAssist.isEnabled = precisionLongPressRightClick
        precisionAssist.shouldIgnoreScreenPoint = { [weak self] pt in
            self?.containsScreenPoint(pt) ?? false
        }
        precisionAssist.start()

        inputSources.onChange = { [weak self] in
            guard let self else { return }
            if self.lastSourceID != self.inputSources.currentSourceID {
                self.lastSourceID = self.inputSources.currentSourceID
                self.clearSystemCandidates()
                self.quickType.clear()
                self.quickType.language = self.inputSources.language
                self.keyView.clearTypedContext()
                self.keyView.usesSystemIME = self.inputSources.usesComposition
                self.keyView.systemKeymap = self.inputSources.keymap
                self.keyView.japaneseMode = self.inputSources.japaneseMode
                self.refreshSystemCandidates()
            }
            self.keyView.currentSourceName = self.inputSources.currentSourceName
            self.keyView.isChineseActive = self.inputSources.isChineseActive
            self.keyView.isCapsLockOn = self.inputSources.isCapsLockOn
            self.topBarView.isChineseActive = self.inputSources.isChineseActive
            if self.inputSources.isChineseActive {
                self.quickType.clear()
                if self.inputSources.currentSourceID.lowercased().contains("opdrime") {
                    self.sendIMEKeyboardState()
                }
            } else if !self.inputSources.usesComposition {
                self.handleCandidateSnapshot(.empty)
            }
        }
        inputSources.start()
        keyView.currentSourceName = inputSources.currentSourceName
        keyView.isChineseActive = inputSources.isChineseActive
        keyView.isCapsLockOn = inputSources.isCapsLockOn
        topBarView.isChineseActive = inputSources.isChineseActive

        // Start ultra-low-latency local UNIX-domain IPC for OPDInputMethod (librime)
        let ipc = OPDDatagramEndpoint(
            localPath: OPDKeyboardIPCPaths.keyboardSocketPath(),
            peerPath: OPDKeyboardIPCPaths.inputMethodSocketPath(),
            queueLabel: "org.unixnu.opdkbd.imeipc"
        )
        ipc.onMessage = { [weak self] msg in
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                switch msg {
                case .candidateUpdate(let snap):
                    guard !OPDInputSourceManager.isSystemIME(self.inputSources.currentSourceID) else { return }
                    self.handleCandidateSnapshot(snap)
                case .imePong:
                    self.lastIMEPongTime = CACurrentMediaTime()
                    opdKbdPerfLog("[kbd-ime] pong received")
                    self.sendIMEKeyboardState()
                case .toggleVirtualKeyboard:
                    if self.bridge?.hasExternalHardwareKeyboard == true {
                        opdKbdPerfLog("[kbd-ime] toggleVirtualKeyboard ignored: external keyboard connected")
                        self.sendIMEKeyboardState()
                        return
                    }
                    self.toggle()
                default:
                    break
                }
            }
        }
        ipc.start()
        imeIPC = ipc
        sendIMEKeyboardState()

        // Screen rotation / HiDPI scale change listener
        let nc = NotificationCenter.default
        observers.append(nc.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.floatingOrigin = nil
                if self.isVisible {
                    self.relayoutPanel(animated: false)
                }
                if self.nativeLockSpaceActive {
                    self.repositionLockToggle()
                }
                self.repositionEdgeCapsule()
            }
        })

        // System Light / Dark appearance change listener
        let dnc = DistributedNotificationCenter.default()
        dncObservers.append(dnc.addObserver(
            forName: Notification.Name("AppleInterfaceThemeChangedNotification"),
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.applyEffectiveAppearance()
            }
        })

        // Remote CLI control notifications (zero-TCC, scriptable for docs/13 visual verification)
        dncObservers.append(dnc.addObserver(
            forName: Notification.Name("org.unixnu.opdkbd.Command"),
            object: nil,
            queue: .main
        ) { [weak self] note in
            let cmd = (note.object as? String) ?? ""
            Task { @MainActor [weak self] in
                self?.handleRemoteCommand(cmd)
            }
        })

        updateEdgeCapsuleVisibility()
        warmUpPanelIfNeeded()
    }

    /// Pre-sizes the panel, warms CoreGraphics SF Symbol cache, and runs a single
    /// invisible off-screen backing-store / Liquid Glass shader commit at startup
    /// so the very first real focus popup pays zero cold-start penalty.
    private func warmUpPanelIfNeeded() {
        guard !didWarmUp else { return }
        didWarmUp = true
        let t0 = CACurrentMediaTime()
        if let sf = (NSScreen.main ?? NSScreen.screens.first)?.frame {
            keyView.isPortrait = (sf.height >= sf.width)
        }
        let target = computeTargetFrame()
        if panel.frame != target {
            panel.setFrame(target, display: false)
        }
        layoutContainerSubviews(in: target.size)
        keyView.syncAllLayersNow()
        keyView.warmUpAudioAndSymbols()
        guard !isVisible else { return }
        // Capture the desktop panel: enterNativeLockScreen() may swap `panel` to the lock-space
        // window within the 80 ms prewarm window, and the delayed cleanup must never order out
        // or un-gate the lock window.
        let warmPanel = panel
        warmPanel.ignoresMouseEvents = true
        warmPanel.alphaValue = 0.0
        warmPanel.orderFrontRegardless()
        warmPanel.displayIfNeeded()
        let warmMs = (CACurrentMediaTime() - t0) * 1000.0
        opdKbdPerfLog(String(format: "[kbd-perf] prewarm frame=(%.0f,%.0f,%.0f,%.0f) ms=%.1f",
                             target.origin.x, target.origin.y, target.width, target.height, warmMs))
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.08) { [weak self] in
            guard let self else { return }
            // Only the desktop panel can be mid-show; once `panel` was swapped to the
            // lock-space window, the captured prewarm window is always safe to order out.
            if self.panel === warmPanel && self.isVisible { return }
            warmPanel.orderOut(nil)
            warmPanel.ignoresMouseEvents = false
        }
    }

    func stop() {
        if nativeLockSpaceActive {
            leaveNativeLockScreen()
        } else {
            hide(animated: false, manual: false)
        }
        hideLockToggle()
        imeIPC?.send(.keyboardState(visible: false, isDocked: false))
        imeIPC?.stop()
        imeIPC = nil
        undoHighlightWork?.cancel()
        undoHighlightWork = nil
        quickType.clear()
        precisionAssist.stop()
        if let frontAppObserver { NSWorkspace.shared.notificationCenter.removeObserver(frontAppObserver) }
        frontAppObserver = nil
        inputSources.stop()
        for o in observers { NotificationCenter.default.removeObserver(o) }
        observers.removeAll()
        for o in dncObservers { DistributedNotificationCenter.default().removeObserver(o) }
        dncObservers.removeAll()
        edgeCapsulePanel?.orderOut(nil)
        edgeCapsulePanel = nil
    }

    private func loadPreferences() {
        let ud = UserDefaults.standard
        if ud.object(forKey: Self.prefKeyTheme) != nil {
            themeMode = OPDKeyboardThemeMode(rawValue: ud.integer(forKey: Self.prefKeyTheme)) ?? .system
        }
        if ud.object(forKey: Self.prefKeyFloat) != nil {
            presentationMode = OPDKeyboardPresentationMode(rawValue: ud.integer(forKey: Self.prefKeyFloat)) ?? .docked
        }
        if ud.object(forKey: Self.prefKeyLandscape) != nil {
            landscapeLayoutStyle = OPDLandscapeLayoutStyle(rawValue: ud.integer(forKey: Self.prefKeyLandscape)) ?? .comfort
        }
        if ud.object(forKey: Self.prefKeyCapsule) != nil {
            showEdgeCapsule = ud.bool(forKey: Self.prefKeyCapsule)
        }
        if Self.isLoginWindowSession {
            // Root login-window host: no auto-summon path at all. In-memory only, so the
            // logged-in user's defaults domain is never written from this process.
            autoPopupEnabled = false
            doubleTapToShowEnabled = false
        } else {
            if ud.object(forKey: Self.prefKeyAutoPopup) != nil {
                autoPopupEnabled = ud.bool(forKey: Self.prefKeyAutoPopup)
            }
            if ud.object(forKey: Self.prefKeyDoubleTap) != nil {
                doubleTapToShowEnabled = ud.bool(forKey: Self.prefKeyDoubleTap)
            }
        }
        if ud.object(forKey: Self.prefKeyExtSilence) != nil {
            silenceOnExternalKeyboard = ud.bool(forKey: Self.prefKeyExtSilence)
        }
        if ud.object(forKey: Self.prefKeySound) != nil {
            keySoundEnabled = ud.bool(forKey: Self.prefKeySound)
        }
        if ud.object(forKey: Self.prefKeyQuickType) != nil {
            quickTypeEnabled = ud.bool(forKey: Self.prefKeyQuickType)
        }
        if ud.object(forKey: Self.prefKeyQuickPath) != nil {
            quickPathEnabled = ud.bool(forKey: Self.prefKeyQuickPath)
        }
        if ud.object(forKey: Self.prefKeyHitBias) != nil {
            dynamicHitBiasEnabled = ud.bool(forKey: Self.prefKeyHitBias)
        }
        if ud.object(forKey: Self.prefKeyLongPress) != nil {
            precisionLongPressRightClick = ud.bool(forKey: Self.prefKeyLongPress)
        }
        if let data = ud.data(forKey: Self.prefKeyCustomSlots),
           let decoded = try? JSONDecoder().decode([OPDCustomShortcut].self, from: data),
           !decoded.isEmpty {
            customShortcuts = decoded
        }
        if ud.object(forKey: Self.prefKeyFnHoldUsage) != nil,
           let savedSpecial = OPDBarSpecialKey(rawValue: ud.integer(forKey: Self.prefKeyFnHoldUsage)) {
            barSpecialKey = savedSpecial
            keyView.barSpecialKey = savedSpecial
        }
        if ud.object(forKey: Self.prefKeyBarSwapOrbs) != nil {
            barSwapOrbs = ud.bool(forKey: Self.prefKeyBarSwapOrbs)
            keyView.barSwapOrbs = barSwapOrbs
        }
        if let savedSingles = ud.stringArray(forKey: Self.prefKeyBarSingleKeys), !savedSingles.isEmpty {
            barSingleKeyIDs = savedSingles
            keyView.barSingleKeyIDs = savedSingles
        }
        if let savedCombos = ud.stringArray(forKey: Self.prefKeyBarComboKeys) {
            barComboKeyIDs = savedCombos
            keyView.barComboKeyIDs = savedCombos
        }
        if ud.object(forKey: Self.prefKeyCollapseToBar) != nil {
            collapseToBar = ud.bool(forKey: Self.prefKeyCollapseToBar)
        }
        if ud.object(forKey: Self.prefKeyBarEdge) != nil,
           let savedEdge = OPDBarEdge(rawValue: ud.integer(forKey: Self.prefKeyBarEdge)) {
            barEdge = savedEdge
            keyView.barEdge = savedEdge
        }
        if ud.object(forKey: Self.prefKeyDefaultMode) != nil,
           let mode = OPDKeyboardPresentationMode(rawValue: ud.integer(forKey: Self.prefKeyDefaultMode)) {
            suppressPresentationModePersistence = true
            setDefaultMode(mode)
            suppressPresentationModePersistence = false
        } else {
            suppressPresentationModePersistence = true
            setDefaultMode(presentationMode)
            suppressPresentationModePersistence = false
        }
    }

    private func handleRemoteCommand(_ cmd: String) {
        switch cmd {
        case "show":        show(animated: true)
        case "hide":        hide(animated: true, manual: true)
        case "toggle":      toggle()
        case "docked":      selectTransientMode(.docked)
        case "floating":    selectTransientMode(.floating)
        case "split":       selectTransientMode(.split)
        case "bar":         selectTransientMode(.bar)
        case "landscape:comfort": landscapeLayoutStyle = .comfort
        case "landscape:pro":     landscapeLayoutStyle = .pro
        case "theme:auto":  themeMode = .system
        case "theme:light": themeMode = .light
        case "theme:dark":  themeMode = .dark
        case "context:normal":    applyContextKind(.normal)
        case "context:url":       applyContextKind(.url)
        case "context:email":     applyContextKind(.email)
        case "context:search":    applyContextKind(.search)
        case "context:password":  applyContextKind(.password)
        case "context:terminal":  applyContextKind(.terminal)
        case "context:messaging": applyContextKind(.messaging)
        case "sound:on":      keySoundEnabled = true
        case "sound:off":     keySoundEnabled = false
        case "quicktype:on":  quickTypeEnabled = true
        case "quicktype:off": quickTypeEnabled = false
        case "quickpath:on":  quickPathEnabled = true
        case "quickpath:off": quickPathEnabled = false
        case "hitbias:on":    dynamicHitBiasEnabled = true
        case "hitbias:off":   dynamicHitBiasEnabled = false
        case "layer:letters": keyView.currentLayer = .letters
        case "layer:numbers": keyView.currentLayer = .numbers
        case "layer:symbols": keyView.currentLayer = .symbols
        case "globe:cycle":   keyboardViewDidRequestGlobeTap()
        case "globe:picker":
            if isVisible {
                let anchor = NSRect(x: panel.frame.minX + 95, y: panel.frame.minY + 46, width: 42, height: 36)
                keyboardViewDidRequestGlobePicker(anchorRectInScreen: anchor)
            }
        case "combo:deck":
            if !isVisible { show(animated: false) }
            let anchor = NSRect(x: panel.frame.maxX - 96, y: panel.frame.maxY - 34, width: 84, height: 30)
            keyboardViewDidRequestComboDeck(anchorRectInScreen: anchor)
        case "combo:close":
            dismissPopover()
        case "capsule:on":  showEdgeCapsule = true
        case "capsule:off": showEdgeCapsule = false
        case "autopopup:on":
            autoPopupEnabled = OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: Self.isLoginWindowSession)
        case "autopopup:off": autoPopupEnabled = false
        case "doubletap:on":
            doubleTapToShowEnabled = OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: Self.isLoginWindowSession)
        case "doubletap:off": doubleTapToShowEnabled = false
        case "extsilence:on":  silenceOnExternalKeyboard = true
        case "extsilence:off": silenceOnExternalKeyboard = false
        case "debug:touch:on":
            keyView.debugTouchLogging = true
            normalPanel.debugEventLogging = true
            focusMonitor?.debugLogging = true
        case "debug:touch:off":
            keyView.debugTouchLogging = false
            normalPanel.debugEventLogging = false
            focusMonitor?.debugLogging = false
        case "ime:ping":
            imeIPC?.send(.imePing)
        case "dump":
            let f = panel.frame
            let winList = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
            var caretWins = 0
            for w in winList {
                let owner = (w[kCGWindowOwnerName as String] as? String) ?? ""
                if owner.contains("OPDInputMethod") || owner.contains("SCIM") {
                    let alpha = (w[kCGWindowAlpha as String] as? Double) ?? 1.0
                    if alpha > 0.01 { caretWins += 1 }
                }
            }
            let obj: [String: Any] = [
                "visible": isVisible,
                "trusted": AXIsProcessTrusted(),
                "mode": presentationMode.rawValue,
                "landscapeStyle": landscapeLayoutStyle.rawValue,
                "isPortrait": keyView.isPortrait,
                "ctx": keyView.inputContextKind.rawValue,
                "isChinese": inputSources.isChineseActive,
                "sourceID": inputSources.currentSourceID,
                "sourceName": inputSources.currentSourceName,
                "isComposing": topBarView.candidateState.isComposing,
                "preedit": topBarView.candidateState.preedit,
                "candidates": topBarView.candidateState.candidates,
                "rebuilds": keyView.keyplaneRebuildCount,
                "qp": quickPathEnabled,
                "hitBias": dynamicHitBiasEnabled,
                "dark": effectiveDark,
                "caretWins": caretWins,
                "pongAgeSec": lastIMEPongTime > 0 ? round((CACurrentMediaTime() - lastIMEPongTime) * 1000) / 1000 : -1,
                "frame": ["x": f.origin.x, "y": f.origin.y, "w": f.width, "h": f.height],
                "grabberH": keyView.grabberRect.height,
                "cursorMode": keyView.cursorTrackpadActive,
                "undoHighlight": topBarView.highlightUndo,
                "gridExpanded": topBarView.isGridExpanded,
                "topBarCount": topBarView.debugItemSnapshots().count,
                "topBarLabels": topBarView.debugItemSnapshots().map { $0.label.isEmpty ? $0.id : $0.label },
                "keyCount": keyView.cells.count,
                "sources": inputSources.sources.map { $0.id },
                "doubleTapEnabled": doubleTapToShowEnabled,
                "hasExternalKeyboard": bridge?.hasExternalHardwareKeyboard ?? false,
                "secureInput": inputSources.isSecureEventInputEnabled,
                "shiftOneShot": keyView.isShiftOneShotActive,
            ]
            if let data = try? JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys]) {
                try? data.write(to: URL(fileURLWithPath: "/tmp/opd-kbd-state.json"))
            }
        case "dump:keys":
            let scrH = (NSScreen.main ?? NSScreen.screens.first)?.frame.height ?? 840
            let scrW = (NSScreen.main ?? NSScreen.screens.first)?.frame.width ?? 1260
            func toTopLeft(_ rect: NSRect, in view: NSView) -> [String: Any] {
                let winR = view.convert(rect, to: nil)
                let scrR = panel.convertToScreen(winR)
                let tlY = scrH - scrR.maxY
                let cx = scrR.midX
                let cy = tlY + scrR.height * 0.5
                return [
                    "x": round(scrR.minX * 10) / 10,
                    "y": round(tlY * 10) / 10,
                    "w": round(scrR.width * 10) / 10,
                    "h": round(scrR.height * 10) / 10,
                    "cx": round(cx * 10) / 10,
                    "cy": round(cy * 10) / 10,
                    "nx": round((cx / max(scrW, 1)) * 10000) / 10000,
                    "ny": round((cy / max(scrH, 1)) * 10000) / 10000,
                ]
            }
            var keysArr: [[String: Any]] = []
            for cell in keyView.cells {
                var d = toTopLeft(cell.frame, in: keyView)
                d["id"] = cell.spec.id
                if case .character(_, _, let lbl, _, let flickLbl, _, _, _) = cell.spec.role {
                    d["label"] = lbl
                    if let fl = flickLbl { d["flick"] = fl }
                }
                keysArr.append(d)
            }
            var candsArr: [[String: Any]] = []
            for c in topBarView.debugCandidateSnapshots() {
                var d = toTopLeft(c.frame, in: topBarView)
                d["idx"] = c.index
                d["text"] = c.text
                candsArr.append(d)
            }
            var itemsArr: [[String: Any]] = []
            for it in topBarView.debugItemSnapshots() {
                var d = toTopLeft(it.frame, in: topBarView)
                d["id"] = it.id
                d["label"] = it.label
                itemsArr.append(d)
            }
            let payload: [String: Any] = [
                "screen": ["w": scrW, "h": scrH],
                "keys": keysArr,
                "candidates": candsArr,
                "topBarItems": itemsArr,
                "grabber": keyView.grabberRect.isEmpty ? [:] : toTopLeft(keyView.grabberRect, in: keyView),
            ]
            if let data = try? JSONSerialization.data(withJSONObject: payload, options: [.sortedKeys]) {
                try? data.write(to: URL(fileURLWithPath: "/tmp/opd-kbd-keys.json"))
            }
        case "status":
            let f = panel.frame
            opdKbdPerfLog(String(format: "[kbd-status] visible=%d trusted=%d mode=%d ctx=%d qt=%d qp=%d sound=%d warm=%d dark=%d capsule=%d auto=%d dbl=%d extkbd=%d frame=(%.0f,%.0f,%.0f,%.0f)",
                                 isVisible ? 1 : 0, AXIsProcessTrusted() ? 1 : 0,
                                 presentationMode.rawValue, keyView.inputContextKind.rawValue,
                                 quickTypeEnabled ? 1 : 0, quickPathEnabled ? 1 : 0, keySoundEnabled ? 1 : 0,
                                 didWarmUp ? 1 : 0, effectiveDark ? 1 : 0, showEdgeCapsule ? 1 : 0,
                                 autoPopupEnabled ? 1 : 0, doubleTapToShowEnabled ? 1 : 0,
                                 (bridge?.hasExternalHardwareKeyboard ?? false) ? 1 : 0,
                                 f.origin.x, f.origin.y, f.width, f.height))
        default:
            if cmd.hasPrefix("snap:") {
                let path = String(cmd.dropFirst(5))
                if let rep = containerView.bitmapImageRepForCachingDisplay(in: containerView.bounds) {
                    containerView.cacheDisplay(in: containerView.bounds, to: rep)
                    if let png = rep.representation(using: .png, properties: [:]) {
                        try? png.write(to: URL(fileURLWithPath: path))
                    }
                }
            }
        }
    }

    func toggle() {
        leaveStaleNativeLockHostIfUnlocked()
        if isVisible { hide(animated: true, manual: true) }
        else         { show(animated: true) }
    }

    /// Verified CGSession lock snapshot. The LoginWindow session (root, euid < 500)
    /// has no meaningful Aqua lock state, and a failed query is not evidence of an
    /// unlocked desktop: both report `.unknown` so the host is never torn down on a guess.
    private func sessionLockSnapshot() -> OPDSessionLockSnapshot {
        guard geteuid() >= 500 else { return .unknown }
        return OPDSessionLockSnapshot.fromCGSessionDictionary(CGSessionCopyCurrentDictionary() as? [String: Any])
    }

    /// Tears down a stale lock-screen host when the session is verifiably unlocked.
    /// Unlock notifications can be dropped (sleep/wake, off-console switch), which
    /// would otherwise leave desktop summoning drawing into the private lock space.
    /// Public entry for unlock notifications that may arrive late or out of order.
    func leaveNativeLockScreenIfUnlocked() {
        leaveStaleNativeLockHostIfUnlocked()
    }

    private func leaveStaleNativeLockHostIfUnlocked() {
        guard nativeLockSpaceActive else { return }
        guard case .valid(let onConsole, let screenIsLocked) = sessionLockSnapshot() else { return }
        guard OPDLockScreenHostReconcile.shouldLeave(
            lockActive: nativeLockSpaceActive, onConsole: onConsole, screenIsLocked: screenIsLocked) else { return }
        opdKbdPerfLog("[kbd-lock-space] stale host detected on desktop, leaving lock space")
        leaveNativeLockScreen()
    }

    /// Moves the already-rendered OPD keyboard view into the private window space
    /// that macOS exposes above the native Aqua LockScreen. Password verification
    /// continues to receive the same HID reports from the existing key handlers.
    /// - Returns: `true` when the keyboard is (now) hosted in the lock space,
    ///   either by this call or by an earlier one. Only a `true` result may
    ///   latch the caller's "in lock space" flag.
    @discardableResult
    func enterNativeLockScreen() -> Bool {
        leaveStaleNativeLockHostIfUnlocked()
        guard !nativeLockSpaceActive else {
            // Repeated lock notifications must not collapse a keyboard the user
            // already expanded; only make sure the toggle entry exists.
            if lockToggleWindow == nil { showLockToggle() }
            return true
        }
        // The private space controller is created on demand so ordinary desktop
        // sessions never touch the private framework.
        if lockSpace == nil {
            lockSpace = OPDLockScreenSpaceController(uuid: "org.unixnu.opd.native-lock-keyboard")
        }
        guard let lockSpace,
              let lockWindow = lockSpace.makeWindow(withContentRect: panel.frame),
              let content = panel.contentView else {
            opdKbdPerfLog("[kbd-lock-space] unavailable, keeping the Aqua panel path")
            return false
        }
        // A first attach during a root login-window session can race a keyboard
        // the user already summoned: remember its visibility and restore it
        // once the content sits in the lock-space window.
        let wasVisible = isVisible
        if isVisible { hide(animated: false, manual: false) }
        // Lock screen keeps the user's split/floating choice; docked (the default)
        // falls back to split because the full-width keyboard hides the password field.
        lockPreviousPresentationMode = presentationMode
        let lockMode: OPDKeyboardPresentationMode =
            OPDLockScreenKeyboardMode.resolved(desktopMode: presentationMode.rawValue) == .floating
                ? .floating : .split
        suppressPresentationModePersistence = true
        presentationMode = lockMode
        suppressPresentationModePersistence = false

        applyLockScreenClearance(lockMode == .split)
        let sourceFrame = computeTargetFrame()
        layoutContainerSubviews(in: sourceFrame.size)
        panel.contentView = nil
        lockWindow.contentView = content
        lockWindow.setFrame(sourceFrame, display: false)
        lockWindow.isOpaque = false
        lockWindow.backgroundColor = .clear
        lockWindow.hasShadow = false
        lockWindow.level = Self.keyboardBaseLevel
        lockWindow.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        lockWindow.ignoresMouseEvents = true
        lockWindow.alphaValue = 1.0

        nativeLockWindow = lockWindow
        panel = lockWindow
        nativeLockSpaceActive = true
        lockKeyboardAttached = false
        isVisible = false
        // The flag flip changes the capsule gate: re-evaluate so the desktop
        // capsule is orderOut'd (it cannot render above the lock screen).
        updateEdgeCapsuleVisibility()
        showLockToggle()
        if wasVisible {
            // The user had the keyboard up when the attach raced it: bring it
            // back instead of leaving it silently folded.
            show(animated: false)
        }
        opdKbdPerfLog(String(format: "[kbd-lock-space] attached hidden mode=%@ frame=(%.0f,%.0f,%.0f,%.0f)",
                             presentationMode == .floating ? "floating" : "split",
                             sourceFrame.minX, sourceFrame.minY, sourceFrame.width, sourceFrame.height))
        return true
    }

    func leaveNativeLockScreen() {
        guard nativeLockSpaceActive, let lockWindow = nativeLockWindow else { return }
        if isVisible {
            hide(animated: false, manual: false)
        }
        hideLockToggle()
        if lockKeyboardAttached {
            lockSpace?.opdDetachPanel(lockWindow)
            lockKeyboardAttached = false
        }
        let content = lockWindow.contentView
        lockWindow.contentView = nil
        lockWindow.orderOut(nil)
        if let content {
            normalPanel.contentView = content
        }
        panel = normalPanel
        nativeLockWindow = nil
        nativeLockSpaceActive = false
        isVisible = false
        applyLockScreenClearance(false)
        if let previous = lockPreviousPresentationMode {
            lockPreviousPresentationMode = nil
            suppressPresentationModePersistence = true
            presentationMode = previous
            suppressPresentationModePersistence = false
        }
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
        // The flag flip changes the capsule gate: re-evaluate so a capsule the
        // user had enabled is visible again on the desktop after unlock.
        updateEdgeCapsuleVisibility()
        opdKbdPerfLog("[kbd-lock-space] detached after Aqua unlock")
    }

    // -------------------------------------------------------------------------
    // Native lock-screen keyboard toggle. The keyboard stays hidden by default;
    // this small glass button is the only lock-screen entry point and toggles
    // the OPD keyboard in the same private lock space.
    // -------------------------------------------------------------------------
    private func lockToggleRect() -> NSRect {
        let scr = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0)
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        return OPDLockScreenKeyboardGeometry.toggleRect(in: sf)
    }

    /// Keeps the toggle button and its direct-touch rect in sync after a rotation
    /// or HiDPI change, whether or not the keyboard is expanded.
    private func repositionLockToggle() {
        guard nativeLockSpaceActive, let w = lockToggleWindow else { return }
        let rect = lockToggleRect()
        if w.frame != rect { w.setFrame(rect, display: true) }
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func showLockToggle() {
        guard nativeLockSpaceActive, let lockSpace else { return }
        if let existing = lockToggleWindow {
            existing.orderFrontRegardless()
            updateLockToggleAppearance()
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
            return
        }
        let rect = lockToggleRect()
        guard let w = lockSpace.makeWindow(withContentRect: rect) else {
            opdKbdPerfLog("[kbd-lock-space] toggle window unavailable")
            return
        }
        w.isOpaque = false
        w.backgroundColor = .clear
        w.hasShadow = false
        w.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue + 2)
        w.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        w.ignoresMouseEvents = false
        w.alphaValue = 1.0
        w.setFrame(rect, display: false)

        let host = NSHostingView(rootView: OPDEdgeCapsuleView(isKeyboardVisible: isVisible, isDark: effectiveDark))
        host.sizingOptions = []
        host.frame = NSRect(origin: .zero, size: rect.size)
        let drag = OPDEdgeCapsuleDragView(frame: NSRect(origin: .zero, size: rect.size))
        drag.addSubview(host)
        drag.onTap = { [weak self] in
            self?.toggleLockKeyboard()
        }
        w.contentView = drag
        // Keep the window out of the controller until it is really attached: a
        // failed attach must stay retryable by the next lock notification.
        guard lockSpace.opdAttachPanel(w) else {
            opdKbdPerfLog("[kbd-lock-space] toggle attach failed")
            w.orderOut(nil)
            return
        }
        lockToggleHost = host
        lockToggleWindow = w
        w.orderFrontRegardless()
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func hideLockToggle() {
        guard let w = lockToggleWindow else { return }
        lockSpace?.opdDetachPanel(w)
        w.orderOut(nil)
        lockToggleWindow = nil
        lockToggleHost = nil
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func updateLockToggleAppearance() {
        guard lockToggleWindow != nil else { return }
        lockToggleHost?.rootView = OPDEdgeCapsuleView(isKeyboardVisible: isVisible, isDark: effectiveDark)
    }

    private func toggleLockKeyboard() {
        if isVisible {
            hide(animated: true, manual: true)
        } else {
            show(animated: false)
        }
    }

    @discardableResult
    private func attachLockKeyboardIfNeeded() -> Bool {
        guard nativeLockSpaceActive, let lockWindow = nativeLockWindow else { return true }
        if lockKeyboardAttached { return true }
        guard let lockSpace, lockSpace.opdAttachPanel(lockWindow) else {
            opdKbdPerfLog("[kbd-lock-space] addWindow failed")
            return false
        }
        lockKeyboardAttached = true
        lockWindow.level = Self.keyboardBaseLevel
        lockWindow.ignoresMouseEvents = false
        return true
    }

    private func detachLockKeyboard() {
        guard nativeLockSpaceActive, let lockWindow = nativeLockWindow, lockKeyboardAttached else { return }
        lockSpace?.opdDetachPanel(lockWindow)
        lockKeyboardAttached = false
    }

    func show(animated: Bool = true, perfContext: OPDFocusPerfContext? = nil) {
        leaveStaleNativeLockHostIfUnlocked()
        if pinch != nil { relayoutPanel(animated: false) }
        finishTransition()
        // Fresh popup on desktop: return to `.bar` only when the previous session was a
        // temporary full-keyboard expansion from the shortcut bar; explicit mode selections
        // (such as CLI `"floating"` / `"split"` while hidden) are preserved.
        if !isVisible {
            let target = modeState.modeForFreshShow(isLockScreen: nativeLockSpaceActive)
            if presentationMode != target {
                isSyncingModeState = true
                presentationMode = target
                isSyncingModeState = false
            }
        }
        let tShowStart = CACurrentMediaTime()
        visibilityGeneration &+= 1
        dismissPopover()
        applyEffectiveAppearance()
        // Instant CapsLock flag sync without blocking on full Carbon TIS list IPC
        inputSources.refreshCapsLock()

        // Context-Aware Layout & Top Bar Sync (fixes Safari showing Terminal shortcuts!)
        let rawCtx = perfContext?.inputContextKind ?? focusMonitor?.lastInputContextKind ?? .normal
        // Native lock-screen input is always a password context, even if the system
        // secure-input flag has not flipped yet.
        let ctxKind: OPDInputContextKind = (inputSources.isSecureEventInputEnabled || nativeLockSpaceActive) ? .password : rawCtx
        applyContextKind(ctxKind)
        setCandidateGridExpanded(false)

        // Update orientation flag before computing frame
        let scr = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0)
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let vf = scr?.visibleFrame ?? sf
        keyView.isPortrait = (sf.height >= sf.width)

        let ff = perfContext?.focusedFrameInScreen ?? focusMonitor?.lastFocusedFrameInScreen ?? .zero

        // Floating mode: automatically place the floating keyboard in an unobstructed quadrant
        // without moving or resizing the active application window.
        if presentationMode == .floating && !ff.isEmpty &&
            (floatingOrigin == nil || panel.frame.intersects(ff.insetBy(dx: -16, dy: -16))) {
            let floatSize = OPDKeyboardGeometry.floatingSize(in: vf)
            floatingOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(
                focusedFrame: ff,
                floatingSize: floatSize,
                visibleScreenFrame: vf
            )
        }

        // Populate QuickType only for text fields without an active composition engine.
        if quickTypeEnabled && !inputSources.usesComposition && !nativeLockSpaceActive &&
           (ctxKind == .normal || ctxKind == .messaging || ctxKind == .search) {
            focusMonitor?.readTextBeforeCursorAsync { [weak self] text in
                guard let self, self.isVisible, !text.isEmpty, !self.inputSources.usesComposition,
                      self.keyView.inputContextKind != .password, !self.inputSources.isSecureEventInputEnabled,
                      !self.nativeLockSpaceActive else { return }
                self.quickType.updateContext(
                    text,
                    isPassword: false,
                    isChinese: self.inputSources.isChineseActive,
                    isTerminal: false,
                    isURL: false
                )
            }
        } else {
            quickType.clear()
        }

        let target = computeTargetFrame()
        let frameChanged = (panel.frame != target)
        if frameChanged {
            panel.setFrame(target, display: false)
        }
        layoutContainerSubviews(in: target.size)
        panel.ignoresMouseEvents = false
        var attachOutcome: OPDLockScreenAttachOutcome = .attached
        if nativeLockSpaceActive {
            attachOutcome = attachLockKeyboardIfNeeded() ? .attached : .failed
        }
        // Never publish visible state or touch rects for a keyboard that failed to
        // mount in the lock space.
        guard OPDLockScreenVisibilityPolicy.shouldCommitVisible(
            lockActive: nativeLockSpaceActive, attach: attachOutcome) else {
            panel.ignoresMouseEvents = true
            return
        }

        if !isVisible {
            isVisible = true
            sendIMEKeyboardState()
            refreshSystemCandidates()
            updateEdgeCapsuleAppearance()
            updateLockToggleAppearance()
            onVisibilityChanged?(true)
            // Push 2D direct-touch rect to kernel immediately before animation finishes
            syncDirectTouchRectToKernel(panelFrame: target, force: true)

            let start = panel.isVisible ? containerView.layer?.presentation()?.transform : nil
            containerView.layer?.removeAllAnimations()
            panel.alphaValue = 1
            panel.orderFrontRegardless()
            if animated && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
                animateVisibility(showing: true, start: start)
            }

            // Position & arm the fixed-frame callout overlay once per show() (zero per-tap window-move IPC)
            calloutOverlay.hide()
            syncCalloutPanelFrame(for: target)
            // The callout panel is a plain panel: it is invisible above the lock
            // screen, so never order it front while hosted in the lock space.
            if !nativeLockSpaceActive, !calloutPanel.isVisible {
                calloutPanel.alphaValue = 1.0
                calloutPanel.orderFrontRegardless()
            }

            let tOrderMs = (CACurrentMediaTime() - tShowStart) * 1000.0
            let gen = visibilityGeneration
            DispatchQueue.main.async { [weak self] in
                guard let self, self.visibilityGeneration == gen else { return }
                // Start AVAudioEngine strictly AFTER orderFrontRegardless() & off @MainActor (RC1 fix)
                if self.isVisible {
                    self.keyView.resumeAudio()
                }
                let tCommitMs = (CACurrentMediaTime() - tShowStart) * 1000.0
                if let p = perfContext {
                    let sinceEventMs = (CACurrentMediaTime() - p.tEventStart) * 1000.0
                    let sinceTapMs = (p.tTapDown > 0 && (tShowStart - p.tTapDown) < 0.8)
                        ? (CACurrentMediaTime() - p.tTapDown) * 1000.0
                        : -1.0
                    opdKbdPerfLog(String(
                        format: "[kbd-perf] show trigger=%@ pid=%d role=%@ ax=%.1fms edit=%.1fms order=%.1fms commit=%.1fms event2frame=%.1fms tap2frame=%.1fms resize=%d warm=%d",
                        p.trigger, p.pid, p.role, p.tAxFetchMs, p.tEditableMs,
                        tOrderMs, tCommitMs, sinceEventMs, sinceTapMs,
                        frameChanged ? 1 : 0, self.didWarmUp ? 1 : 0
                    ))
                } else {
                    opdKbdPerfLog(String(
                        format: "[kbd-perf] show trigger=manual order=%.1fms commit=%.1fms resize=%d warm=%d",
                        tOrderMs, tCommitMs, frameChanged ? 1 : 0, self.didWarmUp ? 1 : 0
                    ))
                }
            }
        } else {
            panel.orderFrontRegardless()
            if frameChanged {
                relayoutPanel(animated: animated)
            } else {
                syncDirectTouchRectToKernel(panelFrame: target, force: true)
            }
        }
    }

    func hide(animated: Bool = true, manual: Bool = false) {
        if !manual, presentationMode == .bar, (isBarPinned || isBarMiniOrb) { return }
        if manual {
            isBarPinned = false
            isBarMiniOrb = false
        }
        hideMiniOrbDropZone()
        hideMiniOrbHint()
        isDPadExpanded = false
        dismissPopover()
        keyboardViewDidHideCallout()
        calloutPanel.orderOut(nil)
        if pinch != nil { relayoutPanel(animated: false) }
        finishTransition()
        keyboardViewDidHideVariants()
        keyView.resetAllInputState(sendClear: true)
        clearSystemCandidates()
        quickType.clear()
        setCandidateGridExpanded(false)
        imeIPC?.send(.clearComposition)
        handleCandidateSnapshot(.empty)
        topBarView.quickTypeCandidates = []
        if !inputSources.isSecureEventInputEnabled {
            applyContextKind(.normal)
        }

        guard isVisible else {
            keyView.suspendAudio()
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
            return
        }
        visibilityGeneration &+= 1
        let gen = visibilityGeneration
        isVisible = false
        // A transparent panel would still take the taps meant for the window below it.
        panel.ignoresMouseEvents = true
        keyView.suspendAudio()
        sendIMEKeyboardState()
        updateEdgeCapsuleAppearance()
        updateLockToggleAppearance()
        onVisibilityChanged?(false)
        if manual { onManualDismiss?() }

        if nativeLockSpaceActive {
            detachLockKeyboard()
            panel.orderOut(nil)
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
            return
        }

        if animated && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
            let start = containerView.layer?.presentation()?.transform
            CATransaction.begin()
            CATransaction.setCompletionBlock { [weak self] in
                Task { @MainActor in
                    guard let self, self.visibilityGeneration == gen, !self.isVisible else { return }
                    self.panel.orderOut(nil)
                    self.containerView.layer?.removeAllAnimations()
                }
            }
            animateVisibility(showing: false, start: start)
            CATransaction.commit()
        } else {
            containerView.layer?.removeAllAnimations()
            panel.orderOut(nil)
        }
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func animateVisibility(showing: Bool, start: CATransform3D?) {
        guard let layer = containerView.layer else { return }
        let bounds = containerView.bounds
        let floating = presentationMode == .floating
        let hidden = floating
            ? Self.transform(from: bounds, to: bounds.insetBy(dx: bounds.width * 0.06, dy: bounds.height * 0.06), anchor: layer.anchorPoint)
            : CATransform3DMakeTranslation(0, -bounds.height, 0)
        // UIKeyboardItemContainerView position/bounds, curve 7, 24B8117.
        let spring = CASpringAnimation(keyPath: "transform")
        spring.mass = 1
        spring.stiffness = 555.027
        spring.damping = 47.118
        spring.duration = 0.3833
        spring.fromValue = NSValue(caTransform3D: start ?? (showing ? hidden : CATransform3DIdentity))
        spring.toValue = NSValue(caTransform3D: showing ? CATransform3DIdentity : hidden)
        spring.fillMode = .forwards
        spring.isRemovedOnCompletion = showing
        layer.add(spring, forKey: "visibility")
        if floating {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.duration = 0.2
            fade.fromValue = showing ? 0 : 1
            fade.toValue = showing ? 1 : 0
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = showing
            layer.add(fade, forKey: "opacity")
        }
    }

    /// True if screenPoint falls inside our keyboard panel or active popover/capsule (for AX focus filtering).
    func containsScreenPoint(_ pt: NSPoint) -> Bool {
        leaveStaleNativeLockHostIfUnlocked()
        // Must mirror the kernel direct-touch rects exactly (see syncDirectTouchRectToKernel).
        if nativeLockSpaceActive {
            let frame = currentPanelFrame
            if isVisible {
                let mode: OPDLockScreenKeyboardMode = (presentationMode == .floating) ? .floating : .split
                let wings = (mode == .split) ? OPDKeyboardGeometry.wings(in: frame) : nil
                let rects = OPDLockScreenKeyboardGeometry.directTouchRects(
                    keyboardFrame: frame, mode: mode, wings: wings, toggleFrame: lockToggleWindow?.frame)
                if rects.primary.contains(pt) || rects.secondary.contains(pt) { return true }
            } else {
                let rects = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: lockToggleWindow?.frame)
                if rects.primary.contains(pt) || rects.secondary.contains(pt) { return true }
            }
        } else if isVisible && currentPanelFrame.contains(pt) {
            if presentationMode != .split { return true }
            let wings = OPDKeyboardGeometry.wings(in: currentPanelFrame)
            if wings.left.contains(pt) || wings.right.contains(pt) { return true }
        }
        if let p = popoverPanel, p.isVisible && p.frame.contains(pt) { return true }
        if let c = edgeCapsulePanel, c.isVisible && c.frame.contains(pt) { return true }
        if let lt = lockToggleWindow, lt.frame.contains(pt) { return true }
        return false
    }

    var currentPanelFrame: NSRect { transitionFrame ?? panel.frame }

    private func computeTargetFrame() -> NSRect {
        let scr = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0)
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let vf = scr?.visibleFrame ?? sf

        if presentationMode == .floating {
            let bounds = nativeLockSpaceActive ? sf : vf
            let size = OPDKeyboardGeometry.floatingSize(in: bounds)
            let origin = floatingOrigin ?? CGPoint(x: bounds.maxX - size.width, y: bounds.minY + 40)
            let frame = OPDKeyboardGeometry.floatingFrame(CGRect(origin: origin, size: size), in: bounds, snap: true)
            floatingOrigin = frame.origin
            return frame
        } else if presentationMode == .split {
            return CGRect(x: sf.minX, y: sf.minY + 4, width: sf.width,
                          height: min(344, sf.height * 0.40).rounded())
        } else if presentationMode == .bar {
            let bleed = OPDKeyboardGeometry.barGlassBleed
            let visual: CGRect
            if isBarMiniOrb, let origin = miniOrbOrigin {
                let s = OPDKeyboardGeometry.barMiniOrbSize
                let pad = OPDKeyboardGeometry.barMiniOrbEdgeMargin
                let x = min(max(vf.minX + pad, origin.x), vf.maxX - s - pad).rounded()
                let y = min(max(vf.minY + pad, origin.y), vf.maxY - s - pad).rounded()
                visual = CGRect(x: x, y: y, width: s, height: s)
            } else {
                visual = OPDKeyboardGeometry.barFrame(in: vf, edge: barEdge, dpadExpanded: isDPadExpanded,
                                                      miniOrb: isBarMiniOrb, swapOrbs: barSwapOrbs)
            }
            return visual.insetBy(dx: -bleed, dy: -bleed)
        } else {
            return CGRect(x: sf.minX, y: sf.minY, width: sf.width,
                          height: OPDKeyboardGeometry.dockedHeight(in: sf).rounded())
        }
    }

    private func beginMorph(fromFloating: Bool, source: CGRect, target: CGRect) {
        guard let stage = panel.contentView else { return }
        let small = fromFloating ? source : target
        let full = fromFloating ? target : source
        morph = OPDKeyboardMorph(stage: stage, small: small, full: full, fromFloating: fromFloating,
                                 keyboard: keyView, toolbar: topBarView)
        if morph != nil {
            containerView.layer?.opacity = 0
            panel.hasShadow = false
        }
    }

    private func removeMorph() {
        guard let morph else { return }
        morph.stop()
        self.morph = nil
        containerView.layer?.opacity = 1
        panel.hasShadow = presentationMode == .floating
    }

    // Only the final key geometry participates in the kernel's hit rectangles.
    private func relayoutPanel(animated: Bool) {
        let source = pinch?.frame ?? transitionFrame ?? panel.frame
        pinch = nil
        let target = computeTargetFrame()
        if let sf = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0)?.frame {
            keyView.isPortrait = sf.height >= sf.width
        }
        transitionGeneration &+= 1
        let generation = transitionGeneration
        let animate = animated && (source != target || morph != nil) && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
        if !animate { removeMorph() }
        let stage = animate ? (morph == nil ? source : panel.frame).union(target) : target
        panel.setFrame(stage, display: false)
        morph?.frame = CGRect(origin: .zero, size: stage.size)
        containerView.setFrameOrigin(CGPoint(x: target.minX - stage.minX, y: target.minY - stage.minY))
        layoutContainerSubviews(in: target.size)
        syncCalloutPanelFrame(for: target)
        syncDirectTouchRectToKernel(panelFrame: target, force: true)
        transitionFrame = nil
        guard let layer = containerView.layer else { return }
        layer.removeAnimation(forKey: "morph")
        guard animate else { return }
        transitionFrame = target
        if let morph {
            panel.hasShadow = false
            if presentationMode == .floating {
                morph.smallCenter = CGPoint(x: target.midX, y: target.midY)
            }
            morph.move(to: presentationMode == .floating ? 0 : 1) { [weak self] in
                guard let self, self.transitionGeneration == generation else { return }
                self.finishTransition()
            }
            return
        }
        let spring = Self.transitionSpring()
        if presentationMode == .bar, source.size != target.size, source.width > 1, source.height > 1, target.width > 1, target.height > 1 {
            // Native-style spring scale + translation morph anchored on the Special orb side.
            let anchorX: CGFloat = barEdge.isVertical ? 0.5 : (barSwapOrbs ? 0.0 : 1.0)
            let anchorY: CGFloat = barEdge.isVertical ? (barSwapOrbs ? 1.0 : 0.0) : (barEdge == .top ? 1.0 : 0.0)
            let fromT = Self.transform(from: target, to: source, anchor: CGPoint(x: anchorX, y: anchorY))
            spring.fromValue = NSValue(caTransform3D: fromT)
            spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
        } else {
            spring.fromValue = NSValue(caTransform3D: CATransform3DMakeTranslation(source.midX - target.midX, source.midY - target.midY, 0))
            spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
        }
        CATransaction.begin()
        CATransaction.setCompletionBlock { [weak self] in
            Task { @MainActor in
                guard let self, self.transitionGeneration == generation else { return }
                self.finishTransition()
            }
        }
        layer.add(spring, forKey: "morph")
        CATransaction.commit()
    }

    private func finishTransition() {
        guard let target = transitionFrame else { return }
        transitionGeneration &+= 1
        transitionFrame = nil
        removeMorph()
        containerView.layer?.removeAnimation(forKey: "morph")
        containerView.setFrameOrigin(.zero)
        panel.setFrame(target, display: true)
    }

    private static func transform(from source: CGRect, to target: CGRect, anchor: CGPoint) -> CATransform3D {
        let x = target.minX - source.minX + anchor.x * (target.width - source.width)
        let y = target.minY - source.minY + anchor.y * (target.height - source.height)
        return CATransform3DScale(CATransform3DMakeTranslation(x, y, 0),
                                  target.width / source.width, target.height / source.height, 1)
    }

    private static func transitionSpring() -> CASpringAnimation {
        let spring = CASpringAnimation(keyPath: "transform")
        let frequency = 2 * CGFloat.pi / 0.20
        spring.mass = 1
        spring.stiffness = frequency * frequency
        spring.damping = 2 * frequency * 0.9
        spring.duration = spring.settlingDuration
        return spring
    }

    func syncDirectTouchRectToKernel(panelFrame: NSRect, force: Bool) {
        let targetFrame: NSRect
        if isVisible {
            targetFrame = panelFrame
        } else if nativeLockSpaceActive, let lt = lockToggleWindow {
            targetFrame = lt.frame
        } else if !nativeLockSpaceActive, showEdgeCapsule, let cp = edgeCapsulePanel, cp.isVisible {
            // Keep the tiny 48x48 pt floating edge capsule tappable even in Trackpad Mode!
            // Never on the lock screen: the capsule panel does not exist there, so a
            // stale rect would mark touches the lock screen can never receive.
            targetFrame = cp.frame
        } else {
            bridge?.clearDirectTouchRect()
            return
        }
        let now = CACurrentMediaTime()
        if !force && (now - lastRectSyncTime) < (1.0 / 30.0) { return }
        lastRectSyncTime = now

        let builtinId = CGDirectDisplayID(bridge?.builtinDisplayID ?? 0)
        let resolvedId = (builtinId != kCGNullDirectDisplay) ? builtinId : opdResolveBuiltinDisplayID()
        let scr = opdBuiltinNSScreen(displayID: resolvedId)
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let rot = Int32(CGDisplayRotation(resolvedId).rounded())
        let lockPopoverFrame: NSRect? = popoverLockAttached ? popoverPanel?.frame : nil
        if nativeLockSpaceActive {
            // Lock screen: the toggle button stays tappable in every layout and the
            // central password channel is never covered (see OPDLockScreenKeyboardCore).
            let rects: OPDDirectTouchRects
            if isVisible {
                let mode: OPDLockScreenKeyboardMode = (presentationMode == .floating) ? .floating : .split
                let wings = (mode == .split) ? OPDKeyboardGeometry.wings(in: targetFrame) : nil
                rects = OPDLockScreenKeyboardGeometry.directTouchRects(
                    keyboardFrame: targetFrame,
                    mode: mode,
                    wings: wings,
                    toggleFrame: lockToggleWindow?.frame
                )
            } else {
                rects = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: lockToggleWindow?.frame)
            }
            let merged = lockPopoverFrame.map {
                OPDLockScreenKeyboardGeometry.mergingPopover(into: rects, popoverFrame: $0)
            } ?? rects
            _ = bridge?.syncLogicalPanelFrame(merged.primary, inScreenFrame: sf, rotationDeg: rot)
            _ = bridge?.syncSecondaryLogicalPanelFrame(merged.secondary, inScreenFrame: sf, rotationDeg: rot)
            return
        }
        if isVisible && presentationMode == .split {
            let wings = OPDKeyboardGeometry.wings(in: targetFrame)
            var left = wings.left
            var right = wings.right
            if let pf = lockPopoverFrame {
                if left.intersects(pf) { left = left.union(pf) }
                if right.intersects(pf) { right = right.union(pf) }
            }
            _ = bridge?.syncLogicalPanelFrame(left, inScreenFrame: sf, rotationDeg: rot)
            _ = bridge?.syncSecondaryLogicalPanelFrame(right, inScreenFrame: sf, rotationDeg: rot)
        } else {
            // Give the 48x48 mini orb (60x60 with bleed) an extra 8 pt touch halo so bezel grabs never miss.
            let baseFrame = (isVisible && presentationMode == .bar && isBarMiniOrb)
                ? targetFrame.insetBy(dx: -8, dy: -8).intersection(sf)
                : targetFrame
            let rect = lockPopoverFrame.map { baseFrame.union($0) } ?? baseFrame
            _ = bridge?.syncLogicalPanelFrame(rect, inScreenFrame: sf, rotationDeg: rot)
            _ = bridge?.syncSecondaryLogicalPanelFrame(.zero, inScreenFrame: sf, rotationDeg: rot)
        }
    }

    private func applyEffectiveAppearance(force: Bool = false) {
        let nextDark: Bool
        switch themeMode {
        case .light:
            nextDark = false
        case .dark:
            nextDark = true
        case .system:
            let style = UserDefaults.standard.string(forKey: "AppleInterfaceStyle")
            nextDark = (style?.lowercased() == "dark")
        }
        guard force || lastAppliedDark != nextDark else { return }
        effectiveDark = nextDark
        lastAppliedDark = nextDark
        let appAppearance = NSAppearance(named: effectiveDark ? .darkAqua : .aqua)
        panel.appearance = appAppearance
        calloutPanel.appearance = appAppearance
        calloutOverlay.setDark(effectiveDark)
        keyView.isDarkAppearance = effectiveDark
        topBarView.isDarkAppearance = effectiveDark
        candidateGridView.isDarkAppearance = effectiveDark
        updateBackdrop()
        updateEdgeCapsuleAppearance()
        updateLockToggleAppearance()
    }

    private func updateBackdrop() {
        let isBar = (presentationMode == .bar)
        let radius: CGFloat = isBar ? OPDKeyboardGeometry.barCornerRadius : (presentationMode == .split ? 15 : (presentationMode == .floating ? 27 : 28))
        panel.hasShadow = (presentationMode == .floating)
        let split = (presentationMode == .split)
        let floating = (presentationMode == .floating)
        let plan = OPDKeyboardLayoutBuilder.shortcutBarRows(
            dpadExpanded: isDPadExpanded,
            singleIDs: barSingleKeyIDs,
            comboIDs: barComboKeyIDs,
            specialKey: barSpecialKey,
            swapOrbs: barSwapOrbs
        )
        let middle = plan.singles + plan.combos
        let singleCount = plan.singles.count
        let totalMiddle = middle.count
        let dpadIndex = middle.firstIndex(where: { $0.role == .dpad }) ?? 0
        let barSig = "\(singleCount):\(totalMiddle):\(dpadIndex)"
        guard lastBackdropDark != effectiveDark || lastBackdropFloating != floating || lastBackdropRadius != radius
                || lastBackdropSplit != split || lastBackdropBar != isBar || lastBackdropBarMiniOrb != isBarMiniOrb
                || lastBackdropBarEdge != barEdge || lastBackdropBarSwap != barSwapOrbs
                || lastBackdropBarSig != barSig || lastBackdropDPad != isDPadExpanded else { return }
        lastBackdropDark = effectiveDark
        lastBackdropFloating = floating
        lastBackdropRadius = radius
        lastBackdropSplit = split
        lastBackdropBar = isBar
        lastBackdropBarMiniOrb = isBarMiniOrb
        lastBackdropBarEdge = barEdge
        lastBackdropBarSwap = barSwapOrbs
        lastBackdropBarSig = barSig
        lastBackdropDPad = isDPadExpanded
        backdropView.configure(isDark: effectiveDark, isFloating: floating, cornerRadius: radius, isSplit: split,
                               isBar: isBar, isBarMiniOrb: isBarMiniOrb, barEdge: barEdge, barSwapOrbs: barSwapOrbs,
                               barSingleCount: singleCount, barTotalMiddleCount: totalMiddle, barDPadIndex: dpadIndex,
                               isDPadExpanded: isDPadExpanded)
    }

    // -------------------------------------------------------------------------
    // OPDKeyboardViewDelegate
    // -------------------------------------------------------------------------
    func keyboardViewDidRequestDismiss() {
        if modeState.shouldCollapseToBarOnDismiss(collapseToBar: collapseToBar, isLockScreen: nativeLockSpaceActive) {
            isSyncingModeState = true
            presentationMode = .bar
            isSyncingModeState = false
            return
        }
        hide(animated: true, manual: true)
    }

    func keyboardViewDidRequestDPadToggle() {
        guard presentationMode == .bar else { return }
        isDPadExpanded.toggle()
        if isVisible { relayoutPanel(animated: true) }
    }

    func keyboardViewDidRequestCycleBarEdge() {
        guard presentationMode == .bar else { return }
        dismissPopover()
        barEdge = barEdge.next
    }

    func keyboardViewDidRequestExpandKeyboard() {
        dismissPopover()
        isBarMiniOrb = false
        let target = modeState.expandFromBar(isLockScreen: nativeLockSpaceActive)
        isSyncingModeState = true
        presentationMode = target
        isSyncingModeState = false
    }

    func keyboardViewDidToggleBarPin() {
        guard presentationMode == .bar else { return }
        isBarPinned.toggle()
    }

    func keyboardViewDidSetBarMiniOrb(_ mini: Bool) {
        guard presentationMode == .bar, isBarMiniOrb != mini else { return }
        dismissPopover()
        hideMiniOrbDropZone()
        hideMiniOrbHint()
        if mini { isDPadExpanded = false }
        isBarMiniOrb = mini
        if isVisible { relayoutPanel(animated: true) }
        if mini && !didShowMiniOrbHint {
            didShowMiniOrbHint = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                self?.showMiniOrbHint()
            }
        }
    }

    private func showMiniOrbHint() {
        guard isVisible, presentationMode == .bar, isBarMiniOrb,
              let screen = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0) else { return }
        hideMiniOrbHint()
        let edgeWord: String
        switch barEdge {
        case .bottom: edgeWord = OPDL10n.s(en: "bottom edge", zh: "底边")
        case .top:    edgeWord = OPDL10n.s(en: "top edge", zh: "顶边")
        case .left:   edgeWord = OPDL10n.s(en: "left edge", zh: "左边")
        case .right:  edgeWord = OPDL10n.s(en: "right edge", zh: "右边")
        }
        let text = OPDL10n.s(en: "Drag to \(edgeWord) to restore", zh: "拖回\(edgeWord)恢复快捷条")
        let isDark = effectiveDark
        let view = Text(text)
            .font(.system(size: 12, weight: .medium))
            .foregroundStyle(isDark ? Color.white : Color(white: 0.12))
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .glassEffect(.regular, in: Capsule())
            .padding(6)
            .environment(\.colorScheme, isDark ? .dark : .light)
        let host = NSHostingView(rootView: view)
        let sz = host.fittingSize
        let vf = screen.visibleFrame
        let orb = panel.frame
        let x = min(max(vf.minX + 8, orb.midX - sz.width / 2), vf.maxX - sz.width - 8).rounded()
        let y = min(vf.maxY - sz.height - 8, orb.maxY + 2).rounded()
        let p = OPDNonActivatingPanel(contentRect: NSRect(x: x, y: y, width: sz.width, height: sz.height),
                                      styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = false
        p.ignoresMouseEvents = true
        p.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue + 3)
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        p.contentView = host
        p.orderFrontRegardless()
        miniOrbHintPanel = p
        let work = DispatchWorkItem { [weak self] in self?.hideMiniOrbHint() }
        miniOrbHintWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.2, execute: work)
    }

    private func hideMiniOrbHint() {
        miniOrbHintWork?.cancel()
        miniOrbHintWork = nil
        miniOrbHintPanel?.orderOut(nil)
        miniOrbHintPanel = nil
    }

    private func updateMiniOrbDropZone(hot: Bool, in screen: NSScreen) {
        let vf = screen.visibleFrame
        let isDark = effectiveDark
        // Option A · Silver Frost: pure macOS-native neutral frosted glass (no saturated blue).
        let tint: Color
        let fg: Color
        let border: Color
        if hot {
            tint = isDark ? Color.white.opacity(0.18) : Color.white.opacity(0.88)
            fg = isDark ? Color.white.opacity(0.96) : Color(white: 0.11)
            border = isDark ? Color.white.opacity(0.48) : Color.black.opacity(0.26)
        } else {
            tint = isDark ? Color.white.opacity(0.06) : Color.white.opacity(0.52)
            fg = isDark ? Color.white.opacity(0.55) : Color.black.opacity(0.52)
            border = isDark ? Color.white.opacity(0.20) : Color.black.opacity(0.16)
        }
        let thickness = OPDKeyboardGeometry.barThickness
        let content: AnyView
        if barEdge.isVertical {
            let icon = barEdge == .left ? "chevron.right" : "chevron.left"
            let verticalText = hot
                ? OPDL10n.s(en: "DROP", zh: "松手恢复")
                : OPDL10n.s(en: "DOCK", zh: "拖回恢复")
            let chars = Array(verticalText.enumerated())
            content = AnyView(
                VStack(spacing: 4) {
                    Image(systemName: icon)
                        .font(.system(size: 11, weight: .semibold))
                    ForEach(chars, id: \.offset) { item in
                        Text(String(item.element)).font(.system(size: 11.5, weight: .medium))
                    }
                }
                .foregroundStyle(fg)
                .frame(width: thickness, height: 184)
                .glassEffect(.regular.tint(tint), in: Capsule())
                .overlay(Capsule().strokeBorder(border, style: StrokeStyle(lineWidth: hot ? 1.25 : 1, dash: hot ? [] : [5, 4])))
                .padding(6)
                .environment(\.colorScheme, isDark ? .dark : .light)
            )
        } else {
            let label = hot
                ? OPDL10n.s(en: "Release to restore shortcut bar", zh: "松手恢复完整快捷条")
                : OPDL10n.s(en: "Drag here to restore shortcut bar", zh: "拖至此处恢复快捷条")
            content = AnyView(
                Text(label)
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(fg)
                    .frame(width: 300, height: thickness)
                    .glassEffect(.regular.tint(tint), in: Capsule())
                    .overlay(Capsule().strokeBorder(border, style: StrokeStyle(lineWidth: hot ? 1.25 : 1, dash: hot ? [] : [5, 4])))
                    .padding(6)
                    .environment(\.colorScheme, isDark ? .dark : .light)
            )
        }
        let host = NSHostingView(rootView: content)
        let sz = host.fittingSize
        let origin: CGPoint
        switch barEdge {
        case .bottom: origin = CGPoint(x: (vf.midX - sz.width / 2).rounded(), y: (vf.minY + 6).rounded())
        case .top:    origin = CGPoint(x: (vf.midX - sz.width / 2).rounded(), y: (vf.maxY - sz.height - 6).rounded())
        case .left:   origin = CGPoint(x: (vf.minX + 6).rounded(), y: (vf.midY - sz.height / 2).rounded())
        case .right:  origin = CGPoint(x: (vf.maxX - sz.width - 6).rounded(), y: (vf.midY - sz.height / 2).rounded())
        }
        let rect = NSRect(origin: origin, size: sz)
        if let p = miniOrbDropZonePanel {
            p.contentView = host
            p.setFrame(rect, display: true)
            p.orderFrontRegardless()
        } else {
            let p = OPDNonActivatingPanel(contentRect: rect, styleMask: [.borderless, .nonactivatingPanel],
                                          backing: .buffered, defer: false)
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false
            p.ignoresMouseEvents = true
            p.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue - 1)
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
            p.contentView = host
            p.orderFrontRegardless()
            miniOrbDropZonePanel = p
        }
    }

    private func hideMiniOrbDropZone() {
        miniOrbDropZonePanel?.orderOut(nil)
        miniOrbDropZonePanel = nil
    }

    func keyboardViewDidRequestGlobeTap() {
        dismissPopover()
        inputSources.cycleNextInputSource { [weak self] in
            // Secure Event Input fallback: HID Consumer 0x029D (AC Next Keyboard Layout / Globe)
            _ = self?.bridge?.sendConsumerTap(0x029D)
        }
    }

    private func switchKeyboardSource(_ id: String) {
        let isChinese = inputSources.sources.first(where: { $0.id == id })?.isChinese ?? false
        if isChinese || OPDInputSourceManager.isSystemIME(id) {
            inputSources.switchViaGlobeTo(targetID: id, remainingHops: 4) { [weak self] in
                _ = self?.bridge?.sendConsumerTap(0x029D)
            }
        } else {
            inputSources.selectInputSource(id: id)
        }
    }

    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect) {
        inputSources.refresh()
        let items = inputSources.sources
        guard !items.isEmpty else {
            keyboardViewDidRequestGlobeTap()
            return
        }
        let view = OPDGlobePickerView(sources: items, isDark: effectiveDark) { [weak self] sid in
            self?.dismissPopover()
            self?.switchKeyboardSource(sid)
        }
        let h = CGFloat(items.count) * 30 + 26
        showNonActivatingPopover(rootView: view, size: NSSize(width: 212, height: h), anchorRectInScreen: anchorRectInScreen)
    }

    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect) {
        let lockOnly = nativeLockSpaceActive
        let view = OPDDockFloatMenuView(
            currentMode: presentationMode,
            isDark: effectiveDark,
            lockScreenOnly: lockOnly,
            onChoose: { [weak self] mode in
                self?.dismissPopover()
                self?.setDefaultMode(mode)
            },
            onDismiss: { [weak self] in
                self?.dismissPopover()
                self?.hide(animated: true, manual: true)
            }
        )
        showNonActivatingPopover(rootView: view,
                                 size: NSSize(width: 236, height: lockOnly ? 150 : 226),
                                 anchorRectInScreen: anchorRectInScreen)
    }

    func keyboardViewDidRequestEmoji() {
        dismissPopover()
        // Summon macOS native Character Viewer / Emoji Picker (Ctrl + Cmd + Space)
        let mods = OPDHidMod.ctrl | OPDHidMod.cmd
        var keys: [UInt8] = [OPDHidKey.space]
        _ = bridge?.sendKeyStateMods(mods, keys: &keys, count: 1)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.018) { [weak self] in
            _ = self?.bridge?.sendKeyStateMods(0, keys: nil, count: 0)
        }
    }

    func keyboardViewDidRequestComboDeck(anchorRectInScreen: NSRect) {
        if popoverPanel != nil {
            dismissPopover()
            return
        }
        let view = OPDComboDeckPopoverView(
            isDark: effectiveDark,
            onFire: { [weak self] mods, usage in
                guard let self else { return }
                var keys: [UInt8] = [usage]
                _ = self.bridge?.sendKeyStateMods(mods, keys: &keys, count: 1)
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.020) { [weak self] in
                    _ = self?.bridge?.sendKeyStateMods(0, keys: nil, count: 0)
                }
                self.dismissPopover()
            },
            onClose: { [weak self] in
                self?.dismissPopover()
            }
        )
        showNonActivatingPopover(rootView: view, size: NSSize(width: 436, height: 472), anchorRectInScreen: anchorRectInScreen)
    }

    func keyboardViewDidRequestDictation() {
        guard isVisible, keyView.inputContextKind != .password, !inputSources.isSecureEventInputEnabled,
              let pid = NSWorkspace.shared.frontmostApplication?.processIdentifier else { return }
        dismissPopover()
        Task { [weak self] in
            let invoked = await Task.detached(priority: .userInitiated) {
                OPDSystemDictation.pressMenuItem(pid: pid)
            }.value
            guard let self, self.isVisible, !invoked, self.keyView.inputContextKind != .password,
                  !self.inputSources.isSecureEventInputEnabled,
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
            OPDSystemDictation.openSettings()
        }
    }

    func keyboardViewDidPinch(scale: CGFloat, center: CGPoint, ended: Bool, cancelled: Bool) {
        guard !nativeLockSpaceActive, isVisible, presentationMode != .bar, candidateGridView.isHidden,
              let screen = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0) else { return }
        let floating = presentationMode == .floating
        let now = CACurrentMediaTime()
        let sf = screen.frame
        let vf = screen.visibleFrame
        let dock = CGRect(x: sf.minX, y: sf.minY, width: sf.width,
                          height: OPDKeyboardGeometry.dockedHeight(in: sf).rounded())
        if pinch == nil {
            guard !cancelled, floating ? scale > 1 : scale < 1 else { return }
            finishTransition()
            let source = panel.frame
            pinch = PinchTracking(source: source, startTime: now, sampleTime: now, frame: source)
            panel.setFrame(sf, display: false)
            containerView.setFrameOrigin(CGPoint(x: source.minX - sf.minX, y: source.minY - sf.minY))
        }
        guard var state = pinch else { return }
        let size = OPDKeyboardGeometry.floatingSize(in: vf)
        let proposed = CGRect(x: center.x - size.width / 2, y: center.y - size.height / 2,
                              width: size.width, height: size.height)
        let small = OPDKeyboardGeometry.floatingFrame(proposed, in: vf, snap: ended)
        let target = floating ? dock : small
        let progress = OPDKeyboardGeometry.gestureProgress(scale: scale, fromFloating: floating, dockedWidth: sf.width)
        let dt = now - state.sampleTime
        if dt > 0.08 {
            state.velocity = 0
        } else if dt > 0.001 && !ended {
            let smoothing = 1 - exp(-dt / 0.08)
            state.velocity += ((scale - state.scale) / dt - state.velocity) * smoothing
        }
        state.sampleTime = now
        state.scale = scale
        let start = state.source
        let frame = CGRect(x: start.minX + (target.minX - start.minX) * progress,
                           y: start.minY + (target.minY - start.minY) * progress,
                           width: start.width + (target.width - start.width) * progress,
                           height: start.height + (target.height - start.height) * progress)
        state.frame = frame
        pinch = state
        if ended {
            let projected = OPDKeyboardGeometry.projected(scale, velocity: state.velocity)
            let projectedProgress = OPDKeyboardGeometry.gestureProgress(scale: projected, fromFloating: floating, dockedWidth: sf.width)
            if !cancelled && (now - state.startTime <= 0.25 || projectedProgress >= 0.5) {
                if !floating { floatingOrigin = small.origin }
                keyboardViewDidRequestPinchMorph(shrink: !floating)
            }
            if pinch != nil { relayoutPanel(animated: true) }
            return
        }
        guard !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { return }
        if morph == nil { beginMorph(fromFloating: floating, source: start, target: target) }
        if !floating { morph?.smallCenter = CGPoint(x: small.midX, y: small.midY) }
        morph?.move(to: floating ? progress : 1 - progress)
    }

    func keyboardViewDidRequestPinchMorph(shrink: Bool) {
        isPinchMorphing = true
        defer { isPinchMorphing = false }
        if nativeLockSpaceActive {
            // Docked is not offered on the lock screen; expanding maps to split.
            presentationMode = shrink ? .floating : .split
            return
        }
        if shrink && presentationMode != .floating {
            presentationMode = .floating
        } else if !shrink && presentationMode != .docked {
            presentationMode = .docked
        }
    }

    func keyboardViewDidBulkDelete() {
        topBarView.highlightUndo = true
        undoHighlightWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.topBarView.highlightUndo = false
        }
        undoHighlightWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 3.5, execute: work)
    }

    func keyboardViewDidUpdateTypedContext(_ text: String) {
        guard quickTypeEnabled, !inputSources.usesComposition, !inputSources.isSecureEventInputEnabled,
              !nativeLockSpaceActive else { return }
        let ctx = keyView.inputContextKind
        quickType.updateContext(
            text,
            isPassword: ctx == .password,
            isChinese: inputSources.isChineseActive,
            isTerminal: ctx == .terminal,
            isURL: ctx == .url
        )
    }

    // MARK: - Context Sync & OPDInputMethod IPC

    private func applyContextKind(_ kind: OPDInputContextKind) {
        let effectiveKind: OPDInputContextKind = (inputSources.isSecureEventInputEnabled || nativeLockSpaceActive) ? .password : kind
        keyView.inputContextKind = effectiveKind
        topBarView.contextKind = effectiveKind
        if effectiveKind == .password || effectiveKind == .terminal || effectiveKind == .url {
            quickType.clear()
            topBarView.quickTypeCandidates = []
            keyView.clearOneShotModifiers()
        }
        if effectiveKind == .password {
            clearSystemCandidates()
            imeIPC?.send(.clearComposition)
            handleCandidateSnapshot(.empty)
            // The only input source change the keyboard makes by itself: a password field gets the
            // first non-Chinese source. Every other change follows a key press (Globe, Japanese
            // mode) or a picker choice, so a third-party Chinese input method stays selected.
            if inputSources.isChineseActive, !inputSources.isSecureEventInputEnabled,
               let ascii = inputSources.sources.first(where: { !$0.isChinese }) {
                _ = inputSources.selectInputSource(id: ascii.id)
            }
        }
    }

    func notifyExternalKeyboardChanged(_ connected: Bool) {
        imeIPC?.send(.externalKeyboardState(connected: connected))
    }

    private func sendIMEKeyboardState() {
        imeIPC?.send(.keyboardState(visible: isVisible, isDocked: presentationMode != .floating))
        imeIPC?.send(.externalKeyboardState(connected: bridge?.hasExternalHardwareKeyboard ?? false))
    }

    private var inlineClient: pid_t? {
        guard isVisible, inputSources.inlineMode != nil, !inputSources.isSecureEventInputEnabled,
              keyView.inputContextKind != .password else { return nil }
        return NSWorkspace.shared.frontmostApplication?.processIdentifier
    }

    private func handleInline(_ action: OPDEngineAction) -> Bool {
        guard let mode = inputSources.inlineMode, let pid = inlineClient else {
            if inlineOwner != nil { clearSystemCandidates() }
            return false
        }
        if let owner = inlineOwner, owner != pid { clearSystemCandidates() }
        // A space or punctuation mark freezes the current reading until the
        // asynchronous conversion completes. Keep subsequent strokes in order.
        if pendingAcceptance != nil {
            pendingAcceptance?.following.append(action)
            return true
        }
        switch action {
        case .emitChar(_, let text, false, _) where keyView.isCapsLockOn && text.first?.isUppercase == true:
            // Finish the pending preedit before inserting literal capitals in the same input source.
            if !inlineBuffer.isEmpty {
                commitFirstChoice(suffix: text)
            } else {
                keyboardViewDidTypeUnicodeText(text)
            }
            return true
        case .emitChar(let id, let text, let flick, _):
            if mode == .kana && id == "kana_mark" {
                guard !inlineBuffer.isEmpty else { return true }
                let combining = text == "゜" ? "\u{309A}" : "\u{3099}"
                inlineBuffer = (inlineBuffer + combining).precomposedStringWithCanonicalMapping
            } else if !flick, mode != .kana || id.hasPrefix("kana_"),
                      text.count == 1, text.first?.isLetter == true || (!inlineBuffer.isEmpty && (text == "'" || text == "-")) {
                if inlineBuffer.count >= 64 { commitInline(inlineBuffer) }
                inlineOwner = pid
                inlineBuffer.append(text)
            } else {
                guard !inlineBuffer.isEmpty else { return false }
                commitFirstChoice(suffix: text)
                return true
            }
        case .emitBackspace(let word) where !inlineBuffer.isEmpty:
            if word { inlineBuffer = "" } else { inlineBuffer.removeLast() }
        case .emitReturn where !inlineBuffer.isEmpty:
            if mode == .pinyin { commitInline(inlineBuffer) } else { commitFirstChoice() }
            return true
        case .emitSpace where !inlineBuffer.isEmpty:
            commitFirstChoice()
            return true
        default:
            return false
        }
        updateInlineCandidates()
        return true
    }

    private func updateInlineCandidates() {
        guard !inlineBuffer.isEmpty, let mode = inputSources.inlineMode,
              let pid = inlineClient, pid == inlineOwner else {
            clearSystemCandidates()
            return
        }
        candidateTask?.cancel()
        inlineGeneration &+= 1
        inlineChoices.removeAll(keepingCapacity: true)
        let generation = inlineGeneration
        let text = inlineBuffer
        handleCandidateSnapshot(OPDCandidateSnapshot(isComposing: true, preedit: text, generation: generation))
        candidateTask = Task { [weak self, inlineConverter] in
            let choices = await inlineConverter.candidates(text, mode: mode)
            guard let self, !Task.isCancelled, self.inlineGeneration == generation else { return }
            guard self.inlineClient == pid, self.inputSources.inlineMode == mode else {
                self.clearSystemCandidates()
                return
            }
            self.candidateTask = nil
            self.inlineChoices = choices
            if let pending = self.pendingAcceptance {
                self.pendingAcceptance = nil
                self.commitFirstChoice(suffix: pending.suffix)
                self.keyView.resumeInlineInput(pending.following)
                return
            }
            self.handleCandidateSnapshot(OPDCandidateSnapshot(isComposing: true, preedit: text,
                                                              candidates: choices.map(\.text), generation: generation))
        }
    }

    private func commitFirstChoice(suffix: String = "") {
        let acceptance = OPDInlineConverter.Acceptance(suffix: suffix)
        if candidateTask != nil {
            pendingAcceptance = acceptance
            return
        }
        let choice = acceptance.resolve(inlineChoices.first, reading: inlineBuffer)
        commitInline(choice.text, consumed: choice.consumed)
    }

    private func commitInline(_ text: String, consumed: Int? = nil) {
        guard let pid = inlineClient, inlineOwner == pid else { clearSystemCandidates(); return }
        inlineBuffer = String(inlineBuffer.dropFirst(consumed ?? inlineBuffer.count))
        keyboardViewDidTypeUnicodeText(text)
        updateInlineCandidates()
    }

    private var systemCandidatePID: pid_t? {
        guard isVisible, inputSources.usesSystemCandidates, keyView.inputContextKind != .password,
              !inputSources.isSecureEventInputEnabled, !nativeLockSpaceActive, AXIsProcessTrusted() else { return nil }
        return NSWorkspace.shared.frontmostApplication?.processIdentifier
    }

    private var candidateCoverFrame: CGRect {
        var frame = currentPanelFrame
        frame.origin.y = (NSScreen.screens.first?.frame.maxY ?? 0) - frame.maxY
        if presentationMode == .split { frame = OPDKeyboardGeometry.wings(in: frame).right }
        return frame
    }

    private func observeCandidateWindows(_ pid: pid_t?) {
        guard pid != observedClient else { return }
        windowTask?.cancel()
        windowTask = nil
        if let candidateObserver {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(candidateObserver), .commonModes)
        }
        candidateObserver = nil
        observedClient = nil
        guard let pid else { return }
        var observer: AXObserver?
        let status = AXObserverCreate(pid, { observer, window, notification, context in
            guard let context else { return }
            MainActor.assumeIsolated {
                let controller = Unmanaged<OPDKeyboardController>.fromOpaque(context).takeUnretainedValue()
                guard controller.candidateObserver === observer, let pid = controller.observedClient,
                      controller.systemCandidatePID == pid else { return }
                let candidates = controller.systemCandidates
                let frame = controller.candidateCoverFrame
                let layout = (notification as String) == kAXLayoutChangedNotification
                controller.windowTask = Task.detached(priority: .userInitiated) {
                    await candidates.windowChanged(window, layout: layout, pid: pid, behind: frame)
                }
            }
        }, &observer)
        guard status == .success, let observer else { return }
        let app = AXUIElementCreateApplication(pid)
        let context = Unmanaged.passUnretained(self).toOpaque()
        for name in [kAXCreatedNotification, kAXMovedNotification, kAXResizedNotification, kAXLayoutChangedNotification] {
            AXObserverAddNotification(observer, app, name as CFString, context)
        }
        candidateObserver = observer
        observedClient = pid
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
    }

    private func clearSystemCandidates() {
        observeCandidateWindows(nil)
        inlineGeneration &+= 1
        inlineBuffer = ""
        pendingAcceptance = nil
        inlineChoices.removeAll(keepingCapacity: true)
        inlineOwner = nil
        candidateTask?.cancel()
        candidateTask = nil
        Task { [systemCandidates] in await systemCandidates.clear() }
        if topBarView.candidateState.isComposing { handleCandidateSnapshot(.empty) }
    }

    private func refreshSystemCandidates(more: Bool = false) {
        guard let pid = systemCandidatePID else {
            if inputSources.usesSystemCandidates && topBarView.candidateState.isComposing {
                clearSystemCandidates()
            }
            return
        }
        observeCandidateWindows(pid)
        candidateTask?.cancel()
        let source = inputSources.currentSourceID
        candidateTask = Task { [weak self] in
            // IMK creates the panel asynchronously and may replace its rows after the first reply.
            // JIMSession schedules prediction separately from the initial conversion.
            let japanese = OPDJapaneseMode(sourceID: source) != .none
            let delays = more ? [0] : (japanese ? [4, 28, 68, 180, 220, 400, 600] : [4, 28, 68, 180])
            for delay in delays {
                try? await Task.sleep(for: .milliseconds(delay))
                guard let self, !Task.isCancelled, self.systemCandidatePID == pid,
                      self.inputSources.currentSourceID == source else { return }
                let snapshot = await self.systemCandidates.snapshot(pid: pid, behind: self.candidateCoverFrame, more: more)
                guard !Task.isCancelled, self.systemCandidatePID == pid,
                      self.inputSources.currentSourceID == source else { return }
                self.handleCandidateSnapshot(snapshot)
                if snapshot.isComposing && delay >= 220 { return }
            }
        }
    }

    private func handleCandidateSnapshot(_ snap: OPDCandidateSnapshot) {
        let suppressed = !isVisible || keyView.inputContextKind == .password || inputSources.isSecureEventInputEnabled || nativeLockSpaceActive
        let effective = suppressed ? .empty : snap
        // Update ONLY topBarView (and candidateGridView only when expanded) — 0 keyplane bitmap rebuilds!
        topBarView.candidateState = effective
        if isCandidateGridExpanded && candidateGridView.candidateState != effective {
            candidateGridView.candidateState = effective
        }
        if !effective.isComposing && isCandidateGridExpanded {
            setCandidateGridExpanded(false)
        }
    }

    private func setCandidateGridExpanded(_ expanded: Bool) {
        isCandidateGridExpanded = expanded
        topBarView.isGridExpanded = expanded
        if expanded {
            candidateGridView.candidateState = topBarView.candidateState
            if inputSources.usesSystemCandidates && !topBarView.candidateState.isLastPage {
                refreshSystemCandidates(more: true)
            }
        }
        candidateGridView.isHidden = !expanded
        keyView.isHidden = expanded && presentationMode != .split
        keyView.rightWingCovered = expanded && presentationMode == .split
    }

    // MARK: - OPDTopBarDelegate

    func topBarDidTriggerAction(_ action: OPDTopBarAction, anchorRectInScreen: NSRect) {
        switch action {
        case .combo(let mods, let usage):
            keyView.sendComboTap(mods: mods, usage: usage)
            if mods == OPDHidMod.cmd && usage == OPDHidKey.z {
                topBarView.highlightUndo = false
            }
        case .literal(let str):
            keyboardViewDidTypeUnicodeText(str)
        case .pasteAndGo:
            keyView.sendComboTap(mods: OPDHidMod.cmd, usage: OPDHidKey.v)
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.045) { [weak self] in
                self?.keyView.sendComboTap(mods: 0, usage: OPDHidKey.enter)
            }
        case .clearField:
            keyView.sendComboTap(mods: OPDHidMod.cmd, usage: OPDHidKey.a)
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.025) { [weak self] in
                self?.keyView.sendComboTap(mods: 0, usage: OPDHidKey.backspace)
                self?.keyView.clearTypedContext()
                self?.quickType.clear()
            }
        case .quickType(_, let text):
            let partialCount = quickType.currentPartialWord.count
            keyView.replaceTrailingPartialWord(charsToDelete: partialCount, with: text)
            quickType.clear()
        case .openMoreMenu:
            keyboardViewDidRequestComboDeck(anchorRectInScreen: anchorRectInScreen)
        case .spacer:
            break
        }
    }

    func topBarDidSelectCandidate(index: Int, generation: UInt64) {
        if !inlineBuffer.isEmpty {
            guard generation == inlineGeneration, inlineChoices.indices.contains(index) else { return }
            let choice = inlineChoices[index]
            commitInline(choice.text, consumed: choice.consumed)
        } else if inputSources.usesSystemCandidates {
            guard let pid = systemCandidatePID, generation == topBarView.candidateState.generation else { return }
            candidateTask?.cancel()
            candidateTask = Task { [weak self] in
                guard let self, !Task.isCancelled, self.systemCandidatePID == pid else { return }
                _ = await self.systemCandidates.select(index: index, generation: generation, pid: pid)
                guard !Task.isCancelled, self.systemCandidatePID == pid else { return }
                self.refreshSystemCandidates()
            }
        } else {
            imeIPC?.send(.selectCandidate(index: index, generation: generation))
        }
        if isCandidateGridExpanded {
            setCandidateGridExpanded(false)
        }
    }

    func topBarDidTapPreeditRaw() {
        guard pendingAcceptance == nil else { return }
        if !inlineBuffer.isEmpty {
            commitInline(inlineBuffer)
            return
        }
        imeIPC?.send(.commitRaw)
        setCandidateGridExpanded(false)
    }

    func topBarDidToggleCandidateGrid() {
        guard topBarView.candidateState.isComposing else { return }
        setCandidateGridExpanded(!isCandidateGridExpanded)
    }

    func topBarDidRequestMoreCandidates() {
        if inputSources.usesSystemCandidates {
            refreshSystemCandidates(more: true)
        } else {
            imeIPC?.send(.pageChange(delta: 1))
        }
    }

    func keyboardViewDidTypeUnicodeText(_ text: String) {
        guard !text.isEmpty, let src = CGEventSource(stateID: .hidSystemState) else { return }
        let units = Array(text.utf16)
        var offset = 0
        while offset < units.count {
            var chunkLen = min(16, units.count - offset)
            if offset + chunkLen < units.count && UTF16.isLeadSurrogate(units[offset + chunkLen - 1]) {
                chunkLen -= 1
            }
            var slice = Array(units[offset..<(offset + chunkLen)])
            if let down = CGEvent(keyboardEventSource: src, virtualKey: 0, keyDown: true),
               let up = CGEvent(keyboardEventSource: src, virtualKey: 0, keyDown: false) {
                down.keyboardSetUnicodeString(stringLength: chunkLen, unicodeString: &slice)
                up.keyboardSetUnicodeString(stringLength: chunkLen, unicodeString: &slice)
                down.post(tap: .cghidEventTap)
                up.post(tap: .cghidEventTap)
            }
            offset += chunkLen
        }
    }

    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, anchorRectInScreen: NSRect) {
        // The variants bar is a plain panel, invisible above the lock screen:
        // skip it entirely while hosted in the lock space.
        guard !nativeLockSpaceActive else { return }
        let w = CGFloat(variants.count) * 38 + 20
        let h: CGFloat = 56
        if variantsPanel == nil {
            let p = OPDNonActivatingPanel(
                contentRect: NSRect(x: 0, y: 0, width: w, height: h),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false
            p.ignoresMouseEvents = true
            p.canBecomeVisibleWithoutLogin = true
            p.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue + 2)
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
            p.contentView = OPDVariantsBarView(frame: NSRect(x: 0, y: 0, width: w, height: h))
            variantsPanel = p
        }
        guard let vp = variantsPanel, let bar = vp.contentView as? OPDVariantsBarView else { return }
        bar.isDark = effectiveDark
        bar.variants = variants
        bar.selectedIndex = selectedIndex
        let scr = NSScreen.main ?? NSScreen.screens.first
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let x = min(max(anchorRectInScreen.midX - w * 0.5, sf.minX + 6), sf.maxX - w - 6)
        let y = anchorRectInScreen.maxY + 4
        let targetFrame = NSRect(x: round(x), y: round(y), width: w, height: h)
        if vp.frame != targetFrame {
            vp.setFrame(targetFrame, display: false)
        }
        if !vp.isVisible {
            vp.orderFrontRegardless()
        }
    }

    func keyboardViewDidHideVariants() {
        variantsPanel?.orderOut(nil)
    }

    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect) {
        // The callout panel is a plain panel, invisible above the lock screen:
        // never show the enlarged glyph while hosted in the lock space.
        guard !nativeLockSpaceActive, isVisible, !text.isEmpty else {
            calloutOverlay.hide()
            return
        }
        let w = round(max(anchorRectInScreen.width + 16, 56))
        let h: CGFloat = 62
        let scr = NSScreen.main ?? NSScreen.screens.first
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let x = round(min(max(anchorRectInScreen.midX - w * 0.5, sf.minX + 2), sf.maxX - w - 2))
        // Sit right above the pressed keycap so the enlarged glyph is clearly visible above the fingertip
        let y = round(min(anchorRectInScreen.maxY - 4, sf.maxY - h - 4))

        let pf = calloutPanel.frame
        let localRect = NSRect(
            x: round(min(max(x - pf.minX, 0), max(0, pf.width - w))),
            y: round(min(max(y - pf.minY, 0), max(0, pf.height - h))),
            width: w,
            height: h
        )
        calloutOverlay.show(text: text, isFlick: isFlick, isDark: effectiveDark, localRect: localRect)
    }

    func keyboardViewDidHideCallout() {
        // Pure GPU CALayer hide inside fixed-frame overlay (0 WindowServer window-move/alpha IPC)
        calloutOverlay.hide()
    }

    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool, cancelled: Bool) {
        guard let screen = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0) else { return }
        if presentationMode == .bar && isBarMiniOrb {
            finishTransition()
            hideMiniOrbHint()
            let bounds = screen.visibleFrame
            let bleed = OPDKeyboardGeometry.barGlassBleed
            let pad = OPDKeyboardGeometry.barMiniOrbEdgeMargin
            let s = OPDKeyboardGeometry.barMiniOrbSize
            var visualOrigin = CGPoint(x: panel.frame.minX + bleed + deltaScreen.x,
                                       y: panel.frame.minY + bleed + deltaScreen.y)
            visualOrigin.x = min(max(bounds.minX + pad, visualOrigin.x), bounds.maxX - s - pad).rounded()
            visualOrigin.y = min(max(bounds.minY + pad, visualOrigin.y), bounds.maxY - s - pad).rounded()
            let edgeZone: CGFloat = 34
            let atDockEdge: Bool
            switch barEdge {
            case .bottom: atDockEdge = visualOrigin.y <= bounds.minY + edgeZone
            case .top:    atDockEdge = visualOrigin.y + s >= bounds.maxY - edgeZone
            case .left:   atDockEdge = visualOrigin.x <= bounds.minX + edgeZone
            case .right:  atDockEdge = visualOrigin.x + s >= bounds.maxX - edgeZone
            }
            if ended {
                hideMiniOrbDropZone()
                if !cancelled && atDockEdge {
                    miniOrbOrigin = nil
                    keyboardViewDidSetBarMiniOrb(false)
                    return
                }
            } else {
                updateMiniOrbDropZone(hot: atDockEdge, in: screen)
            }
            miniOrbOrigin = visualOrigin
            panel.setFrameOrigin(CGPoint(x: visualOrigin.x - bleed, y: visualOrigin.y - bleed))
            syncCalloutPanelFrame(for: panel.frame)
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: ended)
            return
        }
        guard presentationMode == .floating else { return }
        finishTransition()
        let now = CACurrentMediaTime()
        let dt = now - lastDragTime
        if dt > 0.08 {
            dragVelocity = .zero
        } else if dt > 0.001 && !ended {
            let smoothing = 1 - exp(-dt / 0.08)
            dragVelocity.x += (deltaScreen.x / dt - dragVelocity.x) * smoothing
            dragVelocity.y += (deltaScreen.y / dt - dragVelocity.y) * smoothing
        }
        lastDragTime = ended ? 0 : now
        let bounds = nativeLockSpaceActive ? screen.frame : screen.visibleFrame
        var frame = panel.frame.offsetBy(dx: deltaScreen.x, dy: deltaScreen.y)
        let docking = OPDKeyboardGeometry.inDockingRegion(frame, screen: screen.frame)
        if ended {
            if !cancelled && docking {
                keyboardViewDidRequestPinchMorph(shrink: false)
                return
            }
            if !cancelled {
                frame.origin.x = OPDKeyboardGeometry.projected(frame.minX, velocity: dragVelocity.x)
                frame.origin.y = OPDKeyboardGeometry.projected(frame.minY, velocity: dragVelocity.y)
            }
            floatingOrigin = OPDKeyboardGeometry.floatingFrame(frame, in: bounds, snap: true).origin
            relayoutPanel(animated: true)
            return
        }
        // Track against the physical bottom edge even when the macOS Dock reserves space.
        let dragBounds = CGRect(x: bounds.minX, y: screen.frame.minY, width: bounds.width,
                                height: bounds.maxY - screen.frame.minY)
        frame = OPDKeyboardGeometry.floatingFrame(frame, in: dragBounds, snap: false)
        floatingOrigin = frame.origin
        panel.setFrameOrigin(CGPoint(x: frame.minX.rounded(), y: frame.minY.rounded()))
        syncCalloutPanelFrame(for: panel.frame)
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: false)
    }

    private func showNonActivatingPopover<V: View>(rootView: V, size: NSSize, anchorRectInScreen: NSRect) {
        dismissPopover()
        // Inside the lock screen space a regular panel is invisible: host the
        // popover in an AXVWindow attached to the same private space.
        let lockHosted = nativeLockSpaceActive && lockSpace != nil
        let p: NSWindow
        if lockHosted {
            // Inside the lock screen space a regular panel is invisible; never fall
            // back to one, or the popover would be silently unreachable.
            guard let lockSpace,
                  let lw = lockSpace.makeWindow(withContentRect: NSRect(origin: .zero, size: size)) else {
                opdKbdPerfLog("[kbd-lock-space] popover window unavailable")
                return
            }
            p = lw
        } else {
            p = OPDNonActivatingPanel(
                contentRect: NSRect(origin: .zero, size: size),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
        }
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = false
        p.appearance = NSAppearance(named: effectiveDark ? .darkAqua : .aqua)
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue + (lockHosted ? 2 : 1))
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        let host = NSHostingView(rootView: rootView)
        host.sizingOptions = []
        host.frame = NSRect(origin: .zero, size: size)
        p.contentView = host

        let scr = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0) ?? NSScreen.main ?? NSScreen.screens.first
        let sf = scr?.frame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let x = min(max(anchorRectInScreen.midX - size.width * 0.5, sf.minX + 6), sf.maxX - size.width - 6)
        let y = min(anchorRectInScreen.maxY + 4, sf.maxY - size.height - 28)
        p.setFrame(NSRect(x: round(x), y: round(y), width: size.width, height: size.height), display: true)
        if lockHosted, let lockSpace {
            guard lockSpace.opdAttachPanel(p) else {
                opdKbdPerfLog("[kbd-lock-space] popover attach failed")
                p.orderOut(nil)
                return
            }
            popoverLockAttached = true
        } else {
            popoverLockAttached = false
        }
        p.orderFrontRegardless()
        popoverPanel = p
        if popoverLockAttached {
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
        }

        popoverGlobalMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, let pop = self.popoverPanel else { return }
                if !pop.frame.contains(NSEvent.mouseLocation) {
                    self.dismissPopover()
                }
            }
        }
    }

    func dismissPopover() {
        if let m = popoverGlobalMonitor {
            NSEvent.removeMonitor(m)
            popoverGlobalMonitor = nil
        }
        if let p = popoverPanel {
            let wasLockAttached = popoverLockAttached
            if popoverLockAttached {
                lockSpace?.opdDetachPanel(p)
                popoverLockAttached = false
            }
            p.orderOut(nil)
            if wasLockAttached {
                syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
            }
        }
        popoverPanel = nil
    }

    // -------------------------------------------------------------------------
    // Floating Edge Trigger Capsule (Zero-TCC Manual Trigger above SecurityAgent)
    // Auto-hides while the keyboard panel itself is visible so it never overlaps keys.
    // -------------------------------------------------------------------------
    private func updateEdgeCapsuleVisibility() {
        // The capsule panel cannot render above the lock screen: order it out
        // here and never create or re-front it while lock-hosted.
        if !showEdgeCapsule || isVisible || nativeLockSpaceActive {
            edgeCapsulePanel?.orderOut(nil)
            syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
            return
        }
        if edgeCapsulePanel == nil {
            let rect = NSRect(x: 0, y: 0, width: 48, height: 48)
            let p = OPDNonActivatingPanel(
                contentRect: rect,
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false
            p.isFloatingPanel = true
            p.hidesOnDeactivate = false
            p.canBecomeVisibleWithoutLogin = true
            p.level = NSWindow.Level(rawValue: Self.keyboardBaseLevel.rawValue + 1)
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]

            let host = NSHostingView(rootView: OPDEdgeCapsuleView(isKeyboardVisible: isVisible, isDark: effectiveDark))
            host.sizingOptions = []
            host.frame = rect
            let drag = OPDEdgeCapsuleDragView(frame: rect)
            drag.addSubview(host)
            drag.onTap = { [weak self] in
                self?.toggle()
            }
            drag.onDragDelta = { [weak self] delta, ended in
                guard let self, let cp = self.edgeCapsulePanel else { return }
                let sf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
                var o = cp.frame.origin
                o.x = min(max(o.x + delta.x, sf.minX + 4), sf.maxX - cp.frame.width - 4)
                o.y = min(max(o.y + delta.y, sf.minY + 4), sf.maxY - cp.frame.height - 4)
                if ended {
                    // Snap gently to nearest left/right screen edge and remember position
                    o.x = (o.x + cp.frame.width * 0.5 < sf.midX) ? (sf.minX + 6) : (sf.maxX - cp.frame.width - 6)
                    self.customCapsuleOrigin = NSPoint(x: round(o.x), y: round(o.y))
                }
                cp.setFrameOrigin(NSPoint(x: round(o.x), y: round(o.y)))
                if ended {
                    self.syncDirectTouchRectToKernel(panelFrame: self.panel.frame, force: true)
                }
            }
            p.contentView = drag
            edgeCapsuleHost = host
            edgeCapsulePanel = p
            repositionEdgeCapsule()
        }
        updateEdgeCapsuleAppearance()
        edgeCapsulePanel?.orderFrontRegardless()
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func repositionEdgeCapsule() {
        guard let cp = edgeCapsulePanel else { return }
        let vf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let origin = customCapsuleOrigin ?? NSPoint(x: round(vf.maxX - cp.frame.width - 6), y: round(vf.minY + 96))
        let clampedX = min(max(origin.x, vf.minX + 4), vf.maxX - cp.frame.width - 4)
        let clampedY = min(max(origin.y, vf.minY + 4), vf.maxY - cp.frame.height - 4)
        cp.setFrameOrigin(NSPoint(x: round(clampedX), y: round(clampedY)))
        syncDirectTouchRectToKernel(panelFrame: panel.frame, force: true)
    }

    private func updateEdgeCapsuleAppearance() {
        // The desktop edge capsule is a plain panel: invisible above the lock
        // screen, and its tap would route through the desktop toggle. Never
        // summon it while the keyboard is hosted in the lock space.
        if !showEdgeCapsule || isVisible || nativeLockSpaceActive {
            edgeCapsulePanel?.orderOut(nil)
            return
        }
        edgeCapsulePanel?.appearance = NSAppearance(named: effectiveDark ? .darkAqua : .aqua)
        edgeCapsulePanel?.alphaValue = 0.72
        edgeCapsuleHost?.rootView = OPDEdgeCapsuleView(isKeyboardVisible: isVisible, isDark: effectiveDark)
        if edgeCapsulePanel?.isVisible == false {
            edgeCapsulePanel?.orderFrontRegardless()
        }
    }
}
