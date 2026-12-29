// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side Gate C unit tests for OPDTuneCore (`cpu.wall` / `cpu.temp` invariant matching Opd2515PowerProto.h
// and settings parser parity with tools/tablet/opd-tuned/opd-settings.h).

import Foundation

var passed = 0
var failed = 0

func check(_ cond: Bool, _ msg: String, line: Int = #line) {
    if cond {
        passed += 1
    } else {
        failed += 1
        fputs("FAIL (line \(line)): \(msg)\n", stderr)
    }
}

@main
struct TuneCoreSwiftTest {
    static func main() {
        // 1. dieLimitMaxC matches board/opd2515/package/Opd2515PowerProto.h (kWallMaxC = 105)
        check(OPDTunePolicy.dieLimitMaxC(wall: 0) == 93, "stock wall=0 -> 93 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 80) == 93, "wall=80 -> 93 C (matches kernel)")
        check(OPDTunePolicy.dieLimitMaxC(wall: 95) == 93, "wall=95 -> 93 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 96) == 93, "wall=96 -> 93 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 97) == 93, "wall=97 -> 93 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 100) == 96, "wall=100 -> 96 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 105) == 101, "wall=105 -> 101 C")
        check(OPDTunePolicy.dieLimitMaxC(wall: 106) == 93, "out-of-range wall=106 -> 93 C (matches kernel)")
        check(OPDTunePolicy.dieLimitMaxC(wall: 120) == 93, "out-of-range wall=120 -> 93 C (matches kernel)")
        check(OPDTunePolicy.dieLimitMaxC(wall: -5) == 93, "negative wall -> 93 C")

        // 2. Lowering cpu.wall clears orphaned cpu.temp instead of leaving it unselectable or silently dormant
        let hot: [OPDTuneKey: Int] = [.cpuWall: 105, .cpuTemp: 101]
        let loweredToStock = OPDTunePolicy.applyUpdates([.cpuWall: 0], to: hot)
        check(loweredToStock[.cpuWall] == nil, "wall=0 removes stock cpu.wall")
        check(loweredToStock[.cpuTemp] == nil, "lowering wall 105->0 clears cpu.temp=101")
        check(OPDTunePolicy.serializeSettings(loweredToStock).isEmpty, "serialized settings empty after clearing")

        let loweredTo100 = OPDTunePolicy.applyUpdates([.cpuWall: 100], to: hot)
        check(loweredTo100[.cpuWall] == 100, "wall=100 kept")
        check(loweredTo100[.cpuTemp] == nil, "lowering wall 105->100 clears cpu.temp=101 (does not auto-clamp to 96)")

        let kept96 = OPDTunePolicy.applyUpdates([.cpuWall: 100], to: [.cpuWall: 105, .cpuTemp: 96])
        check(kept96[.cpuWall] == 100 && kept96[.cpuTemp] == 96, "cpu.temp=96 remains valid under wall=100")

        let keptIdempotent = OPDTunePolicy.applyUpdates([.cpuWall: 105], to: hot)
        check(keptIdempotent[.cpuWall] == 105 && keptIdempotent[.cpuTemp] == 101,
              "idempotent wall=105 update preserves valid cpu.temp=101")

        let keptUnrelated = OPDTunePolicy.applyUpdates([.cpuMaxMiddle: 2600], to: hot)
        check(keptUnrelated[.cpuWall] == 105 && keptUnrelated[.cpuTemp] == 101 && keptUnrelated[.cpuMaxMiddle] == 2600,
              "unrelated update preserves valid wall=105 + temp=101")

        // 3. Pre-existing stale settings file never silently reactivates cpu.temp=101 when raising cpu.wall
        let stale = OPDTunePolicy.parseSettings("cpu.temp 101\ngpu.max 925\n")
        check(OPDTunePolicy.staleCpuTemp(from: stale) == 101, "detects stale cpu.temp=101 under stock wall=0")
        check(OPDTunePolicy.effectiveCpuTemp(from: stale) == 0, "effective cpu.temp falls back to 0 for Picker")
        check(!OPDTunePolicy.isEffectiveAboveStock(stale), "stale ignored cpu.temp does not trigger active hot banner")

