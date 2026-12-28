// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import QuartzCore

// MARK: - 3-Finger Pull Status Content View

private final class PullStatusContentView: NSView {
    var isTriggered = false {
        didSet {
            if oldValue != isTriggered { needsDisplay = true }
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        self.wantsLayer = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func draw(_ dirtyRect: NSRect) {
        if isTriggered {
            let inset = bounds.insetBy(dx: 2, dy: 2)
            NSColor.controlAccentColor.withAlphaComponent(0.20).setFill()
            NSBezierPath(roundedRect: inset, xRadius: inset.height / 2, yRadius: inset.height / 2).fill()
        }

        let symbolName = isTriggered ? "arrow.down.right.and.arrow.up.left" : "chevron.compact.down"
        let title = isTriggered
            ? OPDL10n.s(en: "Release to Exit Full Screen", zh: "松手退出全屏")
            : OPDL10n.s(en: "Layouts · Pull Farther to Exit", zh: "松手排版窗口 · 再滑退全屏")
        let fg: NSColor = isTriggered
            ? NSColor.controlAccentColor
            : NSColor.labelColor.withAlphaComponent(0.90)

        let font = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: fg]
        let textSz = (title as NSString).size(withAttributes: attrs)

        let iconDim: CGFloat = 14
        let gap: CGFloat = 6
        let totalW = iconDim + gap + textSz.width
        let startX = floor((bounds.width - totalW) / 2)

        if let base = NSImage(systemSymbolName: symbolName, accessibilityDescription: title) {
            let cfg = NSImage.SymbolConfiguration(pointSize: 13, weight: .semibold)
            if let img = base.withSymbolConfiguration(cfg)?.copy() as? NSImage {
                img.isTemplate = true
                let scale = min(iconDim / max(img.size.width, 1), iconDim / max(img.size.height, 1))
                let iw = img.size.width * scale
                let ih = img.size.height * scale
                let ir = NSRect(
                    x: startX + (iconDim - iw) / 2,
                    y: floor((bounds.height - ih) / 2),
                    width: iw,
                    height: ih
                )
                NSGraphicsContext.saveGraphicsState()
                fg.set()
                img.draw(in: ir, from: .zero, operation: .sourceOver, fraction: 1.0)
                NSGraphicsContext.restoreGraphicsState()
            }
        }

        let tr = NSRect(
            x: startX + iconDim + gap,
            y: floor((bounds.height - textSz.height) / 2) + 0.5,
            width: ceil(textSz.width),
            height: ceil(textSz.height)
        )
        (title as NSString).draw(in: tr, withAttributes: attrs)
    }
}

// MARK: - Native macOS Green-Button Window Tiling Card Views

private enum TilingGlyphKind {
    case leftHalf
    case rightHalf
    case topHalf
    case bottomHalf
    case fill
    case arrangeLeftRight
    case arrangeLeftRightQuarters
    case arrangeQuarters
}

private final class TilingSectionHeaderView: NSView {
    let title: String
    var detailText: String = "" {
        didSet {
            if oldValue != detailText { needsDisplay = true }
        }
    }

    init(title: String) {
        self.title = title
        super.init(frame: .zero)
        self.wantsLayer = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func draw(_ dirtyRect: NSRect) {
        let titleAttrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 11.5, weight: .medium),
            .foregroundColor: NSColor.secondaryLabelColor
        ]
        let tsz = (title as NSString).size(withAttributes: titleAttrs)
        let tr = NSRect(x: 16, y: floor((bounds.height - tsz.height) / 2), width: ceil(tsz.width), height: ceil(tsz.height))
        (title as NSString).draw(in: tr, withAttributes: titleAttrs)

        if !detailText.isEmpty {
            let detailAttrs: [NSAttributedString.Key: Any] = [
                .font: NSFont.systemFont(ofSize: 11.0, weight: .medium),
                .foregroundColor: NSColor.tertiaryLabelColor
            ]
            let dsz = (detailText as NSString).size(withAttributes: detailAttrs)
            let dr = NSRect(
                x: bounds.width - 16 - ceil(dsz.width),
                y: floor((bounds.height - dsz.height) / 2),
                width: ceil(dsz.width),
                height: ceil(dsz.height)
            )
            (detailText as NSString).draw(in: dr, withAttributes: detailAttrs)
        }
    }
}

