// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Foundation policy & settings logic for OPDTuneView (host-testable without AppKit/SwiftUI/notify).

import Darwin
import Foundation

/// Keys allowed in `/Library/Application Support/org.unixnu.OPDTune/settings`, paired with driver defaults
/// and accepted value ranges matching `tools/tablet/opd-tuned/opd-tuned.c` (`knobs[]`).
/// (`opd-tuned.c` applies `knobs[]` via `opdApplyAll()`, which sends `cpu.temp` before raising `cpu.wall >= 98`
/// when resetting/lowering `cpu.temp`; keeping `cpuWall` before `cpuTemp` here keeps serialized files readable.)
enum OPDTuneKey: String, CaseIterable {
    case cpuMaxMiddle = "cpu.max0", cpuMaxPrime = "cpu.max1", cpuMin = "cpu.min", cpuHold = "cpu.hold", cpuHoldMs = "cpu.holdms"
    case cpuWall = "cpu.wall", cpuTemp = "cpu.temp", cpuOff = "cpu.off", cpuAhead = "cpu.ahead", caseMore = "case.more", cpuRamp = "cpu.ramp", cpuBackground = "cpu.bg", cpuBusyMiddle = "cpu.busymid", cpuDark = "cpu.dark"
    case gpuMax = "gpu.max", gpuMin = "gpu.min", gpuTemp = "gpu.temp", gpuMemory = "gpu.mem", memoryAuto = "memory.auto", memoryHigh = "memory.high"
    case sensorsSystem = "sensors.macos", touchWake = "touch.wake", dispPromotion = "disp.promotion"
    case wifiFollow = "wifi.follow"
    /// The clock on the dark screen. The last two say how the user reads the time; the page keeps them in step with the system.
    case screenAod = "screen.aod", screenAodStyle = "screen.aodstyle", screenAodFrom = "screen.aodfrom", screenAodTo = "screen.aodto", screenAodSleep = "screen.aodsleep"
    case clock12 = "clock.h12", clockChinese = "clock.zh"

    var stock: Int {
        switch self {
        case .memoryAuto, .cpuAhead, .cpuDark, .sensorsSystem, .touchWake: return 1
        case .dispPromotion: return 4 // 4 = restore kernel boot default (respects opd-dispidle=0/1)
        default: return 0
        }
    }

    var range: ClosedRange<Int> {
        switch self {
        case .cpuMaxMiddle, .cpuMaxPrime: return 0...3801
        case .cpuMin: return 0...2400
        case .cpuHold: return 0...3300
        case .cpuHoldMs: return 0...600_000
        case .cpuWall: return 0...OPDTunePolicy.wallMaxC
        case .cpuTemp: return 0...101
        case .cpuOff: return 0...125
        case .caseMore: return 0...5
        case .cpuAhead, .cpuBusyMiddle, .cpuDark, .memoryAuto, .memoryHigh, .sensorsSystem, .clock12, .clockChinese, .screenAodSleep, .wifiFollow: return 0...1
        case .dispPromotion: return 0...4
        case .cpuRamp: return 0...160
        case .cpuBackground: return 0...3322
        case .gpuMax, .gpuMin: return 0...1225
        case .gpuTemp: return 0...98
        case .gpuMemory, .touchWake, .screenAodStyle: return 0...2
        case .screenAod: return 0...3
        case .screenAodFrom, .screenAodTo: return 0...1439
        }
    }
}

enum OPDTunePolicy {
    static let maxSettingsBytes = 4096
    static let wallMaxC = 105
    static let cpuTempMinC = 60
    static let defaultDieLimitMaxC = 93
    static let cpuTempOptions: [Int] = [65, 70, 75, 80, 86, 90, 93, 96, 101]

    /// Mirrors `dieLimitMaxC()` in `board/opd2515/package/Opd2515PowerProto.h`.
    static func dieLimitMaxC(wall: Int) -> Int {
        (wall >= 97 && wall <= wallMaxC) ? (wall - 4) : defaultDieLimitMaxC
    }

    static func cpuTempChoices(wall: Int) -> [Int] {
        let cap = dieLimitMaxC(wall: wall)
        return cpuTempOptions.filter { $0 <= cap }
    }

