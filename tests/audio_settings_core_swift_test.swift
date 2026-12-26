// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test for tools/tablet/OPDTouchControl/OPDAudioSettingsCore.swift.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)] \(msg)\n", stderr)
        failures += 1
    }
}

private func testSceneMapping() {
    check(OPDAudioXScene.allCases.count == 6, "expected 6 stock OplusAudioX scenes")
    check(OPDAudioXScene(wireValue: "music") == .music, "music wireValue")
    check(OPDAudioXScene(wireValue: " MOVIE \n") == .movie, "case-insensitive trimmed movie")
    check(OPDAudioXScene(wireValue: "common") == .common, "common wireValue")
    check(OPDAudioXScene(wireValue: "game1") == .game1, "game1 wireValue")
    check(OPDAudioXScene(wireValue: "game2") == .game2, "game2 wireValue")
    check(OPDAudioXScene(wireValue: "voice") == .voice, "voice wireValue")
    check(OPDAudioXScene(wireValue: "unknown") == nil, "unknown scene must fail closed")
    check(OPDAudioXScene(wireValue: "") == nil, "empty scene must fail closed")
}

private func testStatusParsing() {
    let sample = """
    alive=1
    version=0x25122401
    hw_device=OPPO Pad Mini Speakers
    io_running=1
    scene=game2
    bypass=0
    vol_lvl=4
    """
    guard let st = OPDAudioXStatus.parse(sample) else {
        check(false, "valid status sample must parse")
        return
    }
    check(st.alive == true, "alive=1")
    check(st.version == "0x25122401", "version")
    check(st.hwDevice == "OPPO Pad Mini Speakers", "hw_device")
    check(st.ioRunning == true, "io_running=1")
    check(st.scene == .game2, "scene=game2")
    check(st.bypass == false, "bypass=0")
    check(st.volLevel == 4, "vol_lvl=4")

    // Bypass ON + out-of-range vol_lvl must clamp to nil safely
    let bypassed = "alive=1\nscene=movie\nbypass=1\nvol_lvl=99\nio_running=0\n"
    let st2 = OPDAudioXStatus.parse(bypassed)
    check(st2?.bypass == true, "bypass=1")
    check(st2?.scene == .movie, "scene=movie")
    check(st2?.volLevel == nil, "invalid vol_lvl must not pass")
    check(st2?.ioRunning == false, "io_running=0")

    // Error text from opd-audiox-ctl when status file missing must return nil
    let errText = "opd-audioxd status unavailable (/tmp/opd-audiox.status not found)\n"
    check(OPDAudioXStatus.parse(errText) == nil, "error output must parse as nil")
    check(OPDAudioXStatus.parse("") == nil, "empty text must parse as nil")
}

private func testControlFileRoundTrip() {
    let serialized = OPDAudioXControlFile.serialize(scene: .movie, bypass: true)
    check(serialized == "scene=movie\nbypass=1\n", "exact opd_audiox_ctl wire format")
    let parsed = OPDAudioXControlFile.parse(serialized)
    check(parsed.scene == .movie && parsed.bypass == true, "round-trip movie/bypass=1")

    let serialized2 = OPDAudioXControlFile.serialize(scene: .voice, bypass: false)
    check(serialized2 == "scene=voice\nbypass=0\n", "exact voice/bypass=0 wire format")
    let parsed2 = OPDAudioXControlFile.parse(serialized2)
    check(parsed2.scene == .voice && parsed2.bypass == false, "round-trip voice/bypass=0")
}

private func testOutputRouteClassification() {
    check(
        OPDAudioXOutputRoute.classify(uid: OPDAudioXConstants.audioxPluginUID, name: "Any") == .audiox,
        "AudioX UID classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: nil, name: OPDAudioXConstants.audioxPluginName) == .audiox,
        "AudioX Name classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: "Speaker", name: "OPPO Pad Mini Speakers") == .rawSpeaker,
        "Raw speaker classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: "bt-1234", name: "AirPods Pro") == .other("AirPods Pro"),
        "External audio device classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: nil, name: nil) == .unknown,
        "Unknown route when both nil"
    )
}

private func testAvailabilityAndCommandPlans() {
    let aliveStatus = OPDAudioXStatus(alive: true, scene: .music, bypass: false)
    let deadStatus = OPDAudioXStatus(alive: false, scene: .music, bypass: false)

    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: aliveStatus) == .ready, "ready when alive")
    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: deadStatus) == .daemonStopped, "stopped when dead")
    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: nil) == .daemonStopped, "stopped when ctl only")
    check(OPDAudioXAvailability.resolve(ctlInstalled: false, status: nil) == .notInstalled, "notInstalled when absent")

    // Scene switch clears bypass first (matching OplusAudioX音效切换.command)
    check(
        OPDAudioXCommandBuilder.forSceneSelection(.movie, currentBypass: true) == [["bypass", "off"], ["scene", "movie"]],
        "scene select while bypassed must unbypass first"
    )
    check(
        OPDAudioXCommandBuilder.forSceneSelection(.game1, currentBypass: false) == [["scene", "game1"]],
        "scene select while active only sends scene"
    )
    check(OPDAudioXCommandBuilder.forBypass(true) == [["bypass", "on"]], "bypass on")
    check(OPDAudioXCommandBuilder.forBypass(false) == [["bypass", "off"]], "bypass off")
    check(OPDAudioXCommandBuilder.forOutputRoute(useAudioX: true) == [["select-audiox"]], "select-audiox")
    check(OPDAudioXCommandBuilder.forOutputRoute(useAudioX: false) == [["select-raw"]], "select-raw")
}

private func testSmartPAKernelStatus() {
    let absent = OPDSmartPAKernelStatus.fromSysctl(enableValue: nil, statusText: nil)
    check(!absent.available && !absent.enabled, "absent sysctl")

    let openLoop = OPDSmartPAKernelStatus.fromSysctl(enableValue: 0, statusText: "mode=open")
    check(openLoop.available && !openLoop.enabled && openLoop.rawSummary == "mode=open", "open-loop sysctl")

    let closedLoop = OPDSmartPAKernelStatus.fromSysctl(enableValue: 1, statusText: " active=1 st=9 \n")
    check(closedLoop.available && closedLoop.enabled && closedLoop.rawSummary == "active=1 st=9", "closed-loop sysctl")
}

@main
enum AudioSettingsCoreTests {
    static func main() {
        testSceneMapping()
        testStatusParsing()
        testControlFileRoundTrip()
        testOutputRouteClassification()
        testAvailabilityAndCommandPlans()
        testSmartPAKernelStatus()

        if failures != 0 {
            fputs("audio_settings_core_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: audio_settings_core_swift_test (6/6 suites: scenes + status + ctrl + routes + commands + smartpa 100% GREEN)")
    }
}