        let raisedWall = OPDTunePolicy.applyUpdates([.cpuWall: 105], to: stale)
        check(raisedWall[.cpuWall] == 105, "new wall=105 applied")
        check(raisedWall[.cpuTemp] == nil, "stale cpu.temp=101 cleared instead of silently reactivating")
        check(raisedWall[.gpuMax] == 925, "unrelated gpu.max preserved")

        let explicitReenable = OPDTunePolicy.applyUpdates([.cpuWall: 105, .cpuTemp: 101], to: stale)
        check(explicitReenable[.cpuWall] == 105 && explicitReenable[.cpuTemp] == 101,
              "explicit atomic wall=105 + temp=101 overrides stale state")

        let otherWrite = OPDTunePolicy.applyUpdates([.gpuMax: 891], to: stale)
        check(otherWrite[.cpuTemp] == nil && otherWrite[.gpuMax] == 891, "stale cpu.temp pruned on next save")

        // 4. Below-minimum (< 60) and negative cpu.temp are treated as invalid/pruned
        let tooLow = OPDTunePolicy.parseSettings("cpu.temp 50\n")
        check(OPDTunePolicy.staleCpuTemp(from: tooLow) == 50, "cpu.temp=50 (<60 kernel lo) flagged stale")
        check(OPDTunePolicy.effectiveCpuTemp(from: tooLow) == 0, "cpu.temp=50 falls back to 0")
        check(OPDTunePolicy.applyUpdates([.gpuMax: 826], to: tooLow)[.cpuTemp] == nil, "cpu.temp=50 pruned on save")
        check(OPDTunePolicy.staleCpuTemp(from: [.cpuTemp: -1]) == -1, "negative cpu.temp flagged stale")
        check(OPDTunePolicy.effectiveCpuTemp(from: [.cpuTemp: -1]) == 0, "negative cpu.temp falls back to 0")
        check(OPDTunePolicy.applyUpdates([.gpuMax: 826], to: [.cpuTemp: -1])[.cpuTemp] == nil, "negative cpu.temp pruned on save")

        // 5. Explicit atomic batch updates
        let atomicValid = OPDTunePolicy.applyUpdates([.cpuWall: 105, .cpuTemp: 101], to: [:])
        check(atomicValid[.cpuWall] == 105 && atomicValid[.cpuTemp] == 101, "atomic valid wall+temp accepted")
        check(OPDTunePolicy.isEffectiveAboveStock(atomicValid), "active wall+temp triggers hot banner")
        check(OPDTunePolicy.staleCpuTemp(from: atomicValid) == nil, "valid pair is not stale")

        let atomicInvalid = OPDTunePolicy.applyUpdates([.cpuWall: 100, .cpuTemp: 101], to: [:])
        check(atomicInvalid[.cpuWall] == 100 && atomicInvalid[.cpuTemp] == nil, "atomic invalid wall=100+temp=101 drops temp")

        let invalidSingle = OPDTunePolicy.applyUpdates([.cpuTemp: 101], to: [:])
        check(invalidSingle[.cpuTemp] == nil, "cpu.temp=101 without raised cpu.wall is dropped")

        // 6. parseSettings() parity with opd-settings.h opdSetting() (first-match-wins, strict syntax, ranges)
        let dupHot = OPDTunePolicy.parseSettings("cpu.wall 105\ncpu.temp 101\ncpu.wall 0\n")
        check(dupHot[.cpuWall] == 105 && dupHot[.cpuTemp] == 101, "duplicate key keeps first match (wall=105 stays hot)")
        check(OPDTunePolicy.isEffectiveAboveStock(dupHot), "duplicate wall=105 then wall=0 still flags active hot limit")

        let dupFirstInvalid = OPDTunePolicy.parseSettings("cpu.wall 120\ncpu.wall 105\ncpu.temp 101\n")
        check(dupFirstInvalid[.cpuWall] == nil, "invalid first cpu.wall=120 blocks later cpu.wall=105 (matches opdSetting)")
        check(OPDTunePolicy.staleCpuTemp(from: dupFirstInvalid) == 101, "cpu.temp=101 is stale when first cpu.wall=120 rejected")
        check(!OPDTunePolicy.isEffectiveAboveStock(dupFirstInvalid), "invalid first wall=120 does not trigger false hot banner")

