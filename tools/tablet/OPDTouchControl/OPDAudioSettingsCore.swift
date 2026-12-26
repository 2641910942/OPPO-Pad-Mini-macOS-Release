// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-Foundation core for OPDTouchControl "音效设置" (OplusAudioX scene switcher,
// bypass A/B toggle, CoreAudio output routing, and optional read-only Smart PA status).
// Compiled into both OPDTouchControl.app and Gate C host test (tests/audio_settings_core_swift_test.swift).

import Foundation

public enum OPDAudioXConstants {
    public static let ctlBinaryPath = "/usr/local/bin/opd-audiox-ctl"
    public static let statusFilePath = "/tmp/opd-audiox.status"
    public static let controlFilePath = "/tmp/opd-audiox.conf"
    public static let audioxPluginUID = "org.unixnu.opd2515.audiox.speaker"
    public static let audioxPluginName = "OPPO Pad Mini Speakers (OplusAudioX)"
    public static let rawSpeakerUID = "Speaker"
    public static let rawSpeakerName = "OPPO Pad Mini Speakers"
}

public enum OPDAudioXScene: String, CaseIterable, Identifiable, Equatable {
    case music
    case movie
    case common
    case game1
    case game2
    case voice

    public var id: String { rawValue }

    public var title: String {
        switch self {
        case .music:  return "音乐模式"
        case .movie:  return "电影模式"
        case .common: return "通用模式"
        case .game1:  return "游戏模式 1"
        case .game2:  return "游戏模式 2"
        case .voice:  return "人声模式"
        }
    }

    public var subtitle: String {
        switch self {
        case .music:  return "Music · 均衡细腻听感"
        case .movie:  return "Movie · 影院空间声场"
        case .common: return "Common · 日常全场景"
        case .game1:  return "Game1 · 空间定位增强"
        case .game2:  return "Game2 · 震撼低频沉浸"
        case .voice:  return "Voice · 清晰对话与播客"
        }
    }

    public var symbol: String {
        switch self {
        case .music:  return "music.note"
        case .movie:  return "film"
        case .common: return "sparkles"
        case .game1:  return "gamecontroller"
        case .game2:  return "gamecontroller.fill"
        case .voice:  return "waveform"
        }
    }

    public init?(wireValue: String) {
        let normalized = wireValue.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.init(rawValue: normalized)
    }
}

public enum OPDAudioXOutputRoute: Equatable {
    case audiox
    case rawSpeaker
    case other(String)
    case unknown

    public var isAudioX: Bool {
        if case .audiox = self { return true }
        return false
    }

    public var isRawSpeaker: Bool {
        if case .rawSpeaker = self { return true }
        return false
    }

    public var displayName: String {
        switch self {
        case .audiox:
            return "OplusAudioX 虚拟扬声器"
        case .rawSpeaker:
            return "原生直通扬声器"
        case .other(let name):
            return name.isEmpty ? "其他输出设备" : name
        case .unknown:
            return "未检测到输出设备"
        }
    }

    public static func classify(uid: String?, name: String?) -> OPDAudioXOutputRoute {
        let cleanUID = (uid ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanName = (name ?? "").trimmingCharacters(in: .whitespacesAndNewlines)

        if cleanUID == OPDAudioXConstants.audioxPluginUID || cleanName == OPDAudioXConstants.audioxPluginName {
            return .audiox
        }
        if cleanUID == OPDAudioXConstants.rawSpeakerUID || cleanName == OPDAudioXConstants.rawSpeakerName {
            return .rawSpeaker
        }
        if !cleanName.isEmpty {
            return .other(cleanName)
        }
        if !cleanUID.isEmpty {
            return .other(cleanUID)
        }
        return .unknown
    }
}

public struct OPDAudioXStatus: Equatable {
    public var alive: Bool = false
    public var version: String = ""
    public var hwDevice: String = ""
    public var ioRunning: Bool = false
    public var scene: OPDAudioXScene? = nil
    public var bypass: Bool = false
    public var volLevel: Int? = nil

    public init(
        alive: Bool = false,
        version: String = "",
        hwDevice: String = "",
        ioRunning: Bool = false,
        scene: OPDAudioXScene? = nil,
        bypass: Bool = false,
        volLevel: Int? = nil
    ) {
        self.alive = alive
        self.version = version
        self.hwDevice = hwDevice
        self.ioRunning = ioRunning
        self.scene = scene
        self.bypass = bypass
        self.volLevel = volLevel
    }