private final class TilingGlyphTileButton: OPDOverlayButton {
    let kind: TilingGlyphKind
    let label: String
    var onActiveLabelChanged: ((String?) -> Void)?

    private var isHovered = false {
        didSet {
            if oldValue != isHovered {
                needsDisplay = true
                onActiveLabelChanged?(isHovered || isPressed ? label : nil)
            }
        }
    }
    private var trackingArea: NSTrackingArea?

    override var isPressed: Bool {
        didSet {
            if oldValue != isPressed {
                onActiveLabelChanged?(isPressed || isHovered ? label : nil)
            }
        }
    }

    init(kind: TilingGlyphKind, label: String, onTap: @escaping () -> Void) {
        self.kind = kind
        self.label = label
        super.init(frame: .zero)
        self.onTap = onTap
        self.toolTip = label
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let ta = trackingArea { removeTrackingArea(ta) }
        let ta = NSTrackingArea(
            rect: .zero,
            options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        trackingArea = ta
    }

    override func mouseEntered(with event: NSEvent) { isHovered = true }
    override func mouseExited(with event: NSEvent) { isHovered = false }

    override func draw(_ dirtyRect: NSRect) {
        if isPressed || isHovered {
            let bgAlpha: CGFloat = isPressed ? 0.14 : 0.08
            NSColor.labelColor.withAlphaComponent(bgAlpha).setFill()
            let bgRect = bounds.insetBy(dx: 2, dy: 2)
            NSBezierPath(roundedRect: bgRect, xRadius: 10, yRadius: 10).fill()
        }

        // Authentic macOS Sequoia/Tahoe 28x20 rounded screen thumbnail
        let frameW: CGFloat = 28
        let frameH: CGFloat = 20
        let outer = NSRect(
            x: round((bounds.width - frameW) / 2) + 0.5,
            y: round((bounds.height - frameH) / 2) + 0.5,
            width: frameW - 1,
            height: frameH - 1
        )

        let activeBoost: CGFloat = (isPressed || isHovered) ? 0.14 : 0.0
        let strokeColor = NSColor.labelColor.withAlphaComponent(min(1.0, 0.72 + activeBoost))
        let primaryFill = NSColor.labelColor.withAlphaComponent(min(1.0, 0.84 + activeBoost))
        let secondaryFill = NSColor.labelColor.withAlphaComponent(min(1.0, 0.25 + activeBoost * 0.4))

        let outerPath = NSBezierPath(roundedRect: outer, xRadius: 4.0, yRadius: 4.0)
        outerPath.lineWidth = 1.4
        strokeColor.setStroke()
        outerPath.stroke()

        // Inner layout region inside screen bezel
        let inner = outer.insetBy(dx: 2.6, dy: 2.6)
        let paneR: CGFloat = 1.8
        let gap: CGFloat = 1.8

        func fillPane(_ rect: NSRect, color: NSColor) {
            color.setFill()
            NSBezierPath(roundedRect: rect, xRadius: paneR, yRadius: paneR).fill()
        }

        let halfW = (inner.width - gap) / 2.0
        let halfH = (inner.height - gap) / 2.0

        switch kind {
        case .leftHalf:
            fillPane(NSRect(x: inner.minX, y: inner.minY, width: halfW, height: inner.height), color: primaryFill)

        case .rightHalf:
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.minY, width: halfW, height: inner.height), color: primaryFill)

        case .topHalf:
            fillPane(NSRect(x: inner.minX, y: inner.maxY - halfH, width: inner.width, height: halfH), color: primaryFill)

        case .bottomHalf:
            fillPane(NSRect(x: inner.minX, y: inner.minY, width: inner.width, height: halfH), color: primaryFill)

        case .fill:
            fillPane(inner, color: primaryFill)

        case .arrangeLeftRight:
            fillPane(NSRect(x: inner.minX, y: inner.minY, width: halfW, height: inner.height), color: primaryFill)
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.minY, width: halfW, height: inner.height), color: secondaryFill)

        case .arrangeLeftRightQuarters:
            fillPane(NSRect(x: inner.minX, y: inner.minY, width: halfW, height: inner.height), color: primaryFill)
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.maxY - halfH, width: halfW, height: halfH), color: secondaryFill)
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.minY, width: halfW, height: halfH), color: secondaryFill)

        case .arrangeQuarters:
            fillPane(NSRect(x: inner.minX, y: inner.maxY - halfH, width: halfW, height: halfH), color: primaryFill)
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.maxY - halfH, width: halfW, height: halfH), color: primaryFill)
            fillPane(NSRect(x: inner.minX, y: inner.minY, width: halfW, height: halfH), color: primaryFill)
            fillPane(NSRect(x: inner.maxX - halfW, y: inner.minY, width: halfW, height: halfH), color: primaryFill)
        }
    }
}

