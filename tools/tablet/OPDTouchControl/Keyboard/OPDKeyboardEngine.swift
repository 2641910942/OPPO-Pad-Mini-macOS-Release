// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-Swift Zero-AppKit iPadOS 27.0 Virtual Keyboard Core Engine.
//
// Shared directly between:
//   - Production UI: tools/tablet/OPDTouchControl/Keyboard/*
//   - L1 Host Tests: tests/kbd_engine_swift_test.swift (compiled & executed in Gate C!)
//   - Quality Scorer: tests/kbd_quality_scorer.py
//
// Implements:
//   1. OPDDynamicHitTester: optional centroid Y-bias + bigram expansion (default OFF in prod)
//   2. OPDKeyStrokeStateMachine: True Touch-Up + Rollover state machine (2nd finger down commits
//      1st finger immediately in arrival order — including spacebar! — eliminating key swaps like
//      "thec at" and eliminating "emit-then-Backspace" hacks for Key Flicks & long-press variants)
//   3. OPDModifierChordTracker: 3-state modifiers (One-Shot / Double-Tap Lock / Physical Chord)
//      + Chord Slide (hold Cmd/Opt/Ctrl and slide to target key, lift to emit combo)
//   4. OPDHidStateComposer: separates held 6KRO state from transient quick-tap pulses so
//      enqueueQuickTap NEVER overwrites held keys or causes ghost double-typing
//   5. OPDViewportAvoidancePlanner: floating keyboard quadrant selection (never resizes or
//      moves the active application window)
//   6. OPDContrastMath & OPDKeyboardPalette: WCAG 2.1 contrast tokens (>= 4.5:1 guaranteed)
//   7. OPDIPadOSVariants & OPDQuickPathDecoder (kept opt-in, default OFF)

import CoreGraphics
import Foundation

// MARK: - Shared Pure Types

public struct OPDEngineKeyRect: Equatable, Sendable {
    public let id: String
    public let primaryChar: String     // lowercase ASCII or label (e.g. "a", " ", "backspace")
    public let shiftedChar: String?
    public let flickChar: String?      // secondary downward-flick char (e.g. "1", "@")
    public let isLetter: Bool
    public let isSpace: Bool
    public let isBackspace: Bool
    public let isReturn: Bool
    public let isShift: Bool
    public let isModifier: Bool
    public let isCharacter: Bool       // letter or punctuation/number character key
    public let hitFrame: CGRect        // edge-to-edge hit box (flipped top-left coordinates)

    public init(
        id: String,
        primaryChar: String,
        shiftedChar: String? = nil,
        flickChar: String? = nil,
        isLetter: Bool = false,
        isSpace: Bool = false,
        isBackspace: Bool = false,
        isReturn: Bool = false,
        isShift: Bool = false,
        isModifier: Bool = false,
        isCharacter: Bool? = nil,
        hitFrame: CGRect
    ) {
        self.id = id
        self.primaryChar = primaryChar
        self.shiftedChar = shiftedChar
        self.flickChar = flickChar
        self.isLetter = isLetter
        self.isSpace = isSpace
        self.isBackspace = isBackspace
        self.isReturn = isReturn
        self.isShift = isShift
        self.isModifier = isModifier || isShift
        self.isCharacter = isCharacter ?? (isLetter || (!isSpace && !isBackspace && !isReturn && !isShift && !isModifier && primaryChar.count == 1))
        self.hitFrame = hitFrame
    }
}

public enum OPDEngineAction: Equatable, Sendable {
    case emitChar(keyID: String, char: String, isFlick: Bool, uppercase: Bool)
    case emitSpace
    case emitDoubleSpacePeriod // Backspace + ". " (suppressed in Chinese/Terminal/Password)
    case emitBackspace(wordLevel: Bool)
    case emitReturn
    case requestAutoCapitalize(Bool)
    case requestReturnToLettersLayer
}

public struct OPDEngineConfig: Equatable, Sendable {
    public var touchCentroidYBiasPt: CGFloat = 2.5
    public var dynamicHitExpansionPt: CGFloat = 4.5
    /// Key Flick thresholds (HI spec: 14–18 pt short travel, ±35° wide angle: 1/tan(35°) ≈ 1.428)
    public var flickPreviewDyPt: CGFloat = 9.0
    public var flickCommitDyPt: CGFloat = 16.0
    public var flickMaxDurationSec: Double = 0.36
    public var flickMinVerticalRatio: CGFloat = 1.428
    public var doubleSpacePeriodMaxGapSec: Double = 0.42
    public var backspaceWordAccelDelaySec: Double = 1.05
    public var backspaceSwipeWordStepPt: CGFloat = 32.0
    public var spaceCursorHoldDelaySec: Double = 0.22
    public var enableRolloverCommit: Bool = true
    public var enableDoubleSpacePeriod: Bool = true
    public var enableAutoCapitalize: Bool = true
    public var enableAutoReturnToLetters: Bool = true
    /// Default OFF in production so aggressive bigram shifts never hijack clear taps.
    public var enableDynamicHitBias: Bool = false

    public init(enableDynamicHitBias: Bool = false) {
        self.enableDynamicHitBias = enableDynamicHitBias
    }
}

// MARK: - 1. Dynamic Hit-Target & Touch Bias Resolver

public enum OPDDynamicHitTester {
    public static let nextLetterWeights: [String: [Character: CGFloat]] = [
        "t": ["h": 1.0, "e": 0.65, "o": 0.6, "i": 0.55, "r": 0.5, "a": 0.45],
        "th": ["e": 1.0, "a": 0.65, "i": 0.6, "o": 0.5, "r": 0.35],
        "h": ["e": 1.0, "a": 0.7, "i": 0.65, "o": 0.6, "u": 0.35],
        "he": ["r": 0.85, "n": 0.65, "l": 0.6, "a": 0.5],
        "q": ["u": 1.0, "i": 0.65],
        "i": ["n": 0.9, "s": 0.7, "t": 0.7, "o": 0.55, "e": 0.5, "c": 0.45],
        "in": ["g": 1.0, "t": 0.6, "d": 0.55, "e": 0.5, "s": 0.45],
        "a": ["n": 0.85, "r": 0.7, "t": 0.65, "l": 0.6, "s": 0.55, "i": 0.5],
        "an": ["d": 1.0, "t": 0.6, "g": 0.6, "y": 0.5, "c": 0.45],
        "e": ["r": 0.85, "n": 0.8, "s": 0.75, "d": 0.65, "a": 0.6, "l": 0.5],
        "o": ["n": 0.85, "r": 0.8, "u": 0.75, "f": 0.6, "m": 0.55, "p": 0.45],
        "s": ["h": 0.75, "t": 0.8, "e": 0.75, "i": 0.65, "o": 0.6, "u": 0.5],
        "c": ["h": 0.85, "o": 0.8, "a": 0.75, "e": 0.65, "k": 0.55, "l": 0.45],
        "n": ["g": 0.85, "e": 0.7, "d": 0.7, "t": 0.7, "o": 0.6, "i": 0.6, "a": 0.55],
        "r": ["e": 0.9, "o": 0.7, "i": 0.7, "a": 0.7, "s": 0.55, "t": 0.5],
        "w": ["h": 0.85, "i": 0.8, "a": 0.75, "o": 0.7, "e": 0.7],
        "p": ["r": 0.75, "a": 0.7, "e": 0.7, "o": 0.7, "i": 0.65, "l": 0.55],
        "z": ["h": 1.0, "i": 0.75, "a": 0.65, "o": 0.6, "u": 0.6, "e": 0.55],
        "zh": ["o": 0.85, "a": 0.85, "i": 0.8, "e": 0.8, "u": 0.75],
        "sh": ["i": 0.9, "e": 0.85, "a": 0.8, "o": 0.75, "u": 0.75],
        "ch": ["a": 0.85, "e": 0.85, "i": 0.8, "o": 0.8, "u": 0.75],
        "x": ["i": 0.95, "u": 0.85],
        "j": ["i": 0.95, "u": 0.85, "o": 0.5, "a": 0.5],
    ]

