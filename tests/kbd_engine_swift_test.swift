// SPDX-License-Identifier: BSD-2-Clause-Patent
// L1 Real-Source Swift Automated Unit Test for OPDKeyboardEngine.swift (wired into Gate C).
// Compiles production tools/tablet/OPDTouchControl/Keyboard/OPDKeyboardEngine.swift directly!

import CoreGraphics
import Foundation

func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        exit(1)
    }
}

func buildIPadMiniKeyplane() -> [OPDEngineKeyRect] {
    var keys: [OPDEngineKeyRect] = []
    let row1: [(String, String)] = [
        ("q","1"),("w","2"),("e","3"),("r","4"),("t","5"),
        ("y","6"),("u","7"),("i","8"),("o","9"),("p","0")
    ]
    let row2: [(String, String)] = [
        ("a","@"),("s","#"),("d","$"),("f","&"),("g","*"),
        ("h","("),("j",")"),("k","'"),("l","\"")
    ]
    let row3: [(String, String)] = [
        ("z","%"),("x","-"),("c","+"),("v","="),("b","/"),
        ("n",";"),("m",":"),(",","!"),(".","?")
    ]
    for (i, (ch, fl)) in row1.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 3.0 + CGFloat(i) * 66.5, y: 7.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "backspace", primaryChar: "backspace", isBackspace: true,
        hitFrame: CGRect(x: 668.0, y: 7.0, width: 79.0, height: 64.5)
    ))
    for (i, (ch, fl)) in row2.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 29.5 + CGFloat(i) * 66.5, y: 71.5, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "return", primaryChar: "\n", isReturn: true,
        hitFrame: CGRect(x: 628.0, y: 71.5, width: 119.0, height: 64.5)
    ))
    keys.append(OPDEngineKeyRect(
        id: "shift", primaryChar: "shift", isShift: true,
        hitFrame: CGRect(x: 3.0, y: 136.0, width: 66.5, height: 64.5)
    ))
    for (i, (ch, fl)) in row3.enumerated() {
        let isL = ch.first?.isLetter == true
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: isL,
            hitFrame: CGRect(x: 69.5 + CGFloat(i) * 66.5, y: 136.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "space", primaryChar: " ", isSpace: true,
        hitFrame: CGRect(x: 210.0, y: 200.5, width: 330.0, height: 64.5)
    ))
    return keys
}

func centerOf(_ id: String, in keys: [OPDEngineKeyRect]) -> CGPoint {
    guard let k = keys.first(where: { $0.id == id }) else { fatalError("missing key \(id)") }
    return CGPoint(x: k.hitFrame.midX, y: k.hitFrame.midY)
}

func replayOverlapping(_ text: String, keys: [OPDEngineKeyRect], overlapSec: Double = 0.025, stepSec: Double = 0.055) -> String {
    let sm = OPDKeyStrokeStateMachine(config: OPDEngineConfig(enableDynamicHitBias: false))
    sm.config.enableDoubleSpacePeriod = false
    var emitted = ""
    func collect(_ acts: [OPDEngineAction]) {
        for a in acts {
            switch a {
            case let .emitChar(_, c, _, _): emitted.append(c)
            case .emitSpace: emitted.append(" ")
            default: break
            }
        }
    }
    var t = 1.0
    let chars = Array(text)
    for (idx, ch) in chars.enumerated() {
        let id = (ch == " ") ? "space" : String(ch)
        let pt = centerOf(id, in: keys)
        collect(sm.handleTouchDown(touchID: idx + 1, point: pt, timestamp: t, keys: keys))
        if idx > 0 {
            let prevId = (chars[idx - 1] == " ") ? "space" : String(chars[idx - 1])
            collect(sm.handleTouchUp(touchID: idx, point: centerOf(prevId, in: keys), timestamp: t + overlapSec, keys: keys))
        }
        t += stepSec
    }
    if let last = chars.last {
        let lastId = (last == " ") ? "space" : String(last)
        collect(sm.handleTouchUp(touchID: chars.count, point: centerOf(lastId, in: keys), timestamp: t + overlapSec, keys: keys))
    }
    return emitted
}