private final class TilingHairlineView: NSView {
    override func draw(_ dirtyRect: NSRect) {
        NSColor.labelColor.withAlphaComponent(0.11).setFill()
        NSRect(x: 16, y: floor(bounds.midY), width: max(0, bounds.width - 32), height: 0.5).fill()
    }
}

private final class TilingFullScreenRowButton: OPDOverlayButton {
    var titleText: String = OPDL10n.s(en: "Exit Full Screen", zh: "退出全屏") {
        didSet {
            if oldValue != titleText { needsDisplay = true }
        }
    }
    var isFullScreenMode: Bool = true {
        didSet {
            if oldValue != isFullScreenMode { needsDisplay = true }
        }
    }

    private var isHovered = false {
        didSet {
            if oldValue != isHovered { needsDisplay = true }
        }
    }
    private var trackingArea: NSTrackingArea?

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let ta = trackingArea { removeTrackingArea(ta) }
        let ta = NSTrackingArea(
            rect: .zero,
            options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        trackingArea = ta
    }

    override func mouseEntered(with event: NSEvent) { isHovered = true }
    override func mouseExited(with event: NSEvent) { isHovered = false }

    override func draw(_ dirtyRect: NSRect) {
        if isPressed || isHovered {
            let bgAlpha: CGFloat = isPressed ? 0.13 : 0.07
            NSColor.labelColor.withAlphaComponent(bgAlpha).setFill()
            let r = bounds.insetBy(dx: 8, dy: 2)
            NSBezierPath(roundedRect: r, xRadius: 10, yRadius: 10).fill()
        }

        let fg = NSColor.labelColor.withAlphaComponent(0.88)
        let iconFg = NSColor.labelColor.withAlphaComponent(0.76)

        // Left icon matching native macOS green-button popover bottom row
        let symbolName = isFullScreenMode ? "arrow.down.right.and.arrow.up.left" : "rectangle.split.2x1"
        if let base = NSImage(systemSymbolName: symbolName, accessibilityDescription: titleText) {
            let cfg = NSImage.SymbolConfiguration(pointSize: 13.5, weight: .regular)
            if let img = base.withSymbolConfiguration(cfg)?.copy() as? NSImage {
                img.isTemplate = true
                let maxDim: CGFloat = 15
                let scale = min(maxDim / max(img.size.width, 1), maxDim / max(img.size.height, 1))
                let iw = img.size.width * scale
                let ih = img.size.height * scale
                let ir = NSRect(x: 18 + (maxDim - iw) / 2, y: floor((bounds.height - ih) / 2), width: iw, height: ih)
                NSGraphicsContext.saveGraphicsState()
                iconFg.set()
                img.draw(in: ir, from: .zero, operation: .sourceOver, fraction: 1.0)
                NSGraphicsContext.restoreGraphicsState()
            }
        }

        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 13.5, weight: .regular),
            .foregroundColor: fg
        ]
        let sz = (titleText as NSString).size(withAttributes: attrs)
        let tr = NSRect(
            x: 41,
            y: floor((bounds.height - sz.height) / 2) + 0.5,
            width: ceil(sz.width),
            height: ceil(sz.height)
        )
        (titleText as NSString).draw(in: tr, withAttributes: attrs)

        // Subtle right chevron matching native macOS popover row
        if let chevBase = NSImage(systemSymbolName: "chevron.right", accessibilityDescription: nil) {
            let cfg = NSImage.SymbolConfiguration(pointSize: 11, weight: .semibold)
            if let img = chevBase.withSymbolConfiguration(cfg)?.copy() as? NSImage {
                img.isTemplate = true
                let h: CGFloat = 11
                let w: CGFloat = img.size.height > 0 ? h * (img.size.width / img.size.height) : 7
                let ir = NSRect(x: bounds.width - 20 - w, y: floor((bounds.height - h) / 2), width: w, height: h)
                NSGraphicsContext.saveGraphicsState()
                NSColor.labelColor.withAlphaComponent(0.42).set()
                img.draw(in: ir, from: .zero, operation: .sourceOver, fraction: 1.0)
                NSGraphicsContext.restoreGraphicsState()
            }
        }
    }
}