        let dupFirstZero = OPDTunePolicy.parseSettings("cpu.wall 0\ncpu.temp 101\ncpu.wall 105\n")
        check(dupFirstZero[.cpuWall] == nil && OPDTunePolicy.staleCpuTemp(from: dupFirstZero) == 101,
              "first cpu.wall=0 wins over later cpu.wall=105")

        for bad in [
            " cpu.wall 105\n",
            "cpu.wall 105 \n",
            "cpu.temp 102\n",
            "cpu.temp -1\n",
            "cpu.temp 90x\n",
            "cpu.temp\n",
            "cpu.temperature 90\n",
            "xcpu.temp 90\n",
            "cpu.wall 120\n",
        ] {
            check(OPDTunePolicy.parseSettings(bad).isEmpty, "rejects malformed/out-of-range line: \(bad.debugDescription)")
        }

        let noTrailingNl = OPDTunePolicy.parseSettings("gpu.max 900\ncpu.temp 90")
        check(noTrailingNl[.gpuMax] == 900 && noTrailingNl[.cpuTemp] == 90, "accepts valid last line without trailing newline")
        let interiorSpaces = OPDTunePolicy.parseSettings("cpu.temp  90\n")
        check(interiorSpaces[.cpuTemp] == 90, "accepts interior spaces after separator (matches strtol)")
        let stockOmitted = OPDTunePolicy.parseSettings("memory.auto 1\ncpu.ahead 1\ncpu.dark 1\nsensors.macos 1\ntouch.wake 1\n")
        check(stockOmitted.isEmpty, "stock defaults omitted on parse")
        let touchWakeOff = OPDTunePolicy.parseSettings("touch.wake 0\n")
        check(touchWakeOff[.touchWake] == 0, "touch.wake=0 preserved as non-stock override")

        // Byte-level parity edge cases: CRLF, combining mark after space, C isspace (\v/\f/\r), NUL truncation
        let crlfPrev = OPDTunePolicy.parseSettings("gpu.max 900\r\ncpu.wall 105\ncpu.temp 101\n")
        check(crlfPrev[.gpuMax] == nil && crlfPrev[.cpuWall] == 105 && crlfPrev[.cpuTemp] == 101,
              "CRLF line does not swallow following cpu.wall=105")
        check(OPDTunePolicy.isEffectiveAboveStock(crlfPrev), "CRLF line followed by wall=105/temp=101 still flags hot")
        let crlfWall = OPDTunePolicy.parseSettings("cpu.wall 105\r\ncpu.temp 90\n")
        check(crlfWall[.cpuWall] == nil && crlfWall[.cpuTemp] == 90,
              "CRLF on cpu.wall does not swallow following cpu.temp=90")

        let combiningMark = OPDTunePolicy.parseSettings("cpu.wall \u{0301}105\ncpu.wall 105\n")
        check(combiningMark[.cpuWall] == nil,
              "combining mark after space still triggers first-match-wins rejection")

        for ws in ["\u{000B}", "\u{000C}", "\r"] {
            let parsedWs = OPDTunePolicy.parseSettings("cpu.wall \(ws)105\n")
            check(parsedWs[.cpuWall] == 105, "skips C isspace byte \(ws.debugDescription) after separator")
        }

        let nulTrunc = OPDTunePolicy.parseSettings("cpu.wall 105\0cpu.temp 101\n")
        check(nulTrunc[.cpuWall] == 105 && nulTrunc[.cpuTemp] == nil,
              "stops parsing at first NUL byte")