func testDynamicHitTestingAndDefaults(_ keys: [OPDEngineKeyRect]) {
    // Default config MUST have enableDynamicHitBias == false
    let defCfg = OPDEngineConfig()
    check(!defCfg.enableDynamicHitBias, "Default OPDEngineConfig.enableDynamicHitBias must be false")

    // With default OFF, tapping 1.5 pt inside 'r' hits 'r' (zero hijack!)
    let boundaryER = CGPoint(x: 204.0, y: 36.0)
    let hitOff = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: defCfg)
    check(hitOff?.id == "r", "With bias OFF, expected 'r', got \(hitOff?.id ?? "nil")")

    // With explicit bias ON, bigram expansion still works as designed
    let onCfg = OPDEngineConfig(enableDynamicHitBias: true)
    let hitAfterTH = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: onCfg)
    check(hitAfterTH?.id == "e", "With bias ON, expected 'e' after 'th', got \(hitAfterTH?.id ?? "nil")")

    let clearR = OPDDynamicHitTester.hitTest(point: centerOf("r", in: keys), keys: keys, recentContext: "th", config: onCfg)
    check(clearR?.id == "r", "Interior tap on 'r' must never be hijacked")

    let boundaryYU = CGPoint(x: 400.5, y: 36.0)
    let hitAfterQ = OPDDynamicHitTester.hitTest(point: boundaryYU, keys: keys, recentContext: "q", config: onCfg)
    check(hitAfterQ?.id == "u", "With bias ON, expected 'u' after 'q', got \(hitAfterQ?.id ?? "nil")")
}

func testRolloverFastTwoThumbTyping(_ keys: [OPDEngineKeyRect]) {
    // 10+ overlapping trajectories including the infamous "the cat" -> "thec at" spacebar swap!
    let phrases = [
        "hello",
        "the cat",
        "the quick brown fox",
        "hello world",
        "nihaoshijie",
        "zhongguo",
        "jintiantianqizhenhao",
        "a b c d e f",
        "apple ipad macos",
        "keyboard input test",
    ]
    for p in phrases {
        let got = replayOverlapping(p, keys: keys, overlapSec: 0.030, stepSec: 0.048)
        check(got == p, "Rollover expected '\(p)', got '\(got)'")
    }

    // 3-finger simultaneous rollover: 't' down, 'h' down (commits 't'), 'e' down (commits 'h'), lift all -> 'the'
    let sm = OPDKeyStrokeStateMachine()
    var out = ""
    func add(_ acts: [OPDEngineAction]) {
        for a in acts { if case let .emitChar(_, c, _, _) = a { out.append(c) } }
    }
    add(sm.handleTouchDown(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.00, keys: keys))
    add(sm.handleTouchDown(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.02, keys: keys))
    add(sm.handleTouchDown(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.04, keys: keys))
    add(sm.handleTouchUp(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.06, keys: keys))
    add(sm.handleTouchUp(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.07, keys: keys))
    add(sm.handleTouchUp(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.08, keys: keys))
    check(out == "the", "3-finger rollover expected 'the', got '\(out)'")
}