    /// Hotter than stock Android limits; UI asks explicit confirmation before applying.
    static func isHot(_ key: OPDTuneKey, _ value: Int) -> Bool {
        switch key {
        case .cpuWall: return value > 95
        case .cpuTemp: return value > 93
        case .gpuTemp: return value > 90
        case .cpuOff:  return value > 120
        case .caseMore: return value > 0
        default: return false
        }
    }

    private static func isValidCpuTemp(_ temp: Int, wall: Int) -> Bool {
        temp == 0 || (temp >= cpuTempMinC && temp <= dieLimitMaxC(wall: wall))
    }

    /// Returns a stored `cpu.temp` that the kernel refuses or ignores (`< 60`, negative, or `> dieLimitMaxC(wall)`).
    static func staleCpuTemp(from values: [OPDTuneKey: Int]) -> Int? {
        guard let temp = values[.cpuTemp], temp != 0 else { return nil }
        let wall = values[.cpuWall] ?? 0
        return isValidCpuTemp(temp, wall: wall) ? nil : temp
    }

    /// Effective `cpu.temp` accepted by `Opd2515ThermalPower.cpp` `kTunes` & `thermalPolicyTuned()`, else `0` (follow mode).
    static func effectiveCpuTemp(from values: [OPDTuneKey: Int]) -> Int {
        guard let temp = values[.cpuTemp], temp != 0 else { return 0 }
        let wall = values[.cpuWall] ?? 0
        return isValidCpuTemp(temp, wall: wall) ? temp : 0
    }

    /// True only when at least one active setting (ignoring an out-of-range `cpu.temp`) exceeds stock limits.
    static func isEffectiveAboveStock(_ values: [OPDTuneKey: Int]) -> Bool {
        for key in [OPDTuneKey.cpuWall, .cpuTemp, .gpuTemp, .cpuOff, .caseMore] {
            let value = (key == .cpuTemp) ? effectiveCpuTemp(from: values) : (values[key] ?? key.stock)
            if isHot(key, value) { return true }
        }
        return false
    }

    /// Applies one or more updates atomically and enforces the kernel `cpu.temp` invariant (`0` or `60...dieLimitMaxC(wall)`).
    /// - Lowering `cpu.wall` below what the stored `cpu.temp` needs clears `cpu.temp` back to `0` (follow mode)
    ///   instead of silently leaving an orphaned Picker tag or clamping to an unrequested hot temperature.
    /// - A pre-existing stale `cpu.temp` (already invalid under the prior `cpu.wall`, or `< 60` / negative) is
    ///   also cleared unless the same atomic update explicitly specifies a valid `.cpuTemp`, preventing silent
    ///   re-activation when `cpu.wall` is later raised.
    static func applyUpdates(_ updates: [OPDTuneKey: Int], to current: [OPDTuneKey: Int]) -> [OPDTuneKey: Int] {
        let oldTempWasInvalid = staleCpuTemp(from: current) != nil
        var next = current
        for (key, value) in updates {
            next[key] = (value == key.stock) ? nil : value
        }
        let finalWall = next[.cpuWall] ?? 0
        if let finalTemp = next[.cpuTemp], finalTemp != 0 {
            if !isValidCpuTemp(finalTemp, wall: finalWall) || (oldTempWasInvalid && updates[.cpuTemp] == nil) {
                next.removeValue(forKey: .cpuTemp)
            }
        }
        return next
    }

    /// Mirrors `opdSettingsRead()` in `tools/tablet/opd-tuned/opd-settings.h`:
    /// rejects symlinks (`O_NOFOLLOW`), FIFOs/non-regular files (`O_NONBLOCK` + `S_ISREG`), and files `>= 4096` bytes.
    static func readSettingsFile(at path: String) -> [OPDTuneKey: Int] {
        let fd = path.withCString { open($0, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) }
        guard fd >= 0 else { return [:] }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              st.st_size > 0,
              st.st_size < off_t(maxSettingsBytes) else {
            return [:]
        }
        var buf = [UInt8](repeating: 0, count: Int(st.st_size))
        var total = 0
        while total < buf.count {
            let n = buf.withUnsafeMutableBytes { raw -> Int in
                guard let base = raw.baseAddress else { return 0 }
                return read(fd, base.advanced(by: total), raw.count - total)
            }
            if n > 0 {
                total += n
            } else if n < 0 && errno == EINTR {
                continue
            } else {
                break
            }
        }
        guard total > 0 else { return [:] }
        return parseSettings(bytes: buf[..<total])
    }

