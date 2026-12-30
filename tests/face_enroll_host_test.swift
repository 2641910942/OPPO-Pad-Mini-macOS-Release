// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for OPDFaceEnrollCore.swift (iOS Face ID 60-tick / 8-sector state machine).

import Foundation

@main
struct FaceEnrollHostTest {
    static var gPass = 0
    static var gFail = 0

    static func check(_ cond: Bool, _ msg: String) {
        if cond {
            gPass += 1
        } else {
            gFail += 1
            fputs("FAIL: \(msg)\n", stderr)
        }
    }

    static let validHex = String(repeating: "a", count: OPDFaceEnrollRingTracker.expectedEmbedHexLen)

    static func makeGoodObs(nowMs: UInt64, sector: Int, yaw: Double = 0, pitch: Double = 0, liveScore: Double = 0.96) -> OPDFaceEnrollObservation {
        OPDFaceEnrollObservation(
            nowMs: nowMs,
            hasFace: true,
            faceCount: 1,
            detScore: 0.92,
            yaw: yaw,
            pitch: pitch,
            rollDeg: 2.0,
            centerDist: 0.15,
            faceSize: 0.48,
            sector: sector,
            liveValid: true,
            liveLabel: 1,
            liveScore: liveScore,
            embedValid: true,
            embedHex: validHex
        )
    }