// MARK: - Full-Screen 3-Finger Swipe-Down Native Window Tiling Card Controller

final class FullScreenHandleController {
    private enum Mode {
        case hidden
        case pulling
        case expanded
    }

    private let pullPillW: CGFloat = 224
    private let pullPillH: CGFloat = 38
    private let pullBaseTopMargin: CGFloat = 20

    private let cardWidth: CGFloat = 252
    private let cardHeight: CGFloat = 218
    private let cardCornerRadius: CGFloat = 20
    private let cardTopMargin: CGFloat = 46

    private let panel: OPDTouchOverlayPanel
    private let glassSurface: LiquidGlassSurfaceView
    private let pullStatusView: PullStatusContentView
    private let cardStack: NSStackView
    private let moveHeader: TilingSectionHeaderView
    private let arrangeHeader: TilingSectionHeaderView
    private let fullScreenRow: TilingFullScreenRowButton
    private var pull = OPDWindowPull()
    private var awaitingRelease = false

    private var mode: Mode = .hidden
    private var transitionToken: Int = 0
    private var activeScreenFrame: NSRect = .zero
    private var currentSnapshot: FullScreenSnapshot = .none
    private var previewPID: pid_t?
    private var isPreviewMode: Bool { previewPID != nil }
    private var suppressUntilUptime: TimeInterval = 0
    private var pullTriggered = false

    private var autoHideTimer: Timer?

    var isVisible: Bool { panel.isVisible }

    var onPlacementSelected: ((WindowPlacement, pid_t, NSRect) -> Void)?

    init() {
        let initialRect = NSRect(x: 0, y: 0, width: pullPillW, height: pullPillH)
        panel = OPDTouchOverlayPanel(contentRect: initialRect)
        panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle]
        panel.canHide = false
        panel.hasShadow = true

        glassSurface = LiquidGlassSurfaceView(
            frame: initialRect,
            cornerRadius: pullPillH / 2
        )

        pullStatusView = PullStatusContentView(frame: glassSurface.bounds)
        pullStatusView.autoresizingMask = [.width, .height]
        pullStatusView.isHidden = true

        moveHeader = TilingSectionHeaderView(title: OPDL10n.s(en: "Move & Resize", zh: "移动与调整大小"))
        arrangeHeader = TilingSectionHeaderView(title: OPDL10n.s(en: "Fill & Arrange", zh: "填充与排列"))
        fullScreenRow = TilingFullScreenRowButton(frame: .zero)

        cardStack = NSStackView()
        cardStack.orientation = .vertical
        cardStack.alignment = .centerX
        cardStack.spacing = 0
        cardStack.edgeInsets = NSEdgeInsets(top: 12, left: 0, bottom: 10, right: 0)
        cardStack.wantsLayer = true
        cardStack.isHidden = true
        cardStack.alphaValue = 0
        cardStack.translatesAutoresizingMaskIntoConstraints = false

        let host = glassSurface.contentContainer
        host.addSubview(pullStatusView)
        host.addSubview(cardStack)

        NSLayoutConstraint.activate([
            cardStack.centerXAnchor.constraint(equalTo: host.centerXAnchor),
            cardStack.topAnchor.constraint(equalTo: host.topAnchor)
        ])

