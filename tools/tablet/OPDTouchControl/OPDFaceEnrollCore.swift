// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDFaceEnrollCore.swift — Zero-UI-dependency iOS Face ID-style 60-tick / 8-sector
// enrollment progress, quality gate, and guidance state machine.
// Shared identically between OPDTouchControl and Gate C host Swift tests.

import Foundation
#if canImport(CryptoKit)
import CryptoKit
#endif
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum OPDFaceEnrollStep: String, Equatable {
    case intro       // Password check + Face ID overview
    case positioning // Center face inside circular viewfinder
    case scanning    // 360-degree slow head rotation (or front-only accessibility mode)
    case saving      // Persisting encrypted templates to opd-unlockd
    case completed   // Done checkmark screen
}

public struct OPDFaceEnrollObservation: Equatable {
    public var nowMs: UInt64
    public var hasFace: Bool
    public var faceCount: Int
    public var detScore: Double
    public var yaw: Double
    public var pitch: Double
    public var rollDeg: Double
    public var centerDist: Double
    public var faceSize: Double
    public var sector: Int          // -1 = frontal center, 0..7 = 45-deg ring sectors
    public var liveValid: Bool
    public var liveLabel: Int       // 1 = Real
    public var liveScore: Double
    public var embedValid: Bool
    public var embedHex: String     // 1024 hex chars (128 float32 = 512 bytes)

    public init(nowMs: UInt64 = 0,
                hasFace: Bool = false,
                faceCount: Int = 0,
                detScore: Double = 0,
                yaw: Double = 0,
                pitch: Double = 0,
                rollDeg: Double = 0,
                centerDist: Double = 1,
                faceSize: Double = 0,
                sector: Int = -1,
                liveValid: Bool = false,
                liveLabel: Int = -1,
                liveScore: Double = 0,
                embedValid: Bool = false,
                embedHex: String = "") {
        self.nowMs = nowMs
        self.hasFace = hasFace
        self.faceCount = faceCount
        self.detScore = detScore
        self.yaw = yaw
        self.pitch = pitch
        self.rollDeg = rollDeg
        self.centerDist = centerDist
        self.faceSize = faceSize
        self.sector = sector
        self.liveValid = liveValid
        self.liveLabel = liveLabel
        self.liveScore = liveScore
        self.embedValid = embedValid
        self.embedHex = embedHex
    }
}

public struct OPDFaceEnrollSnapshot: Equatable {
    public var step: OPDFaceEnrollStep
    public var progress: Double              // 0.0 ... 1.0
    public var completedSectors: [Bool]      // 8 directional sectors
    public var tickFilled: [Bool]            // 60 radial ticks around ring (iOS Face ID style)
    public var hasFrontalAnchor: Bool
    public var templateCount: Int
    public var guidanceTitle: String
    public var guidanceSubtitle: String
    public var isQualityGood: Bool
    public var cursorAngleDeg: Double?       // Live head tilt angle for subtle ring indicator
    public var readyToSave: Bool
}

public struct OPDFaceEnrollRingTracker {
    public static let totalTicks: Int = 60
    public static let totalSectors: Int = 8
    public static let targetRingSectors: Int = 4
    public static let expectedEmbedHexLen: Int = 1024
    public static let accessibilityTargetSamples: Int = 5

    public private(set) var step: OPDFaceEnrollStep = .positioning
    public private(set) var requireLiveness: Bool
    public private(set) var accessibilityFrontOnly: Bool = false

    private var frontalCaptured: Bool = false
    private var sectorCaptured: [Bool] = Array(repeating: false, count: totalSectors)
    private var templates: [String] = []
    private var lastCaptureMs: UInt64 = 0
    private var stablePositionFrames: Int = 0
    private var hasNeutralBaseline: Bool = false
    private var baseYaw: Double = 0.0
    private var basePitch: Double = 0.0

    public init(requireLiveness: Bool = true, accessibilityFrontOnly: Bool = false) {
        self.requireLiveness = requireLiveness
        self.accessibilityFrontOnly = accessibilityFrontOnly
    }

    public mutating func reset(accessibilityFrontOnly: Bool? = nil) {
        if let mode = accessibilityFrontOnly {
            self.accessibilityFrontOnly = mode
        }
        step = .positioning
        frontalCaptured = false
        sectorCaptured = Array(repeating: false, count: Self.totalSectors)
        templates = []
        lastCaptureMs = 0
        stablePositionFrames = 0
        hasNeutralBaseline = false
        baseYaw = 0.0
        basePitch = 0.0
    }