    public static func hitTest(
        point: CGPoint,
        keys: [OPDEngineKeyRect],
        recentContext: String,
        config: OPDEngineConfig = OPDEngineConfig(enableDynamicHitBias: true)
    ) -> OPDEngineKeyRect? {
        guard !keys.isEmpty else { return nil }
        let biased = CGPoint(x: point.x, y: point.y + (config.enableDynamicHitBias ? config.touchCentroidYBiasPt : 0))

        // Direct hit first when bias is disabled (pure geometric accuracy)
        if !config.enableDynamicHitBias {
            if let exact = keys.first(where: { $0.hitFrame.contains(biased) }) {
                return exact
            }
            var best: OPDEngineKeyRect?
            var bestDist: CGFloat = 10.0
            for k in keys {
                let dx = max(k.hitFrame.minX - biased.x, 0, biased.x - k.hitFrame.maxX)
                let dy = max(k.hitFrame.minY - biased.y, 0, biased.y - k.hitFrame.maxY)
                let d = hypot(dx, dy)
                if d < bestDist {
                    bestDist = d
                    best = k
                }
            }
            return best
        }

        let lower = recentContext.lowercased()
        let boostMap: [Character: CGFloat]
        if lower.count >= 2, let m2 = nextLetterWeights[String(lower.suffix(2))] {
            boostMap = m2
        } else if let last = lower.last, let m1 = nextLetterWeights[String(last)] {
            boostMap = m1
        } else {
            boostMap = [:]
        }

        var directMatch: OPDEngineKeyRect?
        for k in keys where k.hitFrame.contains(biased) {
            directMatch = k
            break
        }

        if let dm = directMatch {
            let inset = dm.hitFrame.insetBy(dx: 7.0, dy: 7.0)
            if inset.width > 0 && inset.height > 0 && inset.contains(biased) {
                return dm
            }
        }

        var bestKey: OPDEngineKeyRect? = directMatch
        var bestScore: CGFloat = .greatestFiniteMagnitude
        let maxSearchRadius: CGFloat = 16.0

        for k in keys {
            let dx = max(k.hitFrame.minX - biased.x, 0, biased.x - k.hitFrame.maxX)
            let dy = max(k.hitFrame.minY - biased.y, 0, biased.y - k.hitFrame.maxY)
            let edgeDist = hypot(dx, dy)
            if edgeDist > maxSearchRadius { continue }

            let boost = (k.isLetter ? (k.primaryChar.lowercased().first.flatMap { boostMap[$0] } ?? 0.0) : 0.0) * config.dynamicHitExpansionPt
            let effEdgeDist = max(0.0, edgeDist - boost)
            let centerDist = hypot(biased.x - k.hitFrame.midX, biased.y - k.hitFrame.midY)
            let score = effEdgeDist * 2.5 + centerDist * 0.12 - boost
            if score < bestScore {
                bestScore = score
                bestKey = k
            }
        }
        return bestKey
    }
}

// MARK: - 2. Unified Touch-Up + Rollover Keystroke State Machine

public final class OPDKeyStrokeStateMachine {
    public struct ActiveTouch {
        public let touchID: Int
        public var key: OPDEngineKeyRect
        public let downPoint: CGPoint
        public var currentPoint: CGPoint
        public let downTime: Double
        public var committed: Bool = false
        public var cancelledByGesture: Bool = false
        public var previewingFlick: Bool = false
        public var committedFlick: Bool = false
        public var swipeDeleteAccumX: CGFloat = 0
        public var swipeDeleteLastX: CGFloat = 0
        public var didSwipeDelete: Bool = false
    }

    public var config: OPDEngineConfig
    public private(set) var activeTouches: [Int: ActiveTouch] = [:]
    public private(set) var typedBuffer: String = ""
    public private(set) var isOnSymbolsOrNumbersLayer: Bool = false
    public var shiftEngaged: Bool = false
    var capsLockEngaged = false

    // Shift also selects symbols and alternate scripts. Caps Lock only selects case pairs.
    static func supportsCapsLock(_ plain: String, shifted: String?) -> Bool {
        plain.first?.isLowercase == true && (shifted?.first?.isUppercase ?? true)
    }
    public var contextAllowsAutoCap: Bool = true
    /// Chinese / Terminal / Password guards (prevent double-space period & auto-cap corruption!)
    public var isChineseActive: Bool = false
    public var isTerminalOrCode: Bool = false
    public var isPasswordField: Bool = false {
        didSet {
            if oldValue != isPasswordField { clearContext() }
        }
    }

    private var lastSpaceCommitTime: Double = -10.0
    private var lastCommittedWasWordChar: Bool = false
    private var backspaceHoldStart: Double?
    private var skipNextWordRepeat = false

    // Defer the keystrokes themselves so cancelling Return leaves the text
    // and capitalization of the next letter intact.
    private enum Stroke {
        case key(OPDEngineKeyRect, isFlick: Bool, timestamp: Double)
        case backspace(wordLevel: Bool)
    }
    private var pending: [(waitingForReturn: Int?, stroke: Stroke)] = []

    public init(config: OPDEngineConfig = OPDEngineConfig()) {
        self.config = config
    }

    private var englishErgonomicsAllowed: Bool {
        !isChineseActive && !isTerminalOrCode && !isPasswordField
    }