func testReturnNeedsItsOwnRelease(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    let ret = centerOf("return", in: keys)
    let letter = centerOf("l", in: keys)
    func overlap() {
        check(sm.handleTouchDown(touchID: 1, point: ret, timestamp: 1, keys: keys).isEmpty, "Return on down")
        check(sm.handleTouchDown(touchID: 2, point: letter, timestamp: 1.032, keys: keys).isEmpty,
              "Another finger committed Return before its own release")
    }
    overlap()
    sm.handleTouchCancel(touchID: 1)
    sm.handleTouchCancel(touchID: 2)
    check(sm.typedBuffer.isEmpty && !sm.shiftEngaged, "Cancelled Return changed context")

    // The second finger can lift first. Capitalization must wait for the
    // decision on Return, just like the actual character.
    overlap()
    check(sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys).isEmpty &&
          sm.typedBuffer.isEmpty, "Letter overtook Return")
    let confirmed = sm.handleTouchUp(touchID: 1, point: ret, timestamp: 1.08, keys: keys)
    check(confirmed == [.emitReturn, .requestAutoCapitalize(true),
                        .emitChar(keyID: "l", char: "L", isFlick: false, uppercase: true), .requestAutoCapitalize(false)] &&
          sm.typedBuffer == "\nL", "Return and letter out of order: \(confirmed)")

    sm.clearContext()
    overlap()
    _ = sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys)
    let away = CGPoint(x: ret.x - 100, y: ret.y)
    let slidOff = sm.handleTouchUp(touchID: 1, point: away, timestamp: 1.08, keys: keys)
    check(slidOff == [.emitChar(keyID: "l", char: "l", isFlick: false, uppercase: false)] &&
          sm.typedBuffer == "l", "Sliding off Return must keep only the confirmed letter")
    // The center of the adjacent row is closer than the generic 78 pt
    // slide-off threshold, especially on a compact keyboard.
    let above = CGPoint(x: ret.x, y: centerOf("backspace", in: keys).y)
    _ = sm.handleTouchDown(touchID: 1, point: ret, timestamp: 1.1, keys: keys)
    check(sm.handleTouchUp(touchID: 1, point: above, timestamp: 1.18, keys: keys).isEmpty,
          "Releasing over an adjacent row submitted Return")

    // Return, letter, Return. Resolving one must not confirm the other.
    overlap()
    check(sm.handleTouchDown(touchID: 3, point: ret, timestamp: 1.06, keys: keys).isEmpty,
          "Second Return bypassed the first")
    check(sm.handleTouchUp(touchID: 3, point: ret, timestamp: 1.08, keys: keys).isEmpty,
          "Later Return escaped out of order")
    check(sm.handleTouchCancel(touchID: 1) == [.emitChar(keyID: "l", char: "l", isFlick: false, uppercase: false),
                                               .emitReturn, .requestAutoCapitalize(true)], "Wrong Return cancelled")
    check(sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.1, keys: keys).isEmpty, "Letter committed twice")

    // Backspace normally fires on down. Do not send or accumulate repeats
    // while waiting, even if the word acceleration delay has elapsed.
    let bs = centerOf("backspace", in: keys)
    sm.setExternalContext("one two!")
    _ = sm.handleTouchDown(touchID: 3, point: ret, timestamp: 2, keys: keys)
    check(sm.handleTouchDown(touchID: 4, point: bs, timestamp: 2.03, keys: keys).isEmpty, "Early delete")
    check(sm.handleBackspaceRepeatTick(timestamp: 3.3) == nil && sm.typedBuffer == "one two!",
          "Auto-repeat overtook Return")
    check(sm.handleTouchCancel(touchID: 3) == [.emitBackspace(wordLevel: false)] &&
          sm.typedBuffer == "one two", "Cancelling Return lost or repeated Backspace")
    check(sm.handleBackspaceRepeatTick(timestamp: 3.36) == .emitBackspace(wordLevel: false),
          "Waiting for Return accelerated Backspace to word delete")
    sm.handleTouchCancel(touchID: 4)
    check(sm.handleBackspaceRepeatTick(timestamp: 3.42) == nil && sm.typedBuffer == "one tw",
          "Stale timer deleted after cancel")

    overlap()
    _ = sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys)
    sm.reset()
    check(sm.handleTouchUp(touchID: 1, point: ret, timestamp: 1.08, keys: keys).isEmpty, "Late release after reset")
    _ = sm.handleTouchDown(touchID: 1, point: ret, timestamp: 4, keys: keys)
    check(sm.handleTouchUp(touchID: 1, point: ret, timestamp: 4.08, keys: keys) ==
          [.emitReturn, .requestAutoCapitalize(true)], "Reset leaked pending input into the next tap")
}