        panel.contentView = glassSurface

        buildTilingCard()
        wireCallbacks()
    }

    private func buildTilingCard() {
        for sub in cardStack.arrangedSubviews {
            cardStack.removeArrangedSubview(sub)
            sub.removeFromSuperview()
        }

        let cancelOnMulti: () -> Void = { [weak self] in
            self?.dismissAnimated()
        }

        func addHeader(_ hdr: TilingSectionHeaderView) {
            hdr.translatesAutoresizingMaskIntoConstraints = false
            NSLayoutConstraint.activate([
                hdr.widthAnchor.constraint(equalToConstant: cardWidth),
                hdr.heightAnchor.constraint(equalToConstant: 20)
            ])
            cardStack.addArrangedSubview(hdr)
        }

        func addTileRow(_ items: [(TilingGlyphKind, String, WindowPlacement)], header: TilingSectionHeaderView) {
            let row = NSStackView()
            row.orientation = .horizontal
            row.alignment = .centerY
            row.spacing = 4
            row.edgeInsets = NSEdgeInsets(top: 4, left: 12, bottom: 2, right: 12)
            row.translatesAutoresizingMaskIntoConstraints = false

            for (kind, label, placement) in items {
                let tile = TilingGlyphTileButton(kind: kind, label: label) { [weak self] in
                    self?.triggerPlacement(placement)
                }
                tile.onMultiTouchCancel = cancelOnMulti
                tile.onActiveLabelChanged = { [weak header] text in
                    header?.detailText = text ?? ""
                }
                tile.translatesAutoresizingMaskIntoConstraints = false
                NSLayoutConstraint.activate([
                    tile.widthAnchor.constraint(equalToConstant: 54),
                    tile.heightAnchor.constraint(equalToConstant: 40)
                ])
                row.addArrangedSubview(tile)
            }

            NSLayoutConstraint.activate([
                row.widthAnchor.constraint(equalToConstant: cardWidth),
                row.heightAnchor.constraint(equalToConstant: 46)
            ])
            cardStack.addArrangedSubview(row)
        }

        func addDivider() {
            let div = TilingHairlineView()
            div.translatesAutoresizingMaskIntoConstraints = false
            NSLayoutConstraint.activate([
                div.widthAnchor.constraint(equalToConstant: cardWidth),
                div.heightAnchor.constraint(equalToConstant: 13)
            ])
            cardStack.addArrangedSubview(div)
        }

        // Section 1: 移动与调整大小 (左半屏 / 右半屏 / 上半屏 / 下半屏)
        addHeader(moveHeader)
        addTileRow([
            (.leftHalf, OPDL10n.s(en: "Left", zh: "左侧"), .leftHalf),
            (.rightHalf, OPDL10n.s(en: "Right", zh: "右侧"), .rightHalf),
            (.topHalf, OPDL10n.s(en: "Top", zh: "顶部"), .topHalf),
            (.bottomHalf, OPDL10n.s(en: "Bottom", zh: "底部"), .bottomHalf)
        ], header: moveHeader)

        addDivider()

        // Section 2: 填充与排列 (填充 / 左右排列 / 左一右二 / 四宫格)
        addHeader(arrangeHeader)
        addTileRow([
            (.fill, OPDL10n.s(en: "Fill", zh: "填充"), .fill),
            (.arrangeLeftRight, OPDL10n.s(en: "Side by Side", zh: "左右排列"), .arrangeLeftRight),
            (.arrangeLeftRightQuarters, OPDL10n.s(en: "One Left, Two Right", zh: "左一右二"), .arrangeLeftRightQuarters),
            (.arrangeQuarters, OPDL10n.s(en: "Quarters", zh: "四宫格"), .arrangeQuarters)
        ], header: arrangeHeader)

        addDivider()

        // Section 3: Bottom Full-Screen toggle row (退出全屏 / 全屏)
        fullScreenRow.onTap = { [weak self] in
            guard let self else { return }
            let action: WindowPlacement = self.fullScreenRow.isFullScreenMode ? .exitOnly : .enterFullScreen
            self.triggerPlacement(action)
        }
        fullScreenRow.onMultiTouchCancel = cancelOnMulti
        fullScreenRow.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            fullScreenRow.widthAnchor.constraint(equalToConstant: cardWidth),
            fullScreenRow.heightAnchor.constraint(equalToConstant: 38)
        ])
        cardStack.addArrangedSubview(fullScreenRow)
    }

    private func wireCallbacks() {
        panel.onScrollOrGestureInterrupt = { [weak self] in
            self?.collapseIfExpanded()
        }
    }

    func handleTouches(_ points: [OPDTouchPoint], screenFrame: NSRect) {
        if awaitingRelease {
            if points.isEmpty { awaitingRelease = false }
            return
        }
        if mode == .expanded {
            if let first = points.first, !contains(cocoaPoint: first.position) { collapseIfExpanded() }
            return
        }
        let now = ProcessInfo.processInfo.systemUptime
        guard currentSnapshot.isFullScreen, screenFrame == currentSnapshot.screenFrame,
              now >= suppressUntilUptime else { return }
        switch pull.update(points, now: now) {
        case .progress(let dy, let ready): handleThreeFingerPull(dy: dy, readyToExit: ready)
        case .showPanel:
            awaitingRelease = !points.isEmpty
            handleThreeFingerCommit(exitImmediately: false)
        case .exitFullScreen: handleThreeFingerCommit(exitImmediately: true)
        case .cancel: handleThreeFingerCancel()
        case nil: break
        }
    }

    func cancelPull() {
        awaitingRelease = false
        pull.reset()
        if mode == .pulling { handleThreeFingerCancel() }
    }

    func update(for snapshot: FullScreenSnapshot) {
        let switchingTarget = currentSnapshot.targetPid != snapshot.targetPid || currentSnapshot.screenFrame != snapshot.screenFrame
        if switchingTarget && previewPID != snapshot.targetPid {
            hideImmediately()
        }
        currentSnapshot = snapshot
        if mode == .expanded { syncFullScreenRow() }
        if snapshot.isFullScreen {
            activeScreenFrame = snapshot.screenFrame
        } else if !isPreviewMode {
            hideImmediately()
        }
    }

    func showPreview(for pid: pid_t, on screen: NSScreen) {
        previewPID = pid
        suppressUntilUptime = 0
        activeScreenFrame = screen.frame
        showTilingCard(fromPulling: false)
    }

    func collapseIfExpanded() {
        guard mode == .expanded else { return }
        dismissAnimated()
    }

    func hideImmediately() {
        autoHideTimer?.invalidate()
        autoHideTimer = nil

        transitionToken += 1
        awaitingRelease = false
        previewPID = nil
        mode = .hidden
        pullTriggered = false

        if panel.isVisible {
            panel.orderOut(nil)
            panel.alphaValue = 1.0
        }
        cardStack.isHidden = true
        cardStack.alphaValue = 0
        pullStatusView.isHidden = true
        moveHeader.detailText = ""
        arrangeHeader.detailText = ""
        pull.reset()
    }

    func contains(cocoaPoint pt: NSPoint) -> Bool {
        panel.isVisible && panel.frame.insetBy(dx: -4, dy: -4).contains(pt)
    }

    // MARK: - 3-Finger Swipe Handlers

    private func handleThreeFingerPull(dy: CGFloat, readyToExit: Bool) {
        guard currentSnapshot.isFullScreen else { return }
        guard ProcessInfo.processInfo.systemUptime >= suppressUntilUptime else { return }
        guard activeScreenFrame.width > 0 else { return }

        if mode != .pulling {
            autoHideTimer?.invalidate()
            autoHideTimer = nil
            transitionToken += 1
            mode = .pulling
            pullTriggered = readyToExit

            cardStack.isHidden = true
            cardStack.alphaValue = 0
            pullStatusView.isTriggered = readyToExit
            pullStatusView.alphaValue = 0
            pullStatusView.isHidden = false

            let targetFrame = pullPanelFrame(on: activeScreenFrame, dropOffset: rubberBand(dy))
            glassSurface.currentCornerRadius = pullPillH / 2
            panel.setFrame(targetFrame, display: true)
            panel.alphaValue = 1.0
            panel.orderFrontRegardless()
            panel.invalidateShadow()

            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.12
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                pullStatusView.animator().alphaValue = 1.0
            }
            return
        }

        if readyToExit != pullTriggered {
            pullTriggered = readyToExit
            pullStatusView.isTriggered = readyToExit
            NSHapticFeedbackManager.defaultPerformer.perform(.alignment, performanceTime: .now)
        }

        let targetFrame = pullPanelFrame(on: activeScreenFrame, dropOffset: rubberBand(dy))
        panel.setFrameOrigin(targetFrame.origin)
    }

    private func handleThreeFingerCommit(exitImmediately: Bool) {
        guard mode == .pulling else { return }

        if exitImmediately {
            triggerPlacement(.exitOnly)
        } else {
            showTilingCard(fromPulling: true)
        }
    }

    private func handleThreeFingerCancel() {
        guard mode == .pulling else { return }
        dismissAnimated()
    }

    // MARK: - Geometry & Transitions

    private func pullPanelFrame(on screenFrame: NSRect, dropOffset: CGFloat) -> NSRect {
        let clampedDrop = max(0, dropOffset)
        return NSRect(
            x: round(screenFrame.midX - pullPillW / 2),
            y: round(screenFrame.maxY - pullPillH - pullBaseTopMargin - clampedDrop),
            width: pullPillW,
            height: pullPillH
        )
    }

    private func cardPanelFrame(on screenFrame: NSRect) -> NSRect {
        let x = round(screenFrame.midX - cardWidth / 2)
        let y = round(max(screenFrame.minY + 24, screenFrame.maxY - cardHeight - cardTopMargin))
        return NSRect(x: x, y: y, width: cardWidth, height: cardHeight)
    }

    private func rubberBand(_ rawDelta: CGFloat, maxTravel: CGFloat = 76) -> CGFloat {
        guard rawDelta > 0 else { return 0 }
        let linearLimit: CGFloat = 52
        if rawDelta <= linearLimit {
            return rawDelta * 0.78
        }
        let extra = rawDelta - linearLimit
        let damped = (maxTravel - linearLimit * 0.78) * CGFloat(1.0 - Foundation.exp(Double(-extra / 56.0)))
        return linearLimit * 0.78 + damped
    }

    private func syncFullScreenRow() {
        let inFS = currentSnapshot.isFullScreen && (previewPID == nil || previewPID == currentSnapshot.targetPid)
        fullScreenRow.isFullScreenMode = inFS
        fullScreenRow.titleText = inFS
            ? OPDL10n.s(en: "Exit Full Screen", zh: "退出全屏")
            : OPDL10n.s(en: "Full Screen", zh: "全屏")
    }

    private func showTilingCard(fromPulling: Bool) {
        guard activeScreenFrame.width > 0 else { return }
        autoHideTimer?.invalidate()
        autoHideTimer = nil
        transitionToken += 1
        let token = transitionToken

        mode = .expanded
        pullTriggered = false
        pull.reset()

        syncFullScreenRow()
        moveHeader.detailText = ""
        arrangeHeader.detailText = ""

        cardStack.alphaValue = 0
        cardStack.isHidden = false

        let targetFrame = cardPanelFrame(on: activeScreenFrame)
        glassSurface.currentCornerRadius = cardCornerRadius

        if fromPulling && panel.isVisible {
            panel.alphaValue = 1.0
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.09
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                pullStatusView.animator().alphaValue = 0
            } completionHandler: { [weak self] in
                guard let self, self.mode == .expanded else { return }
                self.pullStatusView.isHidden = true
                self.pullStatusView.alphaValue = 1
            }

            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.30
                ctx.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1.08, 0.34, 1.0)
                panel.animator().setFrame(targetFrame, display: true)
            } completionHandler: { [weak self] in
                guard let self, self.transitionToken == token else { return }
                self.panel.invalidateShadow()
            }
        } else {
            pullStatusView.isHidden = true
            var startFrame = targetFrame.insetBy(dx: 10, dy: 8)
            startFrame.origin.y += 12
            panel.setFrame(startFrame, display: true)
            panel.alphaValue = 0.0
            panel.orderFrontRegardless()
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.26
                ctx.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1.08, 0.34, 1.0)
                panel.animator().setFrame(targetFrame, display: true)
                panel.animator().alphaValue = 1.0
            } completionHandler: { [weak self] in
                guard let self, self.transitionToken == token else { return }
                self.panel.invalidateShadow()
            }
        }

        DispatchQueue.main.asyncAfter(deadline: .now() + 0.06) { [weak self] in
            guard let self, self.transitionToken == token, self.mode == .expanded else { return }
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.18
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                self.cardStack.animator().alphaValue = 1.0
            }
        }

        let timeout: TimeInterval = isPreviewMode ? 14.0 : 8.0
        autoHideTimer = Timer.scheduledTimer(withTimeInterval: timeout, repeats: false) { [weak self] _ in
            self?.dismissAnimated()
        }
    }

    private func dismissAnimated() {
        autoHideTimer?.invalidate()
        autoHideTimer = nil
        transitionToken += 1
        let token = transitionToken

        previewPID = nil
        mode = .hidden
        pullTriggered = false
        pull.dismissPanel()

        guard panel.isVisible else { return }

        var endFrame = panel.frame
        endFrame.origin.y += 12
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.20
            ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
            panel.animator().setFrame(endFrame, display: true)
            panel.animator().alphaValue = 0.0
        } completionHandler: { [weak self] in
            guard let self, self.transitionToken == token, self.mode == .hidden else { return }
            self.panel.orderOut(nil)
            self.panel.alphaValue = 1.0
            self.cardStack.isHidden = true
            self.cardStack.alphaValue = 0
            self.pullStatusView.isHidden = true
            self.moveHeader.detailText = ""
            self.arrangeHeader.detailText = ""
        }
    }

    private func triggerPlacement(_ placement: WindowPlacement) {
        guard mode == .expanded || mode == .pulling else { return }
        let target = previewPID ?? currentSnapshot.targetPid
        let frame = activeScreenFrame
        suppressUntilUptime = ProcessInfo.processInfo.systemUptime + 1.35
        hideImmediately()
        onPlacementSelected?(placement, target, frame)
    }
}

