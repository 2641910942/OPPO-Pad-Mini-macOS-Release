// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bilingual localization helpers for OPDTouchControl.app (English / Simplified Chinese).
import Foundation
import Darwin

enum OPDLanguage: String, CaseIterable, Identifiable {
    case english = "en"
    case chinese = "zh-Hans"

    var id: String { rawValue }

    var title: String {
        switch self {
        case .english: return "English"
        case .chinese: return "简体中文"
        }
    }
}

enum OPDL10n {
    static let defaultsKey = "OPDLanguage"
    static let reopenTabKey = "OPDReopenTab"
    // Tests can redirect this via OPD_L10N_SHARED_PATH to a private temp file.
    static var sharedLanguagePath: String {
        if let p = getenv("OPD_L10N_SHARED_PATH") {
            let s = String(cString: p)
            if !s.isEmpty { return s }
        }
        return "/Users/Shared/org.unixnu.opd2515.language"
    }

    private static let cacheLock = NSLock()
    private static var cachedLanguage: OPDLanguage?
    private static var lastSharedCheck: TimeInterval = 0
    private static let recheckInterval: TimeInterval = 1.0

    /// Safe cross-process read: reject symlinks/FIFOs/devices, bound size and read length.
    private static func readSharedLanguage() -> OPDLanguage? {
        let fd = sharedLanguagePath.withCString { open($0, O_RDONLY | O_NOFOLLOW | O_NONBLOCK) }
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              st.st_size > 0,
              st.st_size <= 32 else { return nil }
        var buf = [UInt8](repeating: 0, count: 32)
        let n = buf.withUnsafeMutableBytes { read(fd, $0.baseAddress!, 32) }
        guard n > 0 else { return nil }
        guard let raw = String(bytes: buf[0..<n], encoding: .utf8) else { return nil }
        return OPDLanguage(rawValue: raw.trimmingCharacters(in: .whitespacesAndNewlines))
    }

    /// Only the unprivileged UI process writes; never create a root-owned file in sticky /Users/Shared.
    private static func writeSharedLanguage(_ lang: OPDLanguage) {
        guard geteuid() != 0 else { return }
        let fd = sharedLanguagePath.withCString { path in
            open(path,
                 O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK,
                 mode_t(S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH))
        }
        guard fd >= 0 else { return }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else { return }
        let bytes = Array((lang.rawValue + "\n").utf8)
        _ = bytes.withUnsafeBytes { write(fd, $0.baseAddress!, $0.count) }
        _ = fchmod(fd, 0o644)
    }

    private static func loadLanguageLocked() -> OPDLanguage {
        let now = Date().timeIntervalSinceReferenceDate
        if cachedLanguage != nil, now - lastSharedCheck < recheckInterval {
            return cachedLanguage!
        }
        lastSharedCheck = now
        if let raw = UserDefaults.standard.string(forKey: defaultsKey),
           let lang = OPDLanguage(rawValue: raw) {
            cachedLanguage = lang
            return lang
        }
        if let shared = readSharedLanguage() {
            cachedLanguage = shared
            return shared
        }
        if cachedLanguage == nil {
            // Preserve the historical Simplified Chinese default for existing users/tests.
            cachedLanguage = .chinese
        }
        return cachedLanguage!
    }

    static var language: OPDLanguage {
        cacheLock.lock()
        defer { cacheLock.unlock() }
        return loadLanguageLocked()
    }

    static func setLanguage(_ lang: OPDLanguage) {
        UserDefaults.standard.set(lang.rawValue, forKey: defaultsKey)
        UserDefaults.standard.synchronize()
        cacheLock.lock()
        cachedLanguage = lang
        lastSharedCheck = Date().timeIntervalSinceReferenceDate
        cacheLock.unlock()
        writeSharedLanguage(lang)
    }

    /// Test hook: drop the in-memory language cache so readSharedLanguage() can be exercised.
    static func resetCacheForTesting() {
        cacheLock.lock()
        cachedLanguage = nil
        lastSharedCheck = 0
        cacheLock.unlock()
    }

    static var isChinese: Bool { language == .chinese }

    static func s(en: String, zh: String) -> String {
        isChinese ? zh : en
    }

    static var idleDisplayUnauthorized: String {
        s(en: "To change display sleep, open /Applications/OPDTouchControl.app from the active desktop and try again.",
          zh: "请在当前登录的桌面上打开系统「应用程序」中的 /Applications/OPDTouchControl.app，再更改息屏设置。")
    }

    private static func isLaunchdManaged() -> Bool {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        task.arguments = ["print", "gui/\(getuid())/org.unixnu.opd-touch-ui"]
        task.standardOutput = FileHandle.nullDevice
        task.standardError = FileHandle.nullDevice
        do {
            try task.run()
            task.waitUntilExit()
            return task.terminationStatus == 0
        } catch {
            return false
        }
    }

    /// Relaunch via launchd KeepAlive and consume a one-shot UserDefaults marker on next startup.
    static func relaunchApp() {
        UserDefaults.standard.set("update", forKey: reopenTabKey)
        UserDefaults.standard.synchronize()
        if isLaunchdManaged() {
            // KeepAlive restarts the app; no child shell is spawned, avoiding process-group teardown.
            exit(0)
        }
        // Not managed by launchd: reopen once after exit without forcing a duplicate instance.
        let bundlePath = Bundle.main.bundlePath
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/bin/sh")
        task.arguments = ["-c", "sleep 0.6; /usr/bin/open -a \"$1\"", "opd-relaunch", bundlePath]
        try? task.run()
        exit(0)
    }
}