func testHidStateComposerZeroOverwrite() {
    var comp = OPDHidStateComposer()
    // Hold Cmd (0x08) + key 'a' (0x04)
    comp.setHeld(mods: 0x08, keys: [0x04])
    check(comp.effectiveReport() == OPDHidReport(mods: 0x08, keys: [0x04]), "Held report mismatch")
    // Begin pulsing space (0x2C): must NOT drop held 'a' or Cmd!
    comp.beginPulse(mods: 0x00, usage: 0x2C)
    let during = comp.effectiveReport()
    check(during.mods == 0x08 && during.keys == [0x04, 0x2C], "Pulse overwrote held keys: \(during)")
    // End pulse: 'a' stays smoothly held without ever having been released & re-pressed!
    comp.endPulse()
    check(comp.effectiveReport() == OPDHidReport(mods: 0x08, keys: [0x04]), "Post-pulse mismatch")
    comp.clearAll()
    check(comp.effectiveReport() == .empty, "ClearAll mismatch")
}

func testChineseTerminalPasswordGuards(_ keys: [OPDEngineKeyRect]) {
    let aPt = centerOf("a", in: keys)
    let spPt = centerOf("space", in: keys)
    let retPt = centerOf("return", in: keys)
    let bsPt = centerOf("backspace", in: keys)

    for (label, setup) in [
        ("Chinese", { (sm: OPDKeyStrokeStateMachine) in sm.isChineseActive = true }),
        ("Terminal", { (sm: OPDKeyStrokeStateMachine) in sm.isTerminalOrCode = true }),
        ("Password", { (sm: OPDKeyStrokeStateMachine) in sm.isPasswordField = true }),
    ] {
        let sm = OPDKeyStrokeStateMachine()
        setup(sm)
        _ = sm.handleTouchDown(touchID: 1, point: aPt, timestamp: 1.0, keys: keys)
        _ = sm.handleTouchUp(touchID: 1, point: aPt, timestamp: 1.05, keys: keys)
        _ = sm.handleTouchDown(touchID: 2, point: spPt, timestamp: 1.12, keys: keys)
        _ = sm.handleTouchUp(touchID: 2, point: spPt, timestamp: 1.16, keys: keys)
        _ = sm.handleTouchDown(touchID: 3, point: spPt, timestamp: 1.24, keys: keys)
        let sp2 = sm.handleTouchUp(touchID: 3, point: spPt, timestamp: 1.28, keys: keys)
        check(!sp2.contains(.emitDoubleSpacePeriod), "\(label): double-space must NOT emit period!")
        check(sp2 == [.emitSpace], "\(label): second space must emit .emitSpace")

        _ = sm.handleTouchDown(touchID: 4, point: retPt, timestamp: 1.40, keys: keys)
        let rActs = sm.handleTouchUp(touchID: 4, point: retPt, timestamp: 1.44, keys: keys)
        check(!rActs.contains(.requestAutoCapitalize(true)), "\(label): return must NOT arm auto-cap!")
    }

    // Password field Backspace guard (Red -> Green):
    // macOS NSSecureTextField ignores Option+Backspace (deleteWordBackward:), so neither
    // long-press Backspace repeat (>1.05s) nor left-swipe on Backspace may escalate to wordLevel=true.
    do {
        let pwSm = OPDKeyStrokeStateMachine()
        pwSm.isPasswordField = true
        pwSm.setExternalContext("secret123")
        let d0 = pwSm.handleTouchDown(touchID: 20, point: bsPt, timestamp: 5.0, keys: keys)
        check(d0 == [.emitBackspace(wordLevel: false)], "Password initial Backspace must be char-level, got \(d0)")
        let repLong = pwSm.handleBackspaceRepeatTick(timestamp: 6.5)
        check(repLong == .emitBackspace(wordLevel: false), "Password long-press Backspace must stay char-level, got \(repLong)")
        let swPw = pwSm.handleTouchMove(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.55, keys: keys)
        check(swPw == [.emitBackspace(wordLevel: false)], "Password left-swipe Backspace must stay char-level, got \(swPw)")
        _ = pwSm.handleTouchUp(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.60, keys: keys)
    }

    // Backspace & clearContext sync typedBuffer accurately
    let sm = OPDKeyStrokeStateMachine()
    for (i, ch) in ["h", "e", "l", "x"].enumerated() {
        _ = sm.handleTouchDown(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1, keys: keys)
        _ = sm.handleTouchUp(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1 + 0.04, keys: keys)
    }
    check(sm.typedBuffer == "helx", "Expected buffer 'helx'")
    _ = sm.handleTouchDown(touchID: 9, point: bsPt, timestamp: 0.5, keys: keys)
    _ = sm.handleTouchUp(touchID: 9, point: bsPt, timestamp: 0.54, keys: keys)
    check(sm.typedBuffer == "hel", "Backspace must sync typedBuffer to 'hel', got '\(sm.typedBuffer)'")
    sm.replaceTrailingContext(deleteCount: 3, replacement: "hello ")
    check(sm.typedBuffer == "hello ", "replaceTrailingContext mismatch: '\(sm.typedBuffer)'")
    sm.clearContext()
    check(sm.typedBuffer.isEmpty, "clearContext must empty buffer")
}