    /// Parses key=value lines produced by `opd-audioxd` (`/tmp/opd-audiox.status`) or `opd-audiox-ctl status`.
    /// Returns `nil` when no recognized key=value fields exist (e.g., error message text or empty file).
    public static func parse(_ text: String) -> OPDAudioXStatus? {
        var result = OPDAudioXStatus()
        var recognized = 0

        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = String(line[..<eq]).trimmingCharacters(in: .whitespaces)
            let val = String(line[line.index(after: eq)...]).trimmingCharacters(in: .whitespaces)

            switch key {
            case "alive":
                result.alive = (val == "1" || val.lowercased() == "true")
                recognized += 1
            case "version":
                result.version = val
                recognized += 1
            case "hw_device":
                result.hwDevice = val
                recognized += 1
            case "io_running":
                result.ioRunning = (val == "1" || val.lowercased() == "true")
                recognized += 1
            case "scene":
                result.scene = OPDAudioXScene(wireValue: val)
                recognized += 1
            case "bypass":
                result.bypass = (val == "1" || val.lowercased() == "true" || val.lowercased() == "on")
                recognized += 1
            case "vol_lvl":
                if let lvl = Int(val), lvl >= 1 && lvl <= 5 {
                    result.volLevel = lvl
                } else {
                    result.volLevel = nil
                }
                recognized += 1
            default:
                break
            }
        }
        return recognized > 0 ? result : nil
    }
}

public enum OPDAudioXControlFile {
    public struct State: Equatable {
        public var scene: OPDAudioXScene?
        public var bypass: Bool

        public init(scene: OPDAudioXScene?, bypass: Bool) {
            self.scene = scene
            self.bypass = bypass
        }
    }

    public static func parse(_ text: String) -> State {
        var scene: OPDAudioXScene? = nil
        var bypass = false
        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = String(line[..<eq]).trimmingCharacters(in: .whitespaces)
            let val = String(line[line.index(after: eq)...]).trimmingCharacters(in: .whitespaces)
            if key == "scene" {
                scene = OPDAudioXScene(wireValue: val)
            } else if key == "bypass" {
                bypass = (Int(val) ?? 0) != 0 || val.lowercased() == "on" || val.lowercased() == "true"
            }
        }
        return State(scene: scene, bypass: bypass)
    }

    public static func serialize(scene: OPDAudioXScene, bypass: Bool) -> String {
        "scene=\(scene.rawValue)\nbypass=\(bypass ? 1 : 0)\n"
    }
}

public enum OPDAudioXAvailability: Equatable {
    case ready
    case daemonStopped
    case notInstalled

    public static func resolve(ctlInstalled: Bool, status: OPDAudioXStatus?) -> OPDAudioXAvailability {
        if let st = status, st.alive {
            return .ready
        }
        if ctlInstalled || status != nil {
            return .daemonStopped
        }
        return .notInstalled
    }

    public var summaryLabel: String {
        switch self {
        case .ready:         return "服务运行中"
        case .daemonStopped: return "服务未运行"
        case .notInstalled:  return "未安装 OPDAudioX"
        }
    }
}

public enum OPDAudioXCommandBuilder {
    /// Matches `OplusAudioX音效切换.command`: selecting a scene when currently bypassed
    /// automatically turns bypass off before switching scene.
    public static func forSceneSelection(_ scene: OPDAudioXScene, currentBypass: Bool) -> [[String]] {
        var cmds: [[String]] = []
        if currentBypass {
            cmds.append(["bypass", "off"])
        }
        cmds.append(["scene", scene.rawValue])
        return cmds
    }

    public static func forBypass(_ bypass: Bool) -> [[String]] {
        [["bypass", bypass ? "on" : "off"]]
    }

    public static func forOutputRoute(useAudioX: Bool) -> [[String]] {
        [[useAudioX ? "select-audiox" : "select-raw"]]
    }
}

public struct OPDSmartPAKernelStatus: Equatable {
    public var available: Bool
    public var enabled: Bool
    public var rawSummary: String

    public init(available: Bool = false, enabled: Bool = false, rawSummary: String = "") {
        self.available = available
        self.enabled = enabled
        self.rawSummary = rawSummary
    }

    public static func fromSysctl(enableValue: Int32?, statusText: String?) -> OPDSmartPAKernelStatus {
        guard let en = enableValue else {
            return OPDSmartPAKernelStatus(available: false, enabled: false, rawSummary: "")
        }
        let trimmed = (statusText ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        return OPDSmartPAKernelStatus(available: true, enabled: en != 0, rawSummary: trimmed)
    }

    public var modeLabel: String {
        if !available { return "当前内核未暴露" }
        return enabled ? "闭环 Smart PA（SpeakerBoost 7.0）" : "开环直推（默认）"
    }
}