    public mutating func setAccessibilityFrontOnly(_ enabled: Bool) {
        guard accessibilityFrontOnly != enabled else { return }
        reset(accessibilityFrontOnly: enabled)
    }

    public var collectedTemplates: [String] { templates }

    public mutating func ingest(_ obs: OPDFaceEnrollObservation) -> OPDFaceEnrollSnapshot {
        if step == .saving || step == .completed {
            return makeSnapshot(isQualityGood: true, title: "面容录入完成", subtitle: "", cursorAngle: nil)
        }

        // 1. Validate framing & liveness quality gates
        if !obs.hasFace || obs.faceCount == 0 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "将面部置于框内",
                subtitle: "请正对前置摄像头并保持充足光线",
                cursorAngle: nil
            )
        }
        if obs.faceCount > 1 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "检测到多张人脸",
                subtitle: "请确保取景框内仅您本人",
                cursorAngle: nil
            )
        }
        if obs.faceSize < 0.15 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "请稍微靠近一点",
                subtitle: "距离平板约 30–50 厘米效果最佳",
                cursorAngle: nil
            )
        }
        if obs.faceSize > 0.90 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "请稍微远离一点",
                subtitle: "让完整面部保持在圆形取景框内",
                cursorAngle: nil
            )
        }
        if obs.centerDist > 0.72 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "将面部移至框内中央",
                subtitle: "请居中对准圆框",
                cursorAngle: nil
            )
        }
        if abs(obs.rollDeg) > 35.0 {
            stablePositionFrames = 0
            return makeSnapshot(
                isQualityGood: false,
                title: "请保持头部自然端正",
                subtitle: "避免过度歪头",
                cursorAngle: nil
            )
        }
        if requireLiveness {
            // Frontal anchor requires strict real-face liveness (>= 0.55) to block photos/screens.
            // Once frontal liveness passes in this live session, tolerate MiniFASNetV2's natural
            // off-axis score dip while turning left/right/up/down (>= 0.30).
            let liveOk: Bool
            if step == .positioning || !frontalCaptured {
                liveOk = obs.liveValid && obs.liveLabel == 1 && obs.liveScore >= 0.55
            } else {
                liveOk = obs.liveValid && ((obs.liveLabel == 1 && obs.liveScore >= 0.30) || obs.liveScore >= 0.45)
            }
            if !liveOk {
                if step == .positioning { stablePositionFrames = 0 }
                return makeSnapshot(
                    isQualityGood: false,
                    title: "活体检测未通过",
                    subtitle: "请确保光线柔和且由本人直视屏幕",
                    cursorAngle: nil
                )
            }
        }
        if obs.detScore < 0.58 {
            return makeSnapshot(
                isQualityGood: false,
                title: "请稍微保持静止",
                subtitle: "正在清晰对焦您的面部",
                cursorAngle: nil
            )
        }

        let validEmbed = obs.embedValid && Self.isValidEmbedHex(obs.embedHex)
        let canCaptureNow = (lastCaptureMs == 0) || (obs.nowMs >= lastCaptureMs + 90)

        // Calibrated relative head pose around the user's comfortable neutral holding angle.
        // Vertical 2D nose-to-eye/mouth ratio shifts less than horizontal yaw, so boost pitch by 1.6x.
        let relYaw = hasNeutralBaseline ? (obs.yaw - baseYaw) : obs.yaw
        let relPitch = hasNeutralBaseline ? ((obs.pitch - basePitch) * 1.6) : obs.pitch
        let tiltRadius = hypot(relYaw, relPitch)
        let cursorAngle: Double? = (tiltRadius >= 0.085)
            ? normalizedAngleDeg(atan2(-relPitch, relYaw) * 180.0 / .pi)
            : nil

        // 2. Positioning phase -> capture personal neutral baseline & frontal anchor quickly (~0.15s)
        if step == .positioning {
            let nearFrontal = (obs.sector == -1) || (abs(obs.yaw) < 0.35 && abs(obs.pitch) < 0.55)
            if nearFrontal {
                stablePositionFrames += 1
                if stablePositionFrames >= 2 && validEmbed && canCaptureNow {
                    baseYaw = obs.yaw
                    basePitch = obs.pitch
                    hasNeutralBaseline = true
                    frontalCaptured = true
                    templates.append(obs.embedHex)
                    lastCaptureMs = obs.nowMs
                    step = .scanning
                }
                return makeSnapshot(
                    isQualityGood: true,
                    title: step == .scanning ? scanningTitle() : "保持正视前方",
                    subtitle: step == .scanning ? scanningSubtitle() : "已定位面部，即将开始扫描",
                    cursorAngle: cursorAngle
                )
            } else {
                return makeSnapshot(
                    isQualityGood: true,
                    title: "请先正视摄像头",
                    subtitle: "居中校准后再开始转动头部",
                    cursorAngle: cursorAngle
                )
            }
        }

        // 3. Scanning phase
        if accessibilityFrontOnly {
            if validEmbed && canCaptureNow && templates.count < Self.accessibilityTargetSamples {
                templates.append(obs.embedHex)
                lastCaptureMs = obs.nowMs
            }
            if templates.count >= Self.accessibilityTargetSamples {
                step = .saving
                return makeSnapshot(isQualityGood: true, title: "扫描完成", subtitle: "正在加密保存面容数据...", cursorAngle: nil)
            }
            return makeSnapshot(
                isQualityGood: true,
                title: "保持正视屏幕",
                subtitle: "辅助模式采样中（\(templates.count)/\(Self.accessibilityTargetSamples)）",
                cursorAngle: cursorAngle
            )
        } else {
            // Compute calibrated 8-sector direction from relative (relYaw, relPitch)
            let effectiveSector: Int
            if hasNeutralBaseline && (abs(obs.yaw) > 1e-4 || abs(obs.pitch) > 1e-4) {
                if tiltRadius >= 0.095 {
                    let ang = normalizedAngleDeg(atan2(-relPitch, relYaw) * 180.0 / .pi)
                    effectiveSector = Int(floor((ang + 22.5) / 45.0)) % Self.totalSectors
                } else {
                    effectiveSector = -1
                }
            } else {
                effectiveSector = obs.sector
            }

            if validEmbed && canCaptureNow {
                if !frontalCaptured && effectiveSector == -1 {
                    frontalCaptured = true
                    templates.append(obs.embedHex)
                    lastCaptureMs = obs.nowMs
                } else if effectiveSector >= 0 && effectiveSector < Self.totalSectors && !sectorCaptured[effectiveSector] {
                    sectorCaptured[effectiveSector] = true
                    templates.append(obs.embedHex)
                    lastCaptureMs = obs.nowMs
                }
            }

            if isRingComplete() {
                step = .saving
                return makeSnapshot(isQualityGood: true, title: "面容扫描完成", subtitle: "正在加密保存面部特征...", cursorAngle: nil)
            }
            return makeSnapshot(
                isQualityGood: true,
                title: scanningTitle(),
                subtitle: scanningSubtitle(),
                cursorAngle: cursorAngle
            )
        }
    }

    public static func isValidEmbedHex(_ hex: String) -> Bool {
        guard hex.utf8.count == expectedEmbedHexLen else { return false }
        for b in hex.utf8 {
            let ok = (b >= 48 && b <= 57) || (b >= 65 && b <= 70) || (b >= 97 && b <= 102)
            if !ok { return false }
        }
        return true
    }

    public mutating func markCompleted() {
        step = .completed
    }

    private func normalizedAngleDeg(_ deg: Double) -> Double {
        var d = deg.truncatingRemainder(dividingBy: 360.0)
        if d < 0 { d += 360.0 }
        return d
    }

    private func isRingComplete() -> Bool {
        guard frontalCaptured else { return false }
        let filled = sectorCaptured.filter { $0 }.count
        if filled >= 5 { return true }
        guard filled >= Self.targetRingSectors else { return false }
        let hasHorizontal = sectorCaptured[0] || sectorCaptured[1] || sectorCaptured[3] ||
                            sectorCaptured[4] || sectorCaptured[5] || sectorCaptured[7]
        let hasVertical   = sectorCaptured[1] || sectorCaptured[2] || sectorCaptured[3] ||
                            sectorCaptured[5] || sectorCaptured[6] || sectorCaptured[7]
        return hasHorizontal && hasVertical
    }

    private func scanningTitle() -> String {
        if accessibilityFrontOnly {
            return "保持正视摄像头"
        }
        return "轻轻上下左右转动头部"
    }

    private func scanningSubtitle() -> String {
        if accessibilityFrontOnly {
            return "正在采集多帧正面特征"
        }
        let filled = min(Self.targetRingSectors, sectorCaptured.filter { $0 }.count)
        let hasRight = sectorCaptured[0] || sectorCaptured[1] || sectorCaptured[7]
        let hasUp    = sectorCaptured[1] || sectorCaptured[2] || sectorCaptured[3]
        let hasLeft  = sectorCaptured[3] || sectorCaptured[4] || sectorCaptured[5]
        let hasDown  = sectorCaptured[5] || sectorCaptured[6] || sectorCaptured[7]
        if !hasLeft {
            return "请稍微向左转头（\(filled)/\(Self.targetRingSectors)）"
        }
        if !hasRight {
            return "请稍微向右转头（\(filled)/\(Self.targetRingSectors)）"
        }
        if !hasUp {
            return "请稍微抬头向上看（\(filled)/\(Self.targetRingSectors)）"
        }
        if !hasDown {
            return "请稍微低头向下看（\(filled)/\(Self.targetRingSectors)）"
        }
        return "再轻轻转动一下头部（\(filled)/\(Self.targetRingSectors)）"
    }

    private func computeTickMask() -> [Bool] {
        var mask = Array(repeating: false, count: Self.totalTicks)
        if step == .saving || step == .completed {
            return Array(repeating: true, count: Self.totalTicks)
        }
        if accessibilityFrontOnly {
            let ratio = min(1.0, Double(templates.count) / Double(Self.accessibilityTargetSamples))
            let lit = Int((ratio * Double(Self.totalTicks)).rounded())
            for i in 0..<min(Self.totalTicks, max(0, lit)) {
                mask[i] = true
            }
            return mask
        }
        // Each captured sector lights a generous 90-degree wedge (+/-45 deg = 15 ticks)
        // so covering Left/Right/Up/Down (or rotating smoothly) fills the entire 60-tick ring cleanly.
        for s in 0..<Self.totalSectors where sectorCaptured[s] {
            let centerDeg = Double(s) * 45.0
            for t in 0..<Self.totalTicks {
                let tickDeg = Double(t) * (360.0 / Double(Self.totalTicks))
                var diff = abs(tickDeg - centerDeg)
                if diff > 180.0 { diff = 360.0 - diff }
                if diff <= 45.0 {
                    mask[t] = true
                }
            }
        }
        return mask
    }

    private func computeProgress() -> Double {
        if step == .saving || step == .completed { return 1.0 }
        if accessibilityFrontOnly {
            return min(1.0, Double(templates.count) / Double(Self.accessibilityTargetSamples))
        }
        let filled = min(Self.targetRingSectors, sectorCaptured.filter { $0 }.count)
        let base = frontalCaptured ? 0.16 : 0.0
        return min(0.99, base + (Double(filled) / Double(Self.targetRingSectors)) * 0.84)
    }

    private func makeSnapshot(isQualityGood: Bool,
                              title: String,
                              subtitle: String,
                              cursorAngle: Double?) -> OPDFaceEnrollSnapshot {
        let ready = (step == .saving) && !templates.isEmpty
        return OPDFaceEnrollSnapshot(
            step: step,
            progress: computeProgress(),
            completedSectors: sectorCaptured,
            tickFilled: computeTickMask(),
            hasFrontalAnchor: frontalCaptured,
            templateCount: templates.count,
            guidanceTitle: title,
            guidanceSubtitle: subtitle,
            isQualityGood: isQualityGood,
            cursorAngleDeg: cursorAngle,
            readyToSave: ready
        )
    }
}