        let nlBeforeValue = OPDTunePolicy.parseSettings("cpu.wall \n105\ncpu.temp 101\n")
        check(nlBeforeValue[.cpuWall] == nil && OPDTunePolicy.staleCpuTemp(from: nlBeforeValue) == 101,
              "newline after separator rejects cpu.wall (matches tightened opdSetting)")
        let crlfBeforeValue = OPDTunePolicy.parseSettings("cpu.wall \r\n105\ncpu.temp 101\n")
        check(crlfBeforeValue[.cpuWall] == nil && OPDTunePolicy.staleCpuTemp(from: crlfBeforeValue) == 101,
              "CRLF after separator rejects cpu.wall (matches tightened opdSetting)")

        // Exact cpu.temp lower bound (59 vs 60) and wall=96 boundary
        let temp59 = OPDTunePolicy.parseSettings("cpu.temp 59\n")
        check(OPDTunePolicy.staleCpuTemp(from: temp59) == 59 && OPDTunePolicy.effectiveCpuTemp(from: temp59) == 0,
              "cpu.temp=59 flagged stale")
        let temp60 = OPDTunePolicy.parseSettings("cpu.temp 60\n")
        check(OPDTunePolicy.staleCpuTemp(from: temp60) == nil && OPDTunePolicy.effectiveCpuTemp(from: temp60) == 60,
              "cpu.temp=60 accepted as effective")
        check(OPDTunePolicy.applyUpdates([.cpuWall: 96, .cpuTemp: 96], to: [:])[.cpuTemp] == nil,
              "wall=96 caps dieLimitMaxC at 93 so cpu.temp=96 is dropped")
        check(OPDTunePolicy.applyUpdates([.cpuWall: 100, .cpuTemp: 101], to: hot)[.cpuTemp] == nil,
              "atomic wall=100 + temp=101 over hot state drops temp=101")
        check(OPDTunePolicy.applyUpdates([.cpuWall: 100], to: [.cpuWall: 105, .cpuTemp: 97])[.cpuTemp] == nil,
              "wall=100 drops cpu.temp=97 (dieLimitMaxC + 1)")
        check(OPDTunePolicy.applyUpdates([.cpuWall: 0], to: [.cpuWall: 100, .cpuTemp: 96])[.cpuTemp] == nil,
              "wall=0 drops cpu.temp=96")
        check(OPDTunePolicy.applyUpdates([.cpuTemp: 0], to: stale)[.cpuTemp] == nil,
              "explicit Clear button ([.cpuTemp: 0]) removes stale cpu.temp")
        check(OPDTunePolicy.applyUpdates([.cpuWall: 105], to: [.cpuTemp: 50])[.cpuTemp] == nil,
              "raising wall clears stale cpu.temp=50 (<60)")

        // Signed / tab / overflow integers matching strtol
        check(OPDTunePolicy.parseSettings("cpu.wall +105\n")[.cpuWall] == 105, "accepts leading + sign")
        check(OPDTunePolicy.parseSettings("cpu.wall \t105\n")[.cpuWall] == 105, "accepts tab after separator")
        check(OPDTunePolicy.parseSettings("cpu.wall 999999999999999999999999\n").isEmpty, "rejects integer overflow")

        // Raw byte readSettingsFile parity with opdSettingsRead(): non-UTF-8 bytes, symlink, >=4096 B
        let tmpDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-tune-test-\(UUID().uuidString)")
        try? FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let nonUtf8File = tmpDir.appendingPathComponent("nonutf8")
        let nonUtf8Bytes = Array("cpu.wall 105\ncpu.temp 101\n# ".utf8) + [0xFF] + Array("\n".utf8)
        FileManager.default.createFile(atPath: nonUtf8File.path, contents: Data(nonUtf8Bytes))
        let parsedNonUtf8 = OPDTunePolicy.readSettingsFile(at: nonUtf8File.path)
        check(parsedNonUtf8[.cpuWall] == 105 && parsedNonUtf8[.cpuTemp] == 101,
              "readSettingsFile parses valid ASCII lines even when file contains invalid UTF-8 byte")

        let bigFile = tmpDir.appendingPathComponent("big")
        let bigPayload = "cpu.wall 105\n" + String(repeating: "#", count: OPDTunePolicy.maxSettingsBytes)
        FileManager.default.createFile(atPath: bigFile.path, contents: Data(bigPayload.utf8))
        check(OPDTunePolicy.readSettingsFile(at: bigFile.path).isEmpty,
              "readSettingsFile rejects file >= 4096 bytes")