// MARK: - Window layout glass

final class LiquidGlassSurfaceView: NSView {
    private let contentHost = NSView()
    private var glassView: NSView?
    private var fallbackBackdrop: NSVisualEffectView?

    var currentCornerRadius: CGFloat = 22 {
        didSet { applyCornerRadius() }
    }

    var contentContainer: NSView { contentHost }

    init(frame: NSRect, cornerRadius: CGFloat) {
        self.currentCornerRadius = cornerRadius
        super.init(frame: frame)
        self.wantsLayer = true
        self.layer?.backgroundColor = NSColor.clear.cgColor
        self.autoresizingMask = [.width, .height]

        contentHost.wantsLayer = true
        contentHost.layer?.backgroundColor = NSColor.clear.cgColor
        contentHost.layer?.masksToBounds = true
        contentHost.autoresizingMask = [.width, .height]

        if #available(macOS 26.0, *) {
            let g = NSGlassEffectView(frame: bounds)
            g.style = .regular
            g.cornerRadius = cornerRadius
            g.tintColor = nil
            g.clipsToBounds = true
            g.autoresizingMask = [.width, .height]
            contentHost.frame = g.bounds
            g.contentView = contentHost
            addSubview(g)
            glassView = g
        } else {
            let ve = NSVisualEffectView(frame: bounds)
            ve.material = .hudWindow
            ve.blendingMode = .behindWindow
            ve.state = .active
            ve.applyRoundedMask(radius: cornerRadius)
            ve.autoresizingMask = [.width, .height]
            contentHost.frame = ve.bounds
            ve.addSubview(contentHost)
            addSubview(ve)
            fallbackBackdrop = ve
        }
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    private func applyCornerRadius() {
        if #available(macOS 26.0, *), let g = glassView as? NSGlassEffectView {
            g.cornerRadius = currentCornerRadius
        } else {
            fallbackBackdrop?.applyRoundedMask(radius: currentCornerRadius)
        }
    }
}