    public func setLayerIsNonLetters(_ nonLetters: Bool) {
        isOnSymbolsOrNumbersLayer = nonLetters
    }

    public func clearContext() {
        typedBuffer.removeAll(keepingCapacity: true)
        lastSpaceCommitTime = -10.0
        lastCommittedWasWordChar = false
    }

    public func setExternalContext(_ text: String) {
        guard !isPasswordField else { return }
        typedBuffer = String(text.suffix(64))
        if let last = typedBuffer.last {
            lastCommittedWasWordChar = last.isLetter || last.isNumber
        } else {
            lastCommittedWasWordChar = false
        }
    }

    public func replaceTrailingContext(deleteCount: Int, replacement: String) {
        guard !isPasswordField else { return }
        let n = min(max(0, deleteCount), typedBuffer.count)
        if n > 0 {
            typedBuffer.removeLast(n)
        }
        typedBuffer.append(replacement)
        trimBuffer()
        if let last = typedBuffer.last {
            lastCommittedWasWordChar = last.isLetter || last.isNumber
        } else {
            lastCommittedWasWordChar = false
        }
    }

    public func reset() {
        activeTouches.removeAll()
        pending.removeAll()
        backspaceHoldStart = nil
    }

    /// Mark an active touch as already handled (e.g. entered 2D cursor trackpad or long-press variants).
    public func markCommitted(touchID: Int, cancelledByGesture: Bool = true) {
        guard var t = activeTouches[touchID] else { return }
        t.committed = true
        t.cancelledByGesture = cancelledByGesture
        activeTouches[touchID] = t
    }

    @discardableResult
    public func handleTouchCancel(touchID: Int) -> [OPDEngineAction] {
        guard let t = activeTouches.removeValue(forKey: touchID) else { return [] }
        if t.key.isBackspace { backspaceHoldStart = nil }
        return t.key.isReturn ? resolveReturn(touchID, cancelled: true) : []
    }

    /// Rollover commits earlier character/space touches in arrival order.
    /// Return reserves its place until that finger actually lifts.
    public func handleTouchDown(
        touchID: Int,
        point: CGPoint,
        timestamp: Double,
        keys: [OPDEngineKeyRect],
        preResolvedKey: OPDEngineKeyRect? = nil
    ) -> [OPDEngineAction] {
        var actions: [OPDEngineAction] = []

        let hitOpt = preResolvedKey ?? OPDDynamicHitTester.hitTest(point: point, keys: keys, recentContext: typedBuffer, config: config)

        let newIsModifier = hitOpt?.isModifier ?? false
        if config.enableRolloverCommit && !activeTouches.isEmpty && !newIsModifier {
            let earlierIDs = activeTouches.values
                .filter {
                    !$0.committed && !$0.cancelledByGesture &&
                    !$0.key.isModifier && !$0.key.isBackspace && !$0.key.isReturn
                }
                .sorted { $0.downTime < $1.downTime }
                .map { $0.touchID }
            for eid in earlierIDs {
                if var prev = activeTouches[eid] {
                    prev.committed = true
                    activeTouches[eid] = prev
                    actions.append(contentsOf: submit(.key(prev.key, isFlick: prev.previewingFlick, timestamp: timestamp)))
                }
            }
        }

        guard let hit = hitOpt else { return actions }

        var touch = ActiveTouch(
            touchID: touchID,
            key: hit,
            downPoint: point,
            currentPoint: point,
            downTime: timestamp,
            swipeDeleteLastX: point.x
        )
        if hit.isReturn && config.enableRolloverCommit {
            pending.append((touchID, .key(hit, isFlick: false, timestamp: timestamp)))
        } else if hit.isBackspace {
            touch.committed = true
            backspaceHoldStart = timestamp
            skipNextWordRepeat = false
            actions.append(contentsOf: submit(.backspace(wordLevel: false)))
        } else if hit.isShift {
            touch.committed = true
            shiftEngaged = true
        } else if hit.isModifier {
            touch.committed = true
        }
        activeTouches[touchID] = touch
        return actions
    }

    /// Touch-Move: tracks Key Flick preview/commit (14-18 pt, ±35°), backspace left-swipe
    /// batch word delete, and gentle horizontal slide-correction before commit.
    public func handleTouchMove(
        touchID: Int,
        point: CGPoint,
        timestamp: Double,
        keys: [OPDEngineKeyRect],
        allowFlickCommitOnMove: Bool = true
    ) -> [OPDEngineAction] {
        guard var t = activeTouches[touchID] else { return [] }
        t.currentPoint = point
        var actions: [OPDEngineAction] = []

        // Backspace left-swipe batch word deletion (stay char-level in password fields because
        // macOS NSSecureTextField ignores Option+Backspace word-boundary deletion).
        if t.key.isBackspace && !t.cancelledByGesture {
            // Count only new leftward travel. Retracing the same few points
            // (or returning from a vertical excursion) must not delete words.
            let advance = t.swipeDeleteLastX - point.x
            t.swipeDeleteLastX = min(t.swipeDeleteLastX, point.x)
            if advance > 0 && abs(point.y - t.downPoint.y) < 36.0 && config.backspaceSwipeWordStepPt > 0 {
                t.swipeDeleteAccumX += advance
                while t.swipeDeleteAccumX >= config.backspaceSwipeWordStepPt {
                    t.swipeDeleteAccumX -= config.backspaceSwipeWordStepPt
                    t.didSwipeDelete = true
                    backspaceHoldStart = nil // pause auto-repeat while actively swiping
                    // Stay char-level in password fields because macOS NSSecureTextField ignores Option+Backspace.
                    actions.append(contentsOf: submit(.backspace(wordLevel: !isPasswordField)))
                }
            }
            activeTouches[touchID] = t
            return actions
        }

        if !t.committed && !t.cancelledByGesture {
            let dx = point.x - t.downPoint.x
            let dy = point.y - t.downPoint.y
            let dt = timestamp - t.downTime
            if t.key.flickChar != nil {
                let absDx = abs(dx)
                let verticalOK = dy >= absDx * config.flickMinVerticalRatio
                if dy >= config.flickCommitDyPt && verticalOK && dt <= config.flickMaxDurationSec {
                    t.previewingFlick = true
                    if allowFlickCommitOnMove {
                        t.committedFlick = true
                        t.committed = true
                        actions.append(contentsOf: submit(.key(t.key, isFlick: true, timestamp: timestamp)))
                    }
                } else if dy >= config.flickPreviewDyPt && dy >= absDx * (config.flickMinVerticalRatio * 0.82) {
                    t.previewingFlick = true
                } else if dy < config.flickPreviewDyPt - 2.0 {
                    t.previewingFlick = false
                }
            }
            // Slide-correction (re-target key while sliding gently horizontally before commit)
            if !t.committed && !t.previewingFlick && abs(dy) < config.flickPreviewDyPt && t.key.isLetter {
                if let rehit = OPDDynamicHitTester.hitTest(point: point, keys: keys, recentContext: typedBuffer, config: config),
                   rehit.isLetter && rehit.id != t.key.id {
                    t.key = rehit
                }
            }
        }

        activeTouches[touchID] = t
        return actions
    }

