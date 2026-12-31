// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLockPinPadView — Floating iPadOS-style frosted-glass PIN popover hosted
// above the native Aqua lock screen's avatar and password field.
//
// Visual reference: rounded frosted-glass popover card with a downward pointer
// arrow, circular translucent digit keys (1..9 + 0, ABC/DEF sub-labels),
// bottom-left keyboard switch key, bottom-right delete key, and a compact top
// header with PIN dots and dismiss button.

import SwiftUI

// MARK: - Unified Apple Popover Bubble Shape (seamless card + downward pointer)

struct OPDLockPopoverBubbleShape: Shape {
    var cornerRadius: CGFloat = 24
    var arrowWidth: CGFloat = 36
    var arrowHeight: CGFloat = 14

    func path(in rect: CGRect) -> Path {
        let aH = min(arrowHeight, rect.height * 0.25)
        let bodyBottom = rect.maxY - aH
        let r = min(cornerRadius, rect.width * 0.5, max(0, bodyBottom - rect.minY) * 0.5)
        let midX = rect.midX
        let halfW = min(arrowWidth * 0.5, max(0, rect.width * 0.5 - r - 4))

        var p = Path()
        p.move(to: CGPoint(x: rect.minX + r, y: rect.minY))
        p.addLine(to: CGPoint(x: rect.maxX - r, y: rect.minY))
        p.addArc(center: CGPoint(x: rect.maxX - r, y: rect.minY + r),
                 radius: r, startAngle: .degrees(-90), endAngle: .degrees(0), clockwise: false)
        p.addLine(to: CGPoint(x: rect.maxX, y: bodyBottom - r))
        p.addArc(center: CGPoint(x: rect.maxX - r, y: bodyBottom - r),
                 radius: r, startAngle: .degrees(0), endAngle: .degrees(90), clockwise: false)

        if aH > 1 && halfW > 2 {
            // Smooth iPadOS NSPopover curved notch pointing straight down at the password field.
            p.addLine(to: CGPoint(x: midX + halfW, y: bodyBottom))
            p.addCurve(
                to: CGPoint(x: midX + 3.2, y: rect.maxY - 1.8),
                control1: CGPoint(x: midX + halfW * 0.55, y: bodyBottom),
                control2: CGPoint(x: midX + halfW * 0.32, y: rect.maxY - 4.5)
            )
            p.addQuadCurve(
                to: CGPoint(x: midX - 3.2, y: rect.maxY - 1.8),
                control: CGPoint(x: midX, y: rect.maxY + 0.6)
            )
            p.addCurve(
                to: CGPoint(x: midX - halfW, y: bodyBottom),
                control1: CGPoint(x: midX - halfW * 0.32, y: rect.maxY - 4.5),
                control2: CGPoint(x: midX - halfW * 0.55, y: bodyBottom)
            )
        }

        p.addLine(to: CGPoint(x: rect.minX + r, y: bodyBottom))
        p.addArc(center: CGPoint(x: rect.minX + r, y: bodyBottom - r),
                 radius: r, startAngle: .degrees(90), endAngle: .degrees(180), clockwise: false)
        p.addLine(to: CGPoint(x: rect.minX, y: rect.minY + r))
        p.addArc(center: CGPoint(x: rect.minX + r, y: rect.minY + r),
                 radius: r, startAngle: .degrees(180), endAngle: .degrees(270), clockwise: false)
        p.closeSubpath()
        return p
    }
}

// MARK: - Zero-latency touch-down circular digit key

struct OPDLockPinDigitKey: View {
    let digit: String
    let letters: String
    let diameter: CGFloat
    let disabled: Bool
    let onTouchDown: () -> Void

    @GestureState private var isPressed = false

