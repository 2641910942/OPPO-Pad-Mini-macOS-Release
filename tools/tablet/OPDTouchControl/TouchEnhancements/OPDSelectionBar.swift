// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import SwiftUI

@MainActor
final class OPDSelectionBar: ObservableObject, OPDTouchConsumer {
    private enum Keys {
        static let selection = "OPDSelectionMode"
        static let handles = "OPDSelectionHandles"
    }

    @Published var selectionMode = OPDSelectionMode(rawValue: UserDefaults.standard.string(forKey: Keys.selection) ?? "") ?? .off {
        didSet {
            UserDefaults.standard.set(selectionMode.rawValue, forKey: Keys.selection)
            settingsChanged?()
        }
    }
    @Published var showHandles = UserDefaults.standard.object(forKey: Keys.handles) as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(showHandles, forKey: Keys.handles)
            if !showHandles { handlesController.hide() }
        }
    }
    @Published private(set) var source: OPDPointerSource = .unknown
    @Published private(set) var trusted = AXIsProcessTrusted()
    @Published private(set) var pointerUnavailable = false
    private var directTouch = false
    private var observingSelection = false
    var requested: Bool { selectionMode != .off }
    var needsPointerAccess: Bool { selectionMode == .automatic }
    var settingsChanged: (() -> Void)?
    weak var keyboard: OPDKeyboardController?
    private let inputMonitor = InputSourceMonitor()
    private let touchDetector = OPDSelectionTouchTracker()
    private let selectionMonitor = SelectionMonitor()
    private lazy var actionBar = ActionBarController()
    private lazy var handlesController = SelectionHandlesController()

    func requestInputMonitoring() {
        _ = CGRequestListenEventAccess()
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_ListenEvent") {
            NSWorkspace.shared.open(url)
        }
    }

    func update(available: Bool, directTouch: Bool, trusted: Bool) {
        self.directTouch = directTouch
        if self.trusted != trusted { self.trusted = trusted }
        let wantsSelection = available && requested
        if wantsSelection != observingSelection {
            observingSelection = wantsSelection
            if wantsSelection {
                wireControllers()
                selectionMonitor.start()
            } else {
                selectionMonitor.setEnabled(false, skipExistingSelection: false)
                selectionMonitor.stop()
                touchDetector.reset()
                actionBar.hideImmediately()
                handlesController.hide(pointerTakeover: true)
            }
        }
        let detectPointer = wantsSelection && directTouch && selectionMode == .automatic
        if detectPointer {
            inputMonitor.start()
        } else {
            inputMonitor.stop()
        }
        pointerUnavailable = detectPointer && !inputMonitor.isRunning
        if wantsSelection { applySelectionMode() }
    }

    func receive(_ points: [OPDTouchPoint], in frame: CGRect) {
        if observingSelection { touchDetector.update(points) }
    }

    func cancelTouches() {
        touchDetector.reset()
        inputMonitor.resetMotion()
        if observingSelection { selectionMonitor.dismissSelection() }
    }

    private func applySelectionMode() {
        let current = directTouch ? inputMonitor.source : .pointer
        if current != source { source = current }
        let enabled = observingSelection && selectionMode.enablesSelection(source: current, directTouch: directTouch)
        guard enabled != selectionMonitor.isEnabled else { return }
        selectionMonitor.setEnabled(enabled, skipExistingSelection: selectionMode == .automatic)
        if !enabled {
            actionBar.hideImmediately()
            handlesController.hide(pointerTakeover: current == .pointer)
        }
    }

    private func wireControllers() {
        touchDetector.onTouchBegan = { [weak self] in
            guard let self, self.selectionMode == .automatic else { return }
            self.inputMonitor.touchBegan()
        }
        inputMonitor.onChange = { [weak self] in self?.applySelectionMode() }
        selectionMonitor.onPointerAction = { [weak self] event in
            guard let self else { return }
            let detector = self.touchDetector
            self.inputMonitor.trackpadAction(event, touchActive: detector.isAnyFingerDown,
                                             lastTouch: detector.lastTouchUptime)
        }
        handlesController.onSyntheticPointerMove = { [weak self] in self?.inputMonitor.resetMotion() }
        selectionMonitor.isPointInsideOwnUI = { [weak self] pt in
            guard let self else { return false }
            return self.actionBar.contains(cocoaPoint: pt)
                || self.handlesController.contains(cocoaPoint: pt)
                || (self.keyboard?.containsScreenPoint(pt) ?? false)
        }
        selectionMonitor.isDraggingHandle = { [weak self] in
            self?.handlesController.isDragging ?? false
        }
        selectionMonitor.isBarVisible = { [weak self] in self?.actionBar.isVisible ?? false }
        selectionMonitor.hardwareTouchAnchorProvider = { [weak self] in
            guard let det = self?.touchDetector else {
                return (.zero, 0, false)
            }
            return (det.lastTouchAnchorCocoa, det.lastTouchUptime, det.isAnyFingerDown)
        }
        touchDetector.onSingleTouchLift = { [weak self] anchorCocoa, dragDist, duration, wasVertScroll in
            self?.selectionMonitor.handleDirectTouchLift(
                anchorCocoa: anchorCocoa,
                dragDist: dragDist,
                duration: duration,
                wasVerticalScroll: wasVertScroll
            )
        }
        touchDetector.onSingleFingerVerticalScroll = { [weak self] in
            self?.selectionMonitor.handleSingleFingerVerticalScroll()
        }
        touchDetector.onTwoFingerTouchBegan = { [weak self] in
            self?.selectionMonitor.handleTwoFingerTouchBegan()
        }
        selectionMonitor.onDismissRequested = { [weak self] in
            self?.actionBar.hideImmediately()
            self?.handlesController.hide()
        }
        selectionMonitor.onScrollPauseRequested = { [weak self] in
            self?.actionBar.hideImmediately()
            self?.handlesController.hide()
        }
        selectionMonitor.onSelectionDetected = { [weak self] barPt, isExact, snap in
            self?.presentSelectionUI(at: barPt, isExactBounds: isExact, snapshot: snap)
        }

        actionBar.onScrollOrGestureInterrupt = { [weak self] in
            self?.selectionMonitor.notifyScrollOrGesture()
        }
        handlesController.onScrollStarted = { [weak self] in
            self?.selectionMonitor.notifyScrollOrGesture()
        }
        handlesController.onDragCancelled = { [weak self] in
            self?.selectionMonitor.dismissSelection()
        }
        handlesController.onDragStarted = { [weak self] in
            self?.selectionMonitor.invalidateReads()
            self?.actionBar.hideImmediately()
        }
        handlesController.onDragFinished = { [weak self] midTopPt in
            self?.selectionMonitor.refreshAfterHandleDrag(fallbackCocoaPt: midTopPt)
        }
    }

    private func presentSelectionUI(at cocoaPt: NSPoint, isExactBounds: Bool, snapshot: SelectionSnapshot) {
        guard CoordHelper.screenContaining(cocoaPoint: cocoaPt) != nil else {
            selectionMonitor.dismissSelection()
            return
        }
        if showHandles, let geom = snapshot.handleGeometry, let window = snapshot.focus.window {
            handlesController.show(geometry: geom, pid: snapshot.pid, window: window)
        } else {
            handlesController.hide()
        }

        let copyAction = MenuAction(title: OPDL10n.s(en: "Copy", zh: "拷贝"), symbol: "doc.on.doc", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.copy)
        }
        let cutAction = MenuAction(title: OPDL10n.s(en: "Cut", zh: "剪切"), symbol: "scissors", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.cut)
        }
        let pasteAction = MenuAction(title: OPDL10n.s(en: "Paste", zh: "粘贴"), symbol: "doc.on.clipboard", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.paste)
        }
        let searchAction = MenuAction(title: OPDL10n.s(en: "Search Web", zh: "搜索网页"), symbol: "magnifyingglass", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot) { _ in KeySender.searchWeb(selectedText: snapshot.selectedText) }
        }
        let selectAllAction = MenuAction(title: OPDL10n.s(en: "Select All", zh: "全选"), symbol: "selection.pin.in.out", keepOpenAfterTap: true) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, keepOpen: true, action: KeySender.selectAll)
        }

        var pillActions: [MenuAction] = []
        if snapshot.hasSelection {
            pillActions.append(copyAction)
            if snapshot.canCut { pillActions.append(cutAction) }
            if snapshot.canPaste { pillActions.append(pasteAction) }
            pillActions.append(selectAllAction)
            if let identity = snapshot.identity, !identity.text.isEmpty {
                pillActions.append(searchAction)
            }
        } else {
            if snapshot.canPaste { pillActions.append(pasteAction) }
            pillActions.append(selectAllAction)
        }

        actionBar.showPill(
            nearCocoaPoint: cocoaPt,
            isExactSelectionBounds: isExactBounds,
            avoiding: keyboard?.isVisible == true ? keyboard?.currentPanelFrame : nil,
            pillActions: pillActions
        )
    }
}

