// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import SwiftUI

@MainActor
final class OPDWindowLayout: ObservableObject, OPDTouchConsumer {
    private static let preference = "OPDThreeFingerWindowPull"
    @Published var tilingEnabled = UserDefaults.standard.bool(forKey: OPDWindowLayout.preference) {
        didSet {
            UserDefaults.standard.set(tilingEnabled, forKey: Self.preference)
            settingsChanged?()
        }
    }
    @Published private(set) var trusted = AXIsProcessTrusted()
    var settingsChanged: (() -> Void)?
    var requested: Bool { tilingEnabled }
    let needsPointerAccess = false
    private let fullScreenManager = FullScreenManager()
    private lazy var fullScreenHandle = FullScreenHandleController()
    @Published private(set) var previewTarget: NSRunningApplication?
    private var previewObserver: NSObjectProtocol?

    init() {
        fullScreenManager.onStateChanged = { [weak self] snapshot in
            self?.fullScreenHandle.update(for: snapshot)
        }
        fullScreenHandle.onPlacementSelected = { [weak self] placement, pid, frame in
            self?.fullScreenManager.perform(placement: placement, preferredPid: pid, preferredScreenFrame: frame)
        }
    }

    func update(available: Bool, directTouch: Bool, trusted: Bool) {
        if self.trusted != trusted { self.trusted = trusted }
        let enabled = available && directTouch && tilingEnabled
        guard enabled != fullScreenManager.isEnabled else { return }
        fullScreenManager.isEnabled = enabled
        if !enabled {
            cancelPreview()
            fullScreenHandle.hideImmediately()
        }
    }

    func receive(_ points: [OPDTouchPoint], in frame: CGRect) {
        guard fullScreenManager.isEnabled else { return }
        fullScreenHandle.handleTouches(points, screenFrame: frame)
    }

    func cancelTouches() {
        guard fullScreenManager.isEnabled else { return }
        cancelPreview()
        fullScreenHandle.cancelPull()
        fullScreenHandle.hideImmediately()
        fullScreenManager.refreshNow()
    }

    func rememberFrontWindow() {
        cancelPreview()
        guard fullScreenManager.isEnabled,
              let app = NSWorkspace.shared.frontmostApplication,
              app.processIdentifier != ProcessInfo.processInfo.processIdentifier else { return }
        previewTarget = app
    }

    private func cancelPreview() {
        previewTarget = nil
        if let previewObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(previewObserver)
            self.previewObserver = nil
        }
    }

    func presentWindowPanel() {
        guard fullScreenManager.isEnabled, let app = previewTarget, !app.isTerminated else { return }
        cancelPreview()
        let target = app.processIdentifier
        guard app.activate(options: []) else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22) { [weak self] in
            guard let self, self.fullScreenManager.isEnabled, !IsSecureEventInputEnabled(),
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == target,
                  let screen = opdBuiltinNSScreen() else { return }
            self.fullScreenManager.refreshNow()
            self.fullScreenHandle.showPreview(for: target, on: screen)
            self.previewObserver = NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main
            ) { [weak self] _ in
                MainActor.assumeIsolated {
                    self?.fullScreenHandle.hideImmediately()
                    self?.cancelPreview()
                }
            }
        }
    }
}

extension KeySender {
    /// Native macOS Toggle Full Screen (Control + Command + F)
    static func toggleFullScreen(for pid: pid_t) {
        sendKey(CGKeyCode(kVK_ANSI_F), flags: [.maskControl, .maskCommand], targetPid: pid)
    }
    /// Escape key fallback for borderless / HTML5 video full screen
    static func escape(for pid: pid_t) { sendKey(CGKeyCode(kVK_Escape), flags: [], targetPid: pid) }
}

struct OPDWindowLayoutSettings: View {
    @ObservedObject var enhancements: OPDWindowLayout

    var body: some View {
        Section(OPDL10n.s(en: "Window Layout", zh: "窗口排版")) {
            Toggle(OPDL10n.s(en: "Three-Finger Swipe Down in Full Screen", zh: "全屏三指下滑"), isOn: $enhancements.tilingEnabled)
            if enhancements.tilingEnabled {
                Text(OPDL10n.s(
                    en: "In direct touch mode, pull down to show window layouts. Pull farther to exit full screen.",
                    zh: "直触模式下，轻拉显示窗口排版，继续下拉退出全屏。"))
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            if enhancements.tilingEnabled && !enhancements.trusted {
                Button(OPDL10n.s(en: "Allow Accessibility Access…", zh: "开启设备控制和数据访问…")) {
                    OPDTouchSession.requestAccessibility()
                }
            }
        }
    }
}