// MARK: - 4-Way Desktop Rotation Adaptation & OPDCamera Pillarbox Removal

public struct OPDFaceActiveCrop: Equatable {
    public let x: Int
    public let y: Int
    public let width: Int
    public let height: Int
    public let previewZoomScale: Double
}

public enum OPDFaceCameraPillarbox {
    /// Normalize display CW rotation angle to {0, 90, 180, 270}.
    public static func normalizeDeg(_ deg: Int) -> Int {
        let m = ((deg % 360) + 360) % 360
        return ((m + 45) / 90 % 4) * 90
    }

    /// Mirrors OPDRaw10Isp.h + Opd2515CameraProto.h:
    /// Front camera sensor mount is 270 deg, so in portrait desktop orientations (dispRot 0 / 180),
    /// OPDCamera CMIO outputs a 3:4 portrait image pillarboxed inside its landscape (e.g. 640x480) buffer.
    /// Cropping out the black bars yields an upright 3:4 frame matching the lockscreen Face Bridge 1:1.
    public static func activeCropRect(srcW: Int, srcH: Int, displayRotDeg: Int) -> OPDFaceActiveCrop {
        guard srcW >= 16, srcH >= 16 else {
            return OPDFaceActiveCrop(x: 0, y: 0, width: max(1, srcW), height: max(1, srcH), previewZoomScale: 1.0)
        }
        let disp = normalizeDeg(displayRotDeg)
        let isPortraitDisplay = (disp == 0 || disp == 180)
        if isPortraitDisplay && srcW > srcH {
            // Upright 3:4 content inside landscape CMIO buffer (srcW x srcH):
            // fitW = (srcH * 3 / 4) aligned to even pixels, centered horizontally.
            let fitW = min(srcW, max(16, ((srcH * 3) / 4) & ~1))
            let offX = max(0, ((srcW - fitW) / 2) & ~1)
            // Square circular previewLayer with .resizeAspectFill fits srcH to circle diameter;
            // scaling by (srcH / fitW) with tiny 1.02 safety margin crops pillarbox bars cleanly outside circle.
            let zoom = (Double(srcH) / Double(fitW)) * 1.02
            return OPDFaceActiveCrop(x: offX, y: 0, width: fitW, height: srcH, previewZoomScale: zoom)
        }
        return OPDFaceActiveCrop(x: 0, y: 0, width: srcW, height: srcH, previewZoomScale: 1.0)
    }
}