    /// Touch-Up: commits uncommitted touch (with touch-up retest & slide-off cancel) and clears state.
    public func handleTouchUp(
        touchID: Int,
        point: CGPoint,
        timestamp: Double,
        keys: [OPDEngineKeyRect]
    ) -> [OPDEngineAction] {
        guard let t = activeTouches.removeValue(forKey: touchID) else { return [] }
        if t.key.isBackspace {
            backspaceHoldStart = nil
            return []
        }
        if t.key.isModifier || t.committed || t.cancelledByGesture {
            return t.key.isReturn ? resolveReturn(touchID, cancelled: true) : []
        }

        let dx = point.x - t.downPoint.x
        let dy = point.y - t.downPoint.y
        let distance = hypot(dx, dy)
        let dt = timestamp - t.downTime
        let isFlick = (t.key.flickChar != nil) &&
                      (dy >= config.flickCommitDyPt || (t.previewingFlick && dy >= config.flickPreviewDyPt + 3.0)) &&
                      dy >= abs(dx) * (config.flickMinVerticalRatio * 0.85) &&
                      dt <= config.flickMaxDurationSec + 0.14

        // On a compact keyboard the next row can be well within 78 pt.
        // Reuse the same hit test (including gaps) as the original press.
        let leftReturn = t.key.isReturn && OPDDynamicHitTester.hitTest(
            point: point, keys: keys, recentContext: typedBuffer, config: config
        )?.id != t.key.id
        let cancelled = leftReturn || (!isFlick && !t.key.isSpace && distance > 78.0)
        if t.key.isReturn && !pending.isEmpty {
            return resolveReturn(touchID, cancelled: cancelled)
        }
        if cancelled { return [] }

        var finalKey = t.key
        if !isFlick && t.key.isLetter && distance > 8.0 && distance < 46.0 {
            if let rehit = OPDDynamicHitTester.hitTest(point: point, keys: keys, recentContext: typedBuffer, config: config),
               rehit.isLetter {
                finalKey = rehit
            }
        }
        return submit(.key(finalKey, isFlick: isFlick, timestamp: timestamp))
    }

    private func submit(_ stroke: Stroke) -> [OPDEngineAction] {
        if pending.isEmpty { return commit(stroke) }
        pending.append((nil, stroke))
        return []
    }

    private func resolveReturn(_ id: Int, cancelled: Bool) -> [OPDEngineAction] {
        guard let index = pending.firstIndex(where: { $0.waitingForReturn == id }) else { return [] }
        if cancelled {
            pending.remove(at: index)
        } else {
            pending[index].waitingForReturn = nil
        }
        // A second Return can still be held, even when fingers lift out of order.
        let ready = pending.firstIndex { $0.waitingForReturn != nil } ?? pending.count
        let actions = pending.prefix(ready).flatMap { commit($0.stroke) }
        pending.removeFirst(ready)
        return actions
    }

    private func commit(_ stroke: Stroke) -> [OPDEngineAction] {
        switch stroke {
        case let .key(key, isFlick, timestamp):
            return commitKey(key, isFlick: isFlick, timestamp: timestamp)
        case let .backspace(wordLevel):
            return [commitBackspace(wordLevel: wordLevel)]
        }
    }

    /// Called by Backspace auto-repeat timer: char-level initially, then word-level after delay.
    public func handleBackspaceRepeatTick(timestamp: Double) -> OPDEngineAction? {
        guard let start = backspaceHoldStart else { return nil }
        guard pending.isEmpty else {
            // Neither queue a burst of deletes nor count the wait toward acceleration.
            backspaceHoldStart = timestamp
            return nil
        }
        let wordLevel = !isPasswordField && (timestamp - start >= config.backspaceWordAccelDelaySec)
        if wordLevel {
            // Throttle before editing the buffer so it follows the HID reports.
            defer { skipNextWordRepeat.toggle() }
            if skipNextWordRepeat { return nil }
        }
        return commitBackspace(wordLevel: wordLevel)
    }

    private func commitBackspace(wordLevel: Bool) -> OPDEngineAction {
        if wordLevel {
            deleteWordFromBuffer()
        } else if !typedBuffer.isEmpty {
            typedBuffer.removeLast()
        }
        lastCommittedWasWordChar = typedBuffer.last.map { $0.isLetter || $0.isNumber } ?? false
        return .emitBackspace(wordLevel: wordLevel)
    }

    private func deleteWordFromBuffer() {
        while let last = typedBuffer.last, last == " " { typedBuffer.removeLast() }
        while let last = typedBuffer.last, last != " " && last != "\n" { typedBuffer.removeLast() }
    }

    private func commitKey(_ key: OPDEngineKeyRect, isFlick: Bool, timestamp: Double) -> [OPDEngineAction] {
        var actions: [OPDEngineAction] = []

        if key.isSpace {
            if config.enableDoubleSpacePeriod &&
               englishErgonomicsAllowed &&
               lastCommittedWasWordChar &&
               (timestamp - lastSpaceCommitTime) <= config.doubleSpacePeriodMaxGapSec &&
               typedBuffer.hasSuffix(" ") {
                typedBuffer.removeLast()
                typedBuffer.append(". ")
                lastSpaceCommitTime = -10.0
                lastCommittedWasWordChar = false
                actions.append(.emitDoubleSpacePeriod)
                if config.enableAutoCapitalize && contextAllowsAutoCap && englishErgonomicsAllowed {
                    shiftEngaged = true
                    actions.append(.requestAutoCapitalize(true))
                }
            } else {
                if !isPasswordField { typedBuffer.append(" ") }
                lastSpaceCommitTime = timestamp
                actions.append(.emitSpace)
                if config.enableAutoReturnToLetters && isOnSymbolsOrNumbersLayer {
                    isOnSymbolsOrNumbersLayer = false
                    actions.append(.requestReturnToLettersLayer)
                }
            }
            trimBuffer()
            return actions
        }

        if key.isReturn {
            if !isPasswordField { typedBuffer.append("\n") }
            lastCommittedWasWordChar = false
            lastSpaceCommitTime = -10.0
            actions.append(.emitReturn)
            if config.enableAutoCapitalize && contextAllowsAutoCap && englishErgonomicsAllowed {
                shiftEngaged = true
                actions.append(.requestAutoCapitalize(true))
            }
            trimBuffer()
            return actions
        }

        if isFlick, let fc = key.flickChar {
            if !isPasswordField { typedBuffer.append(fc) }
            lastCommittedWasWordChar = fc.first?.isLetter == true || fc.first?.isNumber == true
            lastSpaceCommitTime = -10.0
            actions.append(.emitChar(keyID: key.id, char: fc, isFlick: true, uppercase: false))
            trimBuffer()
            return actions
        }

        let locked = capsLockEngaged && Self.supportsCapsLock(key.primaryChar, shifted: key.shiftedChar)
        let upper = shiftEngaged && (key.shiftedChar != nil || (key.isLetter && !isChineseActive))
        // macOS already applies Caps Lock to the HID report. Only explicit Shift needs a modifier.
        let emitted = locked || upper ? (key.shiftedChar ?? key.primaryChar.uppercased()) : key.primaryChar
        if !isPasswordField { typedBuffer.append(emitted) }
        lastCommittedWasWordChar = key.isLetter || (key.primaryChar.first?.isNumber == true)
        lastSpaceCommitTime = -10.0
        actions.append(.emitChar(keyID: key.id, char: emitted, isFlick: false, uppercase: upper))

        if upper || (key.isLetter && shiftEngaged) {
            shiftEngaged = false
            actions.append(.requestAutoCapitalize(false))
        }
        trimBuffer()
        return actions
    }