func testKeyFlickSwipeDeleteAndModifiers(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    // 1. Downward flick on 'q' -> '1' (16 pt, ±35°, zero Backspace hack!)
    let qPt = centerOf("q", in: keys)
    let a0 = sm.handleTouchDown(touchID: 10, point: qPt, timestamp: 1.0, keys: keys)
    check(a0.isEmpty, "Touch down must wait before commit")
    let a1 = sm.handleTouchMove(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 18), timestamp: 1.08, keys: keys)
    check(a1 == [.emitChar(keyID: "q", char: "1", isFlick: true, uppercase: false)], "Expected flick '1', got \(a1)")
    let a2 = sm.handleTouchUp(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 20), timestamp: 1.11, keys: keys)
    check(a2.isEmpty, "Already committed flick must not double-emit on up")

    // 2. Slide-off cancel (> 78 pt away) emits nothing!
    _ = sm.handleTouchDown(touchID: 12, point: qPt, timestamp: 2.0, keys: keys)
    let cancelActs = sm.handleTouchUp(touchID: 12, point: CGPoint(x: qPt.x, y: qPt.y - 110), timestamp: 2.1, keys: keys)
    check(cancelActs.isEmpty, "Slide-off cancel must emit nothing, got \(cancelActs)")

    // 3. Backspace left-swipe batch word deletion
    let bsPt = centerOf("backspace", in: keys)
    sm.setExternalContext("hello world ")
    _ = sm.handleTouchDown(touchID: 15, point: bsPt, timestamp: 3.0, keys: keys)
    let sw1 = sm.handleTouchMove(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.08, keys: keys)
    check(sw1 == [.emitBackspace(wordLevel: true)], "Backspace left-swipe must emit word-level delete, got \(sw1)")
    _ = sm.handleTouchUp(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.12, keys: keys)

    // Four small round trips must not add up to a word. Only new leftward
    // distance counts, including after crossing the first 32 pt boundary.
    sm.setExternalContext("one two three!")
    let first = sm.handleTouchDown(touchID: 16, point: bsPt, timestamp: 3.2, keys: keys)
    check(first == [.emitBackspace(wordLevel: false)], "Backspace must still delete one character on down")
    var time = 3.2
    func moveLeft(_ distance: CGFloat, dy: CGFloat = 0) -> [OPDEngineAction] {
        time += 0.016
        let point = CGPoint(x: bsPt.x - distance, y: bsPt.y + dy)
        return sm.handleTouchMove(touchID: 16, point: point, timestamp: time, keys: keys)
    }
    for _ in 0..<4 {
        check(moveLeft(8).isEmpty && moveLeft(0).isEmpty, "Backspace jitter deleted a word")
    }
    check(moveLeft(31).isEmpty && sm.typedBuffer == "one two three", "No word below the threshold")
    check(moveLeft(32) == [.emitBackspace(wordLevel: true)] && sm.typedBuffer == "one two ", "First word")
    check(moveLeft(0).isEmpty && moveLeft(63).isEmpty, "Revisiting the first step deleted twice")
    check(moveLeft(64) == [.emitBackspace(wordLevel: true)] && sm.typedBuffer == "one ", "Second word")
    check(moveLeft(100, dy: 40).isEmpty && moveLeft(100).isEmpty, "Vertical travel counted as a swipe")
    sm.handleTouchCancel(touchID: 16)

    // 4. Modifier 3-state tracker
    var mt = OPDModifierTracker()
    check(mt.toggleTap(bit: 0x08, timestamp: 1.0) == .oneShot, "1st tap -> oneShot")
    check(mt.toggleTap(bit: 0x08, timestamp: 1.2) == .locked, "2nd tap within 360ms -> locked")
    check(mt.toggleTap(bit: 0x08, timestamp: 2.0) == .off, "3rd tap -> off")
    _ = mt.toggleTap(bit: 0x02, timestamp: 3.0)
    check(mt.consumeOneShots() && mt.state(for: 0x02) == .off, "consumeOneShots must clear oneShot")
}