public struct OPDFaceEnrollWindowLayout: Equatable {
    public let isCompactLandscape: Bool
    public let width: Double
    public let height: Double

    public static func resolve(visibleWidth: Double, visibleHeight: Double) -> OPDFaceEnrollWindowLayout {
        let vw = max(360.0, visibleWidth)
        let vh = max(360.0, visibleHeight)
        if vh < 610.0 && vw > vh {
            return OPDFaceEnrollWindowLayout(
                isCompactLandscape: true,
                width: min(690.0, max(520.0, vw - 40.0)),
                height: min(440.0, max(360.0, vh - 28.0))
            )
        }
        return OPDFaceEnrollWindowLayout(
            isCompactLandscape: false,
            width: min(440.0, max(360.0, vw - 32.0)),
            height: min(590.0, max(480.0, vh - 36.0))
        )
    }
}

// MARK: - POSIX Short-Read Pipe Line Reader (Never Blocks Waiting for 4096B Fill)

/// Reads newline-delimited UTF-8 lines from an IPC pipe fd using raw POSIX `read()`.
/// Unlike `FileHandle.read(upToCount: 4096)` (which loops until 4096 bytes OR EOF and
/// deadlocks on short request/response IPC lines like `{"ready":true}\n`), POSIX `read()`
/// returns immediately as soon as any bytes arrive in the pipe buffer.
public struct OPDFacePipeLineReader {
    private var buf = Data()
    private let maxLineBytes: Int