    /// Mirrors `opdSetting()` in `tools/tablet/opd-tuned/opd-settings.h` at the raw byte level:
    /// - truncates at the first NUL byte (`0x00`) and splits strictly on LF (`0x0A`), so CRLF never swallows the next line;
    /// - exact `<key> ` byte prefix at column 0 (no leading whitespace, no grapheme-cluster merging with combining marks);
    /// - strict first-match-wins per key (if the first matching line is invalid or out of range, the key
    ///   keeps its stock default and later duplicate lines are ignored);
    /// - skips ASCII C `isspace` bytes (`0x20`, `0x09`, `0x0B`, `0x0C`, `0x0D`) after the separator space, matching `strtol`,
    ///   and requires a base-10 integer ending directly at line end within `key.range`.
    static func parseSettings<S: Collection>(bytes rawInput: S) -> [OPDTuneKey: Int] where S.Element == UInt8 {
        var read: [OPDTuneKey: Int] = [:]
        var seen = Set<OPDTuneKey>()
        let bytes: S.SubSequence
        if let nul = rawInput.firstIndex(of: 0) {
            bytes = rawInput[..<nul]
        } else {
            bytes = rawInput[...]
        }
        let keyBytes: [(OPDTuneKey, [UInt8])] = OPDTuneKey.allCases.map { ($0, Array($0.rawValue.utf8) + [0x20]) }
        for rawLine in bytes.split(separator: 0x0A, omittingEmptySubsequences: false) {
            guard !rawLine.isEmpty else { continue }
            for (key, prefix) in keyBytes {
                if seen.contains(key) { continue }
                guard rawLine.count >= prefix.count && rawLine.prefix(prefix.count).elementsEqual(prefix) else { continue }
                seen.insert(key)
                var idx = rawLine.index(rawLine.startIndex, offsetBy: prefix.count)
                while idx < rawLine.endIndex {
                    let b = rawLine[idx]
                    if b == 0x20 || b == 0x09 || b == 0x0B || b == 0x0C || b == 0x0D {
                        idx = rawLine.index(after: idx)
                    } else {
                        break
                    }
                }
                let numBytes = rawLine[idx...]
                guard !numBytes.isEmpty,
                      numBytes.allSatisfy({ ($0 >= 0x30 && $0 <= 0x39) || $0 == 0x2B || $0 == 0x2D }),
                      let numStr = String(bytes: numBytes, encoding: .ascii),
                      let value = Int(numStr),
                      key.range.contains(value) else {
                    break
                }
                if value != key.stock {
                    read[key] = value
                }
                break
            }
        }
        return read
    }

    static func parseSettings(_ text: String) -> [OPDTuneKey: Int] {
        parseSettings(bytes: Array(text.utf8))
    }

    static func serializeSettings(_ values: [OPDTuneKey: Int]) -> String {
        OPDTuneKey.allCases.compactMap { key in
            values[key].map { "\(key.rawValue) \($0)\n" }
        }.joined()
    }

    /// Formats `kern.opd2515.disp_promotion_status` key=value telemetry into a concise UI status string.
    static func formatProMotionStatus(_ raw: String, zh: Bool) -> String {
        var kv: [String: String] = [:]
        for part in raw.split(separator: " ") {
            let pair = part.split(separator: "=", maxSplits: 1)
            if pair.count == 2 { kv[String(pair[0])] = String(pair[1]) }
        }
        guard let userHz = kv["user_hz"], let panelHz = kv["panel_hz"] else { return "" }
        let refresh = kv["idle_refresh"] ?? "0"
        let pace = kv["idle_pace"] ?? "0"
        let slow = kv["slow"] == "1" ? "●" : "○"
        let cntLow = kv["cnt_low"] ?? "0"
        let paceText = (pace == "0") ? (zh ? "原生" : "native") : "\(pace) fps"
        if zh {
            return "系统上限 \(userHz) Hz · 面板当前 \(panelHz) Hz · 静止传输 \(refresh) Hz(\(slow)) · 空闲步调 \(paceText) · 已降频 \(cntLow) 次"
        }
        return "Ceiling \(userHz) Hz · Panel \(panelHz) Hz · Still \(refresh) Hz(\(slow)) · Idle pace \(paceText) · Drops \(cntLow)"
    }
}
