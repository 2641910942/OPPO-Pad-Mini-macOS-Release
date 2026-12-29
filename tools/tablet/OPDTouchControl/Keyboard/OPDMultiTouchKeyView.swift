// SPDX-License-Identifier: BSD-2-Clause-Patent
// Custom Multi-Touch NSView for OPD2515 Apple HI-Aligned Virtual Keyboard.
//
// Core architectural guarantees (Phase 0):
//   - Direct multi-touch (NSTouch allowedTouchTypes = [.direct]) + mouse fallback
//   - Driven directly by production OPDKeyStrokeStateMachine (Touch-Up + Rollover,
//     including spacebar -> zero "thec at" key swaps!)
//   - Driven directly by OPDHidStateComposer (transient quick-tap pulses NEVER
//     overwrite held 6KRO keys -> zero ghost double-typing!)
//   - Zero "emit-then-Backspace" hacks for Key Flicks or long-press variants
//   - Key Flicks: 14-18 pt, ±35°, primary glyph shifts up & fades, secondary glyph centers & enlarges
//   - Modifier 3-state (One-Shot / Double-Tap Lock / Physical Chord) + Chord Slide (e.g. Cmd -> C)
//     + subtle corner shortcut hints on C/V/X/Z/A/S when Cmd is engaged
//   - Spacebar 220 ms long-press -> 2D cursor trackpad + 2nd finger tap text selection
//   - Backspace hold acceleration (char -> word) + left-swipe batch word delete (notifies Undo highlight)
//   - Top bar is strictly external (OPDTopBarView); candidate updates cause 0 keyplane rebuilds!
//   - WCAG 2.1 >= 4.5:1 palette via OPDKeyboardPalette (3 clear visual weight tiers)
//   - 100% native SF Symbols — ZERO Emoji characters

import AppKit
import QuartzCore

struct OPDKeyCell {
    let spec: OPDKeySpec
    let frame: NSRect
}

// The transition owns only layers and two immutable glyph atlases. Its coordinates
// are flipped like the key view, independent of the panel tracking the fingers.
@MainActor
final class OPDKeyplaneTransition {
    typealias Plane = OPDMultiTouchKeyView.TransitionPlane
    typealias Key = OPDMultiTouchKeyView.TransitionKey
    let layer = CALayer()
    private struct Item {
        let small: CGRect
        let full: CGRect
        let cap: CALayer
        let primary: CALayer
        let guide: CALayer?
        let smallRadius: CGFloat
        let fullRadius: CGFloat
        let smallOnly: Bool
        let fullOnly: Bool
        let primarySize: CGSize
        let destinationOffset: CGPoint
        let destinationScale: CGFloat
    }
    private var items: [Item] = []
    private var previousRow: CGFloat = -1

    init(small: Plane, full: Plane) {
        func glyph(_ crop: CGRect, from plane: Plane) -> CALayer {
            let result = CALayer()
            result.contents = plane.atlas
            result.contentsRect = CGRect(x: crop.minX / plane.size.width, y: crop.minY / plane.size.height,
                                         width: crop.width / plane.size.width, height: crop.height / plane.size.height)
            result.bounds.size = crop.size
            return result
        }
        func normalized(_ rect: CGRect, in size: CGSize) -> CGRect {
            CGRect(x: rect.minX / size.width, y: rect.minY / size.height,
                   width: rect.width / size.width, height: rect.height / size.height)
        }
        func add(_ a: Key?, _ b: Key?, collapsed: CGRect = .zero) {
            guard let key = a ?? b else { return }
            let smallRect = a.map { normalized($0.frame, in: small.size) }
            let fullRect = b.map { normalized($0.frame, in: full.size) }
            let cap = CALayer()
            cap.name = key.id
            cap.cornerCurve = .continuous
            cap.backgroundColor = key.color
            layer.addSublayer(cap)
            let primary = glyph(a == nil ? key.frame : key.glyph, from: a == nil ? full : small)
            cap.addSublayer(primary)
            let guide = a == nil ? nil : b?.guide.map { glyph($0, from: full) }
            if let guide { cap.addSublayer(guide) }
            let offset = CGPoint(x: (b?.offset.x ?? 0) - (a?.offset.x ?? 0),
                                 y: (b?.offset.y ?? 0) - (a?.offset.y ?? 0))
            let scale = a != nil ? (b?.pointSize ?? key.pointSize) / key.pointSize : 1
            items.append(Item(small: smallRect ?? collapsed, full: fullRect ?? collapsed,
                              cap: cap, primary: primary, guide: guide,
                              smallRadius: a?.radius ?? key.radius, fullRadius: b?.radius ?? key.radius,
                              smallOnly: b == nil, fullOnly: a == nil, primarySize: primary.bounds.size,
                              destinationOffset: a == nil || b == nil ? .zero : offset, destinationScale: scale))
        }
        // Match keys in the same row and in the same order. Extra controls
        // collapse into the gap between their neighbours, never on top of them.
        func rows(_ plane: Plane) -> [[Key]] {
            Dictionary(grouping: plane.keys.filter { $0.color != nil }, by: { $0.frame.minY })
                .sorted { $0.key < $1.key }.map { $0.value.sorted { $0.frame.minX < $1.frame.minX } }
        }
        let smallRows = rows(small)
        let fullRows = rows(full)
        func gap(_ row: [Key], at index: Int, size: CGSize) -> CGRect {
            let left = index > 0 ? row[index - 1].frame.maxX : 0
            let right = index < row.count ? row[index].frame.minX : size.width
            let frame = CGRect(x: (left + right) / 2, y: row[0].frame.minY, width: 0, height: row[0].frame.height)
            return normalized(frame, in: size)
        }
        let count = max(smallRows.count, fullRows.count)
        for index in 0..<count {
            let smallIndex = index + smallRows.count - count
            let fullIndex = index + fullRows.count - count
            if smallIndex < 0 {
                for key in fullRows[fullIndex] { add(nil, key) }
                continue
            }
            if fullIndex < 0 {
                for key in smallRows[smallIndex] { add(key, nil) }
                continue
            }
            let a = smallRows[smallIndex]
            let b = fullRows[fullIndex]
            var i = 0
            for (j, key) in b.enumerated() {
                guard let match = a[i...].firstIndex(where: { $0.id == key.id }) else {
                    add(nil, key, collapsed: gap(a, at: i, size: small.size))
                    continue
                }
                for extra in a[i..<match] {
                    add(extra, nil, collapsed: gap(b, at: j, size: full.size))
                }
                add(a[match], key)
                i = match + 1
            }
            for extra in a[i...] { add(extra, nil, collapsed: gap(b, at: b.count, size: full.size)) }
        }
        for key in small.keys where key.color == nil {
            add(key, nil, collapsed: normalized(key.frame, in: small.size))
        }
    }

    func update(size: CGSize, progress: CGFloat) {
        let row = OPDKeyboardGeometry.rowProgress(progress)
        let guideAlpha = Float(max(0, 1.5 * row - 0.5))
        let rowChanged = previousRow != row
        previousRow = row
        layer.bounds.size = size
        for item in items {
            let a = item.small
            let b = item.full
            let opacity = item.smallOnly ? 1 - row : (item.fullOnly ? row : 1)
            if rowChanged && (item.smallOnly || item.fullOnly) { item.cap.opacity = Float(opacity) }
            guard opacity > 0 else { continue }
            let width = (a.width + (b.width - a.width) * row) * size.width
            let height = (a.height + (b.height - a.height) * row) * size.height
            let x = (a.midX + (b.midX - a.midX) * row) * size.width
            let y = (a.midY + (b.midY - a.midY) * row) * size.height
            item.cap.bounds.size = CGSize(width: width, height: height)
            item.cap.position = CGPoint(x: x, y: y)
            if rowChanged {
                item.cap.cornerRadius = min(width / 2, item.smallRadius + (item.fullRadius - item.smallRadius) * row)
            }
            let glyph = item.primary
            glyph.position = CGPoint(x: width / 2 + item.destinationOffset.x * row,
                                     y: height / 2 + item.destinationOffset.y * row)
            if item.smallOnly || item.fullOnly || rowChanged {
                let scale = item.smallOnly || item.fullOnly
                    ? min(1, width / item.primarySize.width, height / item.primarySize.height)
                    : 1 + row * (item.destinationScale - 1)
                glyph.transform = CATransform3DMakeScale(scale, scale, 1)
            }
            if let guide = item.guide {
                if guideAlpha > 0 { guide.position = CGPoint(x: width / 2, y: height * 0.205) }
                if rowChanged { guide.opacity = guideAlpha }
            }
        }
    }
}

@MainActor
protocol OPDKeyboardViewDelegate: AnyObject {
    func keyboardViewDidRequestDismiss()
    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestGlobeTap()
    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestEmoji()
    func keyboardViewDidRequestDictation()
    func keyboardViewDidRequestPinchMorph(shrink: Bool)
    func keyboardViewDidPinch(scale: CGFloat, center: CGPoint, ended: Bool, cancelled: Bool)
    func keyboardViewDidUpdateTypedContext(_ text: String)
    func keyboardViewDidBulkDelete()
    func keyboardViewDidTypeUnicodeText(_ text: String)
    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, anchorRectInScreen: NSRect)
    func keyboardViewDidHideVariants()
    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect)
    func keyboardViewDidHideCallout()
    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool, cancelled: Bool)
    func keyboardViewDidRequestDPadToggle()
    func keyboardViewDidRequestCycleBarEdge()
    func keyboardViewDidRequestExpandKeyboard()
    func keyboardViewDidToggleBarPin()
    func keyboardViewDidSetBarMiniOrb(_ mini: Bool)
    func keyboardViewDidRequestComboDeck(anchorRectInScreen: NSRect)
}

// Shortcut bar additions: default no-ops so existing delegates keep compiling.
@MainActor
extension OPDKeyboardViewDelegate {
    func keyboardViewDidRequestDPadToggle() {}
    func keyboardViewDidRequestCycleBarEdge() {}
    func keyboardViewDidRequestExpandKeyboard() {}
    func keyboardViewDidToggleBarPin() {}
    func keyboardViewDidSetBarMiniOrb(_ mini: Bool) {}
    func keyboardViewDidRequestComboDeck(anchorRectInScreen: NSRect) {}
}

@MainActor
private final class OPDDirectTouchGestureRecognizer: NSGestureRecognizer {
    weak var keyView: OPDMultiTouchKeyView?

    init(keyView: OPDMultiTouchKeyView) {
        self.keyView = keyView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func touchesBegan(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .began)
        if state == .possible { state = .began }
        else if state == .began || state == .changed { state = .changed }
    }

    override func touchesMoved(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .moved)
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .ended)
        if keyView?.hasActiveDirectContacts == false { state = .ended }
    }

    override func touchesCancelled(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .cancelled)
        if keyView?.hasActiveDirectContacts == false { state = .cancelled }
    }
}

@MainActor
final class OPDMultiTouchKeyView: NSView {
    weak var delegate: OPDKeyboardViewDelegate?
    weak var bridge: OPDTouchBridge?

    // Telemetry counters for automated Gate C tests:
    //   - keyplaneRebuildCount: candidate updates & keypresses MUST cause 0 keyplane rebuilds!
    //   - fullViewDrawCount: wantsUpdateLayer=true -> 0 full-view NSView draw(_:) backing-store uploads!
    //   - highlightLayerUpdateCount: lightweight CALayer press highlight updates
    private(set) var keyplaneRebuildCount: Int = 0
    private(set) var fullViewDrawCount: Int = 0
    private(set) var highlightLayerUpdateCount: Int = 0

    // Pure GPU sublayer hierarchy (zero full-view CABackingStore upload per keypress!)
    // Implicit actions disabled permanently on sublayers so rapid taps coalesce cleanly
    // into the RunLoop's single vsync-aligned CA commit (zero synchronous per-tap commits!).
    private static let noImplicitActions: [String: CAAction] = [
        "position": NSNull(),
        "bounds": NSNull(),
        "contents": NSNull(),
        "contentsScale": NSNull(),
        "contentsRect": NSNull(),
        "backgroundColor": NSNull(),
        "cornerRadius": NSNull(),
        "hidden": NSNull(),
        "opacity": NSNull(),
        "path": NSNull(),
    ]
    private static let nativeBgraBitmapInfo: UInt32 =
        CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue

    // Each face crops the same glyph atlas. A pressed glyph replaces that crop,
    // leaving exactly one translucent keycap between the label and the live material.
    private var highlightLayers: [String: CALayer] = [:]
    private var activeHighlights = Set<String>()
    private var displayedAtlas: CGImage?
    private let grabberLayer = CALayer()
    private let barSeparatorLayer: CALayer = {
        let l = CALayer()
        l.actions = noImplicitActions
        l.isHidden = true
        l.cornerRadius = 0.5
        return l
    }()
    private var barSeparatorRect: NSRect = .zero
    private let cursorHudLayer: CALayer = {
        let l = CALayer()
        l.actions = noImplicitActions
        l.isHidden = true
        l.contentsGravity = .resize
        return l
    }()
    private let quickPathLayer: CAShapeLayer = {
        let l = CAShapeLayer()
        l.actions = noImplicitActions
        l.isHidden = true
        l.fillColor = nil
        l.strokeColor = CGColor(srgbRed: 0.04, green: 0.48, blue: 0.96, alpha: 0.65)
        l.lineWidth = 6.0
        l.lineCap = .round
        l.lineJoin = .round
        return l
    }()
    private var pressedKeyImageCache: [String: CGImage] = [:]
    private var cursorHudImageCache: [String: CGImage] = [:]
    private(set) var cursorHudCacheMissCount: Int = 0
    private(set) var quickPathLayerUpdateCount: Int = 0

    // Pre-rendered static Retina keyplane bitmap cache (keeps dimmed + normal variants warm)
    private final class AtlasCache {
        var images: [String: CGImage] = [:]
    }
    private var atlasCache = AtlasCache()
    private var endpointScale: CGFloat?
    private var cachedKeyplaneImage: CGImage?
    private var cachedKeyplaneSig: String = ""

    private func invalidateKeyplaneCache() {
        atlasCache.images.removeAll(keepingCapacity: true)
        cachedKeyplaneImage = nil
        cachedKeyplaneSig = ""
        pressedKeyImageCache.removeAll(keepingCapacity: true)
        cursorHudImageCache.removeAll(keepingCapacity: true)
    }

    private func ensureSublayersAttached() {
        guard let root = layer else { return }
        if grabberLayer.superlayer !== root {
            grabberLayer.actions = Self.noImplicitActions
            root.addSublayer(grabberLayer)
            root.addSublayer(barSeparatorLayer)
            root.addSublayer(cursorHudLayer)
            root.addSublayer(quickPathLayer)
        }
    }

    private func currentKeyplaneCacheSignature(shiftEngaged: Bool, cmdEngaged: Bool) -> String {
        let scale = window?.backingScaleFactor ?? endpointScale ?? 2.0
        var modSig = 0
        for (bit, st) in modifierTracker.states { modSig ^= (Int(bit) &* 17 &+ st.rawValue) }
        return "\(Int(bounds.width))x\(Int(bounds.height))@\(Int(scale * 10))|\(isDarkAppearance ? 1 : 0)|\(currentLayer.rawValue)|\(shiftEngaged ? 1 : 0)|\(cmdEngaged ? 1 : 0)|\(isCapsLockOn ? 1 : 0)|\(isChineseActive ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(isShortcutBar ? 1 : 0)|\(isBarMiniOrb ? 1 : 0)|\(barEdge.rawValue)|\(barSpecialKey.rawValue)|\(barSwapOrbs ? 1 : 0)|\(barSingleKeyIDs.joined(separator: ","))|\(barComboKeyIDs.joined(separator: ","))|\(isDPadExpanded ? 1 : 0)|\(isBarPinned ? 1 : 0)|\(isSplitLayout ? 1 : 0)|\(isPortrait ? 1 : 0)|\(landscapeStyle.rawValue)|\(inputContextKind.rawValue)|\(currentSourceName)|\(cells.count)|\(modSig)|\(cursorTrackpadActive ? 1 : 0)"
    }

    private func ensureStaticKeyplaneCache(shiftEngaged: Bool, cmdEngaged: Bool) -> CGImage? {
        guard bounds.width > 4, bounds.height > 4 else { return nil }
        let sig = currentKeyplaneCacheSignature(shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged)
        if sig == cachedKeyplaneSig, let img = cachedKeyplaneImage {
            return img
        }
        if let hit = atlasCache.images[sig] {
            cachedKeyplaneImage = hit
            cachedKeyplaneSig = sig
            return hit
        }
        keyplaneRebuildCount &+= 1
        let scale = max(1.0, window?.backingScaleFactor ?? endpointScale ?? 2.0)
        let pxW = max(1, Int(round(bounds.width * scale)))
        let pxH = max(1, Int(round(bounds.height * scale)))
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
        ctx.translateBy(x: 0, y: bounds.height)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)

        for cell in cells {
            drawKeyCell(cell, isPressed: false, isFlicking: false, shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged, in: ctx)
        }
        drawGrabberIfNeeded()
        NSGraphicsContext.restoreGraphicsState()