    var body: some View {
        VStack(spacing: 0) {
            Text(digit)
                .font(.system(size: diameter * 0.42, weight: .regular, design: .rounded))
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.28), radius: 1.5, y: 0.5)
            if !letters.isEmpty {
                Text(letters)
                    .font(.system(size: max(8, diameter * 0.14), weight: .semibold, design: .rounded))
                    .tracking(1.0)
                    .foregroundStyle(.white.opacity(0.78))
                    .padding(.top, -2)
            }
        }
        .frame(width: diameter, height: diameter)
        .background(
            Circle().fill(
                LinearGradient(
                    colors: [
                        Color.white.opacity(isPressed ? 0.40 : 0.19),
                        Color.white.opacity(isPressed ? 0.28 : 0.10),
                    ],
                    startPoint: .top,
                    endPoint: .bottom
                )
            )
        )
        .overlay(
            Circle()
                .strokeBorder(
                    LinearGradient(
                        colors: [
                            Color.white.opacity(isPressed ? 0.72 : 0.36),
                            Color.white.opacity(isPressed ? 0.42 : 0.14),
                        ],
                        startPoint: .top,
                        endPoint: .bottom
                    ),
                    lineWidth: isPressed ? 1.15 : 0.75
                )
        )
        .contentShape(Circle())
        .scaleEffect(isPressed ? 0.93 : 1.0)
        .animation(.easeOut(duration: 0.08), value: isPressed)
        .gesture(
            DragGesture(minimumDistance: 0)
                .updating($isPressed) { _, pressed, _ in
                    if !disabled { pressed = true }
                }
        )
        .onChange(of: isPressed) { wasPressed, nowPressed in
            if !wasPressed && nowPressed && !disabled {
                onTouchDown()
            }
        }
    }
}

// MARK: - Circular action key (keyboard switch / delete)

struct OPDLockPinIconKey: View {
    let symbol: String
    let diameter: CGFloat
    var prominent: Bool = false
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: diameter * 0.30, weight: .medium))
                .foregroundStyle(.white.opacity(prominent ? 0.95 : 0.88))
                .frame(width: diameter, height: diameter)
                .background(
                    Circle().fill(
                        LinearGradient(
                            colors: [
                                Color.white.opacity(prominent ? 0.22 : 0.12),
                                Color.white.opacity(prominent ? 0.12 : 0.06),
                            ],
                            startPoint: .top,
                            endPoint: .bottom
                        )
                    )
                )
                .overlay(
                    Circle().strokeBorder(
                        Color.white.opacity(prominent ? 0.32 : 0.18),
                        lineWidth: 0.75
                    )
                )
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - Staggered key-row wave helper

struct OPDLockRowWaveModifier: ViewModifier {
    let revealed: Bool
    let rowFromBottom: Int
    let reduceMotion: Bool

    func body(content: Content) -> some View {
        if reduceMotion {
            content.opacity(revealed ? 1.0 : 0.0)
        } else {
            let openDelay = Double(rowFromBottom) * 0.016
            content
                .scaleEffect(revealed ? 1.0 : 0.88, anchor: .bottom)
                .offset(y: revealed ? 0 : 9)
                .opacity(revealed ? 1.0 : 0.0)
                .animation(
                    revealed
                        ? .spring(response: 0.30, dampingFraction: 0.76).delay(openDelay)
                        : .easeOut(duration: 0.10),
                    value: revealed
                )
        }
    }
}

// MARK: - Floating lock-screen PIN popover

struct OPDLockPinPadView: View {
    /// Configured PIN length (auto-submit when this many digits are entered).
    let pinLength: Int
    /// Number of dots currently filled.
    let filledCount: Int
    /// True while verifying: taps are ignored.
    let isVerifying: Bool
    /// Optional status / error / cooldown message shown in the compact header.
    var bannerMessage: String = ""
    var isCooldown: Bool = false
    /// When hosted inside `OPDLockPopoverStageView`'s unified Liquid Glass
    /// morph shell, omit the standalone outer glass bubble and GeometryReader.
    var embeddedInMorphShell: Bool = false
    /// Explicit card size when embedded (eliminates per-frame GeometryReader layout).
    var fixedCardSize: CGSize? = nil
    /// Drives the Scheme A bottom-to-top staggered key-row wave.
    var contentRevealed: Bool = true
    var reduceMotion: Bool = false
    /// Digit / delete taps forwarded to the owning view or controller.
    let onDigit: (String) -> Void
    let onDelete: () -> Void
    /// Optional bottom-left switch to system password floating QWERTY.
    var onSwitchToPassword: (() -> Void)? = nil
    /// Optional top-left switch to pattern unlock (when pattern is enabled).
    var onSwitchToPattern: (() -> Void)? = nil
    /// Optional top-right dismiss callback (collapses the popover).
    var onDismiss: (() -> Void)? = nil