    private func trimBuffer() {
        if typedBuffer.count > 64 {
            typedBuffer = String(typedBuffer.suffix(64))
        }
    }
}

// MARK: - 3. HID 6KRO + Transient Pulse Composer (Zero Ghost Double-Typing!)

public struct OPDHidReport: Equatable, Sendable {
    public let mods: UInt8
    public let keys: [UInt8] // up to 6 unique non-zero HID usages

    public init(mods: UInt8, keys: [UInt8]) {
        self.mods = mods
        self.keys = keys
    }

    public static let empty = OPDHidReport(mods: 0, keys: [])
}

/// Merges physically held keys/modifiers with transient one-shot pulses (e.g. rollover tap,
/// spacebar, backspace repeat, cursor arrow) so pulsing a key NEVER clears and re-presses
/// an already-held key!
public struct OPDHidStateComposer: Sendable {
    public private(set) var heldMods: UInt8 = 0
    public private(set) var heldKeys: [UInt8] = []
    public private(set) var pulseMods: UInt8 = 0
    public private(set) var pulseUsage: UInt8 = 0

    public init() {}

    public mutating func setHeld(mods: UInt8, keys: [UInt8]) {
        heldMods = mods
        heldKeys = Array(keys.filter { $0 != 0 }.prefix(6))
    }

    public mutating func beginPulse(mods: UInt8, usage: UInt8) {
        pulseMods = mods
        pulseUsage = usage
    }

    public mutating func endPulse() {
        pulseMods = 0
        pulseUsage = 0
    }

    public mutating func clearAll() {
        heldMods = 0
        heldKeys.removeAll()
        pulseMods = 0
        pulseUsage = 0
    }

    public func effectiveReport() -> OPDHidReport {
        var outMods = heldMods | pulseMods
        var outKeys = heldKeys
        if pulseUsage != 0 && !outKeys.contains(pulseUsage) && outKeys.count < 6 {
            outKeys.append(pulseUsage)
        }
        // Only carry pulseMods/heldMods if something is actually active
        if outKeys.isEmpty && heldMods == 0 && pulseUsage == 0 {
            outMods = 0
        }
        return OPDHidReport(mods: outMods, keys: outKeys)
    }
}

// MARK: - 4. Modifier 3-State + Chord Slide Helper

public enum OPDModifierState: Int, Equatable, Sendable {
    case off = 0
    case oneShot = 1
    case locked = 2
}

public struct OPDModifierTracker: Sendable {
    public static let cmdShortcutHints: [String: String] = [
        "c": OPDL10n.s(en: "Copy", zh: "复制"),
        "v": OPDL10n.s(en: "Paste", zh: "粘贴"),
        "x": OPDL10n.s(en: "Cut", zh: "剪切"),
        "z": OPDL10n.s(en: "Undo", zh: "撤销"),
        "a": OPDL10n.s(en: "Select All", zh: "全选"),
        "s": OPDL10n.s(en: "Save", zh: "保存"),
    ]

    public private(set) var states: [UInt8: OPDModifierState] = [:]
    private var lastTapTime: [UInt8: Double] = [:]

    public init() {}

    public func state(for bit: UInt8) -> OPDModifierState {
        states[bit] ?? .off
    }

    public mutating func setState(_ newState: OPDModifierState, for bit: UInt8) {
        states[bit] = newState
    }

    public func stickyMask() -> UInt8 {
        var m: UInt8 = 0
        for (bit, st) in states where st != .off { m |= bit }
        return m
    }

    /// Called when a modifier finger is released WITHOUT being used as a physical chord or chord-slide.
    @discardableResult
    public mutating func toggleTap(bit: UInt8, timestamp: Double, doubleTapWindow: Double = 0.36) -> OPDModifierState {
        let cur = states[bit] ?? .off
        let prev = lastTapTime[bit] ?? -10.0
        let next: OPDModifierState
        if cur == .off {
            next = .oneShot
        } else if cur == .oneShot && (timestamp - prev) <= doubleTapWindow {
            next = .locked
        } else {
            next = .off
        }
        states[bit] = next
        lastTapTime[bit] = timestamp
        return next
    }

    @discardableResult
    public mutating func consumeOneShots() -> Bool {
        var changed = false
        for (bit, st) in states where st == .oneShot {
            states[bit] = .off
            changed = true
        }
        return changed
    }

    public mutating func clearAll() {
        for k in states.keys { states[k] = .off }
    }
}

// MARK: - 5. Floating Keyboard Quadrant Avoidance Planner (AppKit bottom-left coords)