        let maxOkFile = tmpDir.appendingPathComponent("maxok")
        let head = "cpu.wall 105\n"
        let maxOkPayload = head + String(repeating: "#", count: OPDTunePolicy.maxSettingsBytes - 1 - head.utf8.count)
        FileManager.default.createFile(atPath: maxOkFile.path, contents: Data(maxOkPayload.utf8))
        check(OPDTunePolicy.readSettingsFile(at: maxOkFile.path)[.cpuWall] == 105,
              "readSettingsFile accepts file of exactly 4095 bytes")

        let linkPath = tmpDir.appendingPathComponent("link")
        try? FileManager.default.createSymbolicLink(atPath: linkPath.path, withDestinationPath: nonUtf8File.path)
        check(OPDTunePolicy.readSettingsFile(at: linkPath.path).isEmpty,
              "readSettingsFile rejects symlink via O_NOFOLLOW")

        let fifoPath = tmpDir.appendingPathComponent("fifo")
        check(fifoPath.path.withCString { mkfifo($0, 0o600) } == 0, "created test fifo")
        check(OPDTunePolicy.readSettingsFile(at: fifoPath.path).isEmpty,
              "readSettingsFile rejects FIFO without blocking via O_NONBLOCK + S_ISREG")

        // 7. Memory clock batch update produces one clean state and omits stock defaults
        let lockMin = OPDTunePolicy.applyUpdates([.memoryAuto: 0, .memoryHigh: 0], to: [.memoryHigh: 1])
        check(lockMin[.memoryAuto] == 0 && lockMin[.memoryHigh] == nil, "lock min sets memory.auto=0 and drops stock memory.high")
        let lockMax = OPDTunePolicy.applyUpdates([.memoryAuto: 1, .memoryHigh: 1], to: lockMin)
        check(lockMax[.memoryAuto] == nil && lockMax[.memoryHigh] == 1, "lock max drops stock memory.auto and sets memory.high=1")

        // 8. Serialization keeps cpu.wall before cpu.temp and picker choices match dieLimitMaxC
        let serialized = OPDTunePolicy.serializeSettings([.cpuTemp: 101, .cpuWall: 105])
        check(serialized == "cpu.wall 105\ncpu.temp 101\n", "cpu.wall serialized before cpu.temp")
        check(OPDTunePolicy.cpuTempChoices(wall: 0).last == 93, "stock picker max is 93 C")
        check(OPDTunePolicy.cpuTempChoices(wall: 100).last == 96, "wall=100 picker max is 96 C")
        check(OPDTunePolicy.cpuTempChoices(wall: 105).last == 101, "wall=105 picker max is 101 C")
        check(OPDTunePolicy.cpuTempChoices(wall: 120).last == 93, "out-of-range wall=120 picker max is 93 C")

        // 9. isEffectiveAboveStock still catches valid hot settings
        check(OPDTunePolicy.isEffectiveAboveStock([.gpuTemp: 92]), "gpu.temp=92 flagged hot")
        check(OPDTunePolicy.isEffectiveAboveStock([.cpuOff: 125]), "cpu.off=125 flagged hot")
        check(OPDTunePolicy.isEffectiveAboveStock([.caseMore: 1]), "case.more=1 flagged hot")
        check(!OPDTunePolicy.isEffectiveAboveStock([.cpuWall: 90, .gpuTemp: 86, .cpuOff: 115]), "below-stock values not flagged hot")

        // 10. touch.wake supports 0 (off), 1 (double-tap, stock default), 2 (single-tap)
        check(OPDTuneKey.touchWake.stock == 1, "touch.wake stock default remains 1 (double-tap)")
        check(OPDTunePolicy.parseSettings("touch.wake 0\n")[.touchWake] == 0, "touch.wake accepts 0 (off)")
        check(OPDTunePolicy.parseSettings("touch.wake 2\n")[.touchWake] == 2, "touch.wake accepts 2 (single-tap)")
        check(OPDTunePolicy.parseSettings("touch.wake 3\n")[.touchWake] == nil, "touch.wake rejects out-of-range 3")
        check(OPDTunePolicy.applyUpdates([.touchWake: 2], to: [:])[.touchWake] == 2, "touch.wake=2 persisted")
        check(OPDTunePolicy.applyUpdates([.touchWake: 1], to: [.touchWake: 2])[.touchWake] == nil, "touch.wake=1 omitted as stock default")