    public init(maxLineBytes: Int = 65536) {
        self.maxLineBytes = max(256, maxLineBytes)
    }

    public mutating func reset() {
        buf.removeAll(keepingCapacity: false)
    }

    public mutating func readLine(fd: Int32) -> String? {
        guard fd >= 0 else { return nil }
        let nl = UInt8(ascii: "\n")
        var tmp = [UInt8](repeating: 0, count: 4096)
        while true {
            if let idx = buf.firstIndex(of: nl) {
                let lineData = buf.subdata(in: 0..<idx)
                buf.removeSubrange(0...idx)
                return String(data: lineData, encoding: .utf8)
            }
            let n = tmp.withUnsafeMutableBytes { raw -> ssize_t in
                guard let base = raw.baseAddress else { return -1 }
                while true {
                    #if canImport(Darwin)
                    let r = Darwin.read(fd, base, raw.count)
                    #else
                    let r = Glibc.read(fd, base, raw.count)
                    #endif
                    if r < 0 && errno == EINTR { continue }
                    return r
                }
            }
            if n <= 0 {
                return nil
            }
            buf.append(tmp, count: Int(n))
            if buf.count > maxLineBytes {
                buf.removeAll(keepingCapacity: false)
                return nil
            }
        }
    }
}

// MARK: - Open-Source MNN Face Model Manifest & Staging Verifier (Shared with Gate C)