    static let maxDotCount = 8
    static let popoverArrowHeight: CGFloat = 14
    /// Transparent outer margin around standalone Liquid Glass bubbles so
    /// specular rim highlights never clip at window bounds.
    static let glassOuterMargin: CGFloat = 6

    private static let rows: [[(String, String)]] = [
        [("1", ""), ("2", "ABC"), ("3", "DEF")],
        [("4", "GHI"), ("5", "JKL"), ("6", "MNO")],
        [("7", "PQRS"), ("8", "TUV"), ("9", "WXYZ")],
    ]

    @ViewBuilder
    private func interiorContent(innerW: CGFloat, innerH: CGFloat) -> some View {
        let bodyH = max(180, innerH - Self.popoverArrowHeight)
        let dia = Self.keyDiameter(for: CGSize(width: innerW - 36, height: bodyH - 70))
        let hGap: CGFloat = max(12, min(20, (innerW - 36 - dia * 3) / 2))
        let vGap: CGFloat = max(8, min(12, dia * 0.18))

        VStack(spacing: 12) {
            headerRow
                .frame(height: 24)
                .modifier(OPDLockRowWaveModifier(
                    revealed: contentRevealed,
                    rowFromBottom: 4,
                    reduceMotion: reduceMotion
                ))

            VStack(spacing: vGap) {
                ForEach(0..<3, id: \.self) { r in
                    HStack(spacing: hGap) {
                        ForEach(0..<3, id: \.self) { c in
                            let item = Self.rows[r][c]
                            OPDLockPinDigitKey(
                                digit: item.0,
                                letters: item.1,
                                diameter: dia,
                                disabled: isVerifying
                            ) {
                                onDigit(item.0)
                            }
                        }
                    }
                    .modifier(OPDLockRowWaveModifier(
                        revealed: contentRevealed,
                        rowFromBottom: 3 - r,
                        reduceMotion: reduceMotion
                    ))
                }

                // Bottom row: [keyboard switch] [0] [delete]
                HStack(spacing: hGap) {
                    if let onSwitchToPassword {
                        OPDLockPinIconKey(
                            symbol: "keyboard",
                            diameter: dia,
                            prominent: true,
                            action: onSwitchToPassword
                        )
                    } else {
                        Color.clear.frame(width: dia, height: dia)
                    }

                    OPDLockPinDigitKey(
                        digit: "0",
                        letters: "",
                        diameter: dia,
                        disabled: isVerifying
                    ) {
                        onDigit("0")
                    }

                    OPDLockPinIconKey(
                        symbol: "delete.left",
                        diameter: dia,
                        prominent: false,
                        action: onDelete
                    )
                    .opacity(filledCount == 0 ? 0.42 : 1.0)
                }
                .modifier(OPDLockRowWaveModifier(
                    revealed: contentRevealed,
                    rowFromBottom: 0,
                    reduceMotion: reduceMotion
                ))
            }
        }
        .padding(.horizontal, 18)
        .padding(.top, 14)
        .padding(.bottom, 24 + Self.popoverArrowHeight)
        .frame(width: innerW, height: innerH, alignment: .top)
    }