func testErgonomicsDoubleSpaceAutoCapAndWordBackspace(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    let aPt = centerOf("a", in: keys)
    let spPt = centerOf("space", in: keys)
    let bsPt = centerOf("backspace", in: keys)

    _ = sm.handleTouchDown(touchID: 1, point: aPt, timestamp: 1.0, keys: keys)
    _ = sm.handleTouchUp(touchID: 1, point: aPt, timestamp: 1.05, keys: keys)
    _ = sm.handleTouchDown(touchID: 2, point: spPt, timestamp: 1.12, keys: keys)
    check(sm.handleTouchUp(touchID: 2, point: spPt, timestamp: 1.16, keys: keys) == [.emitSpace], "First space")
    _ = sm.handleTouchDown(touchID: 3, point: spPt, timestamp: 1.28, keys: keys)
    let sp2 = sm.handleTouchUp(touchID: 3, point: spPt, timestamp: 1.32, keys: keys)
    check(sp2.contains(.emitDoubleSpacePeriod) && sp2.contains(.requestAutoCapitalize(true)), "Double-space period")

    _ = sm.handleTouchDown(touchID: 4, point: aPt, timestamp: 1.50, keys: keys)
    let capA = sm.handleTouchUp(touchID: 4, point: aPt, timestamp: 1.55, keys: keys)
    check(capA.contains(.emitChar(keyID: "a", char: "A", isFlick: false, uppercase: true)), "Auto-cap A")
    check(capA.contains(.requestAutoCapitalize(false)), "Auto-cap disarm")

    sm.setLayerIsNonLetters(true)
    _ = sm.handleTouchDown(touchID: 5, point: spPt, timestamp: 2.0, keys: keys)
    check(sm.handleTouchUp(touchID: 5, point: spPt, timestamp: 2.05, keys: keys).contains(.requestReturnToLettersLayer), "123->ABC")

    sm.setExternalContext("one two three!!")
    _ = sm.handleTouchDown(touchID: 6, point: bsPt, timestamp: 3.0, keys: keys)
    check(sm.handleBackspaceRepeatTick(timestamp: 3.5) == .emitBackspace(wordLevel: false), "0.5s char BS")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.3) == .emitBackspace(wordLevel: true), "1.3s word BS")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.355) == nil && sm.typedBuffer == "one two ",
          "Throttled word repeat changed context without sending a key")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.41) == .emitBackspace(wordLevel: true) &&
          sm.typedBuffer == "one ", "Word repeat didn't resume on the next tick")
}

func testFloatingKeyboardQuadrantAvoidance() {
    let screen = CGRect(x: 0, y: 0, width: 672, height: 980) // below 28pt menu bar
    let floatSize = CGSize(width: 340, height: 258)

    // 1. Floating quadrant selection avoids focused rect in bottom-right
    let brFocus = CGRect(x: 450, y: 40, width: 200, height: 100)
    let flOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: brFocus, floatingSize: floatSize, visibleScreenFrame: screen)
    let flRect = CGRect(origin: flOrigin, size: floatSize)
    check(!flRect.intersects(brFocus), "Floating keyboard must avoid bottom-right focus, got \(flRect)")

    // 2. Empty focused rect defaults to bottom-right quadrant
    let emptyOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: .zero, floatingSize: floatSize, visibleScreenFrame: screen)
    check(emptyOrigin.x > screen.midX - 50 && emptyOrigin.y <= 20, "Empty focus should prefer bottom-right, got \(emptyOrigin)")
}