public struct OPDFaceModelSpec: Equatable, Sendable {
    public let filename: String
    public let expectedSize: UInt64
    public let expectedSha256: String
    public let upstreamName: String
    public let license: String

    public init(filename: String,
                expectedSize: UInt64,
                expectedSha256: String,
                upstreamName: String,
                license: String) {
        self.filename = filename
        self.expectedSize = expectedSize
        self.expectedSha256 = expectedSha256
        self.upstreamName = upstreamName
        self.license = license
    }
}

public enum OPDFaceModelManifest {
    public static let archiveAssetName = "opd2515-face-models-v1.tar.gz"
    public static let maxArchiveBytes: UInt64 = 40 * 1024 * 1024

    public static let downloadURLs: [URL] = [
        URL(string: "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/download/v0.5.5/\(archiveAssetName)")!,
    ]

    public static let specs: [OPDFaceModelSpec] = [
        OPDFaceModelSpec(
            filename: "yunet.mnn",
            expectedSize: 126_792,
            expectedSha256: "5a8b582e9e8deaa8714e28deb5116d70e4d82163fe25ebe5647a6fb7e040f0a1",
            upstreamName: "OpenCV Zoo YuNet (face_detection_yunet_2023mar)",
            license: "MIT"
        ),
        OPDFaceModelSpec(
            filename: "sface.mnn",
            expectedSize: 19_325_192,
            expectedSha256: "0189095e3ec4b75bd6d091c721d3717ac89339a10a3a7f8c17d710cd453c5f8c",
            upstreamName: "OpenCV Zoo SFace (face_recognition_sface_2021dec)",
            license: "Apache-2.0"
        ),
        OPDFaceModelSpec(
            filename: "minifasnet.mnn",
            expectedSize: 902_684,
            expectedSha256: "b8ce433c374fd8eb541901b64c53bfd61907b3934d1824de7621309bd37891cf",
            upstreamName: "Silent-Face-Anti-Spoofing MiniFASNetV2",
            license: "Apache-2.0"
        ),
    ]
}

public enum OPDFaceModelTarGuard {
    public static let maxUncompressedBytes: UInt64 = 32 * 1024 * 1024
    public static let maxListingBytes: Int = 64 * 1024
    private static let allowedFiles: Set<String> = [
        "yunet.mnn",
        "sface.mnn",
        "minifasnet.mnn",
        "LICENSE-MODELS.txt",
        "SHA256SUMS.txt",
    ]
    private static let cLocaleMonths: Set<String> = [
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    ]

    public static func isSafeEntry(_ rawPath: String) -> Bool {
        let trimmed = rawPath.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty,
              !trimmed.hasPrefix("/"),
              !trimmed.hasPrefix("-"),
              !trimmed.contains("\0"),
              !trimmed.contains("\\") else {
            return false
        }
        let isDir = trimmed.hasSuffix("/")
        let parts = trimmed
            .split(separator: "/", omittingEmptySubsequences: false)
            .filter { !$0.isEmpty }
        guard !parts.isEmpty, parts.count <= 2 else { return false }
        for part in parts {
            if part == ".." || part == "." {
                if part == ".." { return false }
            }
        }
        if !isDir {
            guard let leaf = parts.last, allowedFiles.contains(String(leaf)) else {
                return false
            }
        }
        return true
    }

    /// Validates raw entry paths from `tar -tzf`: rejects traversal, absolute paths,
    /// excessive nesting, and any file outside the pinned model/notice allowlist.
    public static func validateTarListing(_ output: String) -> Bool {
        let lines = output
            .split(whereSeparator: { $0 == "\n" || $0 == "\r" })
            .map(String.init)
            .filter { !$0.trimmingCharacters(in: .whitespaces).isEmpty }
        guard !lines.isEmpty, lines.count <= 32 else { return false }
        return lines.allSatisfy { isSafeEntry($0) }
    }