    var body: some View {
        if embeddedInMorphShell, let fixed = fixedCardSize {
            interiorContent(innerW: fixed.width, innerH: fixed.height)
        } else {
            let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: Self.popoverArrowHeight)
            GeometryReader { geo in
                let margin: CGFloat = embeddedInMorphShell ? 0 : Self.glassOuterMargin
                let innerW = max(180, geo.size.width - margin * 2)
                let innerH = max(200, geo.size.height - margin * 2)
                let interior = interiorContent(innerW: innerW, innerH: innerH)

                if embeddedInMorphShell {
                    interior
                        .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                } else {
                    GlassEffectContainer(spacing: 8) {
                        interior
                            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                            .overlay(
                                bubbleShape
                                    .stroke(Color.white.opacity(0.28), lineWidth: 0.9)
                            )
                    }
                    .padding(Self.glassOuterMargin)
                    .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                    .environment(\.colorScheme, .dark)
                }
            }
        }
    }

    @ViewBuilder
    private var headerRow: some View {
        HStack(spacing: 6) {
            if let onSwitchToPattern {
                Button(action: onSwitchToPattern) {
                    Image(systemName: "point.3.connected.trianglepath.dotted")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.84))
                        .frame(width: 24, height: 24)
                        .background(Circle().fill(Color.white.opacity(0.14)))
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
            } else {
                Color.clear.frame(width: 24, height: 24)
            }

            Spacer(minLength: 4)

            if !bannerMessage.isEmpty {
                HStack(spacing: 4) {
                    Image(systemName: isCooldown ? "clock.fill" : "exclamationmark.circle.fill")
                        .font(.system(size: 10, weight: .semibold))
                    Text(bannerMessage)
                        .font(.system(size: 10.5, weight: .medium, design: .rounded))
                        .lineLimit(1)
                        .truncationMode(.tail)
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 8)
                .padding(.vertical, 3)
                .background(Capsule().fill(Color.red.opacity(0.45)))
            } else {
                HStack(spacing: 8) {
                    ForEach(0..<min(pinLength, Self.maxDotCount), id: \.self) { i in
                        Circle()
                            .fill(i < filledCount ? Color.white : Color.clear)
                            .frame(width: 9, height: 9)
                            .overlay(
                                Circle().strokeBorder(Color.white.opacity(0.82), lineWidth: 1.25)
                            )
                            .scaleEffect(i < filledCount ? 1.15 : 1.0)
                            .animation(.spring(response: 0.14, dampingFraction: 0.7), value: filledCount)
                    }
                }
            }

            Spacer(minLength: 4)

            if let onDismiss {
                Button(action: onDismiss) {
                    Image(systemName: "xmark")
                        .font(.system(size: 10.5, weight: .bold))
                        .foregroundStyle(.white.opacity(0.84))
                        .frame(width: 24, height: 24)
                        .background(Circle().fill(Color.white.opacity(0.14)))
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
            } else {
                Color.clear.frame(width: 24, height: 24)
            }
        }
    }

    /// Physical key diameter scaled cleanly to the compact floating popover.
    static func keyDiameter(for size: CGSize) -> CGFloat {
        let widthBudget = (size.width - 24) / 3.0
        let heightBudget = (size.height - 30) / 4.0
        return max(42, min(58, widthBudget, heightBudget))
    }
}

// MARK: - Lock-screen compact floating QWERTY popover (iPadOS popover style)

private enum OPDLockQwertyLayer {
    case letters
    case numbers
    case symbols
}

private enum OPDLockShiftState {
    case off
    case oneShot
    case capsLock
}

private struct OPDLockQwertyKeyCap: View {
    let label: String?
    let symbol: String?
    let isAction: Bool
    let isHighlighted: Bool
    let fontSize: CGFloat
    let onTouchDown: () -> Void
    var onTouchUp: (() -> Void)? = nil

    @GestureState private var isPressed = false