        // 11. disp.promotion knob: stock=4 (boot default), range 0...4, omits stock default on serialize + status formatting
        check(OPDTuneKey.dispPromotion.stock == 4, "disp.promotion stock is 4 (kernel boot default)")
        check(OPDTuneKey.dispPromotion.range == 0...4, "disp.promotion range is 0...4")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 0\n".utf8))[.dispPromotion] == 0, "disp.promotion=0 parsed")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 1\n".utf8))[.dispPromotion] == 1, "disp.promotion=1 parsed")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 2\n".utf8))[.dispPromotion] == 2, "disp.promotion=2 parsed")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 3\n".utf8))[.dispPromotion] == 3, "disp.promotion=3 parsed")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 4\n".utf8))[.dispPromotion] == nil, "disp.promotion=4 (stock) omitted")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion 5\n".utf8))[.dispPromotion] == nil, "disp.promotion=5 rejected")
        check(OPDTunePolicy.parseSettings(bytes: Array("disp.promotion -1\n".utf8))[.dispPromotion] == nil, "disp.promotion=-1 rejected")
        let pmStock = OPDTunePolicy.applyUpdates([.dispPromotion: 4], to: [.dispPromotion: 2])
        check(pmStock[.dispPromotion] == nil, "disp.promotion=4 (stock) dropped from settings")
        let pmOff = OPDTunePolicy.applyUpdates([.dispPromotion: 0], to: [:])
        check(OPDTunePolicy.serializeSettings(pmOff) == "disp.promotion 0\n", "disp.promotion=0 serialized")
        let stZh = OPDTunePolicy.formatProMotionStatus("mode=2 user_hz=120 panel_hz=60 idle_rate=60 idle_refresh=5 idle_pace=30 low=1 slow=1 cnt_slow=42 cnt_low=7 cnt_high=6", zh: true)
        check(stZh == "系统上限 120 Hz · 面板当前 60 Hz · 静止传输 5 Hz(●) · 空闲步调 30 fps · 已降频 7 次", "formatProMotionStatus zh")
        let stEn = OPDTunePolicy.formatProMotionStatus("mode=1 user_hz=60 panel_hz=60 idle_rate=60 idle_refresh=10 idle_pace=0 low=0 slow=0 cnt_slow=1 cnt_low=0 cnt_high=0", zh: false)
        check(stEn == "Ceiling 60 Hz · Panel 60 Hz · Still 10 Hz(○) · Idle pace native · Drops 0", "formatProMotionStatus en")
        check(OPDTunePolicy.formatProMotionStatus("malformed", zh: false).isEmpty, "formatProMotionStatus malformed returns empty")

        // 12. The clock on the dark screen: off unless it is asked for, ranges as in opd-tuned.c
        check(OPDTuneKey.screenAod.stock == 0 && OPDTuneKey.screenAodStyle.stock == 0, "the clock is off by default")
        let clock = OPDTunePolicy.parseSettings("screen.aod 3\nscreen.aodstyle 2\nscreen.aodfrom 420\nscreen.aodto 1439\nscreen.aodsleep 1\nclock.h12 1\nclock.zh 1\n")
        check(clock == [.screenAod: 3, .screenAodStyle: 2, .screenAodFrom: 420, .screenAodTo: 1439, .screenAodSleep: 1, .clock12: 1, .clockChinese: 1], "every line of the clock is read")
        check(OPDTunePolicy.parseSettings("screen.aod 4\nscreen.aodstyle 3\nscreen.aodfrom 1440\nscreen.aodto -1\nclock.h12 2\n").isEmpty, "out of range")

        print("tune_core_swift_test: passed=\(passed) failed=\(failed)")
        if failed != 0 { exit(1) }
    }
}