    static func main() {
        // 1. Quality gates reject multi-face, far face, spoof
        var tracker = OPDFaceEnrollRingTracker(requireLiveness: true)
        var snap = tracker.ingest(OPDFaceEnrollObservation(nowMs: 100, hasFace: true, faceCount: 2))
        check(!snap.isQualityGood && snap.step == .positioning, "multi-face rejected")

        var farObs = makeGoodObs(nowMs: 200, sector: -1)
        farObs.faceSize = 0.10
        snap = tracker.ingest(farObs)
        check(!snap.isQualityGood && snap.guidanceTitle.contains("靠近"), "far face prompts closer")

        var spoofObs = makeGoodObs(nowMs: 300, sector: -1, liveScore: 0.20)
        spoofObs.liveLabel = 2
        snap = tracker.ingest(spoofObs)
        check(!snap.isQualityGood && snap.guidanceTitle.contains("活体"), "spoof frame rejected")

        // 2. Two centered frontal frames lock anchor and enter fast multi-angle scanning
        snap = tracker.ingest(makeGoodObs(nowMs: 500, sector: -1))
        check(snap.step == .positioning && snap.templateCount == 0, "1st frontal frame stabilizes")
        snap = tracker.ingest(makeGoodObs(nowMs: 620, sector: -1))
        check(snap.step == .scanning && snap.hasFrontalAnchor && snap.templateCount == 1,
              "2nd frontal frame captures anchor & starts scanning")

        // 3. Fast 4-cardinal (Right/Up/Left/Down) completion -> all 60 ticks green -> step == .saving
        var tMs: UInt64 = 750
        for sec in [0, 2, 4, 6] {
            let ang = Double(sec) * 45.0 * Double.pi / 180.0
            snap = tracker.ingest(makeGoodObs(nowMs: tMs, sector: sec, yaw: 0.22 * cos(ang), pitch: -0.22 * sin(ang)))
            tMs += 120
        }
        check(snap.step == .saving && snap.readyToSave, "4 cardinal directions complete fast enrollment")
        check(snap.templateCount == 5, "1 frontal + 4 cardinal templates collected")
        check(snap.tickFilled.count == 60 && snap.tickFilled.allSatisfy { $0 }, "all 60 Face ID ticks lit green")
        check(abs(snap.progress - 1.0) < 1e-6, "progress reaches 1.0")

        // 3b. Neutral desk-angle calibration: tablet held below eye level (basePitch = -0.24),
        // looking slightly down (pitch = -0.14) still registers downward sector cleanly!
        var desk = OPDFaceEnrollRingTracker(requireLiveness: true)
        _ = desk.ingest(makeGoodObs(nowMs: 100, sector: -1, yaw: 0.04, pitch: -0.24))
        let dAnchor = desk.ingest(makeGoodObs(nowMs: 220, sector: -1, yaw: 0.04, pitch: -0.24))
        check(dAnchor.step == .scanning && dAnchor.hasFrontalAnchor, "desk-angle neutral baseline accepted")
        // Turn gently right, left, up, and slightly down relative to -0.24 (even with off-axis liveness dip to 0.42!)
        var dSnap = desk.ingest(makeGoodObs(nowMs: 340, sector: -1, yaw: 0.18, pitch: -0.24, liveScore: 0.42))
        check(dSnap.templateCount == 2, "gentle right turn captured even with off-axis liveness=0.42")
        dSnap = desk.ingest(makeGoodObs(nowMs: 460, sector: -1, yaw: -0.10, pitch: -0.24, liveScore: 0.40))
        dSnap = desk.ingest(makeGoodObs(nowMs: 580, sector: -1, yaw: 0.04, pitch: -0.34, liveScore: 0.42))
        dSnap = desk.ingest(makeGoodObs(nowMs: 700, sector: -1, yaw: 0.04, pitch: -0.14, liveScore: 0.42))
        check(dSnap.step == .saving && dSnap.readyToSave && dSnap.templateCount == 5,
              "relative baseline completes downward look despite -0.24 desk tilt")

        // Blatant spoof (liveScore=0.12) is still blocked even during angled scanning
        var sp = OPDFaceEnrollRingTracker(requireLiveness: true)
        _ = sp.ingest(makeGoodObs(nowMs: 100, sector: -1))
        _ = sp.ingest(makeGoodObs(nowMs: 220, sector: -1))
        var midSpoof = makeGoodObs(nowMs: 340, sector: 0, yaw: 0.25, pitch: 0.0, liveScore: 0.12)
        midSpoof.liveLabel = 2
        let midSpoofSnap = sp.ingest(midSpoof)
        check(!midSpoofSnap.isQualityGood && midSpoofSnap.templateCount == 1, "blatant spoof still rejected mid-scan")

        // 4. Accessibility front-only mode completes in 5 frontal frames
        var acc = OPDFaceEnrollRingTracker(requireLiveness: true, accessibilityFrontOnly: true)
        _ = acc.ingest(makeGoodObs(nowMs: 100, sector: -1))
        _ = acc.ingest(makeGoodObs(nowMs: 400, sector: -1)) // anchor #1
        var accSnap = acc.ingest(makeGoodObs(nowMs: 700, sector: -1)) // #2
        accSnap = acc.ingest(makeGoodObs(nowMs: 1000, sector: -1))    // #3
        accSnap = acc.ingest(makeGoodObs(nowMs: 1300, sector: -1))    // #4
        accSnap = acc.ingest(makeGoodObs(nowMs: 1600, sector: -1))    // #5 -> saving
        check(accSnap.step == .saving && accSnap.readyToSave && accSnap.templateCount == 5,
              "accessibility front-only completes with 5 templates")
        check(accSnap.tickFilled.allSatisfy { $0 }, "accessibility lights all 60 ticks")

        // 5. Negative hex validation, debounce, roll/size/center gates, reset & post-saving idempotence
        check(!OPDFaceEnrollRingTracker.isValidEmbedHex(String(repeating: "z", count: 1024)), "non-hex embed rejected")
        check(!OPDFaceEnrollRingTracker.isValidEmbedHex("abcd"), "short hex embed rejected")
        check(OPDFaceEnrollRingTracker.isValidEmbedHex(validHex), "valid 1024-char hex accepted")

        var neg = OPDFaceEnrollRingTracker(requireLiveness: true)
        var tooClose = makeGoodObs(nowMs: 100, sector: -1)
        tooClose.faceSize = 0.94
        check(!neg.ingest(tooClose).isQualityGood, "faceSize > 0.90 rejected")

        var offCenter = makeGoodObs(nowMs: 200, sector: -1)
        offCenter.centerDist = 0.80
        check(!neg.ingest(offCenter).isQualityGood, "centerDist > 0.72 rejected")

        var tilted = makeGoodObs(nowMs: 300, sector: -1)
        tilted.rollDeg = 40.0
        check(!neg.ingest(tilted).isQualityGood, "rollDeg > 35 rejected")

        var badHex = makeGoodObs(nowMs: 400, sector: -1)
        badHex.embedHex = String(repeating: "g", count: 1024)
        _ = neg.ingest(badHex)
        let badHexSnap = neg.ingest(badHex)
        check(badHexSnap.templateCount == 0 && badHexSnap.step == .positioning, "non-hex embed never captured")

        // 90ms capture debounce check
        var deb = OPDFaceEnrollRingTracker(requireLiveness: true)
        _ = deb.ingest(makeGoodObs(nowMs: 1000, sector: -1))
        _ = deb.ingest(makeGoodObs(nowMs: 1120, sector: -1)) // captured anchor at 1120
        let tooFast = deb.ingest(makeGoodObs(nowMs: 1180, sector: 0, yaw: 0.25, pitch: 0)) // delta 60ms < 90ms
        check(tooFast.templateCount == 1, "capture debounced inside 90ms")
        let afterDebounce = deb.ingest(makeGoodObs(nowMs: 1220, sector: 0, yaw: 0.25, pitch: 0)) // delta 100ms >= 90ms
        check(afterDebounce.templateCount == 2, "capture allowed after 90ms")

        // Reset clears templates and restarts positioning
        deb.reset()
        check(deb.collectedTemplates.isEmpty && deb.step == .positioning, "reset clears state")

        // Post-saving idempotence
        let postSave = acc.ingest(makeGoodObs(nowMs: 2000, sector: 0))
        check(postSave.step == .saving && postSave.templateCount == 5, "post-saving ingest is idempotent")

        // 6. 4-way desktop rotation: OPDCamera portrait pillarbox removal & adaptive window layout
        check(OPDFaceCameraPillarbox.normalizeDeg(0) == 0, "normalize 0")
        check(OPDFaceCameraPillarbox.normalizeDeg(90) == 90, "normalize 90")
        check(OPDFaceCameraPillarbox.normalizeDeg(-90) == 270, "normalize -90 -> 270")
        check(OPDFaceCameraPillarbox.normalizeDeg(450) == 90, "normalize 450 -> 90")

        // Portrait desktop (0 / 180) pillarboxes 3:4 upright inside 640x480 landscape CMIO buffer -> crop to 360x480 @ x=140
        for portraitRot in [0, 180] {
            let crop = OPDFaceCameraPillarbox.activeCropRect(srcW: 640, srcH: 480, displayRotDeg: portraitRot)
            check(crop.x == 140 && crop.y == 0 && crop.width == 360 && crop.height == 480,
                  "portrait rot \(portraitRot) crops 360x480 centered inside 640x480")
            check(crop.previewZoomScale > 1.33 && crop.previewZoomScale < 1.40,
                  "portrait rot \(portraitRot) preview zoom removes side pillarbox bars")
        }

        // Landscape desktop (90 / 270) fills full 640x480 -> no crop, zoom == 1.0
        for landscapeRot in [90, 270] {
            let crop = OPDFaceCameraPillarbox.activeCropRect(srcW: 640, srcH: 480, displayRotDeg: landscapeRot)
            check(crop.x == 0 && crop.y == 0 && crop.width == 640 && crop.height == 480,
                  "landscape rot \(landscapeRot) keeps full 640x480")
            check(abs(crop.previewZoomScale - 1.0) < 1e-6,
                  "landscape rot \(landscapeRot) preview zoom is 1.0")
        }

        // Additional resolutions: 816x612 (native 4:3) and 1280x720 (16:9) portrait pillarbox removal
        let crop816 = OPDFaceCameraPillarbox.activeCropRect(srcW: 816, srcH: 612, displayRotDeg: 0)
        check(crop816.width == 458 && crop816.height == 612 && crop816.x == 178 && crop816.previewZoomScale > 1.33,
              "portrait 816x612 crops 458x612 @ x=178 with zoom > 1.33")
        let crop720 = OPDFaceCameraPillarbox.activeCropRect(srcW: 1280, srcH: 720, displayRotDeg: 180)
        check(crop720.width == 540 && crop720.height == 720 && crop720.x == 370 && crop720.previewZoomScale > 1.33,
              "portrait 1280x720 crops 540x720 @ x=370 with zoom > 1.33")

        // Adaptive enrollment window layout: compact landscape HiDPI (e.g. 960x540) vs portrait (540x960)
        let compactLayout = OPDFaceEnrollWindowLayout.resolve(visibleWidth: 960, visibleHeight: 540)
        check(compactLayout.isCompactLandscape && compactLayout.width <= 690 && compactLayout.height <= 440,
              "compact landscape desktop uses side-by-side enrollment layout")
        let portraitLayout = OPDFaceEnrollWindowLayout.resolve(visibleWidth: 540, visibleHeight: 960)
        check(!portraitLayout.isCompactLandscape && portraitLayout.width <= 440 && portraitLayout.height <= 590,
              "portrait desktop uses vertical iOS Face ID enrollment layout")

        // 7. Regression: OPDFacePipeLineReader must return short IPC lines immediately without waiting for 4096B or EOF
        do {
            let pipe = Pipe()
            var reader = OPDFacePipeLineReader()
            let rfd = pipe.fileHandleForReading.fileDescriptor
            let wfd = pipe.fileHandleForWriting.fileDescriptor

            // Write 31-byte ready banner while keeping write end OPEN (the exact deadlock case of FileHandle.read(upToCount: 4096))
            let banner = "{\"ready\":true,\"liveness\":true}\n"
            _ = banner.withCString { Darwin.write(wfd, $0, strlen($0)) }
            let got1 = reader.readLine(fd: rfd)
            check(got1 == "{\"ready\":true,\"liveness\":true}", "short pipe line returns immediately while writer stays open")

            // Two lines coalesced in one write + split line across two writes
            let batch = "{\"ok\":true,\"hasFace\":false}\n{\"ok\":true,\"has"
            _ = batch.withCString { Darwin.write(wfd, $0, strlen($0)) }
            let got2 = reader.readLine(fd: rfd)
            check(got2 == "{\"ok\":true,\"hasFace\":false}", "first line extracted from coalesced chunk")

            let tail = "Face\":true}\n"
            _ = tail.withCString { Darwin.write(wfd, $0, strlen($0)) }
            let got3 = reader.readLine(fd: rfd)
            check(got3 == "{\"ok\":true,\"hasFace\":true}", "split line reassembled across writes")

            // Closing write end yields EOF (nil)
            try? pipe.fileHandleForWriting.close()
            let gotEof = reader.readLine(fd: rfd)
            check(gotEof == nil, "closed pipe returns nil EOF")
            try? pipe.fileHandleForReading.close()
        }

        // 8. Face model manifest, tar safety guard, and staging SHA-256 verifier
        do {
            check(OPDFaceModelManifest.specs.count == 3, "manifest pins 3 open-source MNN models")
            check(OPDFaceModelManifest.downloadURLs.first?.scheme == "https", "download URL uses HTTPS")
            for spec in OPDFaceModelManifest.specs {
                check(spec.expectedSha256.count == 64 && spec.expectedSize > 0, "valid pinned spec for \(spec.filename)")
            }

            // Raw tar -tzf allowlist guard
            check(OPDFaceModelTarGuard.validateTarListing(
                "opd2515-face-models-v1/\nopd2515-face-models-v1/yunet.mnn\nopd2515-face-models-v1/sface.mnn\nopd2515-face-models-v1/minifasnet.mnn\nopd2515-face-models-v1/LICENSE-MODELS.txt\nopd2515-face-models-v1/SHA256SUMS.txt\n"
            ), "valid raw tar listing passes")
            check(!OPDFaceModelTarGuard.validateTarListing("opd2515-face-models-v1/evil.sh\n"),
                  "unlisted filename rejected in raw tar listing")
            check(!OPDFaceModelTarGuard.validateTarListing("../yunet.mnn\n"),
                  "dotdot rejected in raw tar listing")
            check(!OPDFaceModelTarGuard.validateTarListing("/etc/yunet.mnn\n"),
                  "absolute path rejected in raw tar listing")

            // Verbose LC_ALL=C tar -tvzf guard (including space-in-uname bypass, hardlink, device, tar-bomb)
            check(OPDFaceModelTarGuard.validateVerboseTarListing(
                "drwxr-xr-x  0 root wheel      0 Dec 30 06:00 opd2515-face-models-v1/\n" +
                "-rw-r--r--  0 root wheel 126792 Dec 30 06:00 opd2515-face-models-v1/yunet.mnn\n"
            ), "valid verbose tar listing passes")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "lrwxr-xr-x  0 root wheel      0 Dec 30 06:00 yunet.mnn -> /etc/passwd\n"
            ), "symlink entry in tar rejected")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "hrw-r--r--  0 root wheel      0 Dec 30 06:00 yunet.mnn link to /etc/passwd\n"
            ), "hardlink entry in tar rejected")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "crw-r--r--  0 root wheel      0 Dec 30 06:00 yunet.mnn\n"
            ), "device node in tar rejected")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "-rw-r--r--  0 a b wheel 4 Dec 31  1969 ../evil.mnn\n"
            ), "space-in-uname dotdot traversal rejected")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "-rw-r--r--  0 a b wheel 4 Dec 31  1969 /etc/yunet.mnn\n"
            ), "space-in-uname absolute path rejected")
            check(!OPDFaceModelTarGuard.validateVerboseTarListing(
                "-rw-r--r--  0 root wheel 99999999 Dec 30 06:00 opd2515-face-models-v1/sface.mnn\n"
            ), "uncompressed gzip-bomb size rejected")

            let fm = FileManager.default
            let tmp = fm.temporaryDirectory.appendingPathComponent("opd-face-verify-\(UUID().uuidString)")
            let nested = tmp.appendingPathComponent("opd2515-face-models-v1")
            try! fm.createDirectory(at: nested, withIntermediateDirectories: true)
            defer { try? fm.removeItem(at: tmp) }

            // Independent NIST FIPS 180-4 SHA-256 test vector: SHA256("abc")
            let nistFile = nested.appendingPathComponent("a.mnn")
            let nistPayload = Data("abc".utf8)
            let payloadB = Data("sface-vector-123".utf8)
            let fileB = nested.appendingPathComponent("b.mnn")
            try! nistPayload.write(to: nistFile)
            try! payloadB.write(to: fileB)
            let nistExpected = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
            check((try? OPDFaceModelStagingVerifier.sha256Hex(fileURL: nistFile)) == nistExpected,
                  "NIST FIPS 180-4 SHA-256('abc') vector matches")
            let shaB = try! OPDFaceModelStagingVerifier.sha256Hex(fileURL: fileB)
            let testSpecs = [
                OPDFaceModelSpec(filename: "a.mnn", expectedSize: 3, expectedSha256: nistExpected, upstreamName: "A", license: "MIT"),
                OPDFaceModelSpec(filename: "b.mnn", expectedSize: UInt64(payloadB.count), expectedSha256: shaB, upstreamName: "B", license: "Apache-2.0"),
            ]

            // Nested directory resolves and verifies (resolving /var -> /private/var symlink cleanly)
            let resolvedNested = nested.resolvingSymlinksInPath().standardizedFileURL
            check(OPDFaceModelStagingVerifier.resolveAndVerifyDirectory(at: tmp, specs: testSpecs) == .success(resolvedNested),
                  "nested model directory resolves and verifies")

            // Tampered 1 byte -> hashMismatch
            var tampered = payloadB
            tampered[0] ^= 0xFF
            try! tampered.write(to: fileB)
            check(OPDFaceModelStagingVerifier.resolveAndVerifyDirectory(at: tmp, specs: testSpecs) == .failure(.hashMismatch(filename: "b.mnn")),
                  "1-byte tamper triggers hashMismatch")

            // Wrong size -> sizeMismatch
            try! Data("short".utf8).write(to: fileB)
            check(OPDFaceModelStagingVerifier.resolveAndVerifyDirectory(at: tmp, specs: testSpecs) == .failure(.sizeMismatch(filename: "b.mnn", expected: UInt64(payloadB.count), actual: 5)),
                  "wrong size triggers sizeMismatch")

            // Symlink -> symlinkRejected
            try! fm.removeItem(at: fileB)
            try! fm.createSymbolicLink(at: fileB, withDestinationURL: nistFile)
            check(OPDFaceModelStagingVerifier.resolveAndVerifyDirectory(at: tmp, specs: testSpecs) == .failure(.symlinkRejected("b.mnn")),
                  "symlink triggers symlinkRejected")
        }

        print("face_enroll_host_test: PASS=\(gPass) FAIL=\(gFail)")
        exit(gFail == 0 ? 0 : 1)
    }
}