    var body: some View {
        let keyShape = RoundedRectangle(cornerRadius: 8.5, style: .continuous)
        let topFill: Color = {
            if isHighlighted {
                return Color(red: 0.04, green: 0.52, blue: 1.0).opacity(isPressed ? 0.68 : 0.86)
            }
            if isAction {
                return Color.white.opacity(isPressed ? 0.34 : 0.14)
            }
            return Color.white.opacity(isPressed ? 0.44 : 0.24)
        }()
        let bottomFill: Color = {
            if isHighlighted {
                return Color(red: 0.04, green: 0.44, blue: 0.94).opacity(isPressed ? 0.62 : 0.78)
            }
            if isAction {
                return Color.white.opacity(isPressed ? 0.22 : 0.08)
            }
            return Color.white.opacity(isPressed ? 0.32 : 0.14)
        }()
        let borderOpacity: Double = isPressed ? 0.66 : (isAction ? 0.22 : 0.30)

        Group {
            if let symbol {
                Image(systemName: symbol)
                    .font(.system(size: fontSize, weight: .medium))
            } else if let label {
                Text(label)
                    .font(.system(size: fontSize, weight: isAction ? .medium : .regular, design: .rounded))
            }
        }
        .foregroundStyle(isAction && !isHighlighted ? Color.white.opacity(0.92) : Color.white)
        .shadow(color: .black.opacity(0.28), radius: 1.0, y: 0.5)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(
            keyShape.fill(
                LinearGradient(colors: [topFill, bottomFill], startPoint: .top, endPoint: .bottom)
            )
        )
        .overlay(
            keyShape
                .strokeBorder(Color.white.opacity(borderOpacity), lineWidth: isPressed ? 1.1 : 0.75)
        )
        .contentShape(keyShape)
        .scaleEffect(isPressed ? 0.94 : 1.0)
        .animation(.easeOut(duration: 0.06), value: isPressed)
        .gesture(
            DragGesture(minimumDistance: 0)
                .updating($isPressed) { _, pressed, _ in
                    pressed = true
                }
        )
        .onChange(of: isPressed) { wasPressed, nowPressed in
            if !wasPressed && nowPressed {
                onTouchDown()
            } else if wasPressed && !nowPressed {
                onTouchUp?()
            }
        }
    }
}

/// Compact 4-row dark frosted-glass floating QWERTY popover matching the
/// lock-screen PIN popover aesthetic: sits directly above the native lock
/// password box with a unified downward arrow, emits kernel HID usage pulses
/// directly, and provides one-tap switching back to PIN.
struct OPDLockQwertyPopoverView: View {
    let canSwitchToPin: Bool
    var embeddedInMorphShell: Bool = false
    var fixedCardSize: CGSize? = nil
    var isActive: Bool = true
    var contentRevealed: Bool = true
    var reduceMotion: Bool = false
    var isHardwareCapsLockOn: () -> Bool = { false }
    let onHidKey: (_ mods: UInt8, _ usage: UInt8) -> Void
    let onSwitchToPin: () -> Void
    let onDismiss: () -> Void

    @State private var layer: OPDLockQwertyLayer = .letters
    @State private var shift: OPDLockShiftState = .off
    @State private var lastShiftTap: TimeInterval? = nil
    @State private var deleteRepeatTask: Task<Void, Never>?

    private static let letterRow1 = ["q", "w", "e", "r", "t", "y", "u", "i", "o", "p"]
    private static let letterRow2 = ["a", "s", "d", "f", "g", "h", "j", "k", "l"]
    private static let letterRow3 = ["z", "x", "c", "v", "b", "n", "m"]

    private static let numberRow1 = ["1", "2", "3", "4", "5", "6", "7", "8", "9", "0"]
    private static let numberRow2 = ["-", "/", ":", ";", "(", ")", "$", "&", "@", "\""]
    private static let numberRow3 = [".", ",", "?", "!", "'"]

    private static let symbolRow1 = ["[", "]", "{", "}", "#", "%", "^", "*", "+", "="]
    private static let symbolRow2 = ["_", "\\", "|", "~", "<", ">", "`", "'", ",", "."]
    private static let symbolRow3 = [".", ",", "?", "!", "'"]

    private var isUpper: Bool { shift != .off }

    private func emitChar(_ raw: String) {
        let ch = (layer == .letters && isUpper) ? raw.uppercased() : raw
        let hwCapsOn = isHardwareCapsLockOn()
        if let scalar = ch.unicodeScalars.first,
           let mapped = OPDLockAsciiHidMap.hidUsage(for: scalar, capsLockOn: hwCapsOn) {
            onHidKey(mapped.mods, mapped.usage)
        }
        if shift == .oneShot {
            shift = .off
        }
    }

    private func handleShiftTap() {
        let now = opdLockMonotonicNow()
        switch shift {
        case .off:
            shift = .oneShot
        case .oneShot:
            if OPDLockShiftDoubleTapPolicy.isDoubleTap(previousTimestamp: lastShiftTap, now: now) {
                shift = .capsLock
            } else {
                shift = .off
            }
        case .capsLock:
            shift = .off
        }
        lastShiftTap = now
    }