public enum OPDViewportAvoidancePlanner {
    /// Floating keyboard: pick the quadrant (preferring bottom-right, bottom-left, top-right, top-left)
    /// that minimizes overlap with `focusedFrame` expanded by `margin`.
    /// Never moves or resizes the active application window.
    public static func planFloatingOrigin(
        focusedFrame: CGRect,
        floatingSize: CGSize,
        visibleScreenFrame: CGRect,
        edgeInset: CGFloat = 14.0,
        margin: CGFloat = 16.0
    ) -> CGPoint {
        let minX = visibleScreenFrame.minX + edgeInset
        let maxX = max(minX, visibleScreenFrame.maxX - floatingSize.width - edgeInset)
        let minY = visibleScreenFrame.minY + edgeInset
        let maxY = max(minY, visibleScreenFrame.maxY - floatingSize.height - edgeInset)

        let candidates: [CGPoint] = [
            CGPoint(x: maxX, y: minY), // bottom-right (preferred)
            CGPoint(x: minX, y: minY), // bottom-left
            CGPoint(x: maxX, y: maxY), // top-right
            CGPoint(x: minX, y: maxY), // top-left
        ]

        guard !focusedFrame.isEmpty else {
            return CGPoint(x: round(candidates[0].x), y: round(candidates[0].y))
        }
        let avoidRect = focusedFrame.insetBy(dx: -margin, dy: -margin)
        var bestOrigin = candidates[0]
        var bestOverlap: CGFloat = .greatestFiniteMagnitude

        for pt in candidates {
            let rect = CGRect(origin: pt, size: floatingSize)
            let inter = rect.intersection(avoidRect)
            let area = inter.isNull ? 0.0 : (inter.width * inter.height)
            if area < bestOverlap - 0.5 {
                bestOverlap = area
                bestOrigin = pt
            }
        }
        return CGPoint(x: round(bestOrigin.x), y: round(bestOrigin.y))
    }
}

// MARK: - 6. WCAG 2.1 Contrast Math & Shared Liquid Glass Palette Tokens

public struct OPDRGBA: Equatable, Sendable {
    public let r: Double
    public let g: Double
    public let b: Double
    public let a: Double

    public init(_ r: Double, _ g: Double, _ b: Double, _ a: Double = 1.0) {
        self.r = r; self.g = g; self.b = b; self.a = a
    }

    /// Standard sRGB alpha-over compositing (`self` over opaque `backdrop`).
    public func over(_ bg: OPDRGBA) -> OPDRGBA {
        let inv = 1.0 - a
        return OPDRGBA(r * a + bg.r * inv, g * a + bg.g * inv, b * a + bg.b * inv, 1.0)
    }

    public var relativeLuminance: Double {
        func lin(_ c: Double) -> Double {
            c <= 0.04045 ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4)
        }
        return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b)
    }

    public static func contrastRatio(_ c1: OPDRGBA, _ c2: OPDRGBA) -> Double {
        let l1 = max(c1.relativeLuminance, c2.relativeLuminance)
        let l2 = min(c1.relativeLuminance, c2.relativeLuminance)
        return (l1 + 0.05) / (l2 + 0.05)
    }
}

public struct OPDKeyboardPalette: Equatable, Sendable {
    public let backdropTint: OPDRGBA
    public let backdropStroke: OPDRGBA
    public let standardKeyBg: OPDRGBA
    public let standardKeyPressedBg: OPDRGBA
    public let functionKeyBg: OPDRGBA
    public let functionKeyPressedBg: OPDRGBA
    public let accentKeyBg: OPDRGBA
    public let accentKeyPressedBg: OPDRGBA
    public let shortcutKeyBg: OPDRGBA
    public let primaryFg: OPDRGBA
    public let secondaryFg: OPDRGBA
    public let accentFg: OPDRGBA
    public let grabberFill: OPDRGBA

    /// Guaranteed >= 4.5:1 WCAG contrast on ALL key tiers even over extreme #FFFFFF / #000000 / saturated backdrops!
    public static func resolve(isDark: Bool, isFloating: Bool) -> OPDKeyboardPalette {
        if isDark {
            // 24B8117 neutral black/white samples: plate 32...55, key 68...87.
            let tintAlpha = isFloating ? 0.92 : 0.91
            return OPDKeyboardPalette(
                backdropTint: OPDRGBA(0.138, 0.138, 0.14, tintAlpha),
                backdropStroke: OPDRGBA(1.0, 1.0, 1.0, 0.22),
                standardKeyBg: OPDRGBA(1, 1, 1, 0.16),
                standardKeyPressedBg: OPDRGBA(1, 1, 1, 0.32),
                functionKeyBg: OPDRGBA(0.12, 0.12, 0.13, 1),
                functionKeyPressedBg: OPDRGBA(0.42, 0.44, 0.49, 0.98),
                accentKeyBg: OPDRGBA(0.03, 0.42, 0.88, 0.99),
                accentKeyPressedBg: OPDRGBA(0.02, 0.32, 0.74, 1.0),
                shortcutKeyBg: OPDRGBA(0.22, 0.23, 0.26, 0.88),
                primaryFg: OPDRGBA(0.99, 0.99, 1.0, 1.0),
                secondaryFg: OPDRGBA(0.76, 0.78, 0.82, 1.0),
                accentFg: OPDRGBA(1.0, 1.0, 1.0, 1.0),
                grabberFill: OPDRGBA(1, 1, 1, 0.33)
            )
        } else {
            let tintAlpha = isFloating ? 0.88 : 0.87
            return OPDKeyboardPalette(
                backdropTint: OPDRGBA(0.87, 0.879, 0.897, tintAlpha),
                backdropStroke: OPDRGBA(1.0, 1.0, 1.0, 0.78),
                standardKeyBg: OPDRGBA(1, 1, 1, 0.86),
                standardKeyPressedBg: OPDRGBA(0, 0, 0, 0.12),
                functionKeyBg: OPDRGBA(0.70, 0.73, 0.78, 0.94),
                functionKeyPressedBg: OPDRGBA(0.98, 0.98, 0.99, 0.99),
                accentKeyBg: OPDRGBA(0.03, 0.42, 0.88, 0.98),
                accentKeyPressedBg: OPDRGBA(0.02, 0.32, 0.74, 1.0),
                shortcutKeyBg: OPDRGBA(0.94, 0.95, 0.97, 0.92),
                primaryFg: OPDRGBA(0, 0, 0, 1),
                secondaryFg: OPDRGBA(0.28, 0.30, 0.34, 1.0),
                accentFg: OPDRGBA(1.0, 1.0, 1.0, 1.0),
                grabberFill: OPDRGBA(0.18, 0.20, 0.24, 0.48)
            )
        }
    }
}

// MARK: - 7. Full Stock iPadOS 27.0 Variant Table

