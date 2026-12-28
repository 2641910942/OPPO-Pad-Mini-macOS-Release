// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox

extension KeySender {
    static func copy(_ pid: pid_t) { sendKey(CGKeyCode(kVK_ANSI_C), flags: .maskCommand, targetPid: pid) }
    static func cut(_ pid: pid_t) { sendKey(CGKeyCode(kVK_ANSI_X), flags: .maskCommand, targetPid: pid) }
    static func paste(_ pid: pid_t) { sendKey(CGKeyCode(kVK_ANSI_V), flags: .maskCommand, targetPid: pid) }
    static func selectAll(_ pid: pid_t) { sendKey(CGKeyCode(kVK_ANSI_A), flags: .maskCommand, targetPid: pid) }

    static func searchWeb(selectedText: String) {
        guard !IsSecureEventInputEnabled(),
              let url = OPDSelectionCheck.searchURL(text: selectedText, locale: .current) else { return }
        NSWorkspace.shared.open(url)
    }
}

// MARK: - Selection menu items

private final class PillTextButton: OPDOverlayButton {
    let titleText: String
    private static let font = NSFont.menuFont(ofSize: 14)

    init(title: String, onTap: @escaping () -> Void) {
        self.titleText = title
        super.init(frame: .zero)
        self.onTap = onTap
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override var intrinsicContentSize: NSSize {
        let textW = (titleText as NSString).size(withAttributes: [.font: Self.font]).width
        return NSSize(width: max(50, ceil(textW + 24)), height: 40)
    }

    override func draw(_ dirtyRect: NSRect) {
        if isPressed {
            let r = bounds.insetBy(dx: 1, dy: 4)
            NSColor.selectedContentBackgroundColor.setFill()
            NSBezierPath(roundedRect: r, xRadius: 9, yRadius: 9).fill()
        }
        let attrs: [NSAttributedString.Key: Any] = [
            .font: Self.font,
            .foregroundColor: isPressed ? NSColor.selectedMenuItemTextColor : NSColor.labelColor
        ]
        let sz = (titleText as NSString).size(withAttributes: attrs)
        let tr = NSRect(
            x: floor((bounds.width - sz.width) / 2),
            y: floor((bounds.height - sz.height) / 2) + 0.5,
            width: ceil(sz.width),
            height: ceil(sz.height)
        )
        (titleText as NSString).draw(in: tr, withAttributes: attrs)
    }
}

// MARK: - Floating selection menu

struct MenuAction {
    let title: String
    let symbol: String
    let keepOpenAfterTap: Bool
    let action: () -> Void
}

final class ActionBarController {
    private let pillHeight: CGFloat = 40

    private let panel: OPDTouchOverlayPanel
    private let pillStack: NSStackView

    private var hideTimer: Timer?
    private var showGeneration: Int = 0

    var onScrollOrGestureInterrupt: (() -> Void)?
    var isVisible: Bool { panel.isVisible }

    init() {
        let initialRect = NSRect(x: 0, y: 0, width: 240, height: pillHeight)
        panel = OPDTouchOverlayPanel(contentRect: initialRect)
        let backdrop = NSVisualEffectView(frame: initialRect)
        backdrop.material = .menu
        backdrop.blendingMode = .behindWindow
        // Keep the menu active while the document retains keyboard focus.
        backdrop.state = .active
        backdrop.applyRoundedMask(radius: 14)

        pillStack = NSStackView()
        pillStack.orientation = .horizontal
        pillStack.alignment = .centerY
        pillStack.spacing = 0
        pillStack.edgeInsets = NSEdgeInsets(top: 0, left: 8, bottom: 0, right: 8)
        pillStack.wantsLayer = true
        pillStack.translatesAutoresizingMaskIntoConstraints = false

        backdrop.addSubview(pillStack)

        NSLayoutConstraint.activate([
            pillStack.centerXAnchor.constraint(equalTo: backdrop.centerXAnchor),
            pillStack.centerYAnchor.constraint(equalTo: backdrop.centerYAnchor)
        ])

        panel.contentView = backdrop
        panel.onScrollOrGestureInterrupt = { [weak self] in
            self?.hideImmediately()
            self?.onScrollOrGestureInterrupt?()
        }
    }

