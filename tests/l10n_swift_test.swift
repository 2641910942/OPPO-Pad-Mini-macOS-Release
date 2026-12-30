// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C pure Swift unit test for OPDTouchControl/OPDUpdater bilingual localization helpers.
import Foundation
import Darwin

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

@main
struct L10nSwiftTestMain {
    static func main() {
        let tmpDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-l10n-test-\(getpid())")
        try? FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer {
            unsetenv("OPD_L10N_SHARED_PATH")
            try? FileManager.default.removeItem(at: tmpDir)
        }
        let sharedPath = tmpDir.appendingPathComponent("language").path
        _ = sharedPath.withCString { setenv("OPD_L10N_SHARED_PATH", $0, 1) }
        expect(OPDL10n.sharedLanguagePath == sharedPath, "env override must redirect shared path")

        let defaults = UserDefaults.standard
        let oldPref = defaults.string(forKey: OPDL10n.defaultsKey)
        defaults.removeObject(forKey: OPDL10n.defaultsKey)
        try? FileManager.default.removeItem(atPath: sharedPath)
        OPDL10n.resetCacheForTesting()

        expect(OPDL10n.language == .chinese, "default language must preserve Chinese")
        expect(OPDL10n.s(en: "Hello", zh: "你好") == "你好", "default localization must pick zh")

        // Idle display requires the system install in the active desktop session.
        let app = "/Applications/OPDTouchControl.app"
        let zhHint = OPDL10n.idleDisplayUnauthorized
        expect(zhHint.contains(app) && !zhHint.contains("~" + app), "Chinese hint must name the system app")

        // Symlink to /dev/zero must be rejected by O_NOFOLLOW|O_NONBLOCK without hanging/OOM.
        try? FileManager.default.createSymbolicLink(atPath: sharedPath, withDestinationPath: "/dev/zero")
        defaults.removeObject(forKey: OPDL10n.defaultsKey)
        OPDL10n.resetCacheForTesting()
        expect(OPDL10n.language == .chinese, "symlink shared file must be ignored safely")
        try? FileManager.default.removeItem(atPath: sharedPath)

        // Oversized regular file (>32 bytes) must be rejected before reading its body.
        let oversized = Data(("en\n" + String(repeating: "x", count: 64)).utf8)
        try? oversized.write(to: URL(fileURLWithPath: sharedPath))
        defaults.removeObject(forKey: OPDL10n.defaultsKey)
        OPDL10n.resetCacheForTesting()
        expect(OPDL10n.language == .chinese, "oversized shared file must be rejected")
        try? FileManager.default.removeItem(atPath: sharedPath)

        // Valid shared file is consumed when user defaults are absent.
        try? "en\n".write(toFile: sharedPath, atomically: true, encoding: .utf8)
        defaults.removeObject(forKey: OPDL10n.defaultsKey)
        OPDL10n.resetCacheForTesting()
        expect(OPDL10n.language == .english, "valid shared file must select english")
        expect(OPDL10n.s(en: "Hello", zh: "你好") == "Hello", "english localization must pick en")
        let enHint = OPDL10n.idleDisplayUnauthorized
        expect(enHint != zhHint && enHint.contains(app) && !enHint.contains("~" + app),
               "English hint must name the system app")

        // setLanguage persists to UserDefaults and the shared file, and updates cache immediately.
        OPDL10n.setLanguage(.english)
        expect(defaults.string(forKey: OPDL10n.defaultsKey) == OPDLanguage.english.rawValue, "UserDefaults must persist language")
        let shared = try? String(contentsOfFile: sharedPath, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
        expect(shared == OPDLanguage.english.rawValue, "shared language file must sync for root daemon")

        OPDL10n.setLanguage(.chinese)
        expect(OPDL10n.s(en: "Hello", zh: "你好") == "你好", "chinese localization must pick zh")
        let sharedZh = try? String(contentsOfFile: sharedPath, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
        expect(sharedZh == OPDLanguage.chinese.rawValue, "shared language file must update on switch")

        if let oldPref {
            defaults.set(oldPref, forKey: OPDL10n.defaultsKey)
        } else {
            defaults.removeObject(forKey: OPDL10n.defaultsKey)
        }
        OPDL10n.resetCacheForTesting()
        try? FileManager.default.removeItem(atPath: sharedPath)
        print("l10n_swift_test PASS")
    }
}