public enum OPDIPadOSVariants {
    public static let table: [String: [String]] = [
        "a": ["a", "à", "á", "â", "ä", "ǎ", "æ", "ã", "å", "ā"],
        "c": ["c", "ç", "ć", "č"],
        "d": ["d", "ď", "ð"],
        "e": ["e", "è", "é", "ê", "ë", "ě", "ẽ", "ē"],
        "g": ["g", "ğ", "ġ"],
        "h": ["h", "ħ"],
        "i": ["i", "ì", "í", "î", "ï", "ǐ", "ĩ", "ī"],
        "k": ["k", "ķ"],
        "l": ["l", "ł", "ļ", "ľ"],
        "n": ["n", "ñ", "ń", "ņ", "ň"],
        "o": ["o", "ò", "ó", "ô", "ö", "ǒ", "œ", "ø", "õ", "ō"],
        "r": ["r", "ř"],
        "s": ["s", "ß", "ś", "š", "ş"],
        "t": ["t", "ț", "ť", "þ"],
        "u": ["u", "ù", "ú", "û", "ü", "ǔ", "ũ", "ū"],
        "w": ["w", "ŵ"],
        "y": ["y", "ý", "ŷ", "ÿ"],
        "z": ["z", "ź", "ž", "ż"],
        "!": ["!", "¡", "！"],
        "?": ["?", "¿", "？"],
        "-": ["-", "–", "—", "•", "_"],
        "/": ["/", "\\", "、"],
        ".": [".", "…", "。", ".com", ".cn", ".org", ".net"],
        ",": [",", "，", "、", "'"],
        "'": ["'", "’", "‘", "`"],
        "\"": ["\"", "”", "“", "„", "»", "«"],
        "$": ["$", "¥", "€", "£", "₩", "₽"],
        "%": ["%", "‰"],
        "&": ["&", "§"],
        "0": ["0", "°"],
    ]

    public static func variants(for key: String, uppercase: Bool = false) -> [String] {
        guard let list = table[key.lowercased()] else { return [] }
        if uppercase && key.count == 1 && key.first?.isLetter == true {
            return list.map { $0.uppercased() }
        }
        return list
    }
}

// MARK: - 8. QuickPath Continuous Swipe-to-Type Spatial Decoder (Opt-in, Default OFF)

public enum OPDQuickPathDecoder {
    public static let coreLexicon: [String] = [
        "the", "be", "to", "of", "and", "a", "in", "that", "have", "i", "it", "for", "not", "on", "with",
        "he", "as", "you", "do", "at", "this", "but", "his", "by", "from", "they", "we", "say", "her",
        "she", "or", "an", "will", "my", "one", "all", "would", "there", "their", "what", "so", "up",
        "out", "if", "about", "who", "get", "which", "go", "me", "when", "make", "can", "like", "time",
        "no", "just", "him", "know", "take", "people", "into", "year", "your", "good", "some", "could",
        "them", "see", "other", "than", "then", "now", "look", "only", "come", "its", "over", "think",
        "also", "back", "after", "use", "two", "how", "our", "work", "first", "well", "way", "even",
        "new", "want", "because", "any", "these", "give", "day", "most", "us", "hello", "world", "apple",
        "ipad", "macos", "touch", "keyboard", "quick", "fast", "smooth", "test", "screen", "swipe",
        "type", "text", "note", "notes", "safari", "mail", "code", "build", "debug", "great", "thanks",
        "please", "morning", "night", "today", "tomorrow", "where", "here", "right", "left", "down",
        "open", "close", "window", "search", "find", "copy", "paste", "undo", "redo", "delete", "space",
        "enter", "return", "shift", "control", "command", "option", "click", "scroll", "zoom", "home"
    ]

    public static func decode(
        path: [CGPoint],
        letterKeys: [OPDEngineKeyRect],
        extraWords: [String] = [],
        maxResults: Int = 3
    ) -> [String] {
        guard path.count >= 4, !letterKeys.isEmpty else { return [] }
        var centers: [Character: CGPoint] = [:]
        for k in letterKeys where k.isLetter {
            if let ch = k.primaryChar.lowercased().first {
                centers[ch] = CGPoint(x: k.hitFrame.midX, y: k.hitFrame.midY)
            }
        }
        guard !centers.isEmpty else { return [] }

        var totalLen: CGFloat = 0
        for i in 1..<path.count {
            totalLen += hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y)
        }
        guard totalLen >= 45.0 else { return [] }

        let sampled = resample(path: path, count: 24)
        guard let pStart = sampled.first, let pEnd = sampled.last else { return [] }

        let avgKeyW = letterKeys.first?.hitFrame.width ?? 60.0
        let maxEndpointDist = avgKeyW * 1.45

        var scored: [(String, CGFloat)] = []
        var seen = Set<String>()
        let allWords = extraWords.isEmpty ? coreLexicon : (coreLexicon + extraWords)

        for rawWord in allWords {
            let word = rawWord.lowercased()
            guard word.count >= 2, seen.insert(word).inserted else { continue }
            guard let firstCh = word.first, let lastCh = word.last,
                  let cStart = centers[firstCh], let cEnd = centers[lastCh] else { continue }

            let dStart = hypot(pStart.x - cStart.x, pStart.y - cStart.y)
            let dEnd = hypot(pEnd.x - cEnd.x, pEnd.y - cEnd.y)
            if dStart > maxEndpointDist || dEnd > maxEndpointDist { continue }

            var wordPts: [CGPoint] = []
            wordPts.reserveCapacity(word.count)
            var valid = true
            for ch in word {
                if let pt = centers[ch] { wordPts.append(pt) } else { valid = false; break }
            }
            if !valid { continue }

            var pathIdx = 0
            var alignSum: CGFloat = dStart * 1.8 + dEnd * 1.8
            for wi in 1..<(wordPts.count - 1) {
                let target = wordPts[wi]
                var bestD: CGFloat = .greatestFiniteMagnitude
                var bestJ = pathIdx
                let upper = min(sampled.count - 1, pathIdx + 12)
                if pathIdx <= upper {
                    for j in pathIdx...upper {
                        let d = hypot(sampled[j].x - target.x, sampled[j].y - target.y)
                        if d < bestD {
                            bestD = d
                            bestJ = j
                        }
                    }
                }
                pathIdx = bestJ
                alignSum += bestD * 1.4
            }
            let wordSampled = resample(path: wordPts, count: 24)
            var shapeSum: CGFloat = 0
            for i in 0..<24 {
                shapeSum += hypot(sampled[i].x - wordSampled[i].x, sampled[i].y - wordSampled[i].y)
            }
            let normScore = (alignSum / CGFloat(wordPts.count)) + (shapeSum / 24.0) * 1.2
            if normScore < avgKeyW * 1.8 {
                scored.append((word, normScore))
            }
        }