    func showPill(
        nearCocoaPoint pt: NSPoint,
        isExactSelectionBounds: Bool,
        avoiding keyboard: NSRect?,
        pillActions: [MenuAction]
    ) {
        guard !pillActions.isEmpty else { return }
        hideTimer?.invalidate()
        hideTimer = nil

        showGeneration += 1
        let gen = showGeneration

        clearButtons()

        let cancelOnMulti: () -> Void = { [weak self] in
            self?.hideImmediately()
            self?.onScrollOrGestureInterrupt?()
        }

        var totalW: CGFloat = 16
        for item in pillActions {
            let btn = PillTextButton(title: item.title) { [weak self] in
                guard let self, self.showGeneration == gen, self.panel.isVisible, !IsSecureEventInputEnabled() else { return }
                item.action()
                if item.keepOpenAfterTap {
                    self.resetAutoHideTimer()
                } else {
                    self.hideImmediately()
                }
            }
            btn.onMultiTouchCancel = cancelOnMulti
            btn.translatesAutoresizingMaskIntoConstraints = false
            let sz = btn.intrinsicContentSize
            NSLayoutConstraint.activate([
                btn.widthAnchor.constraint(equalToConstant: sz.width),
                btn.heightAnchor.constraint(equalToConstant: pillHeight)
            ])
            pillStack.addArrangedSubview(btn)
            totalW += sz.width
        }

        pillStack.isHidden = false
        pillStack.alphaValue = 1

        let barSize = NSSize(width: max(ceil(totalW), 108), height: pillHeight)
        guard let screen = CoordHelper.screenContaining(cocoaPoint: pt) else {
            hideImmediately()
            return
        }
        let vf = screen.visibleFrame

        let yOffsetAbove: CGFloat = isExactSelectionBounds ? 18 : 36
        let yOffsetBelow: CGFloat = isExactSelectionBounds ? 18 : 30

        var x = pt.x - barSize.width / 2
        var y = pt.y + yOffsetAbove
        if y + barSize.height > vf.maxY - 8 {
            y = pt.y - barSize.height - yOffsetBelow
        }
        x = max(vf.minX + 10, min(x, vf.maxX - barSize.width - 10))
        y = max(vf.minY + 10, min(y, vf.maxY - barSize.height - 10))

        let proposed = NSRect(origin: NSPoint(x: round(x), y: round(y)), size: barSize)
        let targetFrame = OPDSelectionCheck.toolbarFrame(proposed, avoiding: keyboard, visible: vf)
        panel.setFrame(targetFrame, display: true)
        panel.invalidateShadow()

        if !panel.isVisible {
            panel.alphaValue = 0.0
            panel.orderFrontRegardless()
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.15
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                panel.animator().alphaValue = 1.0
            }, completionHandler: { [weak self] in
                guard let self, self.showGeneration == gen else { return }
                self.panel.alphaValue = 1.0
                self.panel.invalidateShadow()
            })
        } else {
            panel.alphaValue = 1.0
            panel.orderFrontRegardless()
        }

        OPDTouchLog.debug("showPill gen=\(gen) frame=(\(Int(targetFrame.origin.x)),\(Int(targetFrame.origin.y)),\(Int(targetFrame.width))x\(Int(targetFrame.height)))")
        resetAutoHideTimer()
    }

    private func resetAutoHideTimer() {
        hideTimer?.invalidate()
        hideTimer = Timer.scheduledTimer(withTimeInterval: 9.0, repeats: false) { [weak self] _ in
            self?.hideImmediately()
        }
    }

    private func clearButtons() {
        for button in pillStack.arrangedSubviews {
            pillStack.removeArrangedSubview(button)
            button.removeFromSuperview()
        }
    }

    func hideImmediately() {
        // Drop action closures holding a selection as soon as the pill closes.
        clearButtons()
        showGeneration += 1
        hideTimer?.invalidate()
        hideTimer = nil
        if panel.isVisible {
            panel.orderOut(nil)
            panel.alphaValue = 1.0
        }
    }

    func contains(cocoaPoint pt: NSPoint) -> Bool {
        panel.isVisible && panel.frame.insetBy(dx: -4, dy: -4).contains(pt)
    }
}