func testWCAGContrastAndThreeTiers() {
    let extremeBackdrops: [(String, OPDRGBA)] = [
        ("white", OPDRGBA(1, 1, 1)),
        ("black", OPDRGBA(0, 0, 0)),
        ("green", OPDRGBA(0, 0.72, 0.25)),
        ("pink",  OPDRGBA(1, 0.15, 0.45)),
        ("blue",  OPDRGBA(0.05, 0.35, 1.0)),
    ]
    for isDark in [true, false] {
        for isFloating in [true, false] {
            let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
            for (bName, wall) in extremeBackdrops {
                let plate = pal.backdropTint.over(wall)
                let stdBg = pal.standardKeyBg.over(plate)
                let fnBg  = pal.functionKeyBg.over(plate)
                let accBg = pal.accentKeyBg.over(plate)
                let cStd = OPDRGBA.contrastRatio(pal.primaryFg, stdBg)
                let cFn  = OPDRGBA.contrastRatio(pal.primaryFg, fnBg)
                let cAcc = OPDRGBA.contrastRatio(pal.accentFg, accBg)
                let tag = "dark=\(isDark) float=\(isFloating) over \(bName)"
                check(cStd >= 4.5, "\(tag) standard key contrast \(cStd) < 4.5")
                check(cFn  >= 4.5, "\(tag) function key contrast \(cFn) < 4.5")
                check(cAcc >= 4.5, "\(tag) accent key contrast \(cAcc) < 4.5")
                // Verify visual separation between standard and function tiers
                let tierDiff = abs(stdBg.relativeLuminance - fnBg.relativeLuminance)
                check(tierDiff >= 0.04, "\(tag) std/fn luminance separation too small: \(tierDiff)")
            }
        }
    }
}

func testVariantsAndQuickPath(_ keys: [OPDEngineKeyRect]) {
    let eVars = OPDIPadOSVariants.variants(for: "e")
    check(eVars.contains("é") && eVars.contains("è") && eVars.contains("ê"), "Missing 'e' accents")
    let dotVars = OPDIPadOSVariants.variants(for: ".")
    check(dotVars.contains("…") && dotVars.contains(".com"), "Missing '.' variants")
}