    /// Validates `LC_ALL=C tar -tvzf` output alongside `validateTarListing`:
    /// rejects symlinks (`l`), hardlinks (`h`), devices, and caps cumulative uncompressed size
    /// to prevent gzip bombs (works even when tar `uname`/`gname` fields contain spaces).
    public static func validateVerboseTarListing(_ output: String,
                                                 maxTotalBytes: UInt64 = maxUncompressedBytes) -> Bool {
        let lines = output
            .split(whereSeparator: { $0 == "\n" || $0 == "\r" })
            .map(String.init)
            .filter { !$0.trimmingCharacters(in: .whitespaces).isEmpty }
        guard !lines.isEmpty, lines.count <= 32 else { return false }
        var totalBytes: UInt64 = 0
        for line in lines {
            guard let modeChar = line.first, modeChar == "-" || modeChar == "d" else {
                return false
            }
            if line.contains(" -> ") || line.contains(" link to ") {
                return false
            }
            let tokens = line.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            // Find C-locale month token (`Jan`..`Dec`) preceded by decimal byte size
            // and followed by `<day> <time/year> <entryPath...>`.
            var parsed = false
            if tokens.count >= 6 {
                for i in stride(from: tokens.count - 4, through: 2, by: -1) {
                    if cLocaleMonths.contains(tokens[i]),
                       let sizeVal = UInt64(tokens[i - 1]),
                       Int(tokens[i + 1]) != nil {
                        let (sum, overflow) = totalBytes.addingReportingOverflow(sizeVal)
                        if overflow || sum > maxTotalBytes { return false }
                        totalBytes = sum
                        let path = tokens[(i + 3)...].joined(separator: " ")
                        if !isSafeEntry(path) { return false }
                        parsed = true
                        break
                    }
                }
            }
            if !parsed { return false }
        }
        return true
    }
}

public enum OPDFaceModelVerifyError: Error, Equatable {
    case missingFile(String)
    case symlinkRejected(String)
    case sizeMismatch(filename: String, expected: UInt64, actual: UInt64)
    case hashMismatch(filename: String)
    case unreadable(String)
}

public enum OPDFaceModelStagingVerifier {
    public static func sha256Hex(fileURL: URL) throws -> String {
        #if canImport(CryptoKit)
        let fh = try FileHandle(forReadingFrom: fileURL)
        defer { try? fh.close() }
        var hasher = SHA256()
        while true {
            let chunk = try fh.read(upToCount: 256 * 1024) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
        #else
        throw OPDFaceModelVerifyError.unreadable("CryptoKit unavailable")
        #endif
    }

    public static func resolveAndVerifyDirectory(
        at root: URL,
        specs: [OPDFaceModelSpec] = OPDFaceModelManifest.specs
    ) -> Result<URL, OPDFaceModelVerifyError> {
        let fm = FileManager.default
        let resolvedRoot = root.resolvingSymlinksInPath().standardizedFileURL
        var candidateDirs: [URL] = [resolvedRoot]
        if let children = try? fm.contentsOfDirectory(
            at: resolvedRoot,
            includingPropertiesForKeys: [.isDirectoryKey, .isSymbolicLinkKey],
            options: [.skipsHiddenFiles]
        ) {
            for child in children {
                let vals = try? child.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey])
                if vals?.isDirectory == true && vals?.isSymbolicLink != true {
                    candidateDirs.append(child.resolvingSymlinksInPath().standardizedFileURL)
                }
            }
        }

        // Prefer the directory that contains the first required model file.
        let targetDir: URL
        if let firstSpec = specs.first,
           let matched = candidateDirs.first(where: { fm.fileExists(atPath: $0.appendingPathComponent(firstSpec.filename).path) }) {
            targetDir = matched
        } else {
            return .failure(.missingFile(specs.first?.filename ?? "yunet.mnn"))
        }

        for spec in specs {
            let fileURL = targetDir.appendingPathComponent(spec.filename)
            guard fm.fileExists(atPath: fileURL.path) else {
                return .failure(.missingFile(spec.filename))
            }
            guard let vals = try? fileURL.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey]) else {
                return .failure(.unreadable(spec.filename))
            }
            if vals.isSymbolicLink == true || vals.isRegularFile != true {
                return .failure(.symlinkRejected(spec.filename))
            }
            let actualSize = UInt64(max(0, vals.fileSize ?? 0))
            if actualSize != spec.expectedSize {
                return .failure(.sizeMismatch(filename: spec.filename, expected: spec.expectedSize, actual: actualSize))
            }
            guard let digest = try? sha256Hex(fileURL: fileURL) else {
                return .failure(.unreadable(spec.filename))
            }
            if digest.lowercased() != spec.expectedSha256.lowercased() {
                return .failure(.hashMismatch(filename: spec.filename))
            }
        }
        return .success(targetDir)
    }
}