private extension OPDPointerSource {
    var title: String {
        switch self {
        case .unknown: return OPDL10n.s(en: "Waiting for input", zh: "等待输入")
        case .touch: return OPDL10n.s(en: "Touchscreen", zh: "触摸屏")
        case .pointer: return OPDL10n.s(en: "Mouse / Trackpad", zh: "鼠标 / 触控板")
        }
    }
}

private extension OPDSelectionMode {
    var title: String {
        switch self {
        case .off: return OPDL10n.s(en: "Off", zh: "关闭")
        case .automatic: return OPDL10n.s(en: "Automatic", zh: "自动识别")
        case .always: return OPDL10n.s(en: "Always On", zh: "始终启用")
        }
    }
}

struct OPDSelectionSettings: View {
    @ObservedObject var enhancements: OPDSelectionBar

    var body: some View {
        Section(OPDL10n.s(en: "Touch Selection", zh: "触屏选字")) {
            Picker(OPDL10n.s(en: "Selection Toolbar", zh: "选字浮条"), selection: $enhancements.selectionMode) {
                ForEach(OPDSelectionMode.allCases, id: \.self) { mode in
                    Text(mode.title).tag(mode)
                }
            }
            if enhancements.selectionMode != .off {
                Toggle(OPDL10n.s(en: "Show Selection Handles", zh: "显示选区拉杆"), isOn: $enhancements.showHandles)
                if enhancements.selectionMode == .automatic {
                    LabeledContent(OPDL10n.s(en: "Current Input", zh: "当前输入"), value: enhancements.source.title)
                }
            }
            if enhancements.requested && !enhancements.trusted {
                Button(OPDL10n.s(en: "Allow Accessibility Access…", zh: "开启辅助功能权限…")) {
                    OPDTouchSession.requestAccessibility()
                }
            }
            if enhancements.pointerUnavailable {
                Button(OPDL10n.s(en: "Allow Input Monitoring to Detect a Mouse…", zh: "开启输入监控以识别外接鼠标…")) {
                    enhancements.requestInputMonitoring()
                }
            }
        }
    }
}