func testPresentationModeAndCLISemantics() {
    // 1. CLI explicit mode while hidden with saved default=.docked MUST survive fresh show()
    var st = OPDKeyboardModeState(defaultMode: .docked, presentationMode: .docked)
    st.selectTransient(.floating, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .floating,
          "CLI floating while hidden must not be overwritten by defaultMode=.docked")
    check(st.defaultMode == .docked, "CLI transient selection must not overwrite saved defaultMode")

    st.selectTransient(.split, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .split,
          "CLI split while hidden must not be overwritten by defaultMode=.docked")

    st.selectTransient(.bar, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .bar,
          "CLI bar while hidden must not be overwritten by defaultMode=.docked")

    // 2. Shortcut bar temporary expand -> hide -> fresh show() returns to .bar
    var barState = OPDKeyboardModeState(defaultMode: .bar, presentationMode: .bar, lastFullKeyboardMode: .floating)
    let expanded = barState.expandFromBar(isLockScreen: false)
    check(expanded == .floating && barState.temporarilyExpandedFromBar,
          "Expanding from bar should restore lastFullKeyboardMode and mark temporary")
    // Pinch morph while temporarily expanded preserves pending bar-return and remembers new full mode
    barState.applyPinchMorph(.docked, isLockScreen: false)
    check(barState.lastFullKeyboardMode == .docked && barState.temporarilyExpandedFromBar,
          "Pinch morph while expanded from bar should keep pending bar-return")
    check(barState.modeForFreshShow(isLockScreen: false) == .bar,
          "Fresh desktop show() after temporary bar expansion should return to .bar")
    check(!barState.temporarilyExpandedFromBar, "Pending bar-return should clear after returning to .bar")

    // 3. CLI explicit override after temporary bar expansion cancels bar-return (even for same mode)
    _ = barState.expandFromBar(isLockScreen: false)
    check(barState.presentationMode == .docked && barState.temporarilyExpandedFromBar,
          "Second bar expand should restore updated lastFullKeyboardMode=.docked")
    barState.selectTransient(.docked, isLockScreen: false)
    check(barState.modeForFreshShow(isLockScreen: false) == .docked,
          "Explicit CLI docked after bar expand must cancel pending bar-return")

    _ = barState.expandFromBar(isLockScreen: false)
    barState.selectTransient(.split, isLockScreen: false)
    check(barState.modeForFreshShow(isLockScreen: false) == .split,
          "Explicit CLI split while hidden with defaultMode=.bar must survive fresh show()")

    // 4. Dismiss behavior: collapses to .bar only for desktop defaultMode=.bar with collapseToBar=true
    var dockedUser = OPDKeyboardModeState(defaultMode: .docked, presentationMode: .docked)
    check(!dockedUser.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: false),
          "Existing .docked users must hide directly on dismiss even when collapseToBar is true")

    barState.selectDefault(.bar, isLockScreen: false)
    _ = barState.expandFromBar(isLockScreen: false)
    check(!barState.shouldCollapseToBarOnDismiss(collapseToBar: false, isLockScreen: false),
          "Dismiss must hide when collapseToBar=false")
    check(barState.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: false)
          && barState.presentationMode == .bar,
          "Dismiss must return to .bar when defaultMode=.bar and collapseToBar=true")

    // 5. Lock-screen safety (#246): never enters .bar or .docked, never overwrites desktop defaultMode
    var lockState = OPDKeyboardModeState(defaultMode: .bar, presentationMode: .bar)
    check(lockState.modeForFreshShow(isLockScreen: true) == .floating,
          "Opening the PIN popover over a shortcut bar must keep the compact floating layout")
    check(lockState.modeForFreshShow(isLockScreen: false) == .bar,
          "Unlock must restore the desktop shortcut bar")
    _ = lockState.expandFromBar()
    check(lockState.modeForFreshShow(isLockScreen: true) == .floating && lockState.temporarilyExpandedFromBar,
          "A lock popover must not consume the desktop's pending return to the bar")
    check(lockState.modeForFreshShow(isLockScreen: false) == .bar,
          "The next desktop popup must still return to the bar after locking mid-expansion")
    lockState.selectTransient(.bar, isLockScreen: true)
    check(lockState.presentationMode == .split, "Lock screen must sanitize .bar to .split")
    lockState.selectDefault(.floating, isLockScreen: true)
    check(lockState.presentationMode == .floating && lockState.defaultMode == .bar,
          "Lock-screen mode switch must remain temporary and preserve desktop defaultMode")
    check(!lockState.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: true),
          "Lock-screen dismiss must never collapse to .bar")
}

@main
struct KbdEngineSwiftTestMain {
    static func main() {
        let keys = buildIPadMiniKeyplane()
        testDynamicHitTestingAndDefaults(keys)
        testRolloverFastTwoThumbTyping(keys)
        testReturnNeedsItsOwnRelease(keys)
        testHidStateComposerZeroOverwrite()
        testChineseTerminalPasswordGuards(keys)
        testKeyFlickSwipeDeleteAndModifiers(keys)
        testErgonomicsDoubleSpaceAutoCapAndWordBackspace(keys)
        testFloatingKeyboardQuadrantAvoidance()
        testWCAGContrastAndThreeTiers()
        testVariantsAndQuickPath(keys)
        testPresentationModeAndCLISemantics()
        print("PASS: kbd_engine_swift_test (11/11 suites: defaults + rollover/spacebar + Return release + HID composer + ZH/term/pw guards + flick/swipe-del/mods + ergonomics + floating quadrant avoidance + WCAG>=4.5:1 + variants + presentation/CLI mode semantics 100% GREEN)")
    }
}