        scored.sort { $0.1 < $1.1 }
        return Array(scored.prefix(maxResults).map { $0.0 })
    }

    private static func resample(path: [CGPoint], count: Int) -> [CGPoint] {
        guard path.count >= 2, count >= 2 else { return path }
        var cum: [CGFloat] = [0]
        cum.reserveCapacity(path.count)
        for i in 1..<path.count {
            let d = hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y)
            cum.append(cum.last! + d)
        }
        let total = cum.last ?? 0
        guard total > 0.001 else { return Array(repeating: path[0], count: count) }
        var out: [CGPoint] = []
        out.reserveCapacity(count)
        var seg = 0
        for k in 0..<count {
            let targetD = total * CGFloat(k) / CGFloat(count - 1)
            while seg + 1 < cum.count - 1 && cum[seg + 1] < targetD { seg += 1 }
            let d0 = cum[seg], d1 = cum[seg + 1]
            let t = (d1 > d0) ? (targetD - d0) / (d1 - d0) : 0
            let p0 = path[seg], p1 = path[seg + 1]
            out.append(CGPoint(x: p0.x + (p1.x - p0.x) * t, y: p0.y + (p1.y - p0.y) * t))
        }
        return out
    }
}

// MARK: - 9. Presentation Mode & Fresh-Show Transition Policy

public enum OPDKeyboardPresentationMode: Int, CaseIterable, Equatable, Sendable {
    case docked = 0
    case floating = 1
    case split = 2
    /// Floating Liquid Glass three-island shortcut bar (plus floating D-pad when expanded).
    case bar = 3

    public var label: String {
        switch self {
        case .docked:   return OPDL10n.s(en: "Docked", zh: "停靠")
        case .floating: return OPDL10n.s(en: "Floating", zh: "悬浮")
        case .split:    return OPDL10n.s(en: "Split", zh: "分裂")
        case .bar:      return OPDL10n.s(en: "Shortcut Bar", zh: "快捷条")
        }
    }

    public var symbol: String {
        switch self {
        case .docked:   return "rectangle.bottomhalf.inset.filled"
        case .floating: return "macwindow.on.rectangle"
        case .split:    return "rectangle.split.2x1"
        case .bar:      return "capsule"
        }
    }
}

/// Pure, zero-AppKit state machine governing desktop/lock-screen keyboard presentation mode
/// transitions, shared by `OPDKeyboardController` and host-side Gate C tests.
///
/// Invariants:
/// - `defaultMode` is the user's configured default form (defaults to `.docked`).
/// - Only a temporary full-keyboard expansion initiated from the shortcut bar (`expandFromBar`)
///   auto-returns to `.bar` on the next fresh desktop `show()`.
/// - Explicit mode changes — CLI remote commands (`"docked"`, `"floating"`, `"split"`, `"bar"`),
///   Onboarding cards, or Settings / mode menu selections — clear `temporarilyExpandedFromBar`
///   so a subsequent `show()` while hidden preserves the explicitly requested mode.
/// - On the native lock screen (`isLockScreen == true`), `.docked` and `.bar` fall back to
///   `.split`, and temporary lock-screen mode switches never overwrite desktop `defaultMode`.
public struct OPDKeyboardModeState: Equatable, Sendable {
    public var defaultMode: OPDKeyboardPresentationMode
    public var presentationMode: OPDKeyboardPresentationMode
    public var lastFullKeyboardMode: OPDKeyboardPresentationMode
    public var temporarilyExpandedFromBar: Bool

    public init(
        defaultMode: OPDKeyboardPresentationMode = .docked,
        presentationMode: OPDKeyboardPresentationMode = .docked,
        lastFullKeyboardMode: OPDKeyboardPresentationMode = .docked,
        temporarilyExpandedFromBar: Bool = false
    ) {
        self.defaultMode = defaultMode
        self.presentationMode = presentationMode
        self.lastFullKeyboardMode = lastFullKeyboardMode
        self.temporarilyExpandedFromBar = temporarilyExpandedFromBar
    }

    public static func sanitized(_ mode: OPDKeyboardPresentationMode, isLockScreen: Bool) -> OPDKeyboardPresentationMode {
        if isLockScreen && (mode == .docked || mode == .bar) { return .split }
        return mode
    }

    /// Explicit choice from Settings or the layout-switcher menu.
    public mutating func selectDefault(_ mode: OPDKeyboardPresentationMode, isLockScreen: Bool) {
        let effective = Self.sanitized(mode, isLockScreen: isLockScreen)
        if !isLockScreen {
            defaultMode = effective
        }
        presentationMode = effective
        if effective != .bar { lastFullKeyboardMode = effective }
        temporarilyExpandedFromBar = false
    }

    /// Explicit mode selection without changing saved `defaultMode` (e.g. CLI remote commands
    /// `"docked"` / `"floating"` / `"split"` / `"bar"` or Onboarding silhouette cards).
    public mutating func selectTransient(_ mode: OPDKeyboardPresentationMode, isLockScreen: Bool) {
        let effective = Self.sanitized(mode, isLockScreen: isLockScreen)
        presentationMode = effective
        if effective != .bar { lastFullKeyboardMode = effective }
        temporarilyExpandedFromBar = false
    }

    /// Pinch morph between full keyboard layouts; updates `lastFullKeyboardMode` without
    /// discarding a pending bar-return if the user had expanded from `.bar`.
    public mutating func applyPinchMorph(_ mode: OPDKeyboardPresentationMode, isLockScreen: Bool) {
        let effective = Self.sanitized(mode, isLockScreen: isLockScreen)
        presentationMode = effective
        if effective != .bar { lastFullKeyboardMode = effective }
    }

    /// Tapping the `⌨` orb on the shortcut bar expands into the last used full keyboard mode.
    @discardableResult
    public mutating func expandFromBar(isLockScreen: Bool = false) -> OPDKeyboardPresentationMode {
        let target: OPDKeyboardPresentationMode = (lastFullKeyboardMode == .bar) ? .docked : lastFullKeyboardMode
        let effective = Self.sanitized(target, isLockScreen: isLockScreen)
        presentationMode = effective
        if effective != .bar { lastFullKeyboardMode = effective }
        temporarilyExpandedFromBar = (!isLockScreen && defaultMode == .bar)
        return effective
    }

    /// Mode to display on a fresh popup (`show()` while hidden).
    @discardableResult
    public mutating func modeForFreshShow(isLockScreen: Bool) -> OPDKeyboardPresentationMode {
        // The native PIN and password popovers share a compact floating host.
        // Only a desktop popup can consume a pending return to the shortcut bar.
        if isLockScreen { return .floating }
        if temporarilyExpandedFromBar, defaultMode == .bar {
            presentationMode = .bar
            temporarilyExpandedFromBar = false
        }
        return presentationMode
    }

    /// Whether tapping dismiss (`⌨↓`) should collapse back to `.bar` instead of hiding.
    public mutating func shouldCollapseToBarOnDismiss(collapseToBar: Bool, isLockScreen: Bool) -> Bool {
        guard !isLockScreen, collapseToBar, defaultMode == .bar, presentationMode != .bar else {
            return false
        }
        presentationMode = .bar
        temporarilyExpandedFromBar = false
        return true
    }
}