        let img = ctx.makeImage()
        if let img {
            if atlasCache.images.count >= 4 {
                atlasCache.images.removeAll(keepingCapacity: true)
            }
            atlasCache.images[sig] = img
        }
        cachedKeyplaneImage = img
        cachedKeyplaneSig = sig
        return img
    }

    private func drawGrabberIfNeeded() {
        guard isCompactFloating && !grabberRect.isEmpty else { return }
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: true)
        let pill = NSRect(x: grabberRect.midX - 23, y: grabberRect.midY - 11.5, width: 46, height: 23)
        nsColor(pal.primaryFg).withAlphaComponent(isDarkAppearance ? 0.10 : 0.06).setFill()
        NSBezierPath(roundedRect: pill, xRadius: 11.5, yRadius: 11.5).fill()
        nsColor(pal.grabberFill).setFill()
        for offset in [-11.5, 0, 11.5] {
            NSBezierPath(ovalIn: NSRect(x: pill.midX + offset - 3.5, y: pill.midY - 3.5, width: 7, height: 7)).fill()
        }
    }

    // MARK: - Configuration Properties

    var isDarkAppearance: Bool = true {
        didSet {
            if oldValue != isDarkAppearance {
                symbolCache.removeAll(keepingCapacity: true)
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    var isCompactFloating: Bool = false { didSet { if oldValue != isCompactFloating { rebuildLayout() } } }
    var isSplitLayout: Bool = false { didSet { if oldValue != isSplitLayout { rebuildLayout() } } }
    /// Shortcut bar keyplane: one row of keycaps, plus the D-pad rows above it when expanded.
    var isShortcutBar: Bool = false { didSet { if oldValue != isShortcutBar { rebuildLayout() } } }
    var isBarMiniOrb: Bool = false { didSet { if oldValue != isBarMiniOrb { rebuildLayout() } } }
    var barEdge: OPDBarEdge = .bottom { didSet { if oldValue != barEdge { rebuildLayout() } } }
    var barSingleKeyIDs: [String] = OPDBarKeyPreset.defaultSingleIDs { didSet { if oldValue != barSingleKeyIDs { rebuildLayout() } } }
    var barComboKeyIDs: [String] = OPDBarKeyPreset.defaultComboIDs { didSet { if oldValue != barComboKeyIDs { rebuildLayout() } } }
    var barSpecialKey: OPDBarSpecialKey = .rightCmd {
        didSet {
            if oldValue != barSpecialKey {
                fnHoldUsage = UInt8(truncatingIfNeeded: barSpecialKey.rawValue)
                rebuildLayout()
            }
        }
    }
    var barSwapOrbs: Bool = false { didSet { if oldValue != barSwapOrbs { rebuildLayout() } } }
    var isDPadExpanded: Bool = false { didSet { if oldValue != isDPadExpanded { rebuildLayout() } } }
    var isBarPinned: Bool = false {
        didSet {
            if oldValue != isBarPinned {
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    /// Key sent by the left-island Cmd/FN key (USB HID usage; 0x80 = Right Command modifier).
    var fnHoldUsage: UInt8 = 0x80
    var rightWingCovered = false {
        didSet { if oldValue != rightWingCovered { updateWingMask() } }
    }

    private func updateWingMask() {
        guard isSplitLayout else { layer?.mask = nil; return }
        let wings = OPDKeyboardGeometry.wings(in: bounds)
        let path = CGMutablePath()
        path.addRect(wings.left)
        if !rightWingCovered { path.addRect(wings.right) }
        let mask = CAShapeLayer()
        mask.frame = bounds
        mask.path = path
        layer?.mask = mask
    }
    var isPortrait: Bool = true { didSet { if oldValue != isPortrait { rebuildLayout() } } }
    var landscapeStyle: OPDLandscapeLayoutStyle = .comfort { didSet { if oldValue != landscapeStyle { rebuildLayout() } } }
    var inputContextKind: OPDInputContextKind = .normal {
        didSet {
            if oldValue != inputContextKind {
                syncEngineFlags()
                rebuildLayout()
            }
        }
    }
    /// Default OFF per HI spec — opt-in only!
    var quickPathEnabled: Bool = false
    /// Default OFF per HI spec — pure geometric accuracy until opt-in!
    var enableDynamicHitBias: Bool = false {
        didSet { stateMachine.config.enableDynamicHitBias = enableDynamicHitBias }
    }
    var enableDoubleSpacePeriod: Bool = true {
        didSet { stateMachine.config.enableDoubleSpacePeriod = enableDoubleSpacePeriod }
    }
    var enableAutoCapitalize: Bool = true {
        didSet { stateMachine.config.enableAutoCapitalize = enableAutoCapitalize }
    }
    var keySoundEnabled: Bool = true { didSet { soundEngine.enabled = keySoundEnabled } }
    var currentLayer: OPDKeyboardLayer = .letters {
        didSet {
            if oldValue != currentLayer {
                stateMachine.setLayerIsNonLetters(currentLayer != .letters)
                rebuildLayout()
            }
        }
    }
    var isChineseActive: Bool = false {
        didSet {
            if oldValue != isChineseActive {
                syncEngineFlags()
                if isChineseActive {
                    // Never carry an English auto-cap one-shot Shift into Chinese pinyin composing
                    // (otherwise typing 'n' sends Shift+N and bypasses IME composition -> "Nihao").
                    _ = modifierTracker.consumeOneShots()
                    stateMachine.clearContext()
                    invalidateKeyplaneCache()
                }
                rebuildLayout()
            }
        }
    }
    var currentSourceName: String = "English" {
        didSet {
            if oldValue != currentSourceName {
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    var isCapsLockOn: Bool {
        get { stateMachine.capsLockEngaged }
        set {
            guard newValue != stateMachine.capsLockEngaged else { return }
            stateMachine.capsLockEngaged = newValue
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }
    var onKeySent: (() -> Void)?
    var onCapsLockRelease: (() -> Void)?
    var composeInline: ((OPDEngineAction) -> Bool)?
    var onJapaneseMode: ((Bool) -> Void)?
    var systemKeymap: OPDSystemKeymap? {
        didSet {
            guard oldValue != systemKeymap else { return }
            invalidateKeyplaneCache()
            clearTypedContext()
            smallKana = false
            if currentLayer != .letters { currentLayer = .letters } else { rebuildLayout() }
        }
    }
    var japaneseMode: OPDJapaneseMode = .none {
        didSet {
            guard oldValue != japaneseMode else { return }
            invalidateKeyplaneCache()
            smallKana = false
            lastKana = nil
            if currentLayer != .letters { currentLayer = .letters } else { rebuildLayout() }
        }
    }
    private var smallKana = false {
        didSet { if oldValue != smallKana { invalidateKeyplaneCache() } }
    }
    private var lastKana: String?
    private var kanaPlane: Bool {
        japaneseMode.isKana && currentLayer == .letters && inputContextKind != .password &&
            systemKeymap?.strokes["あ"] != nil
    }

    var usesSystemIME = false {
        didSet {
            guard oldValue != usesSystemIME else { return }
            syncEngineFlags()
            clearOneShotModifiers()
            stateMachine.clearContext()
        }
    }
    var debugTouchLogging: Bool = false

    private func syncEngineFlags() {
        stateMachine.isChineseActive = isChineseActive || usesSystemIME
        stateMachine.isTerminalOrCode = (inputContextKind == .terminal)
        stateMachine.isPasswordField = (inputContextKind == .password)
        stateMachine.contextAllowsAutoCap = (inputContextKind == .normal || inputContextKind == .messaging)
    }

    // MARK: - Core Engines

    private let stateMachine = OPDKeyStrokeStateMachine(config: OPDEngineConfig(enableDynamicHitBias: false))
    private var modifierTracker = OPDModifierTracker()
    private var hidComposer = OPDHidStateComposer()
    private let soundEngine = OPDKeySoundEngine()
    private var lastSentReport: OPDHidReport = .empty

    // Proper value-equality key for NSTouch.identity
    private struct TouchContactID: Hashable, @unchecked Sendable {
        let key: AnyHashable

        init(touch: NSTouch) {
            if let obj = touch.identity as? NSObject {
                self.key = AnyHashable(obj)
            } else {
                self.key = AnyHashable(ObjectIdentifier(touch.identity as AnyObject))
            }
        }

        init(mouseToken: NSObject) {
            self.key = AnyHashable(mouseToken)
        }

        init(syntheticID: Int) {
            self.key = AnyHashable("synth:\(syntheticID)")
        }
    }

    var isQuickPathTrailVisible: Bool { !quickPathLayer.isHidden && quickPathLayer.path != nil }
    var quickPathTrailGeometryFlipped: Bool { quickPathLayer.isGeometryFlipped }
    var quickPathTrailBoundingBox: CGRect { quickPathLayer.path?.boundingBoxOfPath ?? .zero }
    var isCursorHudVisible: Bool { !cursorHudLayer.isHidden && cursorHudLayer.contents != nil }
    var activeChordSlideTargetID: String? { contacts.values.compactMap { $0.chordSlideTargetID }.first }
    var lastCursorStepsEmitted: Int { cursorStepsEmitted }

    func injectSyntheticTouchDown(id: Int, point: NSPoint, source: String = "synth") {
        handleContactDown(id: TouchContactID(syntheticID: id), at: point, source: source)
    }

    func injectSyntheticTouchMove(id: Int, point: NSPoint) {
        handleContactMove(id: TouchContactID(syntheticID: id), to: point)
    }

    func injectSyntheticTouchUp(id: Int, cancelled: Bool = false, point: NSPoint? = nil) {
        let tid = TouchContactID(syntheticID: id)
        routeContactEnd(id: tid, at: point ?? contacts[tid]?.currentPoint, cancelled: cancelled)
    }

    private(set) var cells: [OPDKeyCell] = []
    private var cellByID: [String: OPDKeyCell] = [:]
    private var engineKeyRects: [OPDEngineKeyRect] = []
    private(set) var grabberRect: NSRect = .zero

    private struct ActiveContact {
        let numericID: Int
        var keyID: String
        var spec: OPDKeySpec
        var cellFrame: NSRect
        let startPoint: NSPoint
        var currentPoint: NSPoint
        let downTime: CFTimeInterval
        var heldHidUsage: UInt8
        var heldModBit: UInt8
        var usedModifierAsChord: Bool
        var chordSlideTargetID: String?
        var isPreviewingFlick: Bool
        var didFlick: Bool
        var isCursorDrag: Bool
        var cursorAnchor: NSPoint
        var cursorLastMoveTime: CFTimeInterval
        var cursorAccumX: CGFloat
        var cursorAccumY: CGFloat
        var isShowingVariants: Bool
        var variantIndex: Int
        var kanaChoice: String?
        var didBulkSwipeDelete: Bool
        var longPressWork: DispatchWorkItem?
        var repeatTimer: Timer?
    }

    private var contacts: [TouchContactID: ActiveContact] = [:]
    private var nextNumericTouchID: Int = 1
    private let mouseContactToken = NSObject()
    private var lastDirectTouchTime: CFTimeInterval = 0
    private var lastDirectGRTime: CFTimeInterval = 0
    private var lastCharCommitTime: CFTimeInterval = 0
    private var isDraggingGrabber: Bool = false
    private var grabberLastScreenPt: NSPoint = .zero

    // 2D Cursor Trackpad state
    private(set) var cursorTrackpadActive: Bool = false
    private var cursorSelectingText: Bool = false
    private var cursorSelectFingerID: TouchContactID?
    private var cursorLastDir: UInt8 = 0
    private var cursorStepsEmitted: Int = 0

    // Opt-in QuickPath state
    private var quickPathPoints: [CGPoint] = []
    private var quickPathContactID: TouchContactID?
    private var quickPathVisitedKeys: Set<String> = []
    private var quickPathActive: Bool = false
    private struct PinchPair {
        let first: TouchContactID
        let second: TouchContactID
        let distance: CGFloat
        let secondDown: CGPoint
        var firstPoint: CGPoint
        var secondPoint: CGPoint
        var tracking = false

        var scale: CGFloat {
            hypot(firstPoint.x - secondPoint.x, firstPoint.y - secondPoint.y) / distance
        }

        var center: CGPoint {
            CGPoint(x: (firstPoint.x + secondPoint.x) / 2, y: (firstPoint.y + secondPoint.y) / 2)
        }
    }

    private var pinchPair: PinchPair?
    private var suppressedContacts = Set<TouchContactID>()
    private var grabberTouch: TouchContactID?
    private var grabberDownPoint = CGPoint.zero
    private var grabberMenuWork: DispatchWorkItem?
    private var didDragGrabber = false
    private var didOpenGrabberMenu = false
    private var miniOrbDownScreenPt = CGPoint.zero
    private var miniOrbLastScreenPt = CGPoint.zero
    private var miniOrbDownTime: CFTimeInterval = 0
    private var didDragMiniOrb = false
    private var isSpecialKeyActive = false
    private var recentlyEndedDirectIDs: [TouchContactID: CFTimeInterval] = [:]

    /// True shortly after the user committed a key on this virtual keyboard (guards against
    /// spurious mid-typing auto-hide when WebKit/AX transiently returns non-editable).
    var isTypingRecently: Bool {
        (CACurrentMediaTime() - lastCharCommitTime) < 0.45 || !contacts.isEmpty
    }

    // 0 ms press highlight + 68 ms smooth visual hold
    private static let minVisualHoldSec: CFTimeInterval = 0.068
    private var visualHoldUntil: [String: CFTimeInterval] = [:]
    private var visualHoldFrames: [String: NSRect] = [:]
    private var visualHoldCleanupWork: DispatchWorkItem?

    private var activeCalloutKeyID: String?
    private var calloutHideWork: DispatchWorkItem?

    // Strictly serialized pulse + callback queue (zero Backspace/Unicode race!)
    private struct QueuedTap {
        let mods: UInt8
        let usage: UInt8
        let isCursorStep: Bool
        let completion: (() -> Void)?
    }
    private var quickTapQueue: [QueuedTap] = []
    private var quickTapDraining: Bool = false

    private var watchdogHeartbeatTimer: Timer?
    private var symbolCache: [String: NSImage] = [:]

    override var isFlipped: Bool { true }
    override var wantsUpdateLayer: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layerContentsRedrawPolicy = .onSetNeedsDisplay
        layer?.backgroundColor = NSColor.clear.cgColor
        ensureSublayersAttached()
        allowedTouchTypes = [.direct]
        wantsRestingTouches = false
        addGestureRecognizer(OPDDirectTouchGestureRecognizer(keyView: self))
        let pinch = NSMagnificationGestureRecognizer(target: self, action: #selector(handlePinchGesture(_:)))
        addGestureRecognizer(pinch)
        stateMachine.config.flickCommitDyPt = 30
        stateMachine.config.flickPreviewDyPt = 12
        syncEngineFlags()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    @objc private func handlePinchGesture(_ gr: NSMagnificationGestureRecognizer) {
        guard contacts.isEmpty, pinchPair == nil, !isDraggingGrabber, !cursorTrackpadActive,
              inputContextKind != .password else { return }
        let cancelled = gr.state == .cancelled || gr.state == .failed
        delegate?.keyboardViewDidPinch(scale: 1 + gr.magnification, center: screenPoint(forLocal: gr.location(in: self)),
                                      ended: cancelled || gr.state == .ended, cancelled: cancelled)
    }

    // Hold the second key until the pair either spreads/contracts or resolves as a rollover.
    // A pinch must never send a key that would have to be erased in the host.
    private func beginPinchIfPossible(_ id: TouchContactID, at point: CGPoint, cell: OPDKeyCell) -> Bool {
        guard inputContextKind != .password, !quickPathActive, !isDraggingGrabber,
              contacts.count == 1, let (first, contact) = contacts.first, first != id,
              !contact.isShowingVariants, !contact.isPreviewingFlick,
              stateMachine.activeTouches[contact.numericID]?.committed == false,
              case .character = contact.spec.role, case .character = cell.spec.role else { return false }
        let start = contact.currentPoint
        let distance = hypot(point.x - start.x, point.y - start.y)
        guard distance >= 44 else { return false }
        contact.longPressWork?.cancel()
        pinchPair = PinchPair(first: first, second: id, distance: distance, secondDown: point,
                              firstPoint: start, secondPoint: point)
        return true
    }

    private func updatePinch(_ id: TouchContactID, at point: CGPoint) -> Bool {
        guard var pair = pinchPair, pair.first == id || pair.second == id else { return false }
        if id == pair.first { pair.firstPoint = point } else { pair.secondPoint = point }
        let travel = (pair.scale - 1) * pair.distance * (isCompactFloating ? 1 : -1)
        if !pair.tracking && travel >= 12 {
            pair.tracking = true
            pinchPair = nil
            handleContactUp(id: pair.first, cancelled: true)
            hideCalloutImmediately()
        }
        pinchPair = pair
        if pair.tracking {
            delegate?.keyboardViewDidPinch(scale: pair.scale, center: screenPoint(forLocal: pair.center),
                                          ended: false, cancelled: false)
        }
        return true
    }

    private func endPinch(_ id: TouchContactID, cancelled: Bool) -> Bool {
        guard let pair = pinchPair, pair.first == id || pair.second == id else { return false }
        pinchPair = nil
        if pair.tracking {
            suppressedContacts.insert(id == pair.first ? pair.second : pair.first)
            delegate?.keyboardViewDidPinch(scale: pair.scale, center: screenPoint(forLocal: pair.center),
                                          ended: true, cancelled: cancelled)
            return true
        }
        if cancelled {
            handleContactUp(id: pair.first, cancelled: true)
            suppressedContacts.insert(id == pair.first ? pair.second : pair.first)
            return true
        }
        handleContactDown(id: pair.second, at: pair.secondDown, source: "rollover", allowPinch: false)
        return false
    }

    private func beginGrabber(_ id: TouchContactID, point: CGPoint) {
        grabberTouch = id
        grabberDownPoint = point
        grabberLastScreenPt = point
        didDragGrabber = false
        didOpenGrabberMenu = false
        isDraggingGrabber = true
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.grabberTouch == id, !self.didDragGrabber else { return }
            self.didOpenGrabberMenu = true
            self.delegate?.keyboardViewDidRequestModeMenu(anchorRectInScreen: self.screenRect(forLocal: self.grabberRect))
        }
        grabberMenuWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)
    }

    private func moveGrabber(_ id: TouchContactID, point: CGPoint) {
        guard grabberTouch == id else { return }
        guard didDragGrabber || hypot(point.x - grabberDownPoint.x, point.y - grabberDownPoint.y) >= 7 else { return }
        grabberMenuWork?.cancel()
        didDragGrabber = true
        let delta = CGPoint(x: point.x - grabberLastScreenPt.x, y: point.y - grabberLastScreenPt.y)
        grabberLastScreenPt = point
        delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false, cancelled: false)
    }

    private func endGrabber(_ id: TouchContactID, cancelled: Bool) {
        guard grabberTouch == id else { return }
        grabberMenuWork?.cancel()
        grabberTouch = nil
        isDraggingGrabber = false
        if didDragGrabber {
            delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true, cancelled: cancelled)
        } else if !cancelled && !didOpenGrabberMenu {
            // Single tap on the floating mini keyboard's bottom grabber bar opens the layout switcher menu.
            delegate?.keyboardViewDidRequestModeMenu(anchorRectInScreen: screenRect(forLocal: grabberRect))
        }
    }

    // MARK: - Public API

    func warmUpAudioAndSymbols() {
        soundEngine.warmUp()
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        let fg = nsColor(pal.primaryFg)
        let commonSymbols = [
            "delete.left", "delete.left.fill", "capslock", "capslock.fill",
            "return", "arrow.right", "magnifyingglass", "paperplane.fill", "checkmark",
            "shift", "shift.fill", "globe", "face.smiling", "control", "option", "command",
            "arrow.left", "arrow.up", "arrow.down", "arrow.right",
            "keyboard.chevron.compact.down", "hand.draw", "arrow.right.to.line",
        ]
        for s in commonSymbols {
            _ = cachedTintedSymbol(name: s, pointSize: isCompactFloating ? 18 : 21, weight: .regular, color: fg)
        }
    }

    func resumeAudio() { soundEngine.resume() }
    func suspendAudio() { soundEngine.suspend() }

    /// Strictly serialized replacement: sends `charsToDelete` Backspaces first, waits for the
    /// final Backspace to release + 12 ms settle, THEN emits `replacement` (zero ordering race!).
    func replaceTrailingPartialWord(charsToDelete: Int, with replacement: String) {
        let n = max(0, charsToDelete)
        stateMachine.replaceTrailingContext(deleteCount: n, replacement: replacement + " ")
        let payload = replacement + " "
        if n == 0 {
            delegate?.keyboardViewDidTypeUnicodeText(payload)
            delegate?.keyboardViewDidUpdateTypedContext(stateMachine.typedBuffer)
            return
        }
        for i in 0..<n {
            let isLast = (i == n - 1)
            enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace, completion: isLast ? { [weak self] in
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.012) { [weak self] in
                    guard let self else { return }
                    self.delegate?.keyboardViewDidTypeUnicodeText(payload)
                    self.delegate?.keyboardViewDidUpdateTypedContext(self.stateMachine.typedBuffer)
                }
            } : nil)
        }
    }

    func sendComboTap(mods: UInt8, usage: UInt8) {
        enqueueQuickTap(mods: mods, usage: usage)
    }

    func clearTypedContext() {
        stateMachine.clearContext()
        lastKana = nil
    }

    func setExternalTypedContext(_ ctx: String) {
        stateMachine.setExternalContext(ctx)
    }

    var currentTypedContext: String { stateMachine.typedBuffer }

    var hasActiveDirectContacts: Bool {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        return contacts.keys.contains { $0 != mouseID } || isDraggingGrabber || pinchPair != nil || !suppressedContacts.isEmpty
    }

    func resetAllInputState(sendClear: Bool) {
        for (_, c) in contacts {
            c.longPressWork?.cancel()
            c.repeatTimer?.invalidate()
        }
        contacts.removeAll()
        isSpecialKeyActive = false
        didDragMiniOrb = false
        lastKana = nil
        smallKana = false
        stateMachine.reset()
        visualHoldUntil.removeAll()
        visualHoldFrames.removeAll()
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        quickTapQueue.removeAll()
        quickTapDraining = false
        stopHeartbeat()
        cursorTrackpadActive = false
        cursorSelectingText = false
        cursorSelectFingerID = nil
        cursorLastDir = 0
        cursorStepsEmitted = 0
        quickPathActive = false
        quickPathPoints.removeAll(keepingCapacity: true)
        quickPathVisitedKeys.removeAll(keepingCapacity: true)
        quickPathContactID = nil
        isDraggingGrabber = false
        grabberMenuWork?.cancel()
        grabberMenuWork = nil
        grabberTouch = nil
        pinchPair = nil
        suppressedContacts.removeAll()
        recentlyEndedDirectIDs.removeAll(keepingCapacity: true)
        delegate?.keyboardViewDidHideCallout()
        delegate?.keyboardViewDidHideVariants()
        modifierTracker.clearAll()
        hidComposer.clearAll()
        lastSentReport = .empty
        if sendClear {
            bridge?.clearAllKeys()
        }
        invalidateKeyplaneCache()
        needsDisplay = true
    }

    // MARK: - Layout

    override func setFrameSize(_ newSize: NSSize) {
        let oldSize = frame.size
        super.setFrameSize(newSize)
        if cells.isEmpty || abs(newSize.width - oldSize.width) > 0.25 || abs(newSize.height - oldSize.height) > 0.25 {
            rebuildLayout()
        }
    }

    func rebuildLayout() {
        cells.removeAll(keepingCapacity: true)
        cellByID.removeAll(keepingCapacity: true)
        updateWingMask()
        let b = bounds
        guard b.width > 40, b.height > 40 else { return }

        let scale = min(1, b.width / (isCompactFloating ? 334 : 756))
        let grabberH: CGFloat = isCompactFloating ? min(78, b.height * 0.28) : 0
        if isShortcutBar {
            layoutShortcutBar(in: b)
        } else {
            let padX: CGFloat = (isCompactFloating ? 11 : 6) * scale
            let padTop: CGFloat = isCompactFloating ? 0 : 9
            let padBottom: CGFloat = isCompactFloating ? 0 : min(28, b.height * 0.10)
            let rowGap: CGFloat = isCompactFloating ? min(16, b.height * 0.058) : min(9, b.height * 0.034)
            let keyGap: CGFloat = isCompactFloating ? 6 * scale : min(12, max(6, (b.width - 610) / 12 + 4))

            let rows = OPDKeyboardLayoutBuilder.mainRows(
                layer: currentLayer,
                isChinese: isChineseActive,
                compact: isCompactFloating,
                isSplit: isSplitLayout,
                isPortrait: isPortrait,
                landscapeStyle: landscapeStyle,
                contextKind: inputContextKind,
                keymap: kanaPlane ? nil : systemKeymap
            )

            let usableH = max(b.height - padTop - padBottom - grabberH, 80)
            if kanaPlane {
                let pro = !isPortrait && !isCompactFloating && landscapeStyle == .pro && !isSplitLayout
                let tools = pro ? rows.flatMap { $0 }.filter {
                    switch $0.role {
                    case .tab, .capsLock, .arrow, .emoji: return true
                    case .modifier(let bit, _, _): return bit != OPDHidMod.shift
                    default: return false
                    }
                } : []
                layoutKana(in: NSRect(x: padX, y: padTop, width: b.width - padX * 2, height: usableH), tools: tools)
            } else {
                let roman = japaneseMode == .romaji && currentLayer == .letters && inputContextKind != .password
                let plane = roman ? OPDKeyboardLayoutBuilder.romajiRows(rows, compact: isCompactFloating) : rows
                let rowCount = CGFloat(plane.count)
                let rowH = (usableH - rowGap * (rowCount - 1)) / rowCount
                for (index, row) in plane.enumerated() {
                    let y = padTop + CGFloat(index) * (rowH + rowGap)
                    if isSplitLayout, let split = row.firstIndex(where: { $0.role == .spacer }) {
                        let wings = OPDKeyboardGeometry.wings(in: CGRect(x: 0, y: y, width: b.width, height: rowH))
                        let home = row.last?.role == .enter
                        let space = row.contains { $0.role == .space }
                        let gap = min(8, wings.left.width / 40)
                        let stagger = space ? 0 : wings.left.width * 0.07
                        let inset = min(14, wings.left.width * 0.045)
                        let leftStart = wings.left.minX + 6 + (home ? stagger : 0)
                        let leftEnd = wings.left.maxX - inset - (home ? 0 : stagger)
                        let rightStart = wings.right.minX + inset + (home ? stagger : 0)
                        layoutRow(Array(row[..<split]), y: y, height: rowH, from: leftStart, to: leftEnd, gap: gap)
                        layoutRow(Array(row.dropFirst(split + 1)), y: y, height: rowH, from: rightStart, to: wings.right.maxX - 6, gap: gap)
                    } else {
                        let inset = homeRowInset(index: index, width: b.width, scale: scale)
                        let trailing = row.last?.role == .enter ? padX : padX + inset
                        layoutRow(row, y: y, height: rowH, from: padX + inset, to: b.width - trailing, gap: keyGap)
                    }
                }
            }
        }

        if isCompactFloating {
            let footer = NSRect(x: 0, y: b.height - grabberH, width: b.width, height: grabberH)
            grabberRect = footer.insetBy(dx: 72 * scale, dy: 0)
            let buttonSize = min(54 * scale, grabberH)
            let centerY = footer.midY + min(5, grabberH * 0.07)
            grabberRect.origin.y += centerY - grabberRect.midY
            let globe = OPDKeySpec(id: "globe", role: .globe, sfSymbol: "globe")
            let action = inputContextKind == .password
                ? OPDKeySpec(id: "dismiss", role: .dismiss, sfSymbol: "keyboard.chevron.compact.down")
                : OPDKeySpec(id: "dictation", role: .dictation, sfSymbol: "mic")
            for (spec, x) in [(globe, 45 * scale), (action, b.width - 45 * scale)] {
                let frame = NSRect(x: x - buttonSize / 2, y: centerY - buttonSize / 2, width: buttonSize, height: buttonSize)
                let cell = OPDKeyCell(spec: spec, frame: frame)
                cells.append(cell)
                cellByID[spec.id] = cell
            }
        } else {
            grabberRect = .zero
        }

        engineKeyRects = cells.compactMap { cell -> OPDEngineKeyRect? in
            if case .spacer = cell.spec.role { return nil }
            switch cell.spec.role {
            case .character(_, _, let lbl, let shifted, let flickLbl, _, _, _):
                let localized = currentLayer == .letters && !kanaPlane && systemKeymap?.isQWERTY == false
                let isL = lbl.count == 1 && lbl.first?.isLetter == true
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: localized ? lbl : lbl.lowercased(),
                                        shiftedChar: localized ? shifted : nil, flickChar: isCompactFloating ? nil : flickLbl,
                                        isLetter: isL, isCharacter: true, hitFrame: cell.frame)
            case .space:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: " ", isSpace: true, isCharacter: false, hitFrame: cell.frame)
            case .backspace:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "backspace", isBackspace: true, isCharacter: false, hitFrame: cell.frame)
            case .enter:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "\n", isReturn: true, isCharacter: false, hitFrame: cell.frame)
            case .modifier(let bit, _, _):
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: cell.spec.id, isShift: bit == OPDHidMod.shift, isModifier: true, isCharacter: false, hitFrame: cell.frame)
            default:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: cell.spec.id, isCharacter: false, hitFrame: cell.frame)
            }
        }
        // Size and presentation mode are part of the atlas key. Keep both
        // endpoints warm when committing or reversing an interactive transition.
        pressedKeyImageCache.removeAll(keepingCapacity: true)
        cursorHudImageCache.removeAll(keepingCapacity: true)
        needsDisplay = true
    }

    private func layoutKana(in area: CGRect, tools: [OPDKeySpec]) {
        let compact = isCompactFloating
        let rows = compact ? OPDKana.floating : OPDKana.docked
        let gap: CGFloat = compact ? 6 : 8
        let rowCount = CGFloat(rows.count + (tools.isEmpty ? 0 : 1))
        let pitch = (area.height + gap) / rowCount
        let side = compact ? (area.width - 4 * gap) / 5 : area.width * 0.088
        let height = pitch * CGFloat(rows.count) - gap
        let inner = area.width - 2 * (side + gap)
        let wings = OPDKeyboardGeometry.wings(in: bounds)
        let column = (inner + (compact ? gap : 0)) / CGFloat(rows[0].count)
        func place(_ spec: OPDKeySpec, _ frame: CGRect) {
            let cell = OPDKeyCell(spec: spec, frame: frame)
            cells.append(cell)
            cellByID[spec.id] = cell
        }
        func sideKey(_ spec: OPDKeySpec, row: Int, span: Int = 1, right: Bool = false) {
            place(spec, CGRect(x: right ? area.maxX - side : area.minX, y: area.minY + pitch * CGFloat(row),
                               width: side, height: pitch * CGFloat(span) - gap))
        }
        for (y, row) in rows.enumerated() {
            for (x, glyph) in row.enumerated() where glyph != "　" {
                let base = String(glyph)
                let spec = OPDKana.key(base, compact: compact, smallMode: smallKana, katakana: japaneseMode == .katakana,
                                       strokes: systemKeymap?.strokes ?? [:])
                let start = area.minX + side + gap
                let left: CGFloat
                let width: CGFloat
                if isSplitLayout && x < 5 {
                    width = (wings.left.maxX - 10 - start) / 5
                    left = start + CGFloat(x) * width
                } else if isSplitLayout {
                    width = (area.maxX - side - gap - wings.right.minX - 10) / 6
                    left = wings.right.minX + 10 + CGFloat(x - 5) * width
                } else {
                    width = column
                    left = start + CGFloat(x) * width
                }
                let dy = compact ? pitch : height / 5
                let rect = CGRect(x: left, y: area.minY + CGFloat(y) * dy,
                                  width: width - (compact ? gap : 0), height: dy - (compact ? gap : 0))
                place(spec, compact ? rect : rect.insetBy(dx: 0.35, dy: 0.35))
            }
        }
        let symbols = OPDKeySpec(id: "layer_l", role: .layerSwitch(target: .numbers, label: "☆123"))
        let abc = OPDKeySpec(id: "jp_abc", role: .japaneseMode("ABC"))
        if compact {
            sideKey(OPDKeySpec(id: "arr_r", role: .arrow(usage: OPDHidKey.rightArrow, symbol: "arrow.right"),
                               sfSymbol: "arrow.right"), row: 0)
            sideKey(symbols, row: 1)
            sideKey(abc, row: 2, span: 2)
        } else {
            sideKey(symbols, row: 0)
            sideKey(abc, row: 1)
            sideKey(OPDKeySpec(id: "jp_kana", role: .japaneseMode("あいう")), row: 2)
            sideKey(OPDKeySpec(id: "dictation", role: .dictation, sfSymbol: "mic"), row: 3)
            sideKey(OPDKeySpec(id: "globe", role: .globe, sfSymbol: "globe"), row: 4)
            sideKey(OPDKeySpec(id: "dismiss", role: .dismiss, sfSymbol: "keyboard.chevron.compact.down"),
                    row: 4, right: true)
        }
        sideKey(OPDKeySpec(id: "bs", role: .backspace, sfSymbol: "delete.left"), row: 0, right: true)
        sideKey(OPDKeySpec(id: "space", role: .space, style: .spacebar), row: 1, right: true)
        sideKey(OPDKeyboardLayoutBuilder.returnKey(contextKind: inputContextKind, compact: compact, weight: 1),
                row: 2, span: 2, right: true)
        if !tools.isEmpty {
            layoutRow(tools, y: area.minY + height + gap, height: pitch - gap,
                      from: area.minX, to: area.maxX, gap: gap)
        }
    }

    private func homeRowInset(index: Int, width: CGFloat, scale: CGFloat) -> CGFloat {
        guard index == 1, !isSplitLayout else { return 0 }
        if isCompactFloating { return currentLayer == .letters && japaneseMode != .romaji ? 16 * scale : 0 }
        return isPortrait || landscapeStyle == .comfort ? width / 28 : 0
    }

    private func layoutRow(_ specs: [OPDKeySpec], y: CGFloat, height: CGFloat, from start: CGFloat, to end: CGFloat, gap: CGFloat) {
        guard !specs.isEmpty else { return }
        let floatingThird = isCompactFloating && specs.last?.role == .backspace && specs.count > 2
        let side = bounds.width / 334 * 35.5
        let extra = floatingThird ? gap : 0
        let totalWeight = specs.reduce(CGFloat(0)) { $0 + $1.weight }
        let available = end - start - gap * CGFloat(specs.count - 1)
        let unit = floatingThird ? (available - 2 * (side + extra)) / CGFloat(specs.count - 2) : available / totalWeight
        var x = start
        for (index, spec) in specs.enumerated() {
            if floatingThird && (index == 1 || index == specs.count - 1) { x += extra }
            let edge = index == 0 || index == specs.count - 1
            let next = x + (floatingThird && edge ? side : unit * spec.weight)
            let left = (x * 2).rounded() / 2
            let right = (next * 2).rounded() / 2
            let frame = NSRect(x: left, y: y, width: right - left, height: height)
            let resolved = localizedSpec(spec)
            let cell = OPDKeyCell(spec: resolved, frame: frame)
            cells.append(cell)
            cellByID[resolved.id] = cell
            x = next + gap
        }
    }

    private func layoutShortcutBar(in b: CGRect) {
        let content = b.insetBy(dx: OPDKeyboardGeometry.barGlassBleed, dy: OPDKeyboardGeometry.barGlassBleed)
        if isBarMiniOrb {
            let spec = OPDKeySpec(id: "fn", role: .fnKey, style: .standard, weight: 1, sfSymbol: barSpecialKey.sfSymbol)
            let cell = OPDKeyCell(spec: spec, frame: content)
            cells.append(cell)
            cellByID[spec.id] = cell
            barSeparatorRect = .zero
            return
        }
        let plan = OPDKeyboardLayoutBuilder.shortcutBarRows(
            dpadExpanded: isDPadExpanded,
            singleIDs: barSingleKeyIDs,
            comboIDs: barComboKeyIDs,
            specialKey: barSpecialKey,
            swapOrbs: barSwapOrbs
        )
        let middleSpecs = plan.singles + plan.combos
        let singleCount = plan.singles.count
        let totalMiddle = middleSpecs.count
        let dpadIdx = middleSpecs.firstIndex(where: { $0.role == .dpad }) ?? 0
        let islands = OPDKeyboardGeometry.barIslands(
            in: content, edge: barEdge, dpadExpanded: isDPadExpanded, flipped: true,
            singleCount: singleCount, totalMiddleCount: totalMiddle, dpadIndex: dpadIdx
        )

        func place(_ spec: OPDKeySpec, _ frame: CGRect) {
            let resolved = localizedSpec(spec)
            let cell = OPDKeyCell(spec: resolved, frame: frame)
            cells.append(cell)
            cellByID[resolved.id] = cell
        }

        // End orbs: Keyboard orb (fixed) + Special orb (customizable).
        place(plan.leading, islands.leadingOrb)
        place(plan.trailing, islands.trailingOrb)

        // Middle island: Single-key zone | 1 pt separator | Combo-key zone + fixed tools.
        let padMajor = OPDKeyboardGeometry.barMainPadX
        let padMinor = OPDKeyboardGeometry.barMainPadY
        let gap = OPDKeyboardGeometry.barMainKeyGap
        let hasSep = singleCount > 0 && singleCount < totalMiddle
        let sepW: CGFloat = hasSep ? OPDKeyboardGeometry.barMainSepWidth : 0
        let gapCount = max(0, totalMiddle - 1 - (hasSep ? 1 : 0))
        if barEdge.isVertical {
            let keyW = islands.main.width - padMinor * 2
            let keyX = islands.main.minX + padMinor
            let usableH = islands.main.height - padMajor * 2 - sepW - gap * CGFloat(gapCount)
            let keyH = max(18, usableH / CGFloat(max(1, totalMiddle)))
            var y = islands.main.minY + padMajor
            for (i, spec) in middleSpecs.enumerated() {
                let top = (y * 2).rounded() / 2
                let bottom = ((y + keyH) * 2).rounded() / 2
                place(spec, NSRect(x: keyX, y: top, width: keyW, height: bottom - top))
                y += keyH + (hasSep && i == singleCount - 1 ? sepW : gap)
            }
        } else {
            let keyH = islands.main.height - padMinor * 2
            let keyY = islands.main.minY + padMinor
            let usableW = islands.main.width - padMajor * 2 - sepW - gap * CGFloat(gapCount)
            let keyW = max(18, usableW / CGFloat(max(1, totalMiddle)))
            var x = islands.main.minX + padMajor
            for (i, spec) in middleSpecs.enumerated() {
                let left = (x * 2).rounded() / 2
                let right = ((x + keyW) * 2).rounded() / 2
                place(spec, NSRect(x: left, y: keyY, width: right - left, height: keyH))
                x += keyW + (hasSep && i == singleCount - 1 ? sepW : gap)
            }
        }
        barSeparatorRect = islands.separatorRect

        // Optional independent floating D-pad island on the inward side of the D-pad key.
        if isDPadExpanded, plan.dpadRows.count >= 3 {
            let pad = OPDKeyboardGeometry.barDPadPad
            let side = OPDKeyboardGeometry.barDPadKeySize
            let dGap = OPDKeyboardGeometry.barDPadKeyGap
            let step = side + dGap
            let ox = islands.dpad.minX + pad
            let oy = islands.dpad.minY + pad
            if let up = plan.dpadRows[0].first { place(up, NSRect(x: ox + step, y: oy, width: side, height: side)) }
            if plan.dpadRows[1].count >= 3 {
                place(plan.dpadRows[1][0], NSRect(x: ox, y: oy + step, width: side, height: side))
                place(plan.dpadRows[1][1], NSRect(x: ox + step, y: oy + step, width: side, height: side))
                place(plan.dpadRows[1][2], NSRect(x: ox + step * 2, y: oy + step, width: side, height: side))
            }
            if let down = plan.dpadRows[2].first { place(down, NSRect(x: ox + step, y: oy + step * 2, width: side, height: side)) }
        }
    }

    private func localizedSpec(_ spec: OPDKeySpec) -> OPDKeySpec {
        if let map = systemKeymap, !map.isQWERTY, currentLayer != .letters,
           case .character(_, _, let label, _, let alt, _, _, let variants) = spec.role {
            let plain = map.strokes[label]
            let secondary = alt.flatMap { map.strokes[$0] }
            return OPDKeySpec(id: spec.id, role: .character(
                usage: plain?.usage ?? 0, primaryShift: plain?.mods == OPDHidMod.shift,
                label: label, shiftedLabel: label, flickLabel: alt, flickUsage: secondary?.usage ?? 0,
                flickShift: secondary?.mods == OPDHidMod.shift, variants: variants), weight: spec.weight)
        }
        guard inputContextKind != .password else { return spec }
        if japaneseMode == .latin && currentLayer == .letters && (spec.id == "layer_r" || spec.id == "emoji") {
            return OPDKeySpec(id: "jp_kana", role: .japaneseMode("あいう"), weight: spec.weight)
        }
        if japaneseMode.isKana && currentLayer != .letters, case .layerSwitch(.letters, _) = spec.role {
            return OPDKeySpec(id: spec.id, role: .layerSwitch(target: .letters, label: "あいう"), weight: spec.weight)
        }
        return spec
    }

    private func cellAt(_ pt: NSPoint) -> OPDKeyCell? {
        if isShortcutBar {
            if isBarMiniOrb { return cells.first }
            // Strict geometric hit-testing on the shortcut bar so touches in the island gap
            // never snap across into the Cmd or Keyboard orb by mistake.
            return cells.first(where: { $0.spec.role != .spacer && $0.frame.contains(pt) })
        }
        if isSplitLayout {
            let wings = OPDKeyboardGeometry.wings(in: bounds)
            guard wings.left.contains(pt) || (!rightWingCovered && wings.right.contains(pt)) else { return nil }
        }
        if let hit = OPDDynamicHitTester.hitTest(
            point: pt,
            keys: engineKeyRects,
            recentContext: stateMachine.typedBuffer,
            config: stateMachine.config
        ) {
            return cellByID[hit.id]
        }
        return nil
    }

    // MARK: - Direct Touch & Mouse Routing

    // AppKit can coalesce the last move into the release. A missing release
    // (stale or reused ID) can recover an ordinary tap, never a Return.
    private func routeContactEnd(id: TouchContactID, at point: NSPoint?, cancelled: Bool = false) {
        if case .enter = contacts[id]?.spec.role {
            guard let point else { return handleContactUp(id: id, cancelled: true) }
            contacts[id]?.currentPoint = point
        }
        handleContactUp(id: id, cancelled: cancelled)
    }

    func handleDirectTouchEvent(_ event: NSEvent, phase: NSTouch.Phase) {
        let now = CACurrentMediaTime()
        lastDirectTouchTime = now
        lastDirectGRTime = now

        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if phase == .began {
            let liveTouching = Set(event.touches(matching: .touching, in: self).map { TouchContactID(touch: $0) })
            suppressedContacts.formIntersection(liveTouching)
            if let pair = pinchPair, !liveTouching.contains(pair.first) || !liveTouching.contains(pair.second) {
                _ = endPinch(pair.first, cancelled: true)
                suppressedContacts.formIntersection(liveTouching)
            }
            let staleIDs = contacts.keys.filter { $0 != mouseID && !liveTouching.contains($0) }
            for sid in staleIDs {
                recentlyEndedDirectIDs[sid] = now
                routeContactEnd(id: sid, at: nil)
            }
        }

        if !recentlyEndedDirectIDs.isEmpty {
            recentlyEndedDirectIDs = recentlyEndedDirectIDs.filter { now - $0.value < 0.25 }
        }

        // Catch any live touching finger whose .began AppKit omitted while dispatching another
        // finger's event (e.g. rapid 25 ms 2-thumb rollover from space -> next letter).
        if !isDraggingGrabber && pinchPair == nil {
            for lt in event.touches(matching: .touching, in: self) {
                guard lt.phase != .began && lt.phase != .ended && lt.phase != .cancelled else { continue }
                let ltid = TouchContactID(touch: lt)
                if contacts[ltid] == nil && cursorSelectFingerID != ltid && recentlyEndedDirectIDs[ltid] == nil {
                    let lpt = lt.location(in: self)
                    if !(isCompactFloating && grabberRect.contains(lpt)) {
                        handleContactDown(id: ltid, at: lpt, source: "directGR-live-began")
                    }
                }
            }
        }

        // Resolve both fingers from one event before reporting scale or velocity.
        // The panel may change its window coordinates in response to the callback.
        if phase == .moved, var pair = pinchPair {
            for touch in event.touches(matching: .touching, in: self) {
                let id = TouchContactID(touch: touch)
                if id == pair.first { pair.firstPoint = touch.location(in: self) }
                if id == pair.second { pair.secondPoint = touch.location(in: self) }
            }
            pinchPair = pair
            _ = updatePinch(pair.first, at: pair.firstPoint)
            return
        }
        for t in event.touches(matching: phase, in: self) {
            let pt = t.location(in: self)
            let tid = TouchContactID(touch: t)
            switch phase {
            case .began:
                recentlyEndedDirectIDs.removeValue(forKey: tid)
                if isCompactFloating && grabberRect.contains(pt) && contacts.isEmpty && !isDraggingGrabber {
                    beginGrabber(tid, point: screenPoint(forLocal: pt))
                    continue
                }
                handleContactDown(id: tid, at: pt, source: "directGR")
            case .moved:
                if grabberTouch == tid {
                    moveGrabber(tid, point: screenPoint(forLocal: pt))
                    continue
                }
                if contacts[tid] == nil && cursorSelectFingerID != tid && recentlyEndedDirectIDs[tid] == nil {
                    handleContactDown(id: tid, at: pt, source: "directGR-move-began")
                }
                handleContactMove(id: tid, to: pt)
            case .ended, .cancelled:
                if grabberTouch == tid {
                    endGrabber(tid, cancelled: phase == .cancelled)
                    continue
                }
                // Recover a very fast tap whose .began + .ended were coalesced into one NSEvent
                if phase == .ended && contacts[tid] == nil && cursorSelectFingerID != tid && recentlyEndedDirectIDs[tid] == nil {
                    handleContactDown(id: tid, at: pt, source: "directGR-end-began")
                }
                recentlyEndedDirectIDs[tid] = now
                routeContactEnd(id: tid, at: pt, cancelled: phase == .cancelled)
            default:
                break
            }
        }
    }

    override func mouseDown(with event: NSEvent) {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if !contacts.isEmpty && contacts[mouseID] == nil { return }
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.08 { return }
        let pt = convert(event.locationInWindow, from: nil)
        if isCompactFloating && grabberRect.contains(pt) {
            beginGrabber(mouseID, point: NSEvent.mouseLocation)
            return
        }
        handleContactDown(id: mouseID, at: pt, source: "mouse")
    }

    override func mouseDragged(with event: NSEvent) {
        if isDraggingGrabber {
            moveGrabber(TouchContactID(mouseToken: mouseContactToken), point: NSEvent.mouseLocation)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        handleContactMove(id: mouseID, to: convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if isDraggingGrabber {
            endGrabber(TouchContactID(mouseToken: mouseContactToken), cancelled: false)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        routeContactEnd(id: mouseID, at: convert(event.locationInWindow, from: nil))
    }

    // MARK: - Core Contact Lifecycle (Unified Rollover + Zero-Hack Flicks/Variants)

    private func handleContactDown(id: TouchContactID, at pt: NSPoint, source: String, allowPinch: Bool = true) {
        if suppressedContacts.contains(id) || isDraggingGrabber { return }
        if let pair = pinchPair {
            if pair.first == id || pair.second == id { return }
            if pair.tracking {
                suppressedContacts.insert(id)
                return
            }
            pinchPair = nil
            handleContactDown(id: pair.second, at: pair.secondDown, source: "rollover", allowPinch: false)
        }
        if cursorTrackpadActive {
            cursorSelectingText = true
            cursorSelectFingerID = id
            soundEngine.play(.modifier)
            syncOverlayLayers()
            return
        }

        if contacts[id] != nil { routeContactEnd(id: id, at: nil) }
        guard let cell = cellAt(pt) else { return }
        if case .spacer = cell.spec.role { return }
        if cell.spec.role != .kanaModifier { lastKana = nil }
        let now = CACurrentMediaTime()

        if allowPinch && beginPinchIfPossible(id, at: pt, cell: cell) { return }

        // 0 ms tactile key-click sound
        switch cell.spec.role {
        case .character, .literalText:
            soundEngine.play(.letter)
        case .space:
            soundEngine.play(.space)
        case .backspace, .forwardDelete:
            soundEngine.play(.delete)
        default:
            soundEngine.play(.modifier)
        }

        if debugTouchLogging {
            opdKbdPerfLog(String(format: "[kbd-touch] down src=%@ key=%@ pt=(%.1f,%.1f) active=%d",
                                 source, cell.spec.id, pt.x, pt.y, contacts.count + 1))
        }

        quickTapQueue.removeAll { $0.isCursorStep }

        // 0 ms visual highlight + 68 ms minimum visual hold
        visualHoldUntil[cell.spec.id] = now + Self.minVisualHoldSec
        visualHoldFrames[cell.spec.id] = cell.frame
        scheduleVisualHoldCleanup()

        // Mark any physically held modifier as used in a physical chord
        for (otherID, var other) in contacts {
            if case .modifier = other.spec.role {
                other.usedModifierAsChord = true
                other.chordSlideTargetID = nil
                contacts[otherID] = other
            }
        }

        // Sync Shift state into engine before rollover evaluation
        stateMachine.shiftEngaged = (modifierTracker.state(for: OPDHidMod.shift) != .off) || contacts.values.contains { $0.heldModBit == OPDHidMod.shift }

        let numID = nextNumericTouchID
        nextNumericTouchID &+= 1
        var contact = ActiveContact(
            numericID: numID,
            keyID: cell.spec.id,
            spec: cell.spec,
            cellFrame: cell.frame,
            startPoint: pt,
            currentPoint: pt,
            downTime: now,
            heldHidUsage: 0,
            heldModBit: 0,
            usedModifierAsChord: false,
            chordSlideTargetID: nil,
            isPreviewingFlick: false,
            didFlick: false,
            isCursorDrag: false,
            cursorAnchor: pt,
            cursorLastMoveTime: now,
            cursorAccumX: 0,
            cursorAccumY: 0,
            isShowingVariants: false,
            variantIndex: 0,
            didBulkSwipeDelete: false,
            longPressWork: nil,
            repeatTimer: nil
        )

        let engineRect = engineKeyRects.first(where: { $0.id == cell.spec.id })

        switch cell.spec.role {
        case .character(let usage, let primaryShift, let label, let shiftedLabel, _, _, _, let variants):
            let nonShiftMods = effectiveAllMods() & ~OPDHidMod.shift
            if nonShiftMods != 0 {
                // Physical/sticky shortcut chord (e.g. Cmd+C): fire immediately as a pulse and consume one-shot
                contacts[id] = contact
                let mods = effectiveAllMods() | (primaryShift ? OPDHidMod.shift : 0)
                enqueueQuickTap(mods: mods, usage: usage)
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
            } else {
                // Normal typing: delegate to OPDKeyStrokeStateMachine (commits earlier overlapping touch via Rollover!)
                let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
                contacts[id] = contact
                dispatchEngineActions(actions, now: now)

                let displayGlyph = displayCharacter(label, shifted: shiftedLabel, shift: isShiftVisuallyEngaged())
                showCallout(keyID: cell.spec.id, text: displayGlyph, isFlick: false, cellFrame: cell.frame)

                // Opt-in QuickPath (default OFF, strictly disabled in Chinese!)
                if quickPathEnabled && inputContextKind != .password && !isChineseActive && currentLayer == .letters && contacts.count == 1 && label.count == 1 && label.first?.isLetter == true {
                    quickPathContactID = id
                    quickPathPoints = [pt]
                    quickPathVisitedKeys = [cell.spec.id]
                    quickPathActive = false
                }

                // Long-press variants (440 ms stationary hold) — ZERO Backspace hack!
                if !variants.isEmpty {
                    let work = DispatchWorkItem { [weak self] in
                        guard let self, var c = self.contacts[id], !c.didFlick, !c.isCursorDrag else { return }
                        // Only open variants if not already rollover-committed
                        if self.stateMachine.activeTouches[c.numericID]?.committed == true { return }
                        c.isShowingVariants = true
                        c.variantIndex = 0
                        self.contacts[id] = c
                        self.stateMachine.markCommitted(touchID: c.numericID, cancelledByGesture: true)
                        self.hideCalloutImmediately()
                        self.delegate?.keyboardViewDidShowVariants(
                            variants,
                            selectedIndex: 0,
                            anchorRectInScreen: self.screenRect(forLocal: c.cellFrame)
                        )
                    }
                    contacts[id]?.longPressWork = work
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.44, execute: work)
                }
            }

        case .space:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)
            // 220 ms long-press enters 2D cursor trackpad
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id], !c.isCursorDrag else { return }
                if self.stateMachine.activeTouches[c.numericID]?.committed == true { return }
                self.enterCursorTrackpadMode(id: id)
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + stateMachine.config.spaceCursorHoldDelaySec, execute: work)

        case .enter:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)

        case .backspace:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)
            scheduleBackspaceRepeat(for: id)

        case .forwardDelete:
            contacts[id] = contact
            enqueueQuickTap(mods: effectiveAllMods(), usage: OPDHidKey.forwardDelete)
            scheduleGenericRepeat(for: id, usage: OPDHidKey.forwardDelete)

        case .tab:
            contacts[id] = contact
            enqueueQuickTap(mods: effectiveAllMods(), usage: OPDHidKey.tab)
            consumeOneShotModifiersAfterKey()

        case .capsLock:
            // Let macOS distinguish an input-source tap from a lock by the actual hold duration.
            contact.heldHidUsage = OPDHidKey.capsLock
            contacts[id] = contact
            syncHeldHidState()

        case .arrow(let usage, _):
            contacts[id] = contact
            enqueueQuickTap(mods: effectiveAllMods(), usage: usage)
            consumeOneShotModifiersAfterKey()
            scheduleGenericRepeat(for: id, usage: usage)

        case .modifier(let bit, _, _):
            contact.heldModBit = bit
            contacts[id] = contact
            syncHeldHidState()
            if bit == OPDHidMod.shift || bit == OPDHidMod.cmd {
                invalidateKeyplaneCache()
                needsDisplay = true
                return
            }

        case .globe:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true
                self.delegate?.keyboardViewDidRequestGlobePicker(anchorRectInScreen: self.screenRect(forLocal: c.cellFrame))
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .dismiss:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true
                self.delegate?.keyboardViewDidRequestModeMenu(anchorRectInScreen: self.screenRect(forLocal: c.cellFrame))
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .japaneseMode, .kanaModifier:
            contacts[id] = contact

        case .layerSwitch(let target, _):
            contacts[id] = contact
            currentLayer = target

        case .emoji:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestEmoji()

        case .dictation:
            contacts[id] = contact

        case .literalText(let str):
            contacts[id] = contact
            delegate?.keyboardViewDidTypeUnicodeText(str)
            stateMachine.replaceTrailingContext(deleteCount: 0, replacement: str)
            delegate?.keyboardViewDidUpdateTypedContext(stateMachine.typedBuffer)

        case .combo(let mods, let usage, _, _):
            contacts[id] = contact
            enqueueQuickTap(mods: mods, usage: usage)
            consumeOneShotModifiersAfterKey()

        case .fnKey:
            if isBarMiniOrb {
                let sp = screenPoint(forLocal: pt)
                miniOrbDownScreenPt = sp
                miniOrbLastScreenPt = sp
                miniOrbDownTime = now
                didDragMiniOrb = false
            }
            if barSpecialKey == .globe {
                contacts[id] = contact
            } else {
                // 85 ms gesture-disambiguation window: if the finger swipes to collapse/expand the mini orb,
                // cancel before any HID press is emitted; if held stationary, engage Right Cmd / F19 smoothly
                // with active blue highlight + native callout feedback.
                contacts[id] = contact
                let usage = fnHoldUsage
                let glyph = barSpecialKey.calloutGlyph
                let work = DispatchWorkItem { [weak self] in
                    guard let self, var c = self.contacts[id], !c.didFlick else { return }
                    if usage == 0x80 || usage == 0x40 || usage == 0x10 {
                        c.heldModBit = usage
                    } else {
                        c.heldHidUsage = usage
                    }
                    self.contacts[id] = c
                    self.isSpecialKeyActive = true
                    self.syncHeldHidState()
                    self.syncHighlightLayers()
                    self.showCallout(keyID: c.keyID, text: glyph, isFlick: false, cellFrame: c.cellFrame)
                }
                contacts[id]?.longPressWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.085, execute: work)
            }

        case .cursorPad:
            // Dedicated cursor trackpad key: immediately enters 2D cursor drag mode on touch down.
            contacts[id] = contact
            enterCursorTrackpadMode(id: id)

        case .expandKeyboard:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true
                self.delegate?.keyboardViewDidRequestModeMenu(anchorRectInScreen: self.screenRect(forLocal: c.cellFrame))
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .dpad, .barEdgeCycle, .comboDeck:
            contacts[id] = contact

        case .shortcutPage, .quickTypeCandidate, .spacer:
            return
        }

        invalidateKeyRect(cell.frame)
    }

    private func handleContactMove(id: TouchContactID, to pt: NSPoint) {
        if updatePinch(id, at: pt) { return }
        guard var c = contacts[id] else { return }
        let now = CACurrentMediaTime()
        c.currentPoint = pt
        if case .fnKey = c.spec.role {
            if isBarMiniOrb {
                let sp = screenPoint(forLocal: pt)
                let totalDx = sp.x - miniOrbDownScreenPt.x
                let totalDy = sp.y - miniOrbDownScreenPt.y
                if didDragMiniOrb || hypot(totalDx, totalDy) > 10 {
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                    c.didFlick = true
                    didDragMiniOrb = true
                    if c.heldModBit != 0 || c.heldHidUsage != 0 {
                        c.heldModBit = 0
                        c.heldHidUsage = 0
                        contacts[id] = c
                        isSpecialKeyActive = false
                        hideCalloutImmediately()
                        syncHeldHidState()
                        syncHighlightLayers()
                    } else {
                        contacts[id] = c
                    }
                    let delta = CGPoint(x: sp.x - miniOrbLastScreenPt.x, y: sp.y - miniOrbLastScreenPt.y)
                    miniOrbLastScreenPt = sp
                    delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false, cancelled: false)
                }
                return
            }
            let dx = pt.x - c.startPoint.x
            let dy = pt.y - c.startPoint.y
            let moved = hypot(dx, dy)
            if moved > 10 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
                c.didFlick = true
                if c.heldModBit != 0 || c.heldHidUsage != 0 {
                    c.heldModBit = 0
                    c.heldHidUsage = 0
                    contacts[id] = c
                    syncHeldHidState()
                } else {
                    contacts[id] = c
                }
            }
            return
        }
        if case .dpad = c.spec.role, !c.isCursorDrag {
            if hypot(pt.x - c.startPoint.x, pt.y - c.startPoint.y) > 8 {
                c.didFlick = true
                contacts[id] = c
                enterCursorTrackpadMode(id: id)
                return
            }
        }
        if case .expandKeyboard = c.spec.role {
            let dx = pt.x - c.startPoint.x
            let dy = pt.y - c.startPoint.y
            if hypot(dx, dy) > 10 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
            }
            contacts[id] = c
            return
        }
        if kanaPlane && isCompactFloating && c.keyID.hasPrefix("kana_"),
           case .character = c.spec.role, !c.isShowingVariants {
            let base = String(c.keyID.dropFirst(5))
            let next = OPDKana.choice(base: base, dx: pt.x - c.startPoint.x, dy: pt.y - c.startPoint.y)
            if c.kanaChoice != next {
                c.kanaChoice = next
                showCallout(keyID: c.keyID, text: OPDKana.display(next, katakana: japaneseMode == .katakana),
                            isFlick: true, cellFrame: c.cellFrame)
            }
            contacts[id] = c
            return
        }

        // 1. 2D Cursor Trackpad
        if c.isCursorDrag {
            let fdx = pt.x - c.cursorAnchor.x
            var fdy = pt.y - c.cursorAnchor.y
            let dt = max(now - c.cursorLastMoveTime, 0.006)
            c.cursorAnchor = pt
            c.cursorLastMoveTime = now

            if abs(fdx) > abs(fdy) * 3.0 { fdy *= 0.25 }
            let speed = hypot(fdx, fdy) / dt
            let gain = 1.0 + min(max((speed - 180.0) / 520.0, 0.0), 1.2)
            c.cursorAccumX += fdx * gain
            c.cursorAccumY += fdy * gain

            let stepX: CGFloat = 11.0
            let stepY: CGFloat = 18.0
            let mods = modifierTracker.stickyMask() | (cursorSelectingText ? OPDHidMod.shift : 0)
            var emitted = 0
            var dirChanged = false

            while abs(c.cursorAccumX) >= stepX && emitted < 4 {
                let right = c.cursorAccumX > 0
                let usage = right ? OPDHidKey.rightArrow : OPDHidKey.leftArrow
                enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true)
                c.cursorAccumX += right ? -stepX : stepX
                cursorStepsEmitted += 1
                if cursorLastDir != usage { cursorLastDir = usage; dirChanged = true }
                emitted += 1
            }
            while abs(c.cursorAccumY) >= stepY && emitted < 4 {
                let down = c.cursorAccumY > 0
                let usage = down ? OPDHidKey.downArrow : OPDHidKey.upArrow
                enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true)
                c.cursorAccumY += down ? -stepY : stepY
                cursorStepsEmitted += 1
                if cursorLastDir != usage { cursorLastDir = usage; dirChanged = true }
                emitted += 1
            }
            contacts[id] = c
            if dirChanged { syncOverlayLayers() }
            return
        }

        // 2. Modifier Chord Slide (hold Cmd/Opt/Ctrl -> slide onto target letter key!)
        if c.heldModBit != 0 && !c.usedModifierAsChord {
            let prevTarget = c.chordSlideTargetID
            if let hovered = cellAt(pt), hovered.spec.id != c.keyID,
               case .character = hovered.spec.role {
                c.chordSlideTargetID = hovered.spec.id
            } else {
                c.chordSlideTargetID = nil
            }
            contacts[id] = c
            if prevTarget != c.chordSlideTargetID {
                if let p = prevTarget, let pc = cellByID[p] { invalidateKeyRect(pc.frame) }
                if let n = c.chordSlideTargetID, let nc = cellByID[n] { invalidateKeyRect(nc.frame) }
            }
            return
        }

        // 3. Long-press variants scrub
        if c.isShowingVariants,
           case .character(_, _, _, _, _, _, _, let variants) = c.spec.role,
           !variants.isEmpty {
            let relX = pt.x - c.startPoint.x
            let idx = max(0, min(variants.count - 1, Int(floor((relX + 22) / 40.0))))
            if idx != c.variantIndex {
                c.variantIndex = idx
                contacts[id] = c
                delegate?.keyboardViewDidShowVariants(variants, selectedIndex: idx, anchorRectInScreen: screenRect(forLocal: c.cellFrame))
            } else {
                contacts[id] = c
            }
            return
        }

        let rawDx = pt.x - c.startPoint.x
        let rawDy = pt.y - c.startPoint.y

        // 4. Opt-in QuickPath (default OFF, disabled in Chinese)
        if quickPathEnabled && !isChineseActive && !usesSystemIME && quickPathContactID == id && contacts.count == 1 && !c.didFlick && !c.isShowingVariants {
            if let lastPt = quickPathPoints.last, hypot(pt.x - lastPt.x, pt.y - lastPt.y) >= 4.0 {
                quickPathPoints.append(pt)
                if let hovered = cellAt(pt), case .character(_, _, let hl, _, _, _, _, _) = hovered.spec.role,
                   hl.count == 1 && hl.first?.isLetter == true {
                    quickPathVisitedKeys.insert(hovered.spec.id)
                }
                if !quickPathActive && quickPathVisitedKeys.count >= 2 && hypot(rawDx, rawDy) >= 40.0 && !(rawDy >= 16 && rawDy > abs(rawDx) * 1.2) {
                    quickPathActive = true
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                    stateMachine.markCommitted(touchID: c.numericID, cancelledByGesture: true)
                    hideCalloutImmediately()
                }
                if quickPathActive {
                    contacts[id] = c
                    syncOverlayLayers()
                    return
                }
            }
        }

        // 5. Spacebar early horizontal glide -> 2D cursor trackpad
        if c.spec.role == .space, contacts.count == 1 {
            let elapsed = now - c.downTime
            if elapsed >= 0.18 && abs(rawDx) >= 14 && abs(rawDx) > abs(rawDy) * 1.25 {
                contacts[id] = c
                enterCursorTrackpadMode(id: id)
                return
            }
            if abs(rawDy) > 30 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
            }
            contacts[id] = c
            return
        }

        // 6. Delegate move to OPDKeyStrokeStateMachine (Key Flicks, Backspace swipe-delete, slide-correction)
        if case .backspace = c.spec.role {
            let actions = stateMachine.handleTouchMove(touchID: c.numericID, point: pt, timestamp: now, keys: engineKeyRects)
            // A swipe behind a held Return is confirmed even if its HID
            // report is deferred. Stop repeating as soon as it is recognized.
            if stateMachine.activeTouches[c.numericID]?.didSwipeDelete == true {
                c.longPressWork?.cancel()
                c.longPressWork = nil
                c.repeatTimer?.invalidate()
                c.repeatTimer = nil
                c.didBulkSwipeDelete = true
                contacts[id] = c
                dispatchEngineActions(actions, now: now)
                return
            }
        } else if case .character = c.spec.role {
            if abs(rawDy) > (isPortrait ? 110 : 80) && !c.didFlick {
                handleContactUp(id: id, cancelled: true)
                suppressedContacts.insert(id)
                return
            }
            let wasPreviewing = c.isPreviewingFlick
            let prevKeyID = c.keyID
            let actions = stateMachine.handleTouchMove(touchID: c.numericID, point: pt, timestamp: now, keys: engineKeyRects)
            if let smTouch = stateMachine.activeTouches[c.numericID] {
                c.isPreviewingFlick = smTouch.previewingFlick
                if c.isPreviewingFlick {
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                }
                if smTouch.committedFlick { c.didFlick = true }
                if smTouch.key.id != prevKeyID, let newCell = cellByID[smTouch.key.id] {
                    let oldFrame = c.cellFrame
                    c.keyID = newCell.spec.id
                    c.spec = newCell.spec
                    c.cellFrame = newCell.frame
                    invalidateKeyRect(oldFrame)
                    invalidateKeyRect(newCell.frame)
                    if case .character(_, _, let lbl, let shLbl, _, _, _, _) = newCell.spec.role {
                        let g = displayCharacter(lbl, shifted: shLbl, shift: isShiftVisuallyEngaged())
                        showCallout(keyID: newCell.spec.id, text: g, isFlick: false, cellFrame: newCell.frame)
                    }
                }
                if c.isPreviewingFlick != wasPreviewing {
                    if case .character(_, _, let lbl, let shLbl, let fl, _, _, _) = c.spec.role {
                        if c.isPreviewingFlick, let fl, !fl.isEmpty {
                            showCallout(keyID: c.keyID, text: fl, isFlick: true, cellFrame: c.cellFrame)
                        } else {
                            let g = displayCharacter(lbl, shifted: shLbl, shift: isShiftVisuallyEngaged())
                            showCallout(keyID: c.keyID, text: g, isFlick: false, cellFrame: c.cellFrame)
                        }
                    }
                    invalidateKeyRect(c.cellFrame)
                }
            }
            if !actions.isEmpty {
                contacts[id] = c
                dispatchEngineActions(actions, now: now)
                return
            }
        }

        if hypot(rawDx, rawDy) > 16 {
            c.longPressWork?.cancel()
            c.longPressWork = nil
        }
        contacts[id] = c
    }

    private func handleContactUp(id: TouchContactID, cancelled: Bool) {
        if suppressedContacts.remove(id) != nil || endPinch(id, cancelled: cancelled) { return }
        if cursorSelectFingerID == id {
            cursorSelectFingerID = nil
            cursorSelectingText = false
            syncOverlayLayers()
            return
        }

        // Opt-in QuickPath finalize
        if quickPathContactID == id {
            let wasQP = quickPathActive
            let pathCopy = quickPathPoints
            quickPathContactID = nil
            quickPathActive = false
            quickPathPoints.removeAll(keepingCapacity: true)
            quickPathVisitedKeys.removeAll(keepingCapacity: true)
            if wasQP && !cancelled, let c = contacts.removeValue(forKey: id) {
                c.longPressWork?.cancel()
                c.repeatTimer?.invalidate()
                stateMachine.handleTouchCancel(touchID: c.numericID)
                let letterKeys = engineKeyRects.filter { $0.isLetter }
                let cands = OPDQuickPathDecoder.decode(path: pathCopy, letterKeys: letterKeys, maxResults: 3)
                if let best = cands.first {
                    let word = isShiftVisuallyEngaged() ? best.prefix(1).uppercased() + best.dropFirst() : best
                    let finalWord = isCapsLockOn ? best.uppercased() : word
                    consumeOneShotModifiersAfterKey()
                    replaceTrailingPartialWord(charsToDelete: 0, with: finalWord)
                }
                syncOverlayLayers()
                syncHighlightLayers()
                return
            }
        }

        guard let c = contacts.removeValue(forKey: id) else { return }
        if c.heldHidUsage != 0 {
            syncHeldHidState()
            if c.heldHidUsage == OPDHidKey.capsLock { onCapsLockRelease?() }
        }
        let now = CACurrentMediaTime()
        c.longPressWork?.cancel()
        c.repeatTimer?.invalidate()

        if c.isCursorDrag {
            stateMachine.handleTouchCancel(touchID: c.numericID)
            cursorTrackpadActive = false
            cursorSelectingText = false
            cursorSelectFingerID = nil
            cursorLastDir = 0
            cursorStepsEmitted = 0
            quickTapQueue.removeAll { $0.isCursorStep }
            stateMachine.clearContext()
            syncAllLayersNow()
            return
        }

        if c.isShowingVariants {
            delegate?.keyboardViewDidHideVariants()
            stateMachine.handleTouchCancel(touchID: c.numericID)
            if !cancelled,
               case .character(_, _, _, _, _, _, _, let variants) = c.spec.role,
               c.variantIndex >= 0 && c.variantIndex < variants.count {
                let chosen = variants[c.variantIndex]
                if let uni = chosen.unicodeText, chosen.usage == 0 {
                    delegate?.keyboardViewDidTypeUnicodeText(uni)
                    stateMachine.replaceTrailingContext(deleteCount: 0, replacement: uni)
                } else {
                    enqueueQuickTap(mods: chosen.mods, usage: chosen.usage)
                    stateMachine.replaceTrailingContext(deleteCount: 0, replacement: chosen.display)
                }
            }
            invalidateKeyRect(c.cellFrame)
            return
        }

        // Schedule callout dismissal
        if activeCalloutKeyID == c.keyID {
            let holdUntil = visualHoldUntil[c.keyID] ?? now
            let remaining = max(holdUntil - now, c.didFlick ? 0.08 : 0.0)
            if remaining > 0.004 {
                calloutHideWork?.cancel()
                let keyBeingReleased = c.keyID
                let work = DispatchWorkItem { [weak self] in
                    guard let self, self.activeCalloutKeyID == keyBeingReleased else { return }
                    self.activeCalloutKeyID = nil
                    self.delegate?.keyboardViewDidHideCallout()
                }
                calloutHideWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + remaining, execute: work)
            } else {
                hideCalloutImmediately()
            }
        }

        var needFullRedraw = false
        if cancelled {
            let actions = stateMachine.handleTouchCancel(touchID: c.numericID)
            dispatchEngineActions(actions, now: now)
            if c.heldModBit != 0 {
                syncHeldHidState()
                invalidateKeyplaneCache()
                needFullRedraw = true
            }
        } else {
            switch c.spec.role {
            case .modifier(let bit, _, _):
                if let targetID = c.chordSlideTargetID,
                   let targetCell = cellByID[targetID],
                   case .character(let usage, let primaryShift, _, _, _, _, _, _) = targetCell.spec.role {
                    // Chord Slide completed! (e.g. Cmd -> C)
                    let mods = bit | modifierTracker.stickyMask() | (primaryShift ? OPDHidMod.shift : 0)
                    enqueueQuickTap(mods: mods, usage: usage)
                    modifierTracker.setState(.off, for: bit)
                    modifierTracker.consumeOneShots()
                } else if !c.usedModifierAsChord {
                    modifierTracker.toggleTap(bit: bit, timestamp: now)
                }
                syncHeldHidState()
                invalidateKeyplaneCache()
                needFullRedraw = true

            case .character, .space, .enter, .backspace:
                if let choice = c.kanaChoice, stateMachine.activeTouches[c.numericID]?.committed == false {
                    stateMachine.handleTouchCancel(touchID: c.numericID)
                    sendKana(choice)
                    break
                }
                let actions = stateMachine.handleTouchUp(touchID: c.numericID, point: c.currentPoint, timestamp: now, keys: engineKeyRects)
                dispatchEngineActions(actions, now: now)

            case .japaneseMode:
                onJapaneseMode?(c.keyID == "jp_abc")
            case .kanaModifier:
                applyKanaModifier(dx: c.currentPoint.x - c.startPoint.x)
            case .dictation:
                if inputContextKind != .password && c.cellFrame.contains(c.currentPoint) {
                    delegate?.keyboardViewDidRequestDictation()
                }
            case .globe:
                if !c.didFlick { delegate?.keyboardViewDidRequestGlobeTap() }

            case .dismiss:
                if !c.didFlick { delegate?.keyboardViewDidRequestDismiss() }

            case .fnKey:
                let wasHeld = (c.heldModBit != 0 || c.heldHidUsage != 0)
                if isSpecialKeyActive {
                    isSpecialKeyActive = false
                    hideCalloutImmediately()
                }
                if wasHeld { syncHeldHidState() }
                if isBarMiniOrb, didDragMiniOrb {
                    didDragMiniOrb = false
                    // Dragging the mini orb ALWAYS moves it freely (zero conflict with upward drag);
                    // dropping it back on the active dock edge automatically springs open the full bar.
                    delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true, cancelled: cancelled)
                    break
                }
                let dx = c.currentPoint.x - c.startPoint.x
                let dy = c.currentPoint.y - c.startPoint.y
                let swipedCollapse = dy > 16 || (barEdge == .left && dx < -16) || (barEdge == .right && dx > 16)
                let swipedExpand = dy < -16 || (barEdge == .left && dx > 16) || (barEdge == .right && dx < -16)
                if !isBarMiniOrb && swipedCollapse {
                    delegate?.keyboardViewDidSetBarMiniOrb(true)
                } else if isBarMiniOrb && swipedExpand {
                    delegate?.keyboardViewDidSetBarMiniOrb(false)
                } else if !c.didFlick, c.cellFrame.contains(c.currentPoint) {
                    if barSpecialKey == .globe {
                        delegate?.keyboardViewDidRequestGlobeTap()
                    } else if !wasHeld {
                        // Clean stationary short tap (< 85 ms): emit a crisp HID pulse (supports double-tap too).
                        let usage = fnHoldUsage
                        if usage == 0x80 || usage == 0x40 || usage == 0x10 {
                            _ = bridge?.sendKeyStateMods(usage, keys: nil, count: 0)
                            DispatchQueue.main.asyncAfter(deadline: .now() + 0.035) { [weak self] in
                                self?.syncHeldHidState()
                            }
                        } else {
                            enqueueQuickTap(mods: 0, usage: usage)
                        }
                    }
                }

            case .dpad:
                if !c.didFlick, c.cellFrame.insetBy(dx: -4, dy: -4).contains(c.currentPoint) {
                    delegate?.keyboardViewDidRequestDPadToggle()
                }

            case .cursorPad:
                break

            case .barEdgeCycle:
                if c.cellFrame.insetBy(dx: -4, dy: -4).contains(c.currentPoint) {
                    delegate?.keyboardViewDidRequestCycleBarEdge()
                }

            case .comboDeck:
                if c.cellFrame.insetBy(dx: -4, dy: -4).contains(c.currentPoint) {
                    delegate?.keyboardViewDidRequestComboDeck(anchorRectInScreen: screenRect(forLocal: c.cellFrame))
                }

            case .expandKeyboard:
                if !c.didFlick {
                    let dx = c.currentPoint.x - c.startPoint.x
                    let dy = c.currentPoint.y - c.startPoint.y
                    let swipedOut = dy > 16 || (barEdge == .left && dx < -16) || (barEdge == .right && dx > 16)
                    if swipedOut {
                        delegate?.keyboardViewDidRequestDismiss()
                    } else if dy < -16 {
                        delegate?.keyboardViewDidToggleBarPin()
                    } else if c.cellFrame.insetBy(dx: -6, dy: -6).contains(c.currentPoint) {
                        delegate?.keyboardViewDidRequestExpandKeyboard()
                    }
                }

            default:
                break
            }
        }

        if needFullRedraw {
            needsDisplay = true
        } else {
            invalidateKeyRect(c.cellFrame)
            if let tid = c.chordSlideTargetID, let tc = cellByID[tid] { invalidateKeyRect(tc.frame) }
        }
    }

    private func sendKana(_ choice: String) {
        let text = smallKana ? OPDKana.small[choice] ?? choice : choice
        let action = OPDEngineAction.emitChar(keyID: "kana_" + choice, char: text, isFlick: false, uppercase: false)
        if composeInline?(action) != true {
            if let key = systemKeymap?.strokes[text] {
                enqueueQuickTap(mods: key.mods, usage: key.usage)
            } else {
                delegate?.keyboardViewDidTypeUnicodeText(text)
            }
        }
        lastCharCommitTime = CACurrentMediaTime()
        lastKana = text
        if smallKana {
            smallKana = false
            rebuildLayout()
        }
    }

    private func applyKanaModifier(dx: CGFloat) {
        if let lastKana, "かきくけこさしすせそたちつてとはひふへほう".contains(lastKana) {
            let semiVoiced = dx > 12 && "はひふへほ".contains(lastKana)
            let glyph = semiVoiced ? "゜" : "゛"
            let action = OPDEngineAction.emitChar(keyID: "kana_mark", char: glyph, isFlick: false, uppercase: false)
            if composeInline?(action) != true, let mark = systemKeymap?.strokes[glyph] {
                enqueueQuickTap(mods: mark.mods, usage: mark.usage)
            }
            self.lastKana = nil
        } else {
            smallKana.toggle()
            rebuildLayout()
        }
    }

    func resumeInlineInput(_ actions: [OPDEngineAction]) {
        dispatchEngineActions(actions, now: CACurrentMediaTime(), resolvedKana: true)
    }

    private func dispatchEngineActions(_ actions: [OPDEngineAction], now: CFTimeInterval, resolvedKana: Bool = false) {
        guard !actions.isEmpty else { return }
        var contextDirty = false
        for act in actions {
            if !resolvedKana, kanaPlane, case .emitChar(let id, _, _, _) = act, id.hasPrefix("kana_") {
                sendKana(String(id.dropFirst(5)))
                continue
            }
            if composeInline?(act) == true {
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
                continue
            }
            switch act {
            case .emitChar(let keyID, let text, let isFlick, let uppercase):
                guard let cell = cellByID[keyID],
                      case .character(let usage, let primaryShift, _, _, _, let flickUsage, let flickShift, _) = cell.spec.role else { continue }
                let outUsage = (isFlick ? flickUsage : nil) ?? usage
                let needShift = isFlick ? flickShift : (primaryShift || uppercase || isShiftPhysuallyHeld())
                let mods = (modifierTracker.stickyMask() & ~OPDHidMod.shift) | (needShift ? OPDHidMod.shift : 0)
                if outUsage == 0 {
                    delegate?.keyboardViewDidTypeUnicodeText(text)
                } else {
                    enqueueQuickTap(mods: mods, usage: outUsage)
                }
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
                contextDirty = true

            case .emitSpace:
                enqueueQuickTap(mods: effectiveAllMods(), usage: OPDHidKey.space)
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
                contextDirty = true

            case .emitDoubleSpacePeriod:
                enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
                enqueueQuickTap(mods: 0, usage: OPDHidKey.period)
                enqueueQuickTap(mods: 0, usage: OPDHidKey.space)
                lastCharCommitTime = now
                contextDirty = true

            case .emitBackspace(let wordLevel):
                let mods = wordLevel ? OPDHidMod.opt : (effectiveAllMods() & ~OPDHidMod.shift)
                if !deliverInProcessBackspaceIfApplicable(wordLevel: wordLevel, mods: mods) {
                    enqueueQuickTap(mods: mods, usage: OPDHidKey.backspace)
                }
                if wordLevel { delegate?.keyboardViewDidBulkDelete() }
                contextDirty = true

            case .emitReturn:
                enqueueQuickTap(mods: effectiveAllMods(), usage: OPDHidKey.enter)
                consumeOneShotModifiersAfterKey()
                delegate?.keyboardViewDidUpdateTypedContext("")

            case .requestAutoCapitalize(let on):
                let cur = modifierTracker.state(for: OPDHidMod.shift)
                if on && cur == .off {
                    modifierTracker.setState(.oneShot, for: OPDHidMod.shift)
                    invalidateKeyplaneCache()
                    needsDisplay = true
                } else if !on && cur == .oneShot {
                    modifierTracker.setState(.off, for: OPDHidMod.shift)
                    invalidateKeyplaneCache()
                    needsDisplay = true
                }

            case .requestReturnToLettersLayer:
                if currentLayer != .letters {
                    currentLayer = .letters
                }
            }
        }
        if contextDirty && !isChineseActive {
            delegate?.keyboardViewDidUpdateTypedContext(stateMachine.typedBuffer)
        }
    }

    private func enterCursorTrackpadMode(id: TouchContactID) {
        guard var c = contacts[id], !c.isCursorDrag else { return }
        let now = CACurrentMediaTime()
        c.longPressWork?.cancel()
        c.longPressWork = nil
        c.isCursorDrag = true
        c.cursorAnchor = c.currentPoint
        c.cursorLastMoveTime = now
        c.cursorAccumX = 0
        c.cursorAccumY = 0
        contacts[id] = c
        stateMachine.markCommitted(touchID: c.numericID, cancelledByGesture: true)
        hideCalloutImmediately()
        cursorTrackpadActive = true
        cursorLastDir = 0
        cursorStepsEmitted = 0
        soundEngine.play(.modifier)
        syncAllLayersNow()
    }

    // MARK: - Auto-Repeat

    /// When OPDTouchControl itself is the frontmost application (`NSApp.isActive`),
    /// `Backspace` fires on `touchesBegan` / `touchesMoved` / repeat timers while a direct
    /// touch contact is still active on our same-process `OPDNonActivatingPanel`. macOS AppKit
    /// drops kernel-injected `keyDown(0x2A)` events targeted at an application that currently
    /// has an active touch/mouse interaction on one of its own windows, so tapping or swiping
    /// Backspace inside Control Center's password or text fields would otherwise delete nothing.
    /// Route in-process Backspace directly to the active `NSTextView` / `NSSecureTextView` field
    /// editor while keeping the zero-TCC HID path untouched for all external applications.
    private func deliverInProcessBackspaceIfApplicable(wordLevel: Bool, mods: UInt8) -> Bool {
        guard let app = NSApp,
              app.isActive,
              let textView = app.keyWindow?.firstResponder as? NSTextView,
              textView.isEditable else {
            return false
        }
        let isSecure = (textView.delegate is NSSecureTextField)
            || NSStringFromClass(type(of: textView)).contains("Secure")
        if mods == OPDHidMod.cmd {
            textView.deleteToBeginningOfLine(nil)
            return true
        }
        if (wordLevel || mods == OPDHidMod.opt) && !isSecure {
            textView.deleteWordBackward(nil)
            return true
        }
        if mods == 0 || (isSecure && (wordLevel || mods == OPDHidMod.opt)) {
            textView.deleteBackward(nil)
            return true
        }
        return false
    }

    private func scheduleBackspaceRepeat(for id: TouchContactID) {
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.contacts[id] != nil else { return }
            let timer = Timer(timeInterval: 0.055, repeats: true) { [weak self] t in
                Task { @MainActor [weak self] in
                    guard let self, self.contacts[id]?.repeatTimer === t else {
                        t.invalidate()
                        return
                    }
                    let now = CACurrentMediaTime()
                    guard let act = self.stateMachine.handleBackspaceRepeatTick(timestamp: now) else { return }
                    self.dispatchEngineActions([act], now: now)
                    if case .emitBackspace(wordLevel: true) = act { self.soundEngine.play(.delete) }
                }
            }
            RunLoop.main.add(timer, forMode: .common)
            self.contacts[id]?.repeatTimer = timer
        }
        contacts[id]?.longPressWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)
    }

    private func scheduleGenericRepeat(for id: TouchContactID, usage: UInt8) {
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.contacts[id] != nil else { return }
            let timer = Timer.scheduledTimer(withTimeInterval: 0.06, repeats: true) { [weak self] t in
                Task { @MainActor [weak self] in
                    guard let self, self.contacts[id] != nil else {
                        t.invalidate()
                        return
                    }
                    self.enqueueQuickTap(mods: self.effectiveAllMods(), usage: usage)
                }
            }
            self.contacts[id]?.repeatTimer = timer
        }
        contacts[id]?.longPressWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)
    }

    // MARK: - HID 6KRO Composer & Serialized Pulse Queue (Zero Overwrite / Zero Race!)

    private func effectiveAllMods() -> UInt8 {
        var m = modifierTracker.stickyMask()
        for (_, c) in contacts { m |= c.heldModBit }
        return m
    }

    private func isShiftPhysuallyHeld() -> Bool {
        contacts.values.contains { $0.heldModBit == OPDHidMod.shift }
    }

    var isShiftOneShotActive: Bool {
        modifierTracker.state(for: OPDHidMod.shift) == .oneShot
    }

    func clearOneShotModifiers() {
        if modifierTracker.consumeOneShots() {
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }

    private func isShiftVisuallyEngaged() -> Bool {
        modifierTracker.state(for: OPDHidMod.shift) != .off || isShiftPhysuallyHeld()
    }

    private func displayCharacter(_ label: String, shifted: String?, shift: Bool) -> String {
        let locked = isCapsLockOn && OPDKeyStrokeStateMachine.supportsCapsLock(label, shifted: shifted)
        return shift || locked ? (shifted ?? label.uppercased()) : label
    }

    private func isCmdVisuallyEngaged() -> Bool {
        modifierTracker.state(for: OPDHidMod.cmd) != .off || contacts.values.contains { $0.heldModBit == OPDHidMod.cmd }
    }

    private func consumeOneShotModifiersAfterKey() {
        if modifierTracker.consumeOneShots() {
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }

    private func syncHeldHidState() {
        var heldMods: UInt8 = 0
        var heldKeys: [UInt8] = []
        for (_, c) in contacts {
            heldMods |= c.heldModBit
            if c.heldHidUsage != 0 && !heldKeys.contains(c.heldHidUsage) {
                heldKeys.append(c.heldHidUsage)
            }
        }
        hidComposer.setHeld(mods: heldMods, keys: heldKeys)
        emitComposedReport()
    }

    private func emitComposedReport() {
        let rep = hidComposer.effectiveReport()
        guard rep != lastSentReport else { return }
        lastSentReport = rep
        if rep.mods == 0 && rep.keys.isEmpty {
            _ = bridge?.clearAllKeys()
            stopHeartbeat()
        } else {
            rep.keys.withUnsafeBufferPointer { ptr in
                _ = bridge?.sendKeyStateMods(rep.mods, keys: ptr.baseAddress, count: UInt32(ptr.count))
            }
            ensureHeartbeatRunning()
        }
    }

    private func enqueueQuickTap(mods: UInt8, usage: UInt8, isCursorStep: Bool = false, completion: (() -> Void)? = nil) {
        if isCursorStep {
            let pendingCursor = quickTapQueue.filter { $0.isCursorStep }.count
            if pendingCursor >= 3, let firstIdx = quickTapQueue.firstIndex(where: { $0.isCursorStep }) {
                quickTapQueue.remove(at: firstIdx)
            }
        }
        quickTapQueue.append(QueuedTap(mods: mods, usage: usage, isCursorStep: isCursorStep, completion: completion))
        if !quickTapDraining {
            drainNextQuickTap()
        }
    }

    private func drainNextQuickTap() {
        guard !quickTapQueue.isEmpty else {
            quickTapDraining = false
            return
        }
        quickTapDraining = true
        let next = quickTapQueue.removeFirst()
        hidComposer.beginPulse(mods: next.mods, usage: next.usage)
        emitComposedReport()
        onKeySent?()

        let holdDelay = next.isCursorStep ? 0.005 : 0.006
        let gapDelay  = next.isCursorStep ? 0.004 : 0.004
        DispatchQueue.main.asyncAfter(deadline: .now() + holdDelay) { [weak self] in
            guard let self else { return }
            self.hidComposer.endPulse()
            self.emitComposedReport()
            next.completion?()
            if self.quickTapQueue.isEmpty {
                self.quickTapDraining = false
            } else {
                DispatchQueue.main.asyncAfter(deadline: .now() + gapDelay) { [weak self] in
                    self?.drainNextQuickTap()
                }
            }
        }
    }

    private func ensureHeartbeatRunning() {
        guard watchdogHeartbeatTimer == nil else { return }
        watchdogHeartbeatTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let rep = self.hidComposer.effectiveReport()
                if rep.mods == 0 && rep.keys.isEmpty {
                    self.stopHeartbeat()
                } else {
                    rep.keys.withUnsafeBufferPointer { ptr in
                        _ = self.bridge?.sendKeyStateMods(rep.mods, keys: ptr.baseAddress, count: UInt32(ptr.count))
                    }
                }
            }
        }
    }

    private func stopHeartbeat() {
        watchdogHeartbeatTimer?.invalidate()
        watchdogHeartbeatTimer = nil
    }

    // MARK: - Visual Hold & Callout Helpers

    private func invalidateKeyRect(_ rect: NSRect) {
        _ = rect
        syncHighlightLayers()
    }

    private func scheduleVisualHoldCleanup() {
        let now = CACurrentMediaTime()
        var expiredAny = false
        for (kid, exp) in visualHoldUntil where exp <= now {
            visualHoldUntil.removeValue(forKey: kid)
            if visualHoldFrames.removeValue(forKey: kid) != nil { expiredAny = true }
        }
        if expiredAny {
            syncHighlightLayers()
        }
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        guard let earliest = visualHoldUntil.values.min() else { return }
        let delay = max(earliest - now + 0.002, 0.006)
        let work = DispatchWorkItem { [weak self] in
            self?.scheduleVisualHoldCleanup()
        }
        visualHoldCleanupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func showCallout(keyID: String, text: String, isFlick: Bool, cellFrame: NSRect) {
        guard inputContextKind != .password, isCompactFloating || isFlick else { return }
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = keyID
        delegate?.keyboardViewDidShowCallout(text: text, isFlick: isFlick, anchorRectInScreen: screenRect(forLocal: cellFrame))
    }

    private func hideCalloutImmediately() {
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        delegate?.keyboardViewDidHideCallout()
    }

    private func screenPoint(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return pt }
        return win.convertPoint(toScreen: convert(pt, to: nil))
    }

    private func screenRect(forLocal rect: NSRect) -> NSRect {
        guard let win = window else { return rect }
        return win.convertToScreen(convert(rect, to: nil))
    }

    // MARK: - Pure CALayer Rendering (Static Keyplane Layer + Pooled Highlight Layers)

    override func updateLayer() {
        syncStaticKeyplaneLayer()
        syncHighlightLayers()
        syncOverlayLayers()
    }

    /// Force-sync static keyplane & highlight layers synchronously (useful for tests/offscreen capture).
    func syncAllLayersNow() {
        syncStaticKeyplaneLayer()
        syncHighlightLayers()
        syncOverlayLayers()
    }

    private func syncStaticKeyplaneLayer() {
        ensureSublayersAttached()
        guard bounds.width > 4, bounds.height > 4 else { return }
        let shiftEngaged = isShiftVisuallyEngaged()
        let cmdEngaged = isCmdVisuallyEngaged()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        guard let baseImg = ensureStaticKeyplaneCache(shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged) else { return }
        guard displayedAtlas !== baseImg, let root = layer else { return }
        displayedAtlas = baseImg
        let palette = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        for id in highlightLayers.keys where cellByID[id] == nil {
            highlightLayers.removeValue(forKey: id)?.removeFromSuperlayer()
        }
        for cell in cells where cell.spec.role != .spacer {
            let id = cell.spec.id
            let face = highlightLayers[id] ?? CALayer()
            if face.superlayer == nil {
                face.actions = Self.noImplicitActions
                face.cornerCurve = .continuous
                root.insertSublayer(face, below: cursorHudLayer)
                highlightLayers[id] = face
            }
            face.frame = cell.frame
            face.contentsScale = scale
            if isShortcutBar {
                if isBarMiniOrb {
                    face.cornerRadius = OPDKeyboardGeometry.barMiniOrbSize / 2
                } else if cell.spec.role == .fnKey || cell.spec.role == .expandKeyboard {
                    face.cornerRadius = OPDKeyboardGeometry.barCornerRadius
                } else if id.hasPrefix("dp_") {
                    face.cornerRadius = OPDKeyboardGeometry.barDPadCornerRadius - OPDKeyboardGeometry.barDPadPad
                } else {
                    face.cornerRadius = min(cell.frame.width, cell.frame.height) / 2
                }
            } else {
                face.cornerRadius = kanaPlane && !isCompactFloating && id.hasPrefix("kana_") ? 1 : (isCompactFloating ? 8 : (isPortrait ? 10 : 12))
            }
            restoreFace(face, cell: cell, palette: palette)
        }
        barSeparatorLayer.isHidden = !isShortcutBar || barSeparatorRect.isEmpty
        if isShortcutBar, !barSeparatorRect.isEmpty {
            barSeparatorLayer.frame = barSeparatorRect
            barSeparatorLayer.backgroundColor = CGColor(gray: isDarkAppearance ? 1 : 0, alpha: isDarkAppearance ? 0.14 : 0.10)
        }
        grabberLayer.isHidden = !isCompactFloating
        if isCompactFloating {
            grabberLayer.frame = grabberRect
            grabberLayer.contentsScale = scale
            grabberLayer.contentsRect = atlasRect(grabberRect)
            grabberLayer.contents = baseImg
        }
    }

    private func atlasRect(_ rect: CGRect) -> CGRect {
        CGRect(x: rect.minX / bounds.width, y: rect.minY / bounds.height,
               width: rect.width / bounds.width, height: rect.height / bounds.height)
    }

    // Build the opposite endpoint offscreen. Never resize the view tracking the
    // fingers: doing so changes their local coordinates on the very next event.
    func transitionEndpoint(size: CGSize, floating: Bool) -> OPDMultiTouchKeyView {
        let other = OPDMultiTouchKeyView(frame: .zero)
        other.isDarkAppearance = isDarkAppearance
        other.isPortrait = isPortrait
        other.landscapeStyle = landscapeStyle
        other.inputContextKind = inputContextKind
        other.isChineseActive = isChineseActive
        other.currentSourceName = currentSourceName
        other.systemKeymap = systemKeymap
        other.japaneseMode = japaneseMode
        other.smallKana = smallKana
        other.currentLayer = currentLayer
        other.modifierTracker = modifierTracker
        other.isCapsLockOn = isCapsLockOn
        other.isCompactFloating = floating
        other.frame.size = size
        other.endpointScale = window?.backingScaleFactor
        other.atlasCache = atlasCache
        return other
    }

    struct TransitionKey {
        let id: String
        let frame: CGRect
        let glyph: CGRect
        let guide: CGRect?
        let radius: CGFloat
        let color: CGColor?
        let pointSize: CGFloat
        let offset: CGPoint
    }

    struct TransitionPlane {
        let size: CGSize
        let atlas: CGImage
        let keys: [TransitionKey]
    }

    func transitionPlane() -> TransitionPlane? {
        syncStaticKeyplaneLayer()
        guard let atlas = displayedAtlas else { return nil }
        let palette = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        var keys: [TransitionKey] = []
        for cell in cells {
            guard let face = highlightLayers[cell.spec.id] else { continue }
            let frame = cell.frame
            var glyph = frame
            var guide: CGRect?
            var offset = CGPoint.zero
            var pointSize: CGFloat = 1
            switch cell.spec.role {
            case .character:
                pointSize = min(isCompactFloating ? 23 : 21, frame.height * (isCompactFloating ? 0.65 : 0.48))
            case .modifier, .layerSwitch:
                let target = controlGlyphFrame(for: cell)
                offset = CGPoint(x: target.midX - frame.midX, y: target.midY - frame.midY)
            default: break
            }
            if !isCompactFloating, !kanaPlane,
               case .character(_, _, _, _, .some, _, _, _) = cell.spec.role {
                offset.y = frame.height * 0.18
                let cut = (frame.height * 0.41).rounded()
                guide = CGRect(x: frame.minX, y: frame.minY, width: frame.width, height: cut)
                glyph.origin.y += cut
                glyph.size.height -= cut
            }
            if case .space = cell.spec.role, !kanaPlane {
                offset = CGPoint(x: frame.width / 2, y: frame.height / 2)
            }
            keys.append(TransitionKey(id: cell.spec.id, frame: frame, glyph: glyph, guide: guide,
                                      radius: face.cornerRadius, color: capColor(cell, palette: palette, pressed: false),
                                      pointSize: max(1, pointSize), offset: offset))
        }
        if isCompactFloating {
            keys.append(TransitionKey(id: "grabber", frame: grabberRect, glyph: grabberRect,
                                      guide: nil, radius: 0, color: nil, pointSize: 1, offset: .zero))
        }
        return TransitionPlane(size: bounds.size, atlas: atlas, keys: keys)
    }

    private func restoreFace(_ face: CALayer, cell: OPDKeyCell, palette: OPDKeyboardPalette) {
        face.contentsRect = atlasRect(cell.frame)
        face.contents = displayedAtlas
        face.backgroundColor = capColor(cell, palette: palette, pressed: false)
    }

    private func usesAccent(_ cell: OPDKeyCell) -> Bool {
        if case .modifier(let bit, _, _) = cell.spec.role, bit != OPDHidMod.shift {
            return modifierTracker.state(for: bit) != .off
        }
        return cell.spec.style == .accent
    }

    private func capColor(_ cell: OPDKeyCell, palette: OPDKeyboardPalette, pressed: Bool) -> CGColor? {
        if isShortcutBar {
            // Unified Silver Frost neutral highlights (no saturated blue clash).
            if cell.spec.role == .fnKey && isSpecialKeyActive {
                return CGColor(gray: isDarkAppearance ? 1 : 0, alpha: isDarkAppearance ? 0.24 : 0.14)
            }
            if cell.spec.role == .expandKeyboard && isBarPinned {
                return CGColor(gray: isDarkAppearance ? 1 : 0,
                               alpha: isDarkAppearance ? (pressed ? 0.26 : 0.18) : (pressed ? 0.16 : 0.10))
            }
            if cell.spec.id.hasPrefix("dp_") {
                if cell.spec.id == "dp_ok" {
                    return CGColor(gray: isDarkAppearance ? 1 : 0,
                                   alpha: isDarkAppearance ? (pressed ? 0.26 : 0.16) : (pressed ? 0.16 : 0.10))
                }
                return CGColor(gray: isDarkAppearance ? 1 : 0,
                               alpha: isDarkAppearance ? (pressed ? 0.20 : 0.09) : (pressed ? 0.13 : 0.06))
            }
            if cell.spec.role == .dpad && (pressed || isDPadExpanded) {
                return CGColor(gray: isDarkAppearance ? 1 : 0, alpha: isDarkAppearance ? 0.18 : 0.11)
            }
            if pressed {
                return CGColor(gray: isDarkAppearance ? 1 : 0, alpha: isDarkAppearance ? 0.18 : 0.11)
            }
            return nil
        }
        if isCompactFloating && [.globe, .dictation, .dismiss].contains(cell.spec.role) { return nil }
        if cursorTrackpadActive { return CGColor(gray: 1, alpha: isDarkAppearance ? 0.08 : 0.32) }
        if usesAccent(cell) {
            return nsColor(pressed ? palette.accentKeyPressedBg : palette.accentKeyBg).cgColor
        }
        return nsColor(pressed ? palette.standardKeyPressedBg : palette.standardKeyBg).cgColor
    }

    private func syncHighlightLayers() {
        ensureSublayersAttached()
        let now = CACurrentMediaTime()
        var pressedIDs = Set<String>()
        var flickedIDs = Set<String>()
        var chordTargets = Set<String>()
        if !cursorTrackpadActive {
            for (_, c) in contacts {
                pressedIDs.insert(c.keyID)
                if c.didFlick || c.isPreviewingFlick { flickedIDs.insert(c.keyID) }
                if let tid = c.chordSlideTargetID { chordTargets.insert(tid) }
            }
            for (kid, exp) in visualHoldUntil where exp > now {
                pressedIDs.insert(kid)
            }
        }
        let unionIDs = pressedIDs.union(flickedIDs).union(chordTargets)
        guard !unionIDs.isEmpty || !activeHighlights.isEmpty else { return }
        let palette = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        for id in activeHighlights.subtracting(unionIDs) {
            if let face = highlightLayers[id], let cell = cellByID[id] {
                face.removeAnimation(forKey: "flick")
                restoreFace(face, cell: cell, palette: palette)
            }
        }
        activeHighlights = unionIDs
        let shiftEngaged = isShiftVisuallyEngaged()
        let cmdEngaged = isCmdVisuallyEngaged()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        for kid in unionIDs {
            guard let hl = highlightLayers[kid], let cell = cellByID[kid] else { continue }
            let isP = pressedIDs.contains(kid)
            let isF = flickedIDs.contains(kid)
            let isCT = chordTargets.contains(kid)
            guard let img = cachedPressedKeyImage(
                for: cell,
                isPressed: isP,
                isFlicking: isF,
                shiftEngaged: shiftEngaged,
                cmdEngaged: cmdEngaged,
                scale: scale
            ) else { continue }
            hl.contentsRect = CGRect(x: 0, y: 0, width: 1, height: 1)
            hl.backgroundColor = capColor(cell, palette: palette, pressed: isP || isCT)
            if (hl.contents as AnyObject?) !== (img as AnyObject) {
                if isF && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
                    let transition = CATransition()
                    transition.duration = 0.25
                    transition.type = .fade
                    hl.add(transition, forKey: "flick")
                }
                hl.contents = img
            }
        }
        highlightLayerUpdateCount &+= 1
    }

    private func syncOverlayLayers() {
        ensureSublayersAttached()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)

        if cursorTrackpadActive, bounds.width > 40, bounds.height > 40, !(isShortcutBar && barEdge.isVertical) {
            let wings = OPDKeyboardGeometry.wings(in: bounds)
            let right = contacts.values.contains { $0.isCursorDrag && wings.right.contains($0.startPoint) }
            let region = isSplitLayout ? (right ? wings.right : wings.left) : bounds
            let pillW = min(region.width - 16, isShortcutBar ? 220 : (isCompactFloating ? 210 : 254))
            let pillH: CGFloat = isShortcutBar ? min(32, bounds.height - 6) : (isCompactFloating ? 40 : 46)
            let pr = NSRect(x: round(region.midX - pillW * 0.5), y: round((bounds.height - pillH) * 0.5), width: pillW, height: pillH)
            cursorHudLayer.frame = pr
            cursorHudLayer.contentsScale = scale
            let hudImg = cachedCursorHudImage(size: pr.size, scale: scale)
            if (cursorHudLayer.contents as AnyObject?) !== (hudImg as AnyObject?) {
                cursorHudLayer.contents = hudImg
            }
            if cursorHudLayer.isHidden { cursorHudLayer.isHidden = false }
        } else if !cursorHudLayer.isHidden {
            cursorHudLayer.isHidden = true
        }

        if quickPathActive && quickPathPoints.count >= 2 {
            let cgPath = CGMutablePath()
            cgPath.move(to: quickPathPoints[0])
            for pt in quickPathPoints.dropFirst() {
                cgPath.addLine(to: pt)
            }
            quickPathLayer.frame = bounds
            quickPathLayer.path = cgPath
            quickPathLayer.isHidden = false
            quickPathLayerUpdateCount &+= 1
        } else if !quickPathLayer.isHidden {
            quickPathLayer.isHidden = true
            quickPathLayer.path = nil
        }
    }

    private func cachedPressedKeyImage(
        for cell: OPDKeyCell,
        isPressed: Bool,
        isFlicking: Bool,
        shiftEngaged: Bool,
        cmdEngaged: Bool,
        scale: CGFloat
    ) -> CGImage? {
        let key = "\(cell.frame.size)|\(currentLayer.rawValue)|\(inputContextKind.rawValue)|\(isChineseActive)|\(cell.spec.id)|\(isPressed ? 1 : 0)|\(isFlicking ? 1 : 0)|\(shiftEngaged ? 1 : 0)|\(cmdEngaged ? 1 : 0)|\(isDarkAppearance ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(Int((scale * 10).rounded()))"
        if let hit = pressedKeyImageCache[key] { return hit }
        let w = cell.frame.width
        let h = cell.frame.height
        guard w > 1, h > 1 else { return nil }
        let pxW = max(1, Int(round(w * scale)))
        let pxH = max(1, Int(round(h * scale)))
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
        ctx.translateBy(x: 0, y: h)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.translateBy(x: -cell.frame.minX, y: -cell.frame.minY)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)
        drawKeyCell(
            cell,
            isPressed: isPressed,
            isFlicking: isFlicking,
            shiftEngaged: shiftEngaged,
            cmdEngaged: cmdEngaged,
            in: ctx
        )
        NSGraphicsContext.restoreGraphicsState()

        guard let img = ctx.makeImage() else { return nil }
        if pressedKeyImageCache.count >= 128 {
            pressedKeyImageCache.removeAll(keepingCapacity: true)
        }
        pressedKeyImageCache[key] = img
        return img
    }

    private func cachedCursorHudImage(size: NSSize, scale: CGFloat) -> CGImage? {
        let key = "\(cursorLastDir)|\(cursorSelectingText ? 1 : 0)|\(isDarkAppearance ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(Int(round(size.width)))x\(Int(round(size.height)))@\(Int((scale * 10).rounded()))"
        if let hit = cursorHudImageCache[key] { return hit }
        cursorHudCacheMissCount &+= 1
        guard let img = renderCursorHudImage(size: size, scale: scale) else { return nil }
        if cursorHudImageCache.count >= 24 {
            cursorHudImageCache.removeAll(keepingCapacity: true)
        }
        cursorHudImageCache[key] = img
        return img
    }

    private func renderCursorHudImage(size: NSSize, scale: CGFloat) -> CGImage? {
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
        drawCursorTrackpadHUD(in: NSRect(origin: .zero, size: size), ctx: ctx)
        NSGraphicsContext.restoreGraphicsState()
        return ctx.makeImage()
    }

    override func draw(_ dirtyRect: NSRect) {
        // Not invoked when wantsUpdateLayer == true; kept only as a fallback for legacy callers.
        fullViewDrawCount &+= 1
        syncAllLayersNow()
    }

    private func drawCursorTrackpadHUD(in pr: NSRect, ctx: CGContext) {
        let path = NSBezierPath(roundedRect: pr, xRadius: pr.height * 0.5, yRadius: pr.height * 0.5)
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        nsColor(pal.accentKeyBg).setFill()
        path.fill()
        NSColor.white.withAlphaComponent(0.35).setStroke()
        path.lineWidth = 0.8
        path.stroke()

        let dirSym: String
        switch cursorLastDir {
        case OPDHidKey.leftArrow:  dirSym = "arrow.left"
        case OPDHidKey.rightArrow: dirSym = "arrow.right"
        case OPDHidKey.upArrow:    dirSym = "arrow.up"
        case OPDHidKey.downArrow:  dirSym = "arrow.down"
        default:                   dirSym = "hand.draw"
        }
        drawSFSymbol(dirSym, pointSize: 14.5, weight: .semibold, in: NSRect(x: pr.minX + 14, y: pr.minY, width: 20, height: pr.height), color: .white, ctx: ctx)
        let hudText = cursorSelectingText ? OPDL10n.s(en: "Selection mode · Drag to select text", zh: "选区模式 · 拖动选择文本") : OPDL10n.s(en: "Cursor trackpad · Second finger tap to select words", zh: "光标触控板 · 第二指轻点选字")
        drawCenteredText(hudText, in: NSRect(x: pr.minX + 36, y: pr.minY, width: pr.width - 44, height: pr.height), font: .systemFont(ofSize: 12.5, weight: .semibold), color: .white)
    }

    // On the 13-inch iPad the side controls share an axis 24 pt from the
    // outer edge and sit about 20 pt above the bottom of a 61 pt key.
    func controlGlyphFrame(for cell: OPDKeyCell, labelWidth: CGFloat = 0) -> CGRect {
        let frame = cell.frame
        guard !isCompactFloating, !isSplitLayout, !kanaPlane, !isShortcutBar else { return frame }
        let leading: Bool
        if let space = cellByID["space"]?.frame, space.minY == frame.minY {
            leading = frame.midX < space.midX
        } else {
            leading = frame.midX < bounds.midX
        }
        let inset = min(24, max(16, frame.width * 0.36))
        let axis = min(frame.width / 2, inset + max(0, labelWidth / 2 - 10))
        let x = leading ? frame.minX + axis : frame.maxX - axis
        let y = frame.maxY - max(20, frame.height * 0.32)
        return frame.offsetBy(dx: x - frame.midX, dy: max(0, y - frame.midY))
    }

    private func drawKeyCell(
        _ cell: OPDKeyCell,
        isPressed: Bool,
        isFlicking: Bool,
        shiftEngaged: Bool,
        cmdEngaged: Bool,
        in ctx: CGContext
    ) {
        if case .spacer = cell.spec.role { return }
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        if cursorTrackpadActive { return }
        let gr = cell.frame
        var modState: OPDModifierState = .off
        if case .modifier(let bit, _, _) = cell.spec.role {
            modState = modifierTracker.state(for: bit)
        }
        let fgColor = nsColor(usesAccent(cell) ? pal.accentFg : pal.primaryFg)
        let secColor = nsColor(pal.secondaryFg)
        let symbolSize: CGFloat = isShortcutBar
            ? ((cell.spec.role == .expandKeyboard || cell.spec.role == .fnKey) ? 15.5 : 14.5)
            : min(isCompactFloating ? 18 : 21, min(gr.width * 0.50, gr.height * 0.50))
        let symbolWeight: NSFont.Weight = isShortcutBar ? .semibold : .regular

        func drawControl(_ symbol: String) {
            drawSFSymbol(symbol, pointSize: symbolSize, weight: symbolWeight,
                         in: controlGlyphFrame(for: cell), color: fgColor, ctx: ctx)
        }

        func drawLabel(_ text: String, size: CGFloat, weight: NSFont.Weight = .regular, rounded: Bool = false) {
            let base = NSFont.systemFont(ofSize: size, weight: weight)
            let font: NSFont
            if rounded, let desc = base.fontDescriptor.withDesign(.rounded), let f = NSFont(descriptor: desc, size: size) {
                font = f
            } else {
                font = base
            }
            let width = (text as NSString).size(withAttributes: [.font: font]).width
            drawCenteredText(text, in: controlGlyphFrame(for: cell, labelWidth: width), font: font, color: fgColor)
        }

        if modState == .locked {
            let ul = NSRect(x: controlGlyphFrame(for: cell).midX - 8, y: gr.maxY - 5, width: 16, height: 2.0)
            fgColor.setFill()
            NSBezierPath(roundedRect: ul, xRadius: 1, yRadius: 1).fill()
        }

        switch cell.spec.role {
        case .character(_, _, let label, let shiftedLabel, let flickLabel, _, _, _):
            let mainText = displayCharacter(label, shifted: shiftedLabel, shift: shiftEngaged)
            if kanaPlane {
                let size = min(mainText.count > 1 ? 15 : 21, gr.height * 0.54, gr.width / CGFloat(mainText.count))
                drawCenteredText(mainText, in: gr, font: .systemFont(ofSize: size), color: fgColor)
                return
            }
            let guide = isCompactFloating ? nil : flickLabel
            let punctuation = (cell.spec.id == "comma" || cell.spec.id == "dot") && label.first?.isPunctuation == true && guide != nil
            let mainSize = min(isCompactFloating ? 23 : 21, gr.height * (isCompactFloating ? 0.65 : 0.48))
            let mainFont = NSFont.systemFont(ofSize: mainSize)
            let guideFont = NSFont.systemFont(ofSize: min(12, gr.height * 0.26))
            let guideColor = fgColor.withAlphaComponent(isDarkAppearance ? 0.40 : 0.29)
            let lower = gr.offsetBy(dx: 0, dy: gr.height * 0.18)
            let upper = gr.offsetBy(dx: 0, dy: -gr.height * 0.25)
            if let guide, isFlicking {
                drawCenteredText(guide, in: gr, font: mainFont, color: fgColor)
            } else if let guide, punctuation {
                drawCenteredText(guide, in: upper.offsetBy(dx: 0, dy: 5), font: mainFont, color: fgColor)
                drawCenteredText(label, in: lower, font: mainFont, color: fgColor)
            } else {
                drawCenteredText(mainText, in: guide == nil ? gr : lower, font: mainFont, color: fgColor)
                if let guide {
                    let hint = cmdEngaged ? OPDModifierTracker.cmdShortcutHints[label.lowercased()] : nil
                    drawCenteredText(hint ?? guide, in: upper, font: guideFont, color: hint == nil ? guideColor : secColor)
                }
            }

        case .kanaModifier:
            drawCenteredText(smallKana ? "小" : "゛゜小", in: gr, font: .systemFont(ofSize: min(17, gr.width / 3)),
                             color: smallKana ? nsColor(pal.accentKeyBg) : fgColor)
        case .japaneseMode(let label):
            drawLabel(label, size: min(17, gr.width / 3.4))
        case .space:
            if kanaPlane {
                drawCenteredText("空白", in: gr, font: .systemFont(ofSize: 16), color: fgColor)
                return
            }
            let source = japaneseMode == .romaji || japaneseMode == .latin ? "あ" : currentSourceName.contains("拼音") ? "拼" : (currentSourceName == "ABC" ? "A" : currentSourceName)
            let font = NSFont.systemFont(ofSize: isCompactFloating ? 12 : 14)
            let attr: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: fgColor.withAlphaComponent(0.26)]
            let size = (source as NSString).size(withAttributes: attr)
            if size.width < gr.width - 12 {
                (source as NSString).draw(at: NSPoint(x: gr.maxX - size.width - 6, y: gr.maxY - size.height - 3), withAttributes: attr)
            }

        case .enter:
            if let lbl = cell.spec.secondaryHint, !lbl.isEmpty, gr.width >= 58 {
                let size = min(isPortrait ? 15 : 20, gr.height * 0.46, (gr.width - 12) / CGFloat(lbl.count))
                drawLabel(lbl, size: size)
            } else if let sym = cell.spec.sfSymbol {
                drawControl(sym)
            }

        case .layerSwitch(_, let label):
            drawLabel(label, size: min(18, gr.width * 0.34))

        case .literalText(let text):
            drawLabel(text, size: min(21, gr.height * 0.48, gr.width * 0.72))

        case .modifier(let bit, let sym, _):
            let filled = (bit == OPDHidMod.shift && (modState != .off || contacts.values.contains { $0.heldModBit == bit })) ? "shift.fill" : sym
            drawControl(filled)

        case .capsLock:
            drawControl(isCapsLockOn ? "capslock.fill" : "capslock")

        case .backspace:
            drawControl(isPressed ? "delete.left.fill" : "delete.left")

        case .fnKey:
            if let short = barSpecialKey.shortLabel {
                drawLabel(short, size: 12, weight: .semibold, rounded: true)
            } else {
                drawSFSymbol(barSpecialKey.sfSymbol, pointSize: 15.5, weight: .semibold, in: gr, color: fgColor, ctx: ctx)
            }

        case .dpad:
            drawControl(isDarkAppearance ? "dpad.fill" : "dpad")

        case .cursorPad:
            drawControl("character.cursor.ibeam")

        case .barEdgeCycle:
            drawControl(barEdge.symbol)

        case .expandKeyboard:
            drawControl(cell.spec.sfSymbol ?? "keyboard")
            if isBarPinned {
                let badge = NSRect(x: gr.maxX - 13, y: gr.minY + 4, width: 9, height: 9)
                drawSFSymbol("pin.fill", pointSize: 8, weight: .semibold, in: badge, color: fgColor, ctx: ctx)
            }

        default:
            if let sym = cell.spec.sfSymbol {
                drawControl(sym)
            } else if case .combo(_, _, _, let label) = cell.spec.role, !label.isEmpty {
                let sz: CGFloat = isShortcutBar ? min(13.5, max(10.5, (gr.width - 4) / CGFloat(max(2, label.count)) * 1.15)) : min(18, gr.width * 0.34)
                drawLabel(label, size: sz, weight: isShortcutBar ? .semibold : .regular, rounded: isShortcutBar)
            }
        }
    }

    private func nsColor(_ c: OPDRGBA) -> NSColor {
        NSColor(srgbRed: c.r, green: c.g, blue: c.b, alpha: c.a)
    }

    private func drawCenteredText(_ text: String, in rect: NSRect, font: NSFont, color: NSColor) {
        let attr: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let sz = (text as NSString).size(withAttributes: attr)
        (text as NSString).draw(at: NSPoint(x: round(rect.midX - sz.width * 0.5), y: round(rect.midY - sz.height * 0.5)), withAttributes: attr)
    }

    private func drawSFSymbol(_ name: String, pointSize: CGFloat, weight: NSFont.Weight, in rect: NSRect, color: NSColor, ctx: CGContext) {
        _ = ctx
        guard let img = cachedTintedSymbol(name: name, pointSize: pointSize, weight: weight, color: color) else { return }
        let isz = img.size
        img.draw(in: NSRect(x: round(rect.midX - isz.width * 0.5), y: round(rect.midY - isz.height * 0.5), width: isz.width, height: isz.height))
    }

    private func cachedTintedSymbol(name: String, pointSize: CGFloat, weight: NSFont.Weight, color: NSColor) -> NSImage? {
        let rgb = color.usingColorSpace(.sRGB) ?? color
        let key = "\(name)|\(Int((pointSize * 10).rounded()))|\(Int((weight.rawValue * 100).rounded()))|\(Int(rgb.redComponent * 255)),\(Int(rgb.greenComponent * 255)),\(Int(rgb.blueComponent * 255)),\(Int(rgb.alphaComponent * 255))"
        if let hit = symbolCache[key] { return hit }
        let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
        guard let base = NSImage(systemSymbolName: name, accessibilityDescription: name)?.withSymbolConfiguration(cfg) else { return nil }
        let tinted = NSImage(size: base.size, flipped: false) { dst in
            base.draw(in: dst)
            color.set()
            dst.fill(using: .sourceAtop)
            return true
        }
        tinted.isTemplate = false
        if symbolCache.count > 256 { symbolCache.removeAll(keepingCapacity: true) }
        symbolCache[key] = tinted
        return tinted
    }
}