    private func beginDeleteHold() {
        deleteRepeatTask?.cancel()
        onHidKey(0, OPDHidKey.backspace)
        deleteRepeatTask = Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(360))
            while !Task.isCancelled {
                onHidKey(0, OPDHidKey.backspace)
                try? await Task.sleep(for: .milliseconds(85))
            }
        }
    }

    private func endDeleteHold() {
        deleteRepeatTask?.cancel()
        deleteRepeatTask = nil
    }

    @ViewBuilder
    private func interiorContent(innerW: CGFloat, innerH: CGFloat) -> some View {
        let arrowH = OPDLockPinPadView.popoverArrowHeight
        let bodyH = max(164, innerH - arrowH)
        let rowGap: CGFloat = 7.5
        let keyGap: CGFloat = 5.5
        let padX: CGFloat = 14
        let padY: CGFloat = 13
        let rowH = max(32, (bodyH - padY * 2 - rowGap * 3) / 4.0)

        VStack(spacing: rowGap) {
            // Row 1
            HStack(spacing: keyGap) {
                ForEach(row1Keys, id: \.self) { k in
                    let disp = (layer == .letters && isUpper) ? k.uppercased() : k
                    OPDLockQwertyKeyCap(label: disp, symbol: nil, isAction: false, isHighlighted: false, fontSize: 16.5) {
                        emitChar(k)
                    }
                }
            }
            .frame(height: rowH)
            .modifier(OPDLockRowWaveModifier(
                revealed: contentRevealed,
                rowFromBottom: 3,
                reduceMotion: reduceMotion
            ))

            // Row 2
            HStack(spacing: keyGap) {
                ForEach(row2Keys, id: \.self) { k in
                    let disp = (layer == .letters && isUpper) ? k.uppercased() : k
                    OPDLockQwertyKeyCap(label: disp, symbol: nil, isAction: false, isHighlighted: false, fontSize: 16.5) {
                        emitChar(k)
                    }
                }
            }
            .padding(.horizontal, layer == .letters ? 14 : 0)
            .frame(height: rowH)
            .modifier(OPDLockRowWaveModifier(
                revealed: contentRevealed,
                rowFromBottom: 2,
                reduceMotion: reduceMotion
            ))

            // Row 3
            HStack(spacing: keyGap) {
                if layer == .letters {
                    let shiftSym = shift == .capsLock ? "capslock.fill" : (shift == .oneShot ? "shift.fill" : "shift")
                    OPDLockQwertyKeyCap(label: nil, symbol: shiftSym, isAction: true, isHighlighted: isUpper, fontSize: 14) {
                        handleShiftTap()
                    }
                    .frame(width: 38)
                    .padding(.trailing, 3)
                } else {
                    OPDLockQwertyKeyCap(label: layer == .numbers ? "#+=" : "123", symbol: nil, isAction: true, isHighlighted: false, fontSize: 12.5) {
                        layer = (layer == .numbers) ? .symbols : .numbers
                    }
                    .frame(width: 44)
                    .padding(.trailing, 3)
                }

                ForEach(row3Keys, id: \.self) { k in
                    let disp = (layer == .letters && isUpper) ? k.uppercased() : k
                    OPDLockQwertyKeyCap(label: disp, symbol: nil, isAction: false, isHighlighted: false, fontSize: 16.5) {
                        emitChar(k)
                    }
                }

                OPDLockQwertyKeyCap(
                    label: nil,
                    symbol: "delete.left",
                    isAction: true,
                    isHighlighted: false,
                    fontSize: 14,
                    onTouchDown: { beginDeleteHold() },
                    onTouchUp: { endDeleteHold() }
                )
                .frame(width: layer == .letters ? 38 : 44)
                .padding(.leading, 3)
            }
            .frame(height: rowH)
            .modifier(OPDLockRowWaveModifier(
                revealed: contentRevealed,
                rowFromBottom: 1,
                reduceMotion: reduceMotion
            ))

            // Row 4: [123] [PIN] [space] [return] [dismiss] — balanced iPadOS popover row
            HStack(spacing: keyGap) {
                OPDLockQwertyKeyCap(
                    label: layer == .letters ? "123" : "ABC",
                    symbol: nil,
                    isAction: true,
                    isHighlighted: false,
                    fontSize: 13
                ) {
                    layer = (layer == .letters) ? .numbers : .letters
                    if layer != .letters { shift = .off }
                }
                .frame(width: canSwitchToPin ? 42 : 52)

                if canSwitchToPin {
                    OPDLockQwertyKeyCap(
                        label: nil,
                        symbol: "circle.grid.3x3.fill",
                        isAction: true,
                        isHighlighted: false,
                        fontSize: 13
                    ) {
                        endDeleteHold()
                        onSwitchToPin()
                    }
                    .frame(width: 34)
                }

                OPDLockQwertyKeyCap(
                    label: "",
                    symbol: nil,
                    isAction: false,
                    isHighlighted: false,
                    fontSize: 14
                ) {
                    onHidKey(0, OPDHidKey.space)
                }

                OPDLockQwertyKeyCap(
                    label: nil,
                    symbol: "return",
                    isAction: true,
                    isHighlighted: false,
                    fontSize: 14.5
                ) {
                    onHidKey(0, OPDHidKey.enter)
                }
                .frame(width: 52)

                OPDLockQwertyKeyCap(
                    label: nil,
                    symbol: "keyboard.chevron.compact.down",
                    isAction: true,
                    isHighlighted: false,
                    fontSize: 13
                ) {
                    endDeleteHold()
                    onDismiss()
                }
                .frame(width: 34)
            }
            .frame(height: rowH)
            .modifier(OPDLockRowWaveModifier(
                revealed: contentRevealed,
                rowFromBottom: 0,
                reduceMotion: reduceMotion
            ))
        }
        .padding(.horizontal, padX)
        .padding(.top, padY)
        .padding(.bottom, padY + arrowH)
        .frame(width: innerW, height: innerH, alignment: .top)
    }

    var body: some View {
        if embeddedInMorphShell, let fixed = fixedCardSize {
            interiorContent(innerW: fixed.width, innerH: fixed.height)
                .onChange(of: isActive) { _, active in
                    if !active { endDeleteHold() }
                }
                .onChange(of: contentRevealed) { _, rev in
                    if !rev { endDeleteHold() }
                }
                .onDisappear { endDeleteHold() }
        } else {
            let arrowH = OPDLockPinPadView.popoverArrowHeight
            let outerMargin: CGFloat = embeddedInMorphShell ? 0 : OPDLockPinPadView.glassOuterMargin
            let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: arrowH)
            GeometryReader { geo in
                let innerW = max(240, geo.size.width - outerMargin * 2)
                let innerH = max(180, geo.size.height - outerMargin * 2)
                let interior = interiorContent(innerW: innerW, innerH: innerH)

                if embeddedInMorphShell {
                    interior
                        .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                        .onChange(of: isActive) { _, active in
                            if !active { endDeleteHold() }
                        }
                        .onDisappear { endDeleteHold() }
                } else {
                    GlassEffectContainer(spacing: 6) {
                        interior
                            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                            .overlay(
                                bubbleShape
                                    .stroke(Color.white.opacity(0.28), lineWidth: 0.9)
                            )
                    }
                    .padding(outerMargin)
                    .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                    .environment(\.colorScheme, .dark)
                    .onChange(of: isActive) { _, active in
                        if !active { endDeleteHold() }
                    }
                    .onDisappear { endDeleteHold() }
                }
            }
        }
    }

    private var row1Keys: [String] {
        switch layer {
        case .letters: return Self.letterRow1
        case .numbers: return Self.numberRow1
        case .symbols: return Self.symbolRow1
        }
    }

    private var row2Keys: [String] {
        switch layer {
        case .letters: return Self.letterRow2
        case .numbers: return Self.numberRow2
        case .symbols: return Self.symbolRow2
        }
    }

    private var row3Keys: [String] {
        switch layer {
        case .letters: return Self.letterRow3
        case .numbers: return Self.numberRow3
        case .symbols: return Self.symbolRow3
        }
    }
}
