// SPDX-License-Identifier: BSD-2-Clause-Patent
// System integration, leased p17 FAT32 mount/fsck, GitHub Releases downloader,
// local .opdpkg / boot.img.zst importer, atomic companion installer, and
// root LaunchDaemon (`opd-updaterd`) Unix Socket server for OPD2515.

import CFNetwork
import CryptoKit
import Darwin
import Foundation
import IOKit
import Security

public enum OPDUpdaterSysError: Error, LocalizedError {
    case commandFailed(String, Int32, String)
    case espDeviceNotFound
    case leaseFailed(String)
    case fsckFailed(String)
    case signatureInvalid(String)
    case hashMismatch(String, expected: String, actual: String)
    case blocked([OPDGateBlocker])
    case invalidPackage(String)
    case rootRequired(String)
    case codeSignFailed(String)
    case networkFailed(String)
    case rateLimited(OPDGitHubRateLimitInfo)
    case stateInvalid(String)

    public var errorDescription: String? {
        switch self {
        case .commandFailed(let cmd, let rc, let out): return "\(cmd) exited \(rc): \(out)"
        case .espDeviceNotFound: return "Opd2515EspBlockDevice not found in IORegistry"
        case .leaseFailed(let msg): return "ESP RW lease failed: \(msg)"
        case .fsckFailed(let msg): return "fsck_msdos -n failed: \(msg)"
        case .signatureInvalid(let msg): return "Ed25519 signature verification failed: \(msg)"
        case .hashMismatch(let f, let exp, let act): return "SHA-256 mismatch for \(f): expected \(exp.prefix(16)) got \(act.prefix(16))"
        case .blocked(let list): return list.map { "[\($0.code.rawValue)] \($0.title): \($0.detail)" }.joined(separator: "; ")
        case .invalidPackage(let msg): return "Invalid OTA package: \(msg)"
        case .rootRequired(let msg): return "Root privilege or opd-updaterd required: \(msg)"
        case .codeSignFailed(let msg): return "Companion code-signature check failed: \(msg)"
        case .networkFailed(let msg): return "GitHub Releases request failed: \(msg)"
        case .rateLimited(let info): return info.formattedMessage()
        case .stateInvalid(let msg): return msg
        }
    }
}

// MARK: - Subprocess & Sysctl Helpers

public enum OPDProcessRunner {
    public struct Output {
        public let exitCode: Int32
        public let stdout: String
        public let stderr: String
    }

    public static func run(_ executable: String, _ args: [String], env: [String: String]? = nil,
                           timeout: TimeInterval? = nil) throws -> Output {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = args
        if let env {
            var merged = ProcessInfo.processInfo.environment
            for (k, v) in env { merged[k] = v }
            proc.environment = merged
        }
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        try proc.run()
        // Bound launchctl waits even if a service cannot complete its shutdown.
        let watchdog = DispatchWorkItem {
            if proc.isRunning { _ = Darwin.kill(proc.processIdentifier, SIGKILL) }
        }
        if let timeout {
            DispatchQueue.global().asyncAfter(deadline: .now() + timeout, execute: watchdog)
        }
        defer { watchdog.cancel() }
        // A verbose child can fill stderr while keeping stdout open. Drain
        // both pipes concurrently, keeping diagnostics out of JSON stdout.
        var errData = Data()
        let readError = DispatchWorkItem {
            errData = errPipe.fileHandleForReading.readDataToEndOfFile()
        }
        DispatchQueue.global().async(execute: readError)
        let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
        readError.wait()
        proc.waitUntilExit()
        return Output(
            exitCode: proc.terminationStatus,
            stdout: String(data: outData, encoding: .utf8) ?? "",
            stderr: String(data: errData, encoding: .utf8) ?? ""
        )
    }

    public static func check(_ executable: String, _ args: [String], env: [String: String]? = nil) throws -> String {
        let res = try run(executable, args, env: env)
        if res.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                ([executable] + args).joined(separator: " "),
                res.exitCode,
                (res.stderr + " " + res.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return res.stdout
    }
}

public enum OPDSystemProbe {
    public static var supportDirURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_SUPPORT_DIR"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return URL(fileURLWithPath: OPDUpdaterConstants.supportDir)
    }

    public static var publicKeyHex: String {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_PUBKEY_HEX"], ov.count == 64 {
            return ov
        }
        return OPDUpdaterConstants.defaultPublicKeyHex
    }

    public static func readSysctlString(_ name: String) -> String? {
        var size: Int = 0
        if sysctlbyname(name, nil, &size, nil, 0) != 0 || size == 0 { return nil }
        var buf = [CChar](repeating: 0, count: size + 1)
        var got = size
        if sysctlbyname(name, &buf, &got, nil, 0) != 0 { return nil }
        return String(cString: buf)
    }

    public static func readSysctlInt(_ name: String) -> Int32? {
        var val: Int32 = 0
        var sz = MemoryLayout<Int32>.size
        if sysctlbyname(name, &val, &sz, nil, 0) != 0 { return nil }
        return val
    }

    public static func writeSysctlInt(_ name: String, value: Int32) -> Int32 {
        var v = value
        if sysctlbyname(name, nil, nil, &v, MemoryLayout<Int32>.size) != 0 {
            return errno
        }
        return 0
    }

    public static func readBuildInfo() -> OPDBuildInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BUILD_INFO"], !mock.isEmpty {
            return OPDBuildInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.build_info") {
            return OPDBuildInfo.parse(raw)
        }
        return OPDBuildInfo()
    }

    public static func readBootGuardInfo() -> OPDBootGuardInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BOOT_GUARD"], !mock.isEmpty {
            return OPDBootGuardInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.boot_guard") {
            return OPDBootGuardInfo.parse(raw)
        }
        return OPDBootGuardInfo()
    }

    public static func readEfiVersion(bootGuard: OPDBootGuardInfo) -> String {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_EFI_VERSION"], !mock.isEmpty {
            return mock
        }
        let verFile = supportDirURL.appendingPathComponent(OPDUpdaterConstants.efiVersionFileName)
        if let txt = try? String(contentsOf: verFile, encoding: .utf8) {
            let trimmed = txt.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty { return trimmed }
        }
        if bootGuard.sdamOk {
            return "0x3d,0x3e-74ed59f"
        }
        return ""
    }

    /// Walks IORegistry for `Opd2515EspBlockDevice` -> child `IOMedia` -> `BSD Name`.
    /// Never guesses disk numbers.
    public static func findEspBsdDevice() -> String? {
        if let mockImg = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_IMG"], !mockImg.isEmpty {
            return "mock-img:\(mockImg)"
        }
        if let mockDir = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"], !mockDir.isEmpty {
            return "mock-dir:\(mockDir)"
        }
        guard let matching = IOServiceMatching("Opd2515EspBlockDevice") else { return nil }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }

        var iter: io_iterator_t = 0
        guard IORegistryEntryCreateIterator(service, kIOServicePlane, IOOptionBits(kIORegistryIterateRecursively), &iter) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iter) }

        while true {
            let child = IOIteratorNext(iter)
            if child == 0 { break }
            defer { IOObjectRelease(child) }
            if let prop = IORegistryEntryCreateCFProperty(child, "BSD Name" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String,
               !prop.isEmpty {
                return "/dev/\(prop)"
            }
        }
        return nil
    }

    // Serialize CLI writers with daemon requests and launchd respawns. A new
    // updater can start while its predecessor still owns the activation receipt.
    static let mutatingCommands: Set<String> = [
        "stage-next", "update-companions", "commit-pending", "promote-stable", "rollback",
        "init-builder", "reboot",
    ]

    static func lockOperation(_ command: String) throws -> Int32? {
        // Even a status or check request can hold an ESP mount when launchd
        // replaces the server. Keep the exclusive lock through the endpoint handoff.
        let reader = command == "status" || command == "check"
        guard reader || mutatingCommands.contains(command) else { return nil }
        // Unprivileged standalone probes cannot mount a system ESP.
        if (reader || command == "init-builder") && geteuid() != 0 &&
            ProcessInfo.processInfo.environment["OPD_OTA_SUPPORT_DIR"] == nil { return nil }
        try FileManager.default.createDirectory(at: supportDirURL, withIntermediateDirectories: true)
        let path = supportDirURL.appendingPathComponent("mutation.lock").path
        let mode = reader ? O_SHLOCK : O_EXLOCK
        let fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | mode | O_NONBLOCK, 0o600)
        if fd < 0 && errno == EWOULDBLOCK {
            throw OPDUpdaterSysError.stateInvalid("Updater busy. Retry after the current operation.")
        }
        guard fd >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        return fd
    }

    public static func loadState() -> OPDUpdaterPersistentState {
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        guard let data = try? Data(contentsOf: path),
              let st = try? JSONDecoder().decode(OPDUpdaterPersistentState.self, from: data) else {
            return OPDUpdaterPersistentState()
        }
        return st
    }

    public static func saveState(_ state: OPDUpdaterPersistentState) throws {
        try FileManager.default.createDirectory(at: supportDirURL, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try enc.encode(state)
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        let tmp = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName + ".tmp")
        try data.write(to: tmp, options: .atomic)
        _ = try FileManager.default.replaceItemAt(path, withItemAt: tmp)
    }

    public static func isoTimestampNow() -> String {
        let fmt = ISO8601DateFormatter()
        return fmt.string(from: Date())
    }
}

// MARK: - Lease-Gated p17 ESP Mount Session (Real Hardware + Mock FAT32 Image)

public final class OPDEspMountSession {
    public static func withMountedESP<T>(
        writable: Bool,
        leaseSeconds: Int32 = OPDUpdaterConstants.defaultLeaseSeconds,
        _ body: (URL) throws -> T
    ) throws -> T {
        guard let dev = OPDSystemProbe.findEspBsdDevice() else {
            throw OPDUpdaterSysError.espDeviceNotFound
        }

        // Mock directory mode (for fast unit tests)
        if dev.hasPrefix("mock-dir:") {
            let dir = URL(fileURLWithPath: String(dev.dropFirst("mock-dir:".count)))
            return try body(dir)
        }

        // Mock real FAT32 disk image mode (Host Gate C closed-loop test via hdiutil + fsck_msdos -n)
        if dev.hasPrefix("mock-img:") {
            let imgPath = String(dev.dropFirst("mock-img:".count))
            let tmpMnt = FileManager.default.temporaryDirectory
                .appendingPathComponent("opd-esp-mock-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
            defer { try? FileManager.default.removeItem(at: tmpMnt) }

            var attachArgs = ["attach", "-nobrowse", "-noverify", "-mountpoint", tmpMnt.path, imgPath]
            if !writable { attachArgs.insert("-readonly", at: 1) }
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", attachArgs)
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.commandFailed("hdiutil attach", 1, attachOut)
            }

            var bodyErr: Error? = nil
            var result: T? = nil
            do {
                result = try body(tmpMnt)
            } catch {
                bodyErr = error
            }
            sync()
            _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev])

            if writable {
                let verifyAttach = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-nomount", "-noverify", imgPath])
                let vDev = verifyAttach.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
                defer { if vDev.hasPrefix("/dev/disk") { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", vDev]) } }
                let rawDev = vDev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
                let fsck = try OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev])
                if fsck.exitCode != 0 {
                    throw OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
                }
            }
            if let e = bodyErr { throw e }
            return result!
        }

        // Physical OPD2515 p17 unixnu_esp (`Opd2515EspBlockDevice`)
        if writable && geteuid() != 0 {
            throw OPDUpdaterSysError.rootRequired("Writing p17 unixnu_esp requires root esp_rw_lease")
        }

        // Check if macOS fskit / DiskArbitration already mounted `dev` (e.g. /Volumes/UNIXNU_ESP).
        let existingMount: String? = {
            guard let mOut = try? OPDProcessRunner.check("/sbin/mount", []) else { return nil }
            for line in mOut.split(whereSeparator: \.isNewline) {
                let s = String(line)
                if s.hasPrefix(dev + " on "), let paren = s.range(of: " (") {
                    let start = s.index(s.startIndex, offsetBy: (dev + " on ").count)
                    if start < paren.lowerBound {
                        return String(s[start..<paren.lowerBound])
                    }
                }
            }
            return nil
        }()

        if !writable, let mntPath = existingMount {
            return try body(URL(fileURLWithPath: mntPath))
        }
        if writable && existingMount != nil {
            _ = try? OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", "force", dev])
        }

        let tmpMnt = URL(fileURLWithPath: "/private/tmp/opd-esp-\(getpid())-\(UUID().uuidString.prefix(8))")
        try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpMnt) }

        var leaseArmed = false
        if writable {
            let sec = min(max(leaseSeconds, 1), OPDUpdaterConstants.maxLeaseSeconds)
            let rc = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: sec)
            if rc != 0 {
                throw OPDUpdaterSysError.leaseFailed("sysctl kern.opd2515.esp_rw_lease=\(sec) errno=\(rc)")
            }
            leaseArmed = true
            usleep(350_000) // Allow kIOMessageMediaParametersHaveChanged to propagate Writable=Yes to IOMedia
        }

        defer {
            if leaseArmed {
                _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            }
        }

        // macOS 27.3+ mounts FAT32 via FSKit (`diskutil mount`) because legacy msdosfs.kext is codeless.
        var mountArgs = ["mount"]
        if !writable { mountArgs.append("readOnly") }
        mountArgs += ["-mountOptions", "nobrowse", "-mountPoint", tmpMnt.path, dev]
        _ = try OPDProcessRunner.check("/usr/sbin/diskutil", mountArgs)

        var bodyErr: Error? = nil
        var result: T? = nil
        do {
            result = try body(tmpMnt)
        } catch {
            bodyErr = error
        }

        sync()
        var umountErr: Error? = nil
        do {
            let u1 = try OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", dev])
            if u1.exitCode != 0 {
                _ = try OPDProcessRunner.check("/usr/sbin/diskutil", ["unmount", "force", dev])
            }
        } catch {
            umountErr = error
        }

        var fsckErr: Error? = nil
        if writable && umountErr == nil {
            let rawDev = dev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
            if let fsck = try? OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev]), fsck.exitCode != 0 {
                fsckErr = OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
            }
        }

        // Relock immediately before returning
        if leaseArmed {
            _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            leaseArmed = false
        }

        if let e = bodyErr { throw e }
        if let e = umountErr { throw e }
        if let e = fsckErr { throw e }
        return result!
    }
}

// MARK: - GitHub Releases Client (Exclusive Online Source — Zero Mirrors)

public final class OPDGitHubReleaseClient {
    struct GHAsset: Decodable {
        let name: String
        let size: UInt64
        let browserDownloadUrl: String
        enum CodingKeys: String, CodingKey {
            case name, size
            case browserDownloadUrl = "browser_download_url"
        }
    }

    struct GHRelease: Decodable {
        let tagName: String
        let draft: Bool
        let prerelease: Bool
        let publishedAt: String?
        let body: String?
        let assets: [GHAsset]
        enum CodingKeys: String, CodingKey {
            case tagName = "tag_name"
            case draft, prerelease
            case publishedAt = "published_at"
            case body, assets
        }
    }

    private static func tcpProbeLoopback(family: Int32, ip: String, port: Int, timeoutMs: Int32 = 1000) -> Bool {
        let fd = Darwin.socket(family, SOCK_STREAM, 0)
        if fd < 0 { return false }
        defer { Darwin.close(fd) }
        let flags = Darwin.fcntl(fd, F_GETFL, 0)
        if flags >= 0 { _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK) }
        let rc: Int32
        if family == AF_INET6 {
            var addr6 = sockaddr_in6()
            addr6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
            addr6.sin6_family = sa_family_t(AF_INET6)
            addr6.sin6_port = in_port_t(UInt16(port).bigEndian)
            guard inet_pton(AF_INET6, ip, &addr6.sin6_addr) == 1 else { return false }
            rc = withUnsafePointer(to: &addr6) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        } else {
            var addr = sockaddr_in()
            addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            addr.sin_family = sa_family_t(AF_INET)
            addr.sin_port = in_port_t(UInt16(port).bigEndian)
            guard inet_pton(AF_INET, ip, &addr.sin_addr) == 1 else { return false }
            rc = withUnsafePointer(to: &addr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }
        if rc == 0 { return true }
        guard errno == EINPROGRESS else { return false }
        var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
        let pr = Darwin.poll(&pfd, 1, timeoutMs)
        guard pr > 0, (pfd.revents & Int16(POLLOUT)) != 0 else { return false }
        var soErr: Int32 = 0
        var errLen = socklen_t(MemoryLayout<Int32>.size)
        guard Darwin.getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &errLen) == 0 else { return false }
        return soErr == 0
    }

    private static func detectDeadLocalhostProxy() -> String? {
        guard let cfDict = CFNetworkCopySystemProxySettings()?.takeRetainedValue() as? [String: Any] else {
            return nil
        }
        let checks: [(enableKey: String, hostKey: String, portKey: String)] = [
            ("HTTPSEnable", "HTTPSProxy", "HTTPSPort"),
            ("HTTPEnable", "HTTPProxy", "HTTPPort"),
            ("SOCKSEnable", "SOCKSProxy", "SOCKSPort"),
        ]
        var seen = Set<String>()
        for c in checks {
            guard let enabled = cfDict[c.enableKey] as? NSNumber, enabled.intValue != 0,
                  let rawHost = cfDict[c.hostKey] as? String,
                  let portNum = cfDict[c.portKey] as? NSNumber else { continue }
            let host = rawHost.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            let port = portNum.intValue
            guard (host == "127.0.0.1" || host == "localhost" || host == "::1"), port > 0, port <= 65535 else {
                continue
            }
            let key = "\(host):\(port)"
            if seen.contains(key) { continue }
            seen.insert(key)
            let reachable: Bool
            if host == "::1" {
                reachable = tcpProbeLoopback(family: AF_INET6, ip: "::1", port: port)
            } else if host == "127.0.0.1" {
                reachable = tcpProbeLoopback(family: AF_INET, ip: "127.0.0.1", port: port)
            } else {
                reachable = tcpProbeLoopback(family: AF_INET, ip: "127.0.0.1", port: port)
                    || tcpProbeLoopback(family: AF_INET6, ip: "::1", port: port)
            }
            if !reachable {
                return key
            }
        }
        return nil
    }

    private static func formatNetworkError(_ error: Error) -> String {
        let base = error.localizedDescription
        let ns = error as NSError
        if ns.domain == NSURLErrorDomain,
           [NSURLErrorCannotConnectToHost, NSURLErrorNetworkConnectionLost, NSURLErrorTimedOut, NSURLErrorNotConnectedToInternet].contains(ns.code),
           let deadProxy = detectDeadLocalhostProxy() {
            return OPDL10n.s(
                en: "\(base) (Detected inactive system proxy \(deadProxy); turn off the proxy in System Settings or start your proxy app and retry.)",
                zh: "\(base)（检测到系统代理 \(deadProxy) 未运行，请在「系统设置 → 网络 → 代理」关闭代理或启动代理软件后重试。）"
            )
        }
        return base
    }

    public static func fetchBytesSync(url: URL, headers: [String: String] = [:]) throws -> Data {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 30)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")
        for (k, v) in headers { req.setValue(v, forHTTPHeaderField: k) }

        let sem = DispatchSemaphore(value: 0)
        var gotData: Data?
        var gotResp: URLResponse?
        var gotErr: Error?

        URLSession.shared.dataTask(with: req) { d, r, e in
            gotData = d
            gotResp = r
            gotErr = e
            sem.signal()
        }.resume()
        sem.wait()

        if let e = gotErr { throw OPDUpdaterSysError.networkFailed(formatNetworkError(e)) }
        if let http = gotResp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
            var hdrs: [String: String] = [:]
            for (k, v) in http.allHeaderFields {
                hdrs[String(describing: k)] = String(describing: v)
            }
            if let rl = OPDGitHubReleaseHelper.parseRateLimit(
                statusCode: http.statusCode,
                headers: hdrs,
                body: gotData,
                url: url.absoluteString
            ) {
                throw OPDUpdaterSysError.rateLimited(rl)
            }
            throw OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) for \(url.absoluteString)")
        }
        guard let data = gotData else {
            throw OPDUpdaterSysError.networkFailed("Empty response for \(url.absoluteString)")
        }
        return data
    }

    private static func fetchDirectRelease(
        repo: String,
        tag: String
    ) throws -> (tag: String, manifestData: Data, sigData: Data, assetUrls: [String: String]) {
        guard let mUrlStr = OPDGitHubReleaseHelper.directDownloadURL(repo: repo, tag: tag, assetName: "manifest.json"),
              let sUrlStr = OPDGitHubReleaseHelper.directDownloadURL(repo: repo, tag: tag, assetName: "manifest.json.sig"),
              let mURL = URL(string: mUrlStr),
              let sURL = URL(string: sUrlStr) else {
            throw OPDUpdaterSysError.invalidPackage("Invalid release tag '\(tag)' for direct GitHub Release download")
        }
        let mData = try fetchBytesSync(url: mURL)
        let sData = try fetchBytesSync(url: sURL)
        guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("GitHub Release \(tag) manifest.json.sig rejected by embedded Ed25519 public key")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
        let urls = OPDGitHubReleaseHelper.buildDirectAssetURLs(repo: repo, tag: tag, manifest: manifest)
        return (tag, mData, sData, urls)
    }

    private static func resolveLatestStableTagViaWebRedirect(repo: String) -> String? {
        guard let url = URL(string: OPDGitHubReleaseHelper.latestReleaseWebURL(repo: repo)) else {
            return nil
        }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        req.httpMethod = "HEAD"
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")

        let sem = DispatchSemaphore(value: 0)
        var finalURL: URL?
        URLSession.shared.dataTask(with: req) { _, resp, _ in
            finalURL = resp?.url
            sem.signal()
        }.resume()
        sem.wait()

        guard let finalStr = finalURL?.absoluteString else { return nil }
        return OPDGitHubReleaseHelper.parseTagFromReleaseWebURL(finalStr)
    }

    public static func downloadFileSync(
        url: URL,
        to destination: URL,
        expectedSize: UInt64,
        onProgress: ((UInt64, UInt64) -> Void)? = nil
    ) throws {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 300)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")

        let sem = DispatchSemaphore(value: 0)
        var moveErr: Error?
        var netErr: Error?

        let task = URLSession.shared.downloadTask(with: req) { tmpURL, resp, err in
            defer { sem.signal() }
            if let err { netErr = err; return }
            if let http = resp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                netErr = OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) downloading \(url.lastPathComponent)")
                return
            }
            guard let tmpURL else {
                netErr = OPDUpdaterSysError.networkFailed("No temp file for \(url.lastPathComponent)")
                return
            }
            do {
                if FileManager.default.fileExists(atPath: destination.path) {
                    try FileManager.default.removeItem(at: destination)
                }
                try FileManager.default.moveItem(at: tmpURL, to: destination)
            } catch {
                moveErr = error
            }
        }
        let obs = task.progress.observe(\.completedUnitCount) { prog, _ in
            onProgress?(UInt64(max(0, prog.completedUnitCount)), expectedSize > 0 ? expectedSize : UInt64(max(0, prog.totalUnitCount)))
        }
        task.resume()
        sem.wait()
        obs.invalidate()

        if let e = netErr { throw OPDUpdaterSysError.networkFailed(formatNetworkError(e)) }
        if let e = moveErr { throw e }
    }

    public static func fetchRelease(
        channel: OPDOtaChannel,
        exactTag: String? = nil
    ) throws -> (tag: String, manifestData: Data, sigData: Data, assetUrls: [String: String]) {
        let env = ProcessInfo.processInfo.environment
        let customApi = env["OPD_OTA_GITHUB_API"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let useDefaultGitHub = (customApi == nil || customApi!.isEmpty)
        let repo = OPDUpdaterConstants.githubRepo

        // Fast path: when --release <tag> is specified against default GitHub, fetch signed
        // manifest directly from github.com/<repo>/releases/download/<tag>/ without consuming
        // the 60 req/hr anonymous api.github.com REST quota (Issue #86).
        if useDefaultGitHub, let tag = exactTag, OPDGitHubReleaseHelper.isValidReleaseTag(tag) {
            do {
                return try fetchDirectRelease(repo: repo, tag: tag)
            } catch let err as OPDUpdaterSysError {
                if case .signatureInvalid = err { throw err }
                // Fall back to REST API in case assets differ or release metadata needs inspection.
            } catch {
                // Fall back to REST API below.
            }
        }

        let apiBase = useDefaultGitHub ? OPDUpdaterConstants.githubReleasesAPI : customApi!
        guard let listURL = URL(string: apiBase) else {
            throw OPDUpdaterSysError.networkFailed("Invalid GitHub Releases API URL")
        }

        let raw: Data
        do {
            raw = try fetchBytesSync(url: listURL, headers: OPDGitHubReleaseHelper.apiHeaders(env: env))
        } catch let err as OPDUpdaterSysError {
            if case .rateLimited = err, useDefaultGitHub {
                // Fallback for anonymous api.github.com HTTP 403 rate limit on stable channel:
                // resolve /releases/latest web redirect to /releases/tag/<tag> and fetch direct assets.
                if let tag = exactTag, OPDGitHubReleaseHelper.isValidReleaseTag(tag) {
                    if let direct = try? fetchDirectRelease(repo: repo, tag: tag) {
                        return direct
                    }
                } else if channel == .stable,
                          let latestTag = resolveLatestStableTagViaWebRedirect(repo: repo),
                          let direct = try? fetchDirectRelease(repo: repo, tag: latestTag) {
                    return direct
                }
            }
            throw err
        }

        let releases = try JSONDecoder().decode([GHRelease].self, from: raw)

        let chosen: GHRelease?
        if let tag = exactTag, !tag.isEmpty {
            chosen = releases.first(where: { !$0.draft && $0.tagName == tag })
        } else {
            chosen = releases.first(where: { rel in
                if rel.draft { return false }
                if channel == .stable && rel.prerelease { return false }
                let hasManifest = rel.assets.contains(where: { $0.name == "manifest.json" })
                let hasSig = rel.assets.contains(where: { $0.name == "manifest.json.sig" })
                return hasManifest && hasSig
            })
        }

        guard let rel = chosen else {
            throw OPDUpdaterSysError.networkFailed("No signed OTA release found on GitHub Releases for channel \(channel.rawValue)")
        }
        guard let mAsset = rel.assets.first(where: { $0.name == "manifest.json" }),
              let sAsset = rel.assets.first(where: { $0.name == "manifest.json.sig" }),
              let mURL = URL(string: mAsset.browserDownloadUrl),
              let sURL = URL(string: sAsset.browserDownloadUrl) else {
            throw OPDUpdaterSysError.invalidPackage("Release \(rel.tagName) missing manifest.json or manifest.json.sig")
        }

        let mData = try fetchBytesSync(url: mURL)
        let sData = try fetchBytesSync(url: sURL)
        var urls: [String: String] = [:]
        for a in rel.assets { urls[a.name] = a.browserDownloadUrl }
        return (rel.tagName, mData, sData, urls)
    }

    private struct GHCommitPerson: Codable {
        let date: String?
    }
    private struct GHCommitBody: Codable {
        let message: String?
        let committer: GHCommitPerson?
        let author: GHCommitPerson?
    }
    private struct GHCommitResponse: Codable {
        let sha: String
        let commit: GHCommitBody?
    }

    /// Resolve a Git `main` commit (or explicit 40-hex commit SHA) and assemble a compliant
    /// `source_build` manifest pinned to that exact commit, using Git Smart HTTP `info/refs`
    /// fallback if anonymous `api.github.com` is rate-limited.
    public static func fetchGitMain(
        ref: String = OPDGitMainHelper.defaultBranch
    ) throws -> (commit: String, manifest: OPDOtaManifest, assetUrls: [String: String]) {
        let normalizedRef = ref.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard normalizedRef == OPDGitMainHelper.defaultBranch || OPDGitMainHelper.isValidCommitSha(normalizedRef) else {
            throw OPDUpdaterSysError.invalidPackage("Invalid Git main ref '\(ref)' (expected 'main' or 40-hex commit SHA)")
        }
        let env = ProcessInfo.processInfo.environment
        let repo = OPDUpdaterConstants.githubRepo
        let customCommitsAPI = env["OPD_OTA_GIT_MAIN_API"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let customInfoRefs = env["OPD_OTA_GIT_MAIN_INFO_REFS"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let rawBaseOverride = env["OPD_OTA_GIT_MAIN_RAW_BASE"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let archiveBaseOverride = env["OPD_OTA_GIT_MAIN_ARCHIVE_BASE"]?.trimmingCharacters(in: .whitespacesAndNewlines)

        let commitsBase = (customCommitsAPI != nil && !customCommitsAPI!.isEmpty)
            ? (customCommitsAPI!.hasSuffix("/") ? String(customCommitsAPI!.dropLast()) : customCommitsAPI!)
            : OPDUpdaterConstants.githubCommitsAPI

        guard let commitURL = URL(string: "\(commitsBase)/\(normalizedRef)") else {
            throw OPDUpdaterSysError.networkFailed("Invalid GitHub Commits API URL for ref \(normalizedRef)")
        }

        var resolvedSha = ""
        var publishedAt = ""
        var commitMessage = ""

        do {
            let raw = try fetchBytesSync(url: commitURL, headers: OPDGitHubReleaseHelper.apiHeaders(env: env))
            let resp = try JSONDecoder().decode(GHCommitResponse.self, from: raw)
            resolvedSha = resp.sha.lowercased()
            publishedAt = resp.commit?.committer?.date ?? resp.commit?.author?.date ?? ""
            commitMessage = resp.commit?.message ?? ""
        } catch let err as OPDUpdaterSysError {
            if case .rateLimited = err {
                if OPDGitMainHelper.isValidCommitSha(normalizedRef) {
                    resolvedSha = normalizedRef
                } else if normalizedRef == OPDGitMainHelper.defaultBranch {
                    let refsUrlStr = (customInfoRefs != nil && !customInfoRefs!.isEmpty)
                        ? customInfoRefs!
                        : OPDGitMainHelper.infoRefsURL(repo: repo)
                    guard let refsURL = URL(string: refsUrlStr) else { throw err }
                    let refsData = try fetchBytesSync(url: refsURL)
                    guard let parsed = OPDGitMainHelper.parseGitUploadPackRef(refsData, refName: "refs/heads/\(normalizedRef)") else {
                        throw OPDUpdaterSysError.networkFailed("Git info/refs did not advertise refs/heads/\(normalizedRef)")
                    }
                    resolvedSha = parsed
                } else {
                    throw err
                }
            } else {
                throw err
            }
        }

        guard OPDGitMainHelper.isValidCommitSha(resolvedSha) else {
            throw OPDUpdaterSysError.invalidPackage("GitHub returned invalid commit SHA '\(resolvedSha)' for ref \(normalizedRef)")
        }
        if OPDGitMainHelper.isValidCommitSha(normalizedRef) && resolvedSha != normalizedRef {
            throw OPDUpdaterSysError.invalidPackage("GitHub returned commit '\(resolvedSha)' instead of requested '\(normalizedRef)'")
        }

        // Fetch setup_build.sh (for UNIXNU_COMMIT) and releases/SHA256SUMS.txt pinned to this exact commit.
        guard let setupUrlStr = OPDGitMainHelper.rawFileURL(
            repo: repo, commit: resolvedSha, relpath: "scripts/setup_build.sh", baseOverride: rawBaseOverride
        ), let setupURL = URL(string: setupUrlStr),
              let sumsUrlStr = OPDGitMainHelper.rawFileURL(
                  repo: repo, commit: resolvedSha, relpath: "releases/SHA256SUMS.txt", baseOverride: rawBaseOverride
              ), let sumsURL = URL(string: sumsUrlStr) else {
            throw OPDUpdaterSysError.invalidPackage("Failed to construct raw file URLs for commit \(resolvedSha)")
        }

        let setupData = try fetchBytesSync(url: setupURL)
        let sumsData = try fetchBytesSync(url: sumsURL)
        let setupText = String(data: setupData, encoding: .utf8) ?? ""
        let sumsText = String(data: sumsData, encoding: .utf8) ?? ""

        let unixnuCommit = OPDGitMainHelper.parseUnixnuCommit(fromSetupBuild: setupText)
        guard !unixnuCommit.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("scripts/setup_build.sh at \(resolvedSha.prefix(8)) had no valid UNIXNU_COMMIT")
        }
        let checksums = OPDGitMainHelper.parseReleaseChecksums(sumsText)
        guard !checksums.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("releases/SHA256SUMS.txt at \(resolvedSha.prefix(8)) had no valid SHA-256 entries")
        }

        guard let built = OPDGitMainHelper.buildManifest(
            commit: resolvedSha,
            publishedAt: publishedAt,
            commitMessage: commitMessage,
            unixnuCommit: unixnuCommit,
            checksums: checksums,
            repo: repo,
            rawBaseOverride: rawBaseOverride,
            archiveBaseOverride: archiveBaseOverride
        ) else {
            throw OPDUpdaterSysError.invalidPackage("Failed to assemble Git main manifest for \(resolvedSha)")
        }
        guard !built.manifest.components.isEmpty && !built.manifest.companions.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("releases/SHA256SUMS.txt at \(resolvedSha.prefix(8)) is missing required EFI or companion entries")
        }
        return (resolvedSha, built.manifest, built.assetUrls)
    }
}

// MARK: - Local Offline Package Loader (.opdpkg / boot.img / boot.img.zst)

public final class OPDLocalPackage {
    public let source: String // "local_opdpkg" | "local_bootimg"
    public let signatureVerified: Bool
    public let manifest: OPDOtaManifest
    public let workDir: URL
    public let assetLocalURLs: [String: URL]
    private let ownsWorkDir: Bool

    public init(source: String, signatureVerified: Bool, manifest: OPDOtaManifest, workDir: URL, assetLocalURLs: [String: URL], ownsWorkDir: Bool) {
        self.source = source
        self.signatureVerified = signatureVerified
        self.manifest = manifest
        self.workDir = workDir
        self.assetLocalURLs = assetLocalURLs
        self.ownsWorkDir = ownsWorkDir
    }

    deinit {
        if ownsWorkDir {
            try? FileManager.default.removeItem(at: workDir)
        }
    }

    public static func load(from path: String) throws -> OPDLocalPackage {
        let url = URL(fileURLWithPath: path)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
            throw OPDUpdaterSysError.invalidPackage("File not found: \(path)")
        }

        if isDir.boolValue {
            return try loadOpdpkgDirectory(url, ownsWorkDir: false)
        }

        let lower = url.lastPathComponent.lowercased()
        if lower.hasSuffix(".opdpkg") || lower.hasSuffix(".tar.gz") || lower.hasSuffix(".tgz") || lower.hasSuffix(".tar") {
            let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-opdpkg-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
            do {
                _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", url.path, "-C", td.path])
                return try loadOpdpkgDirectory(td, ownsWorkDir: true)
            } catch {
                try? FileManager.default.removeItem(at: td)
                throw error
            }
        }

        if lower.hasSuffix(".img.zst") || lower.hasSuffix(".zst") || lower.hasSuffix(".img") {
            return try loadLocalBootImage(url)
        }

        throw OPDUpdaterSysError.invalidPackage("Unsupported local package extension: \(url.lastPathComponent) (expected .opdpkg, boot.img, or boot.img.zst)")
    }

    private static func loadOpdpkgDirectory(_ dir: URL, ownsWorkDir: Bool) throws -> OPDLocalPackage {
        let manifestURL = dir.appendingPathComponent("manifest.json")
        let sigURL = dir.appendingPathComponent("manifest.json.sig")
        guard let mData = try? Data(contentsOf: manifestURL),
              let sData = try? Data(contentsOf: sigURL) else {
            throw OPDUpdaterSysError.invalidPackage("Offline .opdpkg missing manifest.json or manifest.json.sig")
        }
        guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("Offline .opdpkg signature rejected")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
        var map: [String: URL] = [:]
        for c in manifest.components {
            let p = dir.appendingPathComponent(c.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[c.assetName] = p }
        }
        if let source = manifest.sourceBuild {
            map[source.sourceTarballAsset] = dir.appendingPathComponent(source.sourceTarballAsset)
        }
        for app in manifest.companions {
            let p = dir.appendingPathComponent(app.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[app.assetName] = p }
        }
        return OPDLocalPackage(source: "local_opdpkg", signatureVerified: true, manifest: manifest, workDir: dir, assetLocalURLs: map, ownsWorkDir: ownsWorkDir)
    }

    private static func loadLocalBootImage(_ url: URL) throws -> OPDLocalPackage {
        let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-bootimg-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
        do {
            let rawBootImg: URL
            if url.lastPathComponent.lowercased().hasSuffix(".zst") {
                let zstdBin = try OPDLocalBuilderBridge.findOrBootstrapZstd(for: url.lastPathComponent)
                rawBootImg = td.appendingPathComponent("boot.img")
                _ = try OPDProcessRunner.check(zstdBin, ["-d", "-f", url.path, "-o", rawBootImg.path])
            } else {
                rawBootImg = url
            }

            // Parse Android Boot Image Header v0 ("ANDROID!")
            let fh = try FileHandle(forReadingFrom: rawBootImg)
            defer { try? fh.close() }
            let hdr = try fh.read(upToCount: 4096) ?? Data()
            guard hdr.count >= 4096, String(data: hdr[0..<8], encoding: .ascii) == "ANDROID!" else {
                throw OPDUpdaterSysError.invalidPackage("Not a valid Android boot image (missing ANDROID! magic)")
            }
            func le32(_ off: Int) -> UInt32 {
                UInt32(hdr[off]) | (UInt32(hdr[off + 1]) << 8) | (UInt32(hdr[off + 2]) << 16) | (UInt32(hdr[off + 3]) << 24)
            }
            let kernelSize = UInt64(le32(8))
            let ramdiskSize = UInt64(le32(16))
            let pageSize = UInt64(le32(36))
            let hdrVer = le32(40)
            guard hdrVer == 0, pageSize == 2048 || pageSize == 4096, ramdiskSize > 0 else {
                throw OPDUpdaterSysError.invalidPackage("Unsupported Android boot header v\(hdrVer) page=\(pageSize)")
            }
            let alignedKernel = ((kernelSize + pageSize - 1) / pageSize) * pageSize
            let ramdiskOff = pageSize + alignedKernel
            try fh.seek(toOffset: ramdiskOff)
            let ramdiskData = try fh.read(upToCount: Int(ramdiskSize)) ?? Data()
            guard UInt64(ramdiskData.count) == ramdiskSize else {
                throw OPDUpdaterSysError.invalidPackage("Truncated boot image payload ramdisk")
            }

            let ramdiskURL = td.appendingPathComponent("payload.fat32.img")
            try ramdiskData.write(to: ramdiskURL)

            let mnt = td.appendingPathComponent("mnt")
            try FileManager.default.createDirectory(at: mnt, withIntermediateDirectories: true)
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-readonly", "-nobrowse", "-noverify", "-mountpoint", mnt.path, ramdiskURL.path])
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.invalidPackage("Failed to attach FAT32 ramdisk from boot image")
            }
            defer { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev]) }

            let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
            let tomlText = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(tomlText)
            let newArgs = parsed.entryArgs.values.first ?? ""
            guard !newArgs.isEmpty else {
                throw OPDUpdaterSysError.invalidPackage("Embedded unixnu.toml missing XNU kernel args")
            }

            let files: [(id: String, src: String, nextRel: String, stableRel: String)] = [
                ("kernel.macho", "EFI/UniXNU/Payloads/kernel.macho", "Payloads/kernel-next.macho", "Payloads/kernel-stable.macho"),
                ("kernel.macho.adt", "EFI/UniXNU/Payloads/kernel.macho.adt", "Payloads/kernel-next.macho.adt", "Payloads/kernel-stable.macho.adt"),
                ("kernel.macho.vroot", "EFI/UniXNU/Payloads/kernel.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot"),
                ("kernel.macho.trustcache", "EFI/UniXNU/Payloads/kernel.macho.trustcache", "Payloads/kernel-next.macho.trustcache", "Payloads/kernel-stable.macho.trustcache"),
                ("kernel.macho.gpuaddon", "EFI/UniXNU/Payloads/kernel.macho.gpuaddon", "Payloads/kernel-next.macho.gpuaddon", "Payloads/kernel-stable.macho.gpuaddon"),
            ]
            var comps: [OPDOtaComponent] = []
            var localMap: [String: URL] = [:]
            for f in files {
                let srcURL = mnt.appendingPathComponent(f.src)
                let dstURL = td.appendingPathComponent(f.id)
                try FileManager.default.copyItem(at: srcURL, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: f.id, espRelpath: f.nextRel, stableRelpath: f.stableRel, assetName: f.id, size: sz, sha256: digest, required: true))
                localMap[f.id] = dstURL
            }
            let dbSrc = mnt.appendingPathComponent("EFI/UniXNU/Drivers/DarwinBoot.efi")
            if FileManager.default.fileExists(atPath: dbSrc.path) {
                let dstURL = td.appendingPathComponent("DarwinBoot.efi")
                try FileManager.default.copyItem(at: dbSrc, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: "DarwinBoot.efi", espRelpath: "Drivers/DarwinBoot.efi", stableRelpath: "Drivers/DarwinBoot.efi", assetName: "DarwinBoot.efi", size: sz, sha256: digest, required: false))
                localMap["DarwinBoot.efi"] = dstURL
            }

            let manifest = OPDOtaManifest(
                schemaVersion: 1,
                release: "local-\(url.deletingPathExtension().lastPathComponent)",
                channel: "local",
                publishedAt: OPDSystemProbe.isoTimestampNow(),
                gitSha: "",
                abiEpoch: OPDUpdaterConstants.currentAbiEpoch,
                breakingLevel: "none",
                minUpdaterVersion: "1.0.0",
                minEfiVersion: "",
                requiredRootVrootSha256: "",
                requiredFirmware: [],
                kernelArgs: newArgs,
                changelogMd: OPDL10n.s(en: "Local offline image import: \(url.lastPathComponent) (Ed25519 online manifest signature is not attached, please confirm the source is trustworthy)", zh: "本地离线镜像导入：\(url.lastPathComponent)（未附带 Ed25519 在线清单签名，请确认来源可信）"),
                components: comps,
                companions: []
            )
            return OPDLocalPackage(source: "local_bootimg", signatureVerified: false, manifest: manifest, workDir: td, assetLocalURLs: localMap, ownsWorkDir: true)
        } catch {
            try? FileManager.default.removeItem(at: td)
            throw error
        }
    }
}

// MARK: - Core Engine Actions (`status`, `check`, `stage-next`, `commit-pending`, `promote-stable`, `rollback`, `update-companions`)

// MARK: - Self-Hosted Compliant Local Builder Bridge (`ota_local_build.py`)

public enum OPDLocalBuilderBridge {
    private struct BuiltComponentJSON: Codable {
        let id: String
        let esp_relpath: String
        let stable_relpath: String
        let local_path: String
        let size: UInt64
        let sha256: String
        let required: Bool
    }

    private struct BuildResultJSON: Codable {
        let ok: Bool
        let kernel_args: String
        let components: [BuiltComponentJSON]
    }

    private struct CheckResultJSON: Codable {
        let ready: Bool
        let detail: String?
        let remediation: String?
    }

    public static var workspaceURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_ROOT"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return OPDSystemProbe.supportDirURL.appendingPathComponent("builder")
    }

    public static func findOrBootstrapZstd(for archiveName: String) throws -> String {
        let fm = FileManager.default
        let wsURL = workspaceURL
        func scan() -> String? {
            var candidates: [String] = [
                wsURL.appendingPathComponent("work/toolchain/bin/zstd").path,
                wsURL.appendingPathComponent("toolchain/bin/zstd").path,
                "/Library/Application Support/OPDUpdater/builder/toolchain/bin/zstd",
                "/opt/homebrew/bin/zstd",
                "/usr/local/bin/zstd",
                "/usr/bin/zstd",
            ]
            let rawPath = ProcessInfo.processInfo.environment["PATH"]
            for dir in (rawPath ?? "").split(separator: ":").map(String.init) where dir.hasPrefix("/") {
                candidates.append(URL(fileURLWithPath: dir).appendingPathComponent("zstd").path)
            }
            return candidates.first(where: { path in
                var isDir: ObjCBool = false
                return fm.fileExists(atPath: path, isDirectory: &isDir) && !isDir.boolValue && fm.isExecutableFile(atPath: path)
            })
        }
        if let found = scan() { return found }

        // On a fresh macOS tablet without Homebrew (real hardware, non-mocked), auto-bootstrap
        // pinned open-source zstd 1.6.0 via ota_toolchain.py so `--oss-only` works out of the box.
        var bootstrapDetail = ""
        let isMocked = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] != nil
            || ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_IMG"] != nil
        if !isMocked {
            do {
                try ensureCommandLineToolsIfNeeded(workspace: wsURL, onProgress: nil)
                var helperCandidates: [String] = []
                if let builderPath = builderScriptPath() {
                    helperCandidates.append(
                        URL(fileURLWithPath: builderPath)
                            .deletingLastPathComponent()
                            .appendingPathComponent("ota_toolchain.py")
                            .path
                    )
                }
                helperCandidates.append(contentsOf: [
                    "/Library/Application Support/org.unixnu.OPDUpdater/ota_toolchain.py",
                    "/Applications/OPDTouchControl.app/Contents/Resources/ota/ota_toolchain.py",
                ])
                if let helper = helperCandidates.first(where: { fm.fileExists(atPath: $0) }) {
                    let res = try OPDProcessRunner.run(
                        preferredPythonPath(),
                        ["-B", helper, "ensure-zstd", "--workspace", wsURL.path]
                    )
                    if res.exitCode == 0, let found = scan() {
                        return found
                    }
                    let msg = (res.stderr.isEmpty ? res.stdout : res.stderr).trimmingCharacters(in: .whitespacesAndNewlines)
                    bootstrapDetail = " (auto-bootstrap exit \(res.exitCode): \(msg.prefix(240)))"
                }
            } catch {
                bootstrapDetail = " (auto-bootstrap error: \(error.localizedDescription))"
            }
        }
        throw OPDUpdaterSysError.invalidPackage("Extracting \(archiveName) requires zstd (install via `brew install zstd` or run `opd-updater init-builder`)\(bootstrapDetail)")
    }

    public static func builderScriptPath() -> String? {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_SCRIPT"],
           !ov.isEmpty, FileManager.default.fileExists(atPath: ov) {
            return ov
        }
        let exeDir = URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent()
        let candidates = [
            exeDir.appendingPathComponent("../Resources/ota/ota_local_build.py").standardizedFileURL.path,
            exeDir.appendingPathComponent("ota_local_build.py").path,
            "/Applications/OPDTouchControl.app/Contents/Resources/ota/ota_local_build.py",
            "/Library/Application Support/org.unixnu.OPDUpdater/ota_local_build.py",
            "/usr/local/share/opd-updater/ota_local_build.py",
        ]
        for c in candidates {
            if FileManager.default.fileExists(atPath: c) { return c }
        }
        return nil
    }

    public static func preferredPythonPath(workspace: URL = workspaceURL) -> String {
        let fm = FileManager.default
        let candidates = [
            workspace.appendingPathComponent("toolchain/python/bin/python3").path,
            workspace.appendingPathComponent("work/toolchain/python/bin/python3").path,
            "/opt/homebrew/opt/python@3.12/libexec/bin/python3",
            "/opt/homebrew/opt/python@3.13/libexec/bin/python3",
            "/opt/homebrew/opt/python@3.11/libexec/bin/python3",
            "/opt/homebrew/bin/python3.12",
            "/opt/homebrew/bin/python3.13",
            "/usr/local/bin/python3.12",
            "/usr/bin/python3",
        ]
        for c in candidates {
            if fm.isExecutableFile(atPath: c) { return c }
        }
        return "/usr/bin/python3"
    }

    /// Ensure real Apple Command Line Tools (and non-stub `/usr/bin/python3`) exist before
    /// spawning Python helpers on a fresh macOS tablet that has neither Homebrew nor CLT yet.
    public static func ensureCommandLineToolsIfNeeded(
        workspace: URL = workspaceURL,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) throws {
        if ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] != nil
            || ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_IMG"] != nil { return }
        let fm = FileManager.default
        if fm.isExecutableFile(atPath: "/Library/Developer/CommandLineTools/usr/bin/clang") { return }
        if let devDir = try? OPDProcessRunner.run("/usr/bin/xcode-select", ["-p"]),
           devDir.exitCode == 0 {
            let base = devDir.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
            if !base.isEmpty && (
                fm.isExecutableFile(atPath: base + "/usr/bin/clang") ||
                fm.isExecutableFile(atPath: base + "/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang")
            ) {
                return
            }
        }
        // Without CLT/Xcode, `/usr/bin/python3` is an xcrun stub that exits 1 before line 1 of Python.
        if geteuid() != 0 {
            throw OPDUpdaterSysError.stateInvalid(
                OPDL10n.s(
                    en: "Apple Command Line Tools are not installed. Run `xcode-select --install` or initialize via opd-updaterd.",
                    zh: "未安装 Apple Command Line Tools，请在终端运行 `xcode-select --install` 或通过后台服务 opd-updaterd 自动安装。"
                )
            )
        }
        onProgress?(OPDProgressEvent(
            stage: "init_builder",
            message: OPDL10n.s(
                en: "Command Line Tools not found; installing automatically via Apple Software Update…",
                zh: "检测到未安装 Command Line Tools，正在通过 Apple 官方服务自动安装…"
            ),
            fraction: 0.02
        ))
        let sentinel = "/tmp/.com.apple.dt.CommandLineTools.installondemand.in-progress"
        let fd = Darwin.open(sentinel, O_WRONLY | O_CREAT | O_NOFOLLOW, 0o644)
        guard fd >= 0 else {
            throw OPDUpdaterSysError.stateInvalid("Failed to create CLT softwareupdate sentinel (errno=\(errno))")
        }
        Darwin.close(fd)
        defer { _ = Darwin.unlink(sentinel) }

        let listOut = try OPDProcessRunner.run("/usr/sbin/softwareupdate", ["-l"])
        let combined = listOut.stdout + "\n" + listOut.stderr
        guard let label = OPDGitMainHelper.parseSoftwareUpdateCLILabel(combined) else {
            throw OPDUpdaterSysError.stateInvalid(
                OPDL10n.s(
                    en: "No Command Line Tools package found via softwareupdate; please run `xcode-select --install`.",
                    zh: "未在 Apple softwareupdate 列表中找到 Command Line Tools，请先在终端运行 `xcode-select --install`。"
                )
            )
        }
        let inst = try OPDProcessRunner.run("/usr/sbin/softwareupdate", ["-i", label, "--verbose"])
        if inst.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                "softwareupdate -i \(label)",
                inst.exitCode,
                (inst.stderr + " " + inst.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
    }

    public static func checkBuilder(_ sb: OPDOtaSourceBuild) -> OPDLocalBuilderCheck {
        guard let script = builderScriptPath() else {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: OPDL10n.s(en: "Native build helper script ota_local_build.py not found", zh: "未找到本机构建辅助脚本 ota_local_build.py"),
                remediation: OPDL10n.s(en: "Please upgrade the new version of OPDTouchControl.app (built-in ota_local_build.py) or set OPD_OTA_BUILDER_SCRIPT first.", zh: "请先升级新版 OPDTouchControl.app（内置 ota_local_build.py）或设置 OPD_OTA_BUILDER_SCRIPT。")
            )
        }
        do {
            let out = try OPDProcessRunner.run(
                preferredPythonPath(),
                ["-B", script, "check", "--workspace", workspaceURL.path, "--json"]
            )
            if let data = out.stdout.data(using: .utf8),
               let parsed = try? JSONDecoder().decode(CheckResultJSON.self, from: data) {
                return OPDLocalBuilderCheck(
                    ready: parsed.ready,
                    detail: parsed.detail ?? "",
                    remediation: parsed.remediation ?? ""
                )
            }
            return OPDLocalBuilderCheck(
                ready: out.exitCode == 0,
                detail: (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines),
                remediation: OPDL10n.s(en: "Click 'Initialize Local Build Environment' or run `sudo opd-updater init-builder`.", zh: "点击「一键初始化本机构建环境」或在终端运行 `sudo opd-updater init-builder`。")
            )
        } catch {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: error.localizedDescription,
                remediation: OPDL10n.s(en: "Please confirm that python3 and Xcode CLT are installed on this machine.", zh: "请确认本机已安装 python3 与 Xcode CLT。")
            )
        }
    }

    public static func initBuilder(
        workspace: String? = nil,
        repoDir: String? = nil,
        fwDir: String? = nil,
        espDir: String? = nil,
        runtimeDir: String? = nil,
        skipClone: Bool = false,
        skipKernelCache: Bool = false,
        skipToolchain: Bool = false,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) throws -> String {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found")
        }
        let wsURL = workspace.map { URL(fileURLWithPath: $0) } ?? workspaceURL
        if !skipToolchain {
            try ensureCommandLineToolsIfNeeded(workspace: wsURL, onProgress: onProgress)
        }
        var args = ["-B", script, "init", "--workspace", wsURL.path, "--json"]
        if let repoDir, !repoDir.isEmpty { args += ["--repo-dir", repoDir] }
        if let fwDir, !fwDir.isEmpty { args += ["--fw-dir", fwDir] }
        if let espDir, !espDir.isEmpty { args += ["--esp-dir", espDir] }
        if let runtimeDir, !runtimeDir.isEmpty { args += ["--runtime-dir", runtimeDir] }
        if skipClone { args.append("--skip-clone") }
        if skipKernelCache { args.append("--skip-kernelcache") }
        if skipToolchain { args.append("--skip-toolchain") }

        guard let onProgress else {
            let out = try OPDProcessRunner.run(preferredPythonPath(workspace: wsURL), args)
            if out.exitCode != 0 {
                throw OPDUpdaterSysError.commandFailed(
                    "ota_local_build.py init",
                    out.exitCode,
                    (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
                )
            }
            return out.stdout
        }

        args.append("--progress-ndjson")
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: preferredPythonPath(workspace: wsURL))
        proc.arguments = args
        let outPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = outPipe
        try proc.run()

        let decoder = JSONDecoder()
        var lineBuf = Data()
        var lastJSONLine = ""
        var diagnostics = Data()
        let fh = outPipe.fileHandleForReading
        while true {
            let chunk = try fh.read(upToCount: 4096) ?? Data()
            if chunk.isEmpty { break }
            diagnostics.append(chunk)
            diagnostics = diagnostics.suffix(8192)
            lineBuf.append(chunk)
            while let nl = lineBuf.firstIndex(of: UInt8(ascii: "\n")) {
                let line = Data(lineBuf[..<nl])
                lineBuf.removeSubrange(...nl)
                if let ev = try? decoder.decode(OPDProgressEvent.self, from: line), ev.type == "progress" {
                    onProgress(ev)
                } else if let s = String(data: line, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
                          s.hasPrefix("{") {
                    lastJSONLine = s
                }
            }
        }
        if !lineBuf.isEmpty,
           let s = String(data: lineBuf, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
           s.hasPrefix("{") {
            lastJSONLine = s
        }
        proc.waitUntilExit()
        if proc.terminationStatus != 0 {
            let errStr = String(decoding: diagnostics, as: UTF8.self)
            throw OPDUpdaterSysError.commandFailed(
                "ota_local_build.py init",
                proc.terminationStatus,
                errStr.trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return lastJSONLine.isEmpty ? "{\"ready\":true}" : lastJSONLine
    }

    public static func buildFromSourceTarball(
        tarballURL: URL,
        cameraKit: URL? = nil,
        unixnuCommit: String,
        release: String = "",
        gitSha: String = "",
        outDir: URL,
        onProgress: ((OPDProgressEvent) -> Void)?
    ) throws -> (kernelArgs: String, components: [OPDOtaComponent], localURLs: [String: URL]) {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found for source_build OTA")
        }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: preferredPythonPath())
        var args = [
            "-B", script, "build",
            "--source-tarball", tarballURL.path,
            "--workspace", workspaceURL.path,
            "--out-dir", outDir.path,
            "--progress-ndjson",
        ]
        if !unixnuCommit.isEmpty {
            args += ["--unixnu-commit", unixnuCommit]
        }
        if !release.isEmpty {
            args += ["--release", release]
        }
        if !gitSha.isEmpty {
            args += ["--git-sha", gitSha]
        }
        if let cameraKit {
            args += ["--camera-kit", cameraKit.path]
        }
        proc.arguments = args
        let outPipe = Pipe()
        // Cargo and Mesa can fill stderr while stdout is still being drained.
        proc.standardOutput = outPipe
        proc.standardError = outPipe
        try proc.run()

        let decoder = JSONDecoder()
        var lineBuf = Data()
        var diagnostics = Data()
        let fh = outPipe.fileHandleForReading
        while true {
            let chunk = try fh.read(upToCount: 4096) ?? Data()
            if chunk.isEmpty { break }
            diagnostics.append(chunk)
            diagnostics = diagnostics.suffix(8192)
            lineBuf.append(chunk)
            while let nl = lineBuf.firstIndex(of: UInt8(ascii: "\n")) {
                let line = Data(lineBuf[..<nl])
                lineBuf.removeSubrange(...nl)
                if let ev = try? decoder.decode(OPDProgressEvent.self, from: line), ev.type == "progress" {
                    onProgress?(ev)
                }
            }
        }
        proc.waitUntilExit()
        if proc.terminationStatus != 0 {
            let errStr = String(decoding: diagnostics, as: UTF8.self)
            throw OPDUpdaterSysError.commandFailed("ota_local_build.py build", proc.terminationStatus, errStr.trimmingCharacters(in: .whitespacesAndNewlines))
        }

        let resPath = outDir.appendingPathComponent("local-build-result.json")
        let resData = try Data(contentsOf: resPath)
        let parsed = try JSONDecoder().decode(BuildResultJSON.self, from: resData)
        guard parsed.ok, !parsed.components.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("Local source build produced no kernel payload components")
        }

        var comps: [OPDOtaComponent] = []
        var urls: [String: URL] = [:]
        for c in parsed.components {
            let assetKey = "local-built-\(c.id)"
            comps.append(OPDOtaComponent(
                id: c.id,
                espRelpath: c.esp_relpath,
                stableRelpath: c.stable_relpath,
                assetName: assetKey,
                size: c.size,
                sha256: c.sha256,
                required: c.required
            ))
            urls[assetKey] = URL(fileURLWithPath: c.local_path)
        }
        return (parsed.kernel_args, comps, urls)
    }
}

public final class OPDUpdaterEngine {
    public static func computeInstalledEspHashes(espRoot: URL) -> [String: String] {
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let rels = [
            "Payloads/kernel-stable.macho",
            "Payloads/kernel-stable.macho.adt",
            "Payloads/kernel-stable.macho.vroot",
            "Payloads/kernel-stable.macho.trustcache",
            "Payloads/kernel-stable.macho.gpuaddon",
            "Payloads/kernel-next.macho",
            "Payloads/kernel-next.macho.adt",
            "Payloads/kernel-next.macho.vroot",
            "Payloads/kernel-next.macho.trustcache",
            "Payloads/kernel-next.macho.gpuaddon",
            "UniXNU.efi",
            "Drivers/DarwinBoot.efi",
        ]
        var out: [String: String] = [:]
        for rel in rels {
            let p = base.appendingPathComponent(rel)
            if FileManager.default.fileExists(atPath: p.path),
               let h = try? OPDOtaCrypto.sha256Hex(fileURL: p) {
                out[rel] = h
            }
        }
        return out
    }

    public static func status(daemonReachable: Bool = false) -> OPDUpdaterStatus {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        let efiVer = OPDSystemProbe.readEfiVersion(bootGuard: bootGuard)
        let state = OPDSystemProbe.loadState()
        let espDev = OPDSystemProbe.findEspBsdDevice() ?? ""

        var defaultEntry = ""
        var fallbackEntry = ""
        var maxFailures = 0
        var hashes: [String: String] = [:]

        if !espDev.isEmpty {
            _ = try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
                let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
                if let txt = try? String(contentsOf: tomlURL, encoding: .utf8) {
                    let parsed = OPDUnixnuToml.parse(txt)
                    defaultEntry = parsed.defaultEntry
                    fallbackEntry = parsed.fallbackEntry
                    maxFailures = parsed.maxFailures
                }
                hashes = computeInstalledEspHashes(espRoot: mnt)
            }
        }

        let currentSlot: String
        if buildInfo.boot != "esp" {
            currentSlot = "ramdisk"
        } else if bootGuard.slot == "next" || bootGuard.slot == "stable" {
            currentSlot = bootGuard.slot
        } else if defaultEntry == "macos-next" {
            currentSlot = "next"
        } else if defaultEntry == "macos-stable" {
            currentSlot = "stable"
        } else {
            currentSlot = "unknown"
        }

        let canPromote = (buildInfo.boot == "esp" && currentSlot == "next" && bootGuard.confirmed && !bootGuard.tripped && state.pendingCommit == nil)

        return OPDUpdaterStatus(
            updaterVersion: OPDUpdaterConstants.updaterVersion,
            daemonReachable: daemonReachable,
            buildInfo: buildInfo,
            bootGuard: bootGuard,
            efiVersion: efiVer,
            currentSlot: currentSlot,
            defaultEntry: defaultEntry,
            fallbackEntry: fallbackEntry,
            maxFailures: maxFailures,
            espDevice: espDev,
            canPromoteStable: canPromote,
            pendingCommit: state.pendingCommit,
            lastRollback: state.lastRollback,
            installedComponentSha256: hashes
        )
    }

    private static func verifyFirmware(_ req: OPDOtaFirmwareRequirement) -> (Bool, Bool) {
        let url = URL(fileURLWithPath: req.path)
        guard FileManager.default.fileExists(atPath: url.path) else {
            return (false, false)
        }
        if req.sha256.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return (true, true)
        }
        guard let actual = try? OPDOtaCrypto.sha256Hex(fileURL: url) else {
            return (true, false)
        }
        return (true, actual.lowercased() == req.sha256.lowercased())
    }

    public static func resolveLocalVrootContentSha256(
        buildInfo: OPDBuildInfo,
        currentSlot: String,
        espRoot: URL
    ) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        // Fallback for older kernels (e.g. v0.5.0/v0.5.1) that only emit `vroot=<bundle_sha256>`:
        // read the ESP `.vroot` bundle whose full SHA-256 matches `buildInfo.vroot` so an
        // unrelated/unauthenticated file on ESP can never spoof the running kernel's policy.
        let liveVroot = buildInfo.vroot.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard liveVroot.count == 64, OPDOtaCrypto.hexToData(liveVroot) != nil else {
            return nil
        }
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let candidates: [String] = (currentSlot == "next")
            ? ["Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot", "Payloads/kernel.macho.vroot"]
            : ["Payloads/kernel-stable.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel.macho.vroot"]
        for rel in candidates {
            let url = base.appendingPathComponent(rel)
            guard FileManager.default.fileExists(atPath: url.path),
                  let data = try? Data(contentsOf: url) else {
                continue
            }
            if OPDOtaCrypto.sha256Hex(data: data).lowercased() == liveVroot {
                return OPDVrootBundle.contentSha256Hex(bundleData: data)
            }
        }
        return nil
    }

    public static func resolveLiveRootContentSha256(buildInfo: OPDBuildInfo, currentSlot: String) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        guard OPDSystemProbe.findEspBsdDevice() != nil else { return nil }
        return try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
            resolveLocalVrootContentSha256(buildInfo: buildInfo, currentSlot: currentSlot, espRoot: mnt)
        }
    }

    public static func check(channel: OPDOtaChannel, localPath: String? = nil, exactTag: String? = nil, ossOnly: Bool = false) throws -> OPDCheckResult {
        let st = status()
        let state = OPDSystemProbe.loadState()
        let rootContentProvider: () -> String? = {
            resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
        }

        if let lp = localPath, !lp.isEmpty {
            let pkg = try OPDLocalPackage.load(from: lp)
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: rootContentProvider
            )
            let diff = OPDDiffPlanner.plan(
                manifest: pkg.manifest,
                installedEspHashes: st.installedComponentSha256,
                installedCompanionHashes: state.installedCompanionSha256
            )
            return OPDCheckResult(
                source: pkg.source,
                releaseTag: pkg.manifest.release,
                signatureVerified: pkg.signatureVerified,
                updateAvailable: true,
                canInstall: blockers.isEmpty,
                manifest: pkg.manifest,
                blockers: blockers,
                diffPlan: diff
            )
        }

        if channel == .prerelease, let gitRef = OPDGitMainHelper.normalizeGitMainRef(exactTag) {
            let fetched = try OPDGitHubReleaseClient.fetchGitMain(ref: gitRef)
            let manifest = fetched.manifest
            let blockers = OPDBreakingGate.evaluate(
                manifest: manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                builderVerifier: OPDLocalBuilderBridge.checkBuilder,
                ossOnly: ossOnly,
                rootContentDigestProvider: rootContentProvider
            )
            let includeComps = !ossOnly || (st.buildInfo.boot == "esp" && st.buildInfo.espFound)
            let diff = OPDDiffPlanner.plan(
                manifest: manifest,
                installedEspHashes: st.installedComponentSha256,
                installedCompanionHashes: state.installedCompanionSha256,
                ossOnly: ossOnly,
                includeComponents: includeComps
            )
            return OPDCheckResult(
                source: OPDGitMainHelper.sourceKind,
                releaseTag: fetched.commit,
                signatureVerified: false,
                updateAvailable: manifest.hasUpdate(
                    for: st.buildInfo, diff: diff, installedCompanionHashes: state.installedCompanionSha256
                ),
                canInstall: blockers.isEmpty,
                manifest: manifest,
                blockers: blockers,
                diffPlan: diff,
                assetUrls: fetched.assetUrls
            )
        }

        let fetched = try OPDGitHubReleaseClient.fetchRelease(channel: channel, exactTag: exactTag)
        guard OPDOtaCrypto.verifyEd25519(manifestData: fetched.manifestData, signatureData: fetched.sigData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("GitHub Release \(fetched.tag) manifest.json.sig rejected by embedded Ed25519 public key")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: fetched.manifestData)
        let blockers = OPDBreakingGate.evaluate(
            manifest: manifest,
            buildInfo: st.buildInfo,
            efiVersion: st.efiVersion,
            firmwareVerifier: verifyFirmware,
            builderVerifier: OPDLocalBuilderBridge.checkBuilder,
            ossOnly: ossOnly,
            rootContentDigestProvider: rootContentProvider
        )
        let includeComps = !ossOnly || (st.buildInfo.boot == "esp" && st.buildInfo.espFound)
        let diff = OPDDiffPlanner.plan(
            manifest: manifest,
            installedEspHashes: st.installedComponentSha256,
            installedCompanionHashes: state.installedCompanionSha256,
            ossOnly: ossOnly,
            includeComponents: includeComps
        )
        return OPDCheckResult(
            source: "github_releases",
            releaseTag: fetched.tag,
            signatureVerified: true,
            updateAvailable: manifest.hasUpdate(
                for: st.buildInfo, diff: diff, installedCompanionHashes: state.installedCompanionSha256
            ),
            canInstall: blockers.isEmpty,
            manifest: manifest,
            blockers: blockers,
            diffPlan: diff,
            assetUrls: fetched.assetUrls
        )
    }

    private static func copyAtomicVerified(from src: URL, to dst: URL, expectedSha: String) throws {
        let dir = dst.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let tmp = dir.appendingPathComponent(".\(dst.lastPathComponent).ota-tmp")
        if FileManager.default.fileExists(atPath: tmp.path) {
            try FileManager.default.removeItem(at: tmp)
        }
        try FileManager.default.copyItem(at: src, to: tmp)
        let writtenSha = try OPDOtaCrypto.sha256Hex(fileURL: tmp)
        guard writtenSha.lowercased() == expectedSha.lowercased() else {
            try? FileManager.default.removeItem(at: tmp)
            throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: expectedSha, actual: writtenSha)
        }
        if FileManager.default.fileExists(atPath: dst.path) {
            try FileManager.default.removeItem(at: dst)
        }
        try FileManager.default.moveItem(at: tmp, to: dst)
    }

    private static func repairState(for manifest: OPDOtaManifest) throws -> OPDUpdaterPersistentState {
        let url = OPDSystemProbe.supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        // Never fall back to an empty state on a malformed or unreadable receipt.
        let state = try JSONDecoder().decode(OPDUpdaterPersistentState.self, from: Data(contentsOf: url))
        guard state.pendingCommit == nil,
              state.lastCommittedRelease.map({ $0 == manifest.release }) ?? true,
              state.lastCommittedGitSha.map({ $0.lowercased() == manifest.gitSha.lowercased() }) ?? true,
              manifest.companions.allSatisfy({ app in
                  guard let hash = state.installedCompanionSha256[app.id] else { return true }
                  return hash.lowercased() == app.sha256.lowercased()
              }) else {
            throw OPDUpdaterSysError.stateInvalid("Companion receipts differ from the running release or an update is pending")
        }
        return state
    }

    public static func stageNext(
        channel: OPDOtaChannel,
        releaseTag: String?,
        localPath: String?,
        ossOnly: Bool = false,
        repairCompanions: Bool = false,
        onInstalled: (Set<String>) throws -> Void = reloadCompanions,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) throws -> OPDUpdaterStatus {
        onProgress?(OPDProgressEvent(stage: "check", message: OPDL10n.s(en: "Verifying signatures and breaking-change gates…", zh: "校验签名与破坏性门禁…"), fraction: 0.05))

        let localPkg: OPDLocalPackage? = (localPath != nil && !localPath!.isEmpty) ? try OPDLocalPackage.load(from: localPath!) : nil
        let checkRes: OPDCheckResult
        if let pkg = localPkg {
            let st = status()
            let state = OPDSystemProbe.loadState()
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: {
                    resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
                }
            )
            let diff = OPDDiffPlanner.plan(manifest: pkg.manifest, installedEspHashes: st.installedComponentSha256, installedCompanionHashes: state.installedCompanionSha256)
            checkRes = OPDCheckResult(source: pkg.source, releaseTag: pkg.manifest.release, signatureVerified: pkg.signatureVerified, updateAvailable: true, canInstall: blockers.isEmpty, manifest: pkg.manifest, blockers: blockers, diffPlan: diff)
        } else {
            checkRes = try check(channel: channel, localPath: nil, exactTag: releaseTag, ossOnly: ossOnly)
        }

        if !checkRes.blockers.isEmpty {
            throw OPDUpdaterSysError.blocked(checkRes.blockers)
        }

        let manifest = checkRes.manifest
        let dlDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-ota-dl-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dlDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dlDir) }

        var fetchedAssets: [String: URL] = [:]
        // Only a signed, matching release may bypass archive receipts. Re-fetch its
        // installed kits so new members unknown to a previous installer are included.
        let plan: OPDDiffPlan
        if repairCompanions {
            guard ossOnly, checkRes.canRepairCompanions(on: status()) else {
                throw OPDUpdaterSysError.stateInvalid("Repair requires the running stable release and no pending update")
            }
            _ = try repairState(for: manifest)
            plan = OPDDiffPlanner.plan(manifest: manifest, installedEspHashes: [:],
                                      installedCompanionHashes: [:], ossOnly: true, includeComponents: false)
        } else {
            plan = checkRes.diffPlan
        }
        let toDownload = plan.items.filter { $0.action == "download" }
        var bytesDone: UInt64 = 0
        let totalDl = plan.downloadBytes
        let hasKnownTotal = totalDl > 0
        let dlSpan: Double = (!ossOnly && manifest.sourceBuild != nil) ? 0.14 : 0.50
        let itemCount = max(toDownload.count, 1)

        // Pre-flight zstd availability before mutating p17 only when a `.tar.zst` asset is queued for download
        if let zstItem = toDownload.first(where: { $0.assetName.lowercased().hasSuffix(".zst") }) {
            _ = try tarEnvForArchive(URL(fileURLWithPath: zstItem.assetName))
        }

        for (idx, item) in toDownload.enumerated() {
            let baseFrac = hasKnownTotal
                ? (0.10 + dlSpan * min(1.0, Double(bytesDone) / Double(totalDl)))
                : (0.10 + dlSpan * (Double(idx) / Double(itemCount)))
            let itemSpan = dlSpan / Double(itemCount)
            onProgress?(OPDProgressEvent(
                stage: "download",
                message: OPDL10n.s(en: "Fetching \(item.id)…", zh: "获取 \(item.id)…"),
                fraction: baseFrac,
                bytesDone: bytesDone,
                bytesTotal: hasKnownTotal ? totalDl : 0
            ))
            let dst = dlDir.appendingPathComponent(item.assetName)
            if let lp = localPkg, let src = lp.assetLocalURLs[item.assetName] {
                try FileManager.default.copyItem(at: src, to: dst)
            } else if let urlStr = checkRes.assetUrls[item.assetName], let url = URL(string: urlStr) {
                try OPDGitHubReleaseClient.downloadFileSync(url: url, to: dst, expectedSize: item.size) { cur, expected in
                    let tot = bytesDone &+ cur
                    let frac: Double
                    if hasKnownTotal {
                        frac = 0.10 + dlSpan * min(1.0, Double(tot) / Double(totalDl))
                    } else {
                        let sub = expected > 0 ? min(1.0, Double(cur) / Double(expected)) : 0.5
                        frac = baseFrac + itemSpan * sub
                    }
                    onProgress?(OPDProgressEvent(
                        stage: "download",
                        message: OPDL10n.s(en: "Download \(item.id)…", zh: "下载 \(item.id)…"),
                        fraction: frac,
                        bytesDone: tot,
                        bytesTotal: hasKnownTotal ? totalDl : 0
                    ))
                }
            } else {
                throw OPDUpdaterSysError.invalidPackage("Missing asset \(item.assetName) in release \(manifest.release)")
            }

            if item.kind == "source", checkRes.source == OPDGitMainHelper.sourceKind, item.sha256.isEmpty {
                // Live GitHub commit archive tarball pinned to an immutable 40-hex commit over HTTPS:
                // verify gzip magic & non-empty payload; ota_local_build.py enforces safe_extract_tarball
                // and Gate A binary audit before anything can touch p17.
                let fh = try FileHandle(forReadingFrom: dst)
                defer { try? fh.close() }
                let head = try fh.read(upToCount: 2) ?? Data()
                guard head.count == 2, head[0] == 0x1f, head[1] == 0x8b else {
                    throw OPDUpdaterSysError.invalidPackage("Downloaded Git main archive \(item.assetName) is not a valid gzip tarball")
                }
            } else {
                let actualSha = try OPDOtaCrypto.sha256Hex(fileURL: dst)
                guard actualSha.lowercased() == item.sha256.lowercased() else {
                    throw OPDUpdaterSysError.hashMismatch(item.assetName, expected: item.sha256, actual: actualSha)
                }
            }
            fetchedAssets[item.assetName] = dst
            if hasKnownTotal {
                bytesDone &+= item.size
            } else if let attrs = try? FileManager.default.attributesOfItem(atPath: dst.path),
                      let sz = (attrs[.size] as? NSNumber)?.uint64Value {
                bytesDone &+= sz
            }
        }

        let curSt = status()
        if repairCompanions && !checkRes.canRepairCompanions(on: curSt) {
            throw OPDUpdaterSysError.stateInvalid("Boot or pending update changed during repair")
        }
        let skipESP = repairCompanions || (ossOnly && (curSt.buildInfo.boot != "esp" || !curSt.buildInfo.espFound))
        var effectiveComponents = skipESP ? [] : manifest.components
        var effectiveKernelArgs = manifest.kernelArgs

        // Compliant self-hosted local build mode: compile locally from Ed25519-verified open-source tarball
        if !ossOnly, let sb = manifest.sourceBuild {
            guard let srcTar = fetchedAssets[sb.sourceTarballAsset] else {
                throw OPDUpdaterSysError.invalidPackage("Source tarball \(sb.sourceTarballAsset) not downloaded")
            }
            onProgress?(OPDProgressEvent(stage: "local_build", message: OPDL10n.s(en: "Starting native compliant incremental compilation with native XnuPrelink…", zh: "开始本机合规增量编译与本地 XnuPrelink…"), fraction: 0.25))
            let buildOutDir = dlDir.appendingPathComponent("local-build-out")
            let built = try OPDLocalBuilderBridge.buildFromSourceTarball(
                tarballURL: srcTar,
                cameraKit: manifest.companions.first { $0.id == "OPDCamera" }.flatMap { fetchedAssets[$0.assetName] },
                unixnuCommit: sb.unixnuCommit,
                release: manifest.release,
                gitSha: manifest.gitSha,
                outDir: buildOutDir,
                onProgress: onProgress
            )
            effectiveComponents.append(contentsOf: built.components)
            for (k, v) in built.localURLs {
                fetchedAssets[k] = v
            }
            if !built.kernelArgs.isEmpty {
                effectiveKernelArgs = built.kernelArgs
            } else if !sb.kernelArgs.isEmpty {
                effectiveKernelArgs = sb.kernelArgs
            }
        }

        let hasKernelPayload = effectiveComponents.contains(where: { $0.espRelpath.contains("kernel-next.macho") })

        // Check the final arguments after local build overrides, before taking a writable ESP lease.
        if hasKernelPayload { try OPDUnixnuToml.validateUpgradeArgs(effectiveKernelArgs) }

        // Write ONLY `next` slot (and/or open-source EFI) on p17 unixnu_esp under timed RW lease
        if !effectiveComponents.isEmpty {
            onProgress?(OPDProgressEvent(stage: "esp_write", message: OPDL10n.s(en: "Requesting a temporary write lease on p17 and writing update components…", zh: "申请 p17 临时写租约并写入更新组件…"), fraction: 0.65))
            try OPDEspMountSession.withMountedESP(writable: true) { mnt in
                let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
                let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
                let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)

                // Guardrail: never allow any manifest component to overwrite stable slot or IDENTITY.BIN / scratch-data.img
                for comp in effectiveComponents {
                    let rel = comp.espRelpath
                    if rel.contains("..") || rel.hasPrefix("/") ||
                        rel.localizedCaseInsensitiveContains("kernel-stable") ||
                        rel.localizedCaseInsensitiveContains("IDENTITY.BIN") ||
                        rel.localizedCaseInsensitiveContains("scratch-data.img") {
                        throw OPDUpdaterSysError.invalidPackage("Forbidden ESP write target in manifest: \(rel)")
                    }
                    let targetURL = uniDir.appendingPathComponent(rel)
                    let stableURL = uniDir.appendingPathComponent(comp.stableRelpath)

                    // Check if target already matches SHA-256
                    if FileManager.default.fileExists(atPath: targetURL.path),
                       let curSha = try? OPDOtaCrypto.sha256Hex(fileURL: targetURL),
                       curSha.lowercased() == comp.sha256.lowercased() {
                        continue
                    }
                    if let downloaded = fetchedAssets[comp.assetName] {
                        try copyAtomicVerified(from: downloaded, to: targetURL, expectedSha: comp.sha256)
                        if comp.id == "UniXNU.efi" {
                            let bootFallback = mnt.appendingPathComponent("EFI/BOOT/BOOTAA64.EFI")
                            if FileManager.default.fileExists(atPath: bootFallback.path) {
                                try copyAtomicVerified(from: downloaded, to: bootFallback, expectedSha: comp.sha256)
                            }
                        }
                    } else if FileManager.default.fileExists(atPath: stableURL.path),
                              let stSha = try? OPDOtaCrypto.sha256Hex(fileURL: stableURL),
                              stSha.lowercased() == comp.sha256.lowercased() {
                        try copyAtomicVerified(from: stableURL, to: targetURL, expectedSha: comp.sha256)
                    } else {
                        throw OPDUpdaterSysError.invalidPackage("Component \(comp.id) missing source and no matching local stable copy")
                    }
                }

                // Patch ONLY macos-next args + default="macos-next" when a kernel payload was staged
                if hasKernelPayload {
                    let patchedToml = try OPDUnixnuToml.patchForStageNext(existingToml, nextArgs: effectiveKernelArgs)
                    let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
                    try patchedToml.write(to: tomlTmp, atomically: true, encoding: .utf8)
                    if FileManager.default.fileExists(atPath: tomlURL.path) {
                        try FileManager.default.removeItem(at: tomlURL)
                    }
                    try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)
                }

                // Re-verify all target components on ESP before unmount + fsck_msdos -n + lease relock
                onProgress?(OPDProgressEvent(stage: "esp_verify", message: OPDL10n.s(en: "Verifying p17 SHA-256 and restoring read-only mode…", zh: "复核 p17 SHA-256 并回锁只读…"), fraction: 0.85))
                for comp in effectiveComponents {
                    let targetURL = uniDir.appendingPathComponent(comp.espRelpath)
                    let actual = try OPDOtaCrypto.sha256Hex(fileURL: targetURL)
                    guard actual.lowercased() == comp.sha256.lowercased() else {
                        throw OPDUpdaterSysError.hashMismatch(comp.espRelpath, expected: comp.sha256, actual: actual)
                    }
                }
            }
        }

        // Stage companions: deferred two-stage commit when a new kernel was staged,
        // or immediate atomic install for pure oss_only companion/EFI updates!
        var state = repairCompanions ? try repairState(for: manifest) : OPDSystemProbe.loadState()
        if !manifest.companions.isEmpty && !hasKernelPayload && (manifest.otaMode == "oss_only" || ossOnly) {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: OPDL10n.s(en: "Atomically updating open-source companion kit…", zh: "原子更新开源随行套件…"), fraction: 0.92))
            let downloaded = manifest.companions.filter { fetchedAssets[$0.assetName] != nil }
            let installed = try installCompanions(from: dlDir, companions: downloaded)
            state.recordInstalled(installed)
            state.lastCommittedRelease = manifest.release
            state.lastCommittedGitSha = manifest.gitSha
            state.pendingCommit = nil
        } else if !manifest.companions.isEmpty {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: OPDL10n.s(en: "Staging companion kit for atomic switch after rebooting into the new kernel…", zh: "暂存随行套件，待重启进新内核后原子切换…"), fraction: 0.92))
            let pendingRoot = OPDSystemProbe.supportDirURL
                .appendingPathComponent(OPDUpdaterConstants.pendingDirName)
                .appendingPathComponent(manifest.release)
            if FileManager.default.fileExists(atPath: pendingRoot.path) {
                try FileManager.default.removeItem(at: pendingRoot)
            }
            try FileManager.default.createDirectory(at: pendingRoot, withIntermediateDirectories: true)

            var stagedList: [OPDOtaCompanion] = []
            for app in manifest.companions {
                if let dl = fetchedAssets[app.assetName] {
                    let dst = pendingRoot.appendingPathComponent(app.assetName)
                    try FileManager.default.copyItem(at: dl, to: dst)
                    stagedList.append(app)
                }
            }
            state.pendingCommit = nil
            if !stagedList.isEmpty {
                state.pendingCommit = OPDPendingCommitRecord(
                    release: manifest.release,
                    gitSha: manifest.gitSha,
                    stagedAt: OPDSystemProbe.isoTimestampNow(),
                    pendingDir: pendingRoot.path,
                    companions: stagedList
                )
            }
        } else {
            state.pendingCommit = nil
        }
        // Clear stale rollback notice once a new candidate is cleanly staged
        state.lastRollback = nil
        try OPDSystemProbe.saveState(state)
        if !hasKernelPayload { try activateCommitted(state, onInstalled: onInstalled) }

        let doneMsg = hasKernelPayload
            ? OPDL10n.s(en: "The next slot is ready, and the new version will be automatically tested after restarting.", zh: "next 槽位准备就绪，重启后将自动试飞新版本。")
            : OPDL10n.s(en: "Open source component updates have been completed.", zh: "开源组件更新已完成。")
        onProgress?(OPDProgressEvent(stage: "done", message: doneMsg, fraction: 1.0))
        return status()
    }

    public static func verifyBundleSignature(at bundleURL: URL, expectedTeamID: String, identifier: String) throws {
        if ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] == "1" {
            return
        }
        var staticCode: SecStaticCode?
        let st1 = SecStaticCodeCreateWithPath(bundleURL as CFURL, [], &staticCode)
        guard st1 == errSecSuccess, let code = staticCode else {
            throw OPDUpdaterSysError.codeSignFailed("SecStaticCodeCreateWithPath failed (\(st1)) for \(bundleURL.lastPathComponent)")
        }
        var req: SecRequirement?
        guard expectedTeamID.range(of: "^[A-Z0-9]{10}$", options: .regularExpression) != nil,
              identifier.range(of: "^[A-Za-z0-9._-]+$", options: .regularExpression) != nil else {
            throw OPDUpdaterSysError.invalidPackage("Invalid signing requirement")
        }
        let reqStr = "identifier \"\(identifier)\" and anchor apple generic and certificate leaf[subject.OU] = \"\(expectedTeamID)\""
        let stReq = SecRequirementCreateWithString(reqStr as CFString, [], &req)
        guard stReq == errSecSuccess, let requirement = req else {
            throw OPDUpdaterSysError.codeSignFailed("Failed to construct SecRequirement for team \(expectedTeamID)")
        }
        var cfErr: Unmanaged<CFError>?
        let st2 = SecStaticCodeCheckValidityWithErrors(code, SecCSFlags(rawValue: kSecCSCheckAllArchitectures), requirement, &cfErr)
        if st2 != errSecSuccess {
            let desc = cfErr?.takeRetainedValue().localizedDescription ?? "OSStatus \(st2)"
            throw OPDUpdaterSysError.codeSignFailed("\(bundleURL.lastPathComponent) failed Team \(expectedTeamID) check: \(desc)")
        }
    }

    private static func kitFiles(_ app: OPDOtaCompanion) -> [OPDKitMemberSpec] {
        OPDKitManifestRules.members(for: app.id, installPath: app.installPath, bundleId: app.bundleId)
    }

    // O_NOFOLLOW_ANY also rejects Darwin's system aliases for temporary directories.
    private static func physicalPath(_ path: String) -> String {
        path.hasPrefix("/var/") || path.hasPrefix("/tmp/") ? "/private" + path : path
    }

    private static func kitDestination(_ path: String) -> URL {
        let expanded = path.replacingOccurrences(of: "~/", with: "/Users/macos/", options: .anchored)
        if let esp = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] {
            return URL(fileURLWithPath: esp).appendingPathComponent("installed").appendingPathComponent(expanded)
        }
        return URL(fileURLWithPath: expanded)
    }

    // Apply ownership in private staging before the swap. Never follow a kit symlink.
    private static func inheritKitOwner(_ source: URL, from parent: URL) throws {
        let fm = FileManager.default
        let owner = try fm.attributesOfItem(atPath: parent.path)
        guard let uid = owner[.ownerAccountID] as? NSNumber,
              let gid = owner[.groupOwnerAccountID] as? NSNumber else {
            throw OPDUpdaterSysError.invalidPackage("Missing owner for \(parent.lastPathComponent)")
        }
        try OPDKitOwnerAssignment.apply(source, uid: uid.uint32Value, gid: gid.uint32Value)
    }

    private static func tarEnvForArchive(_ archive: URL) throws -> [String: String]? {
        guard archive.path.lowercased().hasSuffix(".zst") else { return nil }
        let zstdPath = try OPDLocalBuilderBridge.findOrBootstrapZstd(for: archive.lastPathComponent)
        let rawPath = ProcessInfo.processInfo.environment["PATH"]
        let zstdDir = URL(fileURLWithPath: zstdPath).deletingLastPathComponent().path
        return ["PATH": OPDGitMainHelper.buildZstdPath(zstdDir: zstdDir, existingPath: rawPath)]
    }

    private static var canReloadServices: Bool {
        let env = ProcessInfo.processInfo.environment
        return geteuid() == 0 && env["OPD_OTA_MOCK_ESP_DIR"] == nil &&
            env["OPD_OTA_MOCK_ESP_IMG"] == nil && env["OPD_OTA_ALLOW_ADHOC_TEST"] != "1"
    }

    // GUI agents that have not started yet will use the new files on login.
    private static func restartIfLoaded(_ label: String) throws {
        let info = try OPDProcessRunner.run("/bin/launchctl", ["print", label], timeout: 5)
        switch OPDJobActivation.afterPrint(exitCode: info.exitCode, error: info.stderr) {
        case .skip: return
        case .failed: throw OPDUpdaterSysError.commandFailed("launchctl print \(label)", info.exitCode, info.stderr)
        case .start: break
        }
        let started = try OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-kp", label], timeout: 10)
        guard started.exitCode == 0, let pid = Int(started.stdout.trimmingCharacters(in: .whitespacesAndNewlines)),
              pid > 0 else {
            throw OPDUpdaterSysError.commandFailed("launchctl kickstart \(label)", started.exitCode, started.stderr)
        }
    }

    private static var guiDomain: String? {
        guard let account = getpwnam("macos") else { return nil }
        return "gui/\(account.pointee.pw_uid)/org.unixnu."
    }

    // Activation failures leave receipts and pending archives retryable.
    private static func reloadServices(_ installed: Set<String>) throws {
        guard canReloadServices else { return }
        if installed.contains("OPDUnlock") { try restartIfLoaded("system/org.unixnu.opd-unlockd") }
        if installed.contains("OPDTouchControl") &&
            FileManager.default.fileExists(atPath: "/usr/local/libexec/opd-tuned") {
            try restartIfLoaded("system/org.unixnu.opd-tuned")
        }
        if let gui = guiDomain {
            if installed.contains("OPDCamera") { try restartIfLoaded(gui + "opd-camera") }
            if installed.contains("OPDPenBridge") { try restartIfLoaded(gui + "opd-pen-bridge") }
        }
    }

    public static func activateCommitted(_ state: OPDUpdaterPersistentState,
                                         onInstalled: (Set<String>) throws -> Void = reloadCompanions) throws {
        guard let ids = state.pendingReload else { return }
        try reloadServices(ids)
        try onInstalled(ids)
    }

    private static var isLaunchDaemon: Bool {
        CommandLine.arguments.dropFirst().first == "daemon" && getppid() == 1
    }

    private static func restartEndpoints(_ ids: Set<String>) throws {
        guard canReloadServices, ids.contains("OPDTouchControl") else { return }
        if let gui = guiDomain { try restartIfLoaded(gui + "opd-touch-ui") }
        if !isLaunchDaemon { try restartIfLoaded("system/org.unixnu.opd-updaterd") }
    }

    // Called after EOF for IPC operations. Keep the durable retry marker on any
    // failure. The launchd KeepAlive job must not synchronously restart itself.
    public static func reloadCompanions(_ installed: Set<String>) throws {
        guard !installed.isEmpty else { return }
        var state = OPDSystemProbe.loadState()
        guard state.pendingReload == installed else {
            throw OPDUpdaterSysError.stateInvalid("Companion activation receipts changed")
        }
        try state.activatePending(restartEndpoints)
        try OPDSystemProbe.saveState(state)
        if canReloadServices && installed.contains("OPDTouchControl") && isLaunchDaemon { exit(0) }
    }

    public static func installCompanions(from dir: URL, companions: [OPDOtaCompanion], reloadProcesses: Bool = false) throws -> [String: String] {
        let fm = FileManager.default
        let isolated = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] != nil
        let scratch = fm.temporaryDirectory.appendingPathComponent("opd-kits-\(UUID().uuidString)")
        try fm.createDirectory(at: scratch, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        var keepBackups = false
        defer { if !keepBackups { try? fm.removeItem(at: scratch) } }
        var installedHashes: [String: String] = [:]
        var stagedSleepdDir: URL? = nil
        var stagedSleepd: (installer: URL, binary: URL)? = nil
        defer { if let dir = stagedSleepdDir { try? fm.removeItem(at: dir) } }
        var files: [(source: URL, target: URL, ensureParentDir: Bool)] = []
        for app in companions {
            let archive = dir.appendingPathComponent(app.assetName)
            let sha = try OPDOtaCrypto.sha256Hex(fileURL: archive)
            guard sha.lowercased() == app.sha256.lowercased() else {
                throw OPDUpdaterSysError.hashMismatch(app.assetName, expected: app.sha256, actual: sha)
            }
            let members = kitFiles(app)
            let targetURL = kitDestination(members[0].target)
            // Optional kits only update existing installations. In particular, never enable
            // the login plugin or install a camera agent on a machine without one.
            if ["OPDUnlock", "OPDCamera", "opd-hw-check", "OPDPenBridge"].contains(app.id) && !fm.fileExists(atPath: targetURL.path) {
                continue
            }
            let stage = scratch.appendingPathComponent(UUID().uuidString)
            try fm.createDirectory(at: stage, withIntermediateDirectories: false)
            _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", archive.path, "-C", stage.path], env: try tarEnvForArchive(archive))
            let team = app.teamId.isEmpty ? OPDUpdaterConstants.expectedTeamID : app.teamId
            for member in members {
                let source = stage.appendingPathComponent(member.name)
                let target = kitDestination(member.target)
                var lst = stat()
                let entryExists = (lstat(source.path, &lst) == 0)
                if member.optional && !entryExists {
                    continue
                }
                guard entryExists,
                      fm.fileExists(atPath: source.path),
                      try source.resourceValues(forKeys: [.isSymbolicLinkKey]).isSymbolicLink != true else {
                    throw OPDUpdaterSysError.invalidPackage("Missing or linked kit member: \(member.name)")
                }
                if let identifier = member.codeID {
                    try verifyBundleSignature(at: source, expectedTeamID: team, identifier: identifier)
                }
                if let mode = member.mode {
                    try fm.setAttributes([.posixPermissions: NSNumber(value: mode)], ofItemAtPath: source.path)
                }
                if geteuid() == 0 {
                    if member.target.hasPrefix("~/") {
                        try inheritKitOwner(source, from: target.deletingLastPathComponent())
                    } else if let owner = OPDKitOwnership.ownerFor(targetPath: member.target) {
                        // launchd rejects non-root-owned /Library/LaunchDaemons
                        // plists (bootstrap EIO), so system domains stay root:wheel —
                        // recurse into bundles so their Contents/ members land on
                        // the same owner instead of the staging owner.
                        try OPDKitOwnerAssignment.apply(source, uid: owner.uid, gid: owner.gid)
                    }
                }
                files.append((source, target, member.ensureParentDir))
            }
            // Only upgrade an opted-in tuning service. Keep the user's settings outside the swap.
            if app.bundleId == OPDUpdaterConstants.trustedClientBundleID && (isolated || geteuid() == 0) {
                let daemon = kitDestination("/usr/local/libexec/opd-tuned")
                let plist = kitDestination("/Library/LaunchDaemons/org.unixnu.opd-tuned.plist")
                let contents = stage.appendingPathComponent(members[0].name).appendingPathComponent("Contents")
                let binary = contents.appendingPathComponent("Helpers/opd-tuned")
                let config = contents.appendingPathComponent("Resources/opd-tuned").appendingPathComponent(plist.lastPathComponent)
                if fm.fileExists(atPath: daemon.path) && fm.fileExists(atPath: plist.path) &&
                    (fm.fileExists(atPath: binary.path) || fm.fileExists(atPath: config.path)) {
                    for (src, dst, mode) in [(binary, daemon, 0o755), (config, plist, 0o644)] {
                        let fd = open(physicalPath(src.path), O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC | O_NONBLOCK)
                        guard fd >= 0 else {
                            throw OPDUpdaterSysError.invalidPackage("Missing or linked \(src.lastPathComponent)")
                        }
                        defer { close(fd) }
                        var info = stat()
                        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG else {
                            throw OPDUpdaterSysError.invalidPackage("Invalid \(src.lastPathComponent)")
                        }
                        let copy = scratch.appendingPathComponent(UUID().uuidString)
                        try fm.copyItem(at: src, to: copy)
                        if src == binary {
                            try verifyBundleSignature(at: copy, expectedTeamID: team, identifier: "opd-tuned")
                        }
                        if geteuid() == 0 { try OPDKitOwnerAssignment.apply(copy, uid: 0, gid: 0) }
                        try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: copy.path)
                        files.append((copy, dst, false))
                    }
                }
            }
            // Stage the installed daemon and its Python helpers in the same transaction.
            let helperDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
            if app.bundleId == OPDUpdaterConstants.trustedClientBundleID && geteuid() == 0 &&
                !isolated && fm.fileExists(atPath: helperDir.path) {
                let contents = stage.appendingPathComponent(members[0].name).appendingPathComponent("Contents")
                func stageHelper(_ bundled: URL) throws {
                    let copy = scratch.appendingPathComponent(UUID().uuidString)
                    try fm.copyItem(at: bundled, to: copy)
                    if let owner = OPDKitOwnership.ownerFor(targetPath: helperDir.path) {
                        try OPDKitOwnerAssignment.apply(copy, uid: owner.uid, gid: owner.gid)
                    }
                    files.append((copy, helperDir.appendingPathComponent(bundled.lastPathComponent), false))
                }
                try stageHelper(contents.appendingPathComponent("Helpers/opd-updater"))
                for scriptName in [
                    "firmware_pins.py",
                    "ota_toolchain.py",
                    "ota_local_build.py",
                    "prepare_esp_upgrade.py",
                    "prepare_runtime_inputs.py",
                    "gpu-firmware.pins",
                    "wifi-bdf.pins",
                ] {
                    let src = contents.appendingPathComponent("Resources/ota").appendingPathComponent(scriptName)
                    if fm.fileExists(atPath: src.path) {
                        try stageHelper(src)
                    }
                }
            }
            if app.bundleId == OPDUpdaterConstants.trustedClientBundleID && geteuid() == 0 && !isolated {
                // Stage opd-sleepd + install.sh under fixed root-owned /private/tmp (0700, ignoring TMPDIR)
                // after verifying zero symlinks along the staged bundle chain so post-swap root execution
                // has no /Applications or TMPDIR TOCTOU window.
                let stagedApp = stage.appendingPathComponent(members[0].name)
                if let valid = OPDSleepdBundleValidator.validateAppBundle(stagedApp) {
                    try verifyBundleSignature(at: valid.binary, expectedTeamID: team, identifier: "opd-sleepd")
                    let sleepdRoot = URL(fileURLWithPath: "/private/tmp").appendingPathComponent("opd-sleepd-ota-\(UUID().uuidString)")
                    try fm.createDirectory(at: sleepdRoot, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
                    _ = chown(sleepdRoot.path, 0, 0)
                    stagedSleepdDir = sleepdRoot
                    let sleepdBinCopy = sleepdRoot.appendingPathComponent("opd-sleepd")
                    let sleepdInstCopy = sleepdRoot.appendingPathComponent("install.sh")
                    try fm.copyItem(at: valid.binary, to: sleepdBinCopy)
                    try fm.copyItem(at: valid.installer, to: sleepdInstCopy)
                    _ = chown(sleepdBinCopy.path, 0, 0)
                    _ = chown(sleepdInstCopy.path, 0, 0)
                    _ = chmod(sleepdBinCopy.path, 0o755)
                    _ = chmod(sleepdInstCopy.path, 0o755)
                    stagedSleepd = (sleepdInstCopy, sleepdBinCopy)
                }
            }
            installedHashes[app.id] = sha
        }

        // Move old inodes into the private staging directory. Roll back all earlier
        // members if a later replacement fails, before recording any receipts.
        var changed: [(source: URL, parent: Int32, name: String, existed: Bool)] = []
        defer { for item in changed { close(item.parent) } }
        let targets = Set(files.map { $0.target.standardizedFileURL })
        guard targets.count == files.count else {
            throw OPDUpdaterSysError.invalidPackage("Duplicate companion target")
        }
        do {
            for (source, target, ensureParentDir) in files {
                if ensureParentDir {
                    do {
                        try OPDKitDirectoryEnsure.ensureLeafDirectory(
                            at: target.deletingLastPathComponent(),
                            mode: 0o755,
                            applyRootOwner: true
                        )
                    } catch {
                        throw OPDUpdaterSysError.invalidPackage("Cannot prepare parent for \(target.lastPathComponent): \(error.localizedDescription)")
                    }
                }
                // Pin the parent through rollback, including in the user's writable home.
                let parent = target.deletingLastPathComponent().path
                let dir = open(physicalPath(parent), O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC)
                guard dir >= 0 else {
                    throw OPDUpdaterSysError.invalidPackage("Missing or linked parent for \(target.lastPathComponent)")
                }
                let name = target.lastPathComponent
                var attributes = stat()
                let existed = fstatat(dir, name, &attributes, AT_SYMLINK_NOFOLLOW) == 0
                var staged = stat()
                guard lstat(source.path, &staged) == 0 else {
                    close(dir)
                    throw OPDUpdaterSysError.stateInvalid("Lost staged member \(name)")
                }
                let flags = existed ? RENAME_SWAP : RENAME_EXCL
                guard renameatx_np(AT_FDCWD, source.path, dir, name, UInt32(flags)) == 0 else {
                    let message = String(cString: strerror(errno))
                    close(dir)
                    throw OPDUpdaterSysError.stateInvalid("Cannot replace \(name): \(message)")
                }
                changed.append((source, dir, name, existed))
                guard fstatat(dir, name, &attributes, AT_SYMLINK_NOFOLLOW) == 0,
                      attributes.st_dev == staged.st_dev, attributes.st_ino == staged.st_ino else {
                    throw OPDUpdaterSysError.stateInvalid("Installed member verification failed: \(name)")
                }
            }
        } catch {
            for item in changed.reversed() {
                let flags = item.existed ? RENAME_SWAP : RENAME_EXCL
                if renameatx_np(item.parent, item.name, AT_FDCWD, item.source.path, UInt32(flags)) != 0 {
                    keepBackups = true
                }
            }
            if keepBackups {
                throw OPDUpdaterSysError.stateInvalid("Incomplete rollback; backups retained at \(scratch.path)")
            }
            throw error
        }
        // L-21: Swap disk bundles FIRST, then trigger clean post-swap respawn so LaunchAgent/launchd loads the new inode.
        if let sleepd = stagedSleepd {
            let sleepdResult = runSleepDaemonEnsure(installerURL: sleepd.installer, binaryURL: sleepd.binary)
            if sleepdResult.hasPrefix("error") {
                fputs("[opd-updater] opd-sleepd ensure: \(sleepdResult)\n", stderr)
            }
        }
        if reloadProcesses {
            let ids = Set(installedHashes.keys)
            try reloadServices(ids)
            try restartEndpoints(ids)
        }
        return installedHashes
    }

    private static func runSleepDaemonEnsure(installerURL: URL, binaryURL: URL) -> String {
        guard geteuid() == 0,
              ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] == nil,
              ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] != "1" else {
            return "skipped_env"
        }
        let fm = FileManager.default
        guard let binVals = try? binaryURL.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey]),
              let instVals = try? installerURL.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey]),
              binVals.isRegularFile == true, binVals.isSymbolicLink == false,
              instVals.isRegularFile == true, instVals.isSymbolicLink == false,
              fm.isExecutableFile(atPath: binaryURL.path),
              fm.isReadableFile(atPath: installerURL.path) else {
            return "not_bundled"
        }
        do {
            let res = try OPDProcessRunner.run("/bin/sh", [installerURL.path, "ensure", binaryURL.path])
            let msg = (res.stdout + "\n" + res.stderr).trimmingCharacters(in: .whitespacesAndNewlines)
            return res.exitCode == 0 ? (msg.isEmpty ? "ok" : msg) : "error(\(res.exitCode)): \(msg)"
        } catch {
            return "error: \(error.localizedDescription)"
        }
    }

    /// Best-effort default installation / upgrade of `opd-sleepd` replacing `org.unixnu.desktop-awake` (`caffeinate`).
    /// Never throws: respects user opt-out (`install.sh remove`) and older kernels without `stage=2` deep sleep.
    /// Stages the enclosing app bundle into a root-only 0700 directory and verifies both the app bundle signature
    /// (which seals `Contents/Resources/opd-sleepd/install.sh` in CodeResources) and `Contents/Helpers/opd-sleepd`
    /// before executing `install.sh` as root, eliminating any `/Applications` TOCTOU or unverified-script gap.
    @discardableResult
    public static func ensureSleepDaemon(fromAppBundle appURL: URL) -> String {
        guard geteuid() == 0,
              ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] == nil,
              ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] != "1" else {
            return "skipped_env"
        }
        let fm = FileManager.default
        guard OPDSleepdBundleValidator.validateAppBundle(appURL) != nil else {
            return "not_bundled_or_symlink"
        }
        // Use fixed root-owned /private/tmp rather than FileManager.temporaryDirectory (which honors TMPDIR).
        let scratch = URL(fileURLWithPath: "/private/tmp").appendingPathComponent("opd-sleepd-verify-\(UUID().uuidString)")
        do {
            try fm.createDirectory(at: scratch, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
            _ = chown(scratch.path, 0, 0)
        } catch {
            return "error: scratch mkdir failed: \(error.localizedDescription)"
        }
        defer { try? fm.removeItem(at: scratch) }

        let stagedApp = scratch.appendingPathComponent("OPDTouchControl.app")
        do {
            try fm.copyItem(at: appURL, to: stagedApp)
            guard let valid = OPDSleepdBundleValidator.validateAppBundle(stagedApp) else {
                let msg = "error: staged bundle failed symlink/file validation"
                fputs("[opd-updater] opd-sleepd ensure: \(msg)\n", stderr)
                return msg
            }
            try verifyBundleSignature(
                at: stagedApp,
                expectedTeamID: OPDUpdaterConstants.expectedTeamID,
                identifier: OPDUpdaterConstants.trustedClientBundleID
            )
            try verifyBundleSignature(
                at: valid.binary,
                expectedTeamID: OPDUpdaterConstants.expectedTeamID,
                identifier: "opd-sleepd"
            )
            let result = runSleepDaemonEnsure(installerURL: valid.installer, binaryURL: valid.binary)
            if result.hasPrefix("error") {
                fputs("[opd-updater] opd-sleepd ensure: \(result)\n", stderr)
            }
            return result
        } catch {
            let msg = "unverified_or_copy_failed: \(error.localizedDescription)"
            fputs("[opd-updater] opd-sleepd ensure: \(msg)\n", stderr)
            return msg
        }
    }

    /// Installs or upgrades the root LaunchDaemon (`opd-updaterd`) and helper scripts from the current binary / app bundle.
    /// Strict L-21 order: atomically replace disk files FIRST, then reload launchd service so it maps the new inode.
    public static func installDaemon(fromAppBundle appPath: String? = nil) throws -> [String: String] {
        guard geteuid() == 0 else {
            throw OPDUpdaterSysError.rootRequired("install-daemon requires root (run via sudo)")
        }
        let appURL = URL(fileURLWithPath: appPath ?? "/Applications/OPDTouchControl.app")
        let bundledBin = appURL.appendingPathComponent("Contents/Helpers/opd-updater")
        let selfBin = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
        let srcBin = FileManager.default.isExecutableFile(atPath: bundledBin.path) ? bundledBin : selfBin
        guard FileManager.default.isExecutableFile(atPath: srcBin.path) else {
            throw OPDUpdaterSysError.stateInvalid("opd-updater binary not found at \(srcBin.path)")
        }

        let installDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
        try FileManager.default.createDirectory(at: installDir, withIntermediateDirectories: true)
        let dstBin = installDir.appendingPathComponent("opd-updater")
        let tmpBin = installDir.appendingPathComponent(".opd-updater.install-tmp")
        try? FileManager.default.removeItem(at: tmpBin)
        try FileManager.default.copyItem(at: srcBin, to: tmpBin)
        _ = chmod(tmpBin.path, 0o755)
        _ = chown(tmpBin.path, 0, 0)
        if FileManager.default.fileExists(atPath: dstBin.path) {
            _ = try FileManager.default.replaceItemAt(dstBin, withItemAt: tmpBin)
        } else {
            try FileManager.default.moveItem(at: tmpBin, to: dstBin)
        }

        // Sync helper Python scripts and firmware pins alongside daemon binary
        let otaDirs = [
            appURL.appendingPathComponent("Contents/Resources/ota"),
            srcBin.deletingLastPathComponent().appendingPathComponent("../Resources/ota").standardizedFileURL,
        ]
        for scriptName in [
            "firmware_pins.py",
            "ota_toolchain.py",
            "ota_local_build.py",
            "prepare_esp_upgrade.py",
            "prepare_runtime_inputs.py",
            "gpu-firmware.pins",
            "wifi-bdf.pins",
        ] {
            if let dir = otaDirs.first(where: { FileManager.default.isReadableFile(atPath: $0.appendingPathComponent(scriptName).path) }) {
                let srcS = dir.appendingPathComponent(scriptName)
                let dstS = installDir.appendingPathComponent(scriptName)
                let tmpS = installDir.appendingPathComponent(".\(scriptName).install-tmp")
                try? FileManager.default.removeItem(at: tmpS)
                try FileManager.default.copyItem(at: srcS, to: tmpS)
                _ = chmod(tmpS.path, 0o644)
                _ = chown(tmpS.path, 0, 0)
                if FileManager.default.fileExists(atPath: dstS.path) {
                    _ = try FileManager.default.replaceItemAt(dstS, withItemAt: tmpS)
                } else {
                    try FileManager.default.moveItem(at: tmpS, to: dstS)
                }
            }
        }

        // Install /usr/local/bin/opd-updater symlink
        let usrLocalBin = URL(fileURLWithPath: "/usr/local/bin")
        try? FileManager.default.createDirectory(at: usrLocalBin, withIntermediateDirectories: true)
        let symlinkURL = usrLocalBin.appendingPathComponent("opd-updater")
        try? FileManager.default.removeItem(at: symlinkURL)
        try? FileManager.default.createSymbolicLink(at: symlinkURL, withDestinationURL: dstBin)

        // Install LaunchDaemon plist
        let plistDst = URL(fileURLWithPath: "/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let bundledPlist = appURL.appendingPathComponent("Contents/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let plistData: Data
        if FileManager.default.isReadableFile(atPath: bundledPlist.path), let d = try? Data(contentsOf: bundledPlist) {
            plistData = d
        } else {
            let fallbackPlist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>Label</key>
                <string>org.unixnu.opd-updaterd</string>
                <key>ProgramArguments</key>
                <array>
                    <string>/Library/Application Support/org.unixnu.OPDUpdater/opd-updater</string>
                    <string>daemon</string>
                </array>
                <key>RunAtLoad</key>
                <true/>
                <key>KeepAlive</key>
                <true/>
                <key>ProcessType</key>
                <string>Standard</string>
                <key>StandardErrorPath</key>
                <string>/var/log/opd-updaterd.err</string>
            </dict>
            </plist>
            """
            plistData = Data(fallbackPlist.utf8)
        }
        try plistData.write(to: plistDst, options: .atomic)
        _ = chmod(plistDst.path, 0o644)
        _ = chown(plistDst.path, 0, 0)

        // Reload LaunchDaemon AFTER disk files have been replaced
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["bootout", "system/org.unixnu.opd-updaterd"])
        usleep(200_000)
        _ = try OPDProcessRunner.check("/bin/launchctl", ["bootstrap", "system", plistDst.path])
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-k", "system/org.unixnu.opd-updaterd"])

        let sleepdStatus = ensureSleepDaemon(fromAppBundle: appURL)

        let installedSha = (try? OPDOtaCrypto.sha256Hex(fileURL: dstBin)) ?? ""
        return [
            "binary": dstBin.path,
            "plist": plistDst.path,
            "version": OPDUpdaterConstants.updaterVersion,
            "sha256": installedSha,
            "sleepd": sleepdStatus,
        ]
    }

    public static func commitPending(onInstalled: (Set<String>) throws -> Void = reloadCompanions) throws -> (action: String, status: OPDUpdaterStatus) {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        var state = OPDSystemProbe.loadState()

        let decision = OPDCommitDecision.evaluate(pending: state.pendingCommit, buildInfo: buildInfo, bootGuard: bootGuard)
        switch decision {
        case .noPending:
            if state.pendingReload != nil {
                try activateCommitted(state, onInstalled: onInstalled)
                return ("reloaded", status())
            }
            return ("no_pending", status())
        case .deferUntilTargetBoot:
            return ("deferred", status())
        case .recordRollbackAndKeepOld(let reason):
            if let p = state.pendingCommit {
                state.lastRollback = OPDRollbackRecord(
                    failedRelease: p.release,
                    failedGitSha: p.gitSha,
                    detectedAt: OPDSystemProbe.isoTimestampNow(),
                    fails: bootGuard.fails,
                    tripped: bootGuard.tripped,
                    reason: reason
                )
                try? FileManager.default.removeItem(atPath: p.pendingDir)
                state.pendingCommit = nil
                try OPDSystemProbe.saveState(state)
            }
            return ("rolled_back_kept_old", status())
        case .commitNow:
            guard let p = state.pendingCommit else { return ("no_pending", status()) }
            let hashes = try installCompanions(from: URL(fileURLWithPath: p.pendingDir), companions: p.companions)
            state.recordInstalled(hashes)
            state.lastCommittedRelease = p.release
            state.lastCommittedGitSha = p.gitSha
            state.pendingCommit = nil
            try OPDSystemProbe.saveState(state)
            try? FileManager.default.removeItem(atPath: p.pendingDir)
            try activateCommitted(state, onInstalled: onInstalled)
            return ("committed", status())
        }
    }

    public static func promoteStable() throws -> OPDUpdaterStatus {
        let st = status()
        guard st.canPromoteStable else {
            throw OPDUpdaterSysError.blocked([OPDGateBlocker(
                code: .noNextCanaryConfirmed,
                title: OPDL10n.s(en: "Current state does not meet the requirements to promote to stable", zh: "当前不满足升格稳定槽位条件"),
                detail: OPDL10n.s(en: "Upgrade is allowed only if the device is running next slot that has passed Boot Guard health confirmation (confirmed=1).", zh: "仅当设备正在运行已通过 Boot Guard 健康确认（confirmed=1）的 next 槽位时才允许升格。"),
                remediation: OPDL10n.s(en: "Please reboot into the next slot first and wait for the desktop to confirm its health before executing promote-stable.", zh: "请先重启进入 next 槽位并等待桌面确认健康后再执行 promote-stable。")
            )])
        }

        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(existingToml)
            guard let nextArgs = parsed.entryArgs["macos-next"], !nextArgs.isEmpty else {
                throw OPDUnixnuTomlError.missingArgsLine("macos-next")
            }

            let patched = try OPDUnixnuToml.patchForPromoteStable(existingToml, stableArgs: nextArgs)
            let suffixes = ["", ".adt", ".vroot", ".trustcache", ".gpuaddon"]
            var copied: [(URL, String)] = []
            for suf in suffixes {
                let src = uniDir.appendingPathComponent("Payloads/kernel-next.macho\(suf)")
                let dst = uniDir.appendingPathComponent("Payloads/kernel-stable.macho\(suf)")
                guard FileManager.default.fileExists(atPath: src.path) else {
                    throw OPDUpdaterSysError.invalidPackage("Missing next payload on ESP: \(src.lastPathComponent)")
                }
                let srcSha = try OPDOtaCrypto.sha256Hex(fileURL: src)
                try copyAtomicVerified(from: src, to: dst, expectedSha: srcSha)
                copied.append((dst, srcSha))
            }

            let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
            try patched.write(to: tomlTmp, atomically: true, encoding: .utf8)
            if FileManager.default.fileExists(atPath: tomlURL.path) {
                try FileManager.default.removeItem(at: tomlURL)
            }
            try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)

            for (dst, want) in copied {
                let actual = try OPDOtaCrypto.sha256Hex(fileURL: dst)
                guard actual == want else {
                    throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: want, actual: actual)
                }
            }
        }
        // Reset Boot Guard cell cleanly to non-pending
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }

    public static func rollback() throws -> OPDUpdaterStatus {
        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let patched = try OPDUnixnuToml.patchForRollback(existingToml)
            let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
            try patched.write(to: tomlTmp, atomically: true, encoding: .utf8)
            if FileManager.default.fileExists(atPath: tomlURL.path) {
                try FileManager.default.removeItem(at: tomlURL)
            }
            try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)
        }
        // Clear pending companions if any so stable stays intact
        var state = OPDSystemProbe.loadState()
        if let p = state.pendingCommit {
            try? FileManager.default.removeItem(atPath: p.pendingDir)
            state.pendingCommit = nil
            try? OPDSystemProbe.saveState(state)
        }
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }
}

// MARK: - Root LaunchDaemon (`opd-updaterd`) Unix Socket Server + Peer CodeSign Verification

public final class OPDUpdaterDaemon {
    private static var running = true
    private static let opLock = NSLock()

    private static func verifyPeerAuthorized(_ fd: Int32) -> (isRoot: Bool, isTrustedApp: Bool) {
        var cred = xucred()
        var clen = socklen_t(MemoryLayout<xucred>.size)
        var isRoot = false
        if getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 && cred.cr_version == XUCRED_VERSION {
            isRoot = (cred.cr_uid == 0)
        }
        if isRoot { return (true, true) }

        // Verify peer audit token against Team ID NCZGHKR266 + org.unixnu.OPDTouchControl
        var token = audit_token_t()
        var tlen = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tlen) == 0 else {
            return (false, false)
        }
        let tokenData = withUnsafeBytes(of: token) { Data($0) }
        let attrs: NSDictionary = [kSecGuestAttributeAudit: tokenData]
        var code: SecCode?
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &code) == errSecSuccess, let guest = code else {
            return (false, false)
        }
        let reqStr = "identifier \"\(OPDUpdaterConstants.trustedClientBundleID)\" and certificate leaf[subject.OU] = \"\(OPDUpdaterConstants.expectedTeamID)\""
        var req: SecRequirement?
        guard SecRequirementCreateWithString(reqStr as CFString, [], &req) == errSecSuccess, let requirement = req else {
            return (false, false)
        }
        let valid = SecCodeCheckValidity(guest, [], requirement) == errSecSuccess
        return (false, valid)
    }

    private static func writeLine(_ fd: Int32, _ data: Data) {
        var payload = data
        payload.append(UInt8(ascii: "\n"))
        payload.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var off = 0
            while off < payload.count {
                let w = Darwin.write(fd, base.advanced(by: off), payload.count - off)
                if w <= 0 { break }
                off += w
            }
        }
    }

    private static func handleClient(_ fd: Int32) {
        var installed = Set<String>()
        var operationLock: Int32?
        defer {
            Darwin.close(fd)
            if let operationLock {
                defer { close(operationLock) }
                do { try OPDUpdaterEngine.reloadCompanions(installed) }
                catch { fputs("[opd-updater] retry with commit-pending: \(error.localizedDescription)\n", stderr) }
            }
        }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 300, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var reqData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while reqData.count < 65536 {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            reqData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) { break }
        }

        guard let obj = (try? JSONSerialization.jsonObject(with: reqData)) as? [String: Any],
              let cmd = obj["cmd"] as? String else {
            let err = OPDCommandEnvelope<String>(ok: false, command: "unknown", error: "bad_request")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        let peer = verifyPeerAuthorized(fd)
        let isMutating = OPDSystemProbe.mutatingCommands.contains(cmd)
        if isMutating && !peer.isRoot && !peer.isTrustedApp {
            let err = OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unauthorized", detail: "Peer failed NCZGHKR266 OPDTouchControl code-signature verification")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        opLock.lock()
        defer { opLock.unlock() }
        let enc = JSONEncoder()
        do {
            operationLock = try OPDSystemProbe.lockOperation(cmd)
            switch cmd {
            case "status":
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "check":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let rel = obj["release"] as? String
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                let res = try OPDUpdaterEngine.check(channel: ch, localPath: localPath, exactTag: rel, ossOnly: ossOnly)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: res)))
            case "stage-next":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let rel = obj["release"] as? String
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                _ = try OPDUpdaterEngine.stageNext(channel: ch, releaseTag: rel, localPath: localPath, ossOnly: ossOnly,
                                                   repairCompanions: obj["repairCompanions"] as? Bool ?? false,
                                                   onInstalled: { installed = $0 }) { ev in
                    if let d = try? enc.encode(ev) { writeLine(fd, d) }
                }
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "promote-stable":
                _ = try OPDUpdaterEngine.promoteStable()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "rollback":
                _ = try OPDUpdaterEngine.rollback()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "commit-pending":
                _ = try OPDUpdaterEngine.commitPending(onInstalled: { installed = $0 })
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "init-builder":
                let ws = obj["workspace"] as? String
                let fwDir = obj["fwDir"] as? String
                let espDir = obj["espDir"] as? String
                let runtimeDir = obj["runtimeDir"] as? String
                let skipToolchain = (obj["skipToolchain"] as? Bool) ?? false
                let runInit: (String?) throws -> String = { resolvedEsp in
                    try OPDLocalBuilderBridge.initBuilder(
                        workspace: ws,
                        fwDir: fwDir,
                        espDir: resolvedEsp,
                        runtimeDir: runtimeDir,
                        skipToolchain: skipToolchain
                    ) { ev in
                        if let d = try? enc.encode(ev) { writeLine(fd, d) }
                    }
                }
                let out: String
                if (espDir == nil || espDir!.isEmpty) && (runtimeDir == nil || runtimeDir!.isEmpty) && OPDSystemProbe.findEspBsdDevice() != nil {
                    out = try OPDEspMountSession.withMountedESP(writable: false) { mnt in
                        try runInit(mnt.path)
                    }
                } else {
                    out = try runInit(espDir)
                }
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: out)))
            case "reboot":
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: "rebooting")))
                DispatchQueue.global().asyncAfter(deadline: .now() + 0.4) {
                    _ = try? OPDProcessRunner.run("/sbin/reboot", [])
                }
            default:
                writeLine(fd, try enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unknown_command")))
            }
        } catch {
            if let d = try? enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "operation_failed", detail: error.localizedDescription)) {
                writeLine(fd, d)
            }
        }
    }

    public static func runForever(socketPath: String = OPDUpdaterConstants.socketPath) throws -> Never {
        // Boot-time deferred atomic companion switch (or automatic rollback detection)
        do {
            let lock = try OPDSystemProbe.lockOperation("commit-pending")
            defer { if let lock { close(lock) } }
            let (action, _) = try OPDUpdaterEngine.commitPending()
            fputs("[opd-updaterd] startup commit-pending -> \(action)\n", stderr)
        } catch {
            fputs("[opd-updaterd] startup commit-pending failed: \(error.localizedDescription)\n", stderr)
        }

        signal(SIGPIPE, SIG_IGN)
        unlink(socketPath)

        let srv = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard srv >= 0 else {
            throw OPDUpdaterSysError.commandFailed("socket", errno, "AF_UNIX socket creation failed")
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = socketPath.utf8CString
        let maxSunPath = MemoryLayout.size(ofValue: addr.sun_path)
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxSunPath) { dst in
                for i in 0..<min(pathBytes.count, maxSunPath - 1) {
                    dst[i] = pathBytes[i]
                }
            }
        }

        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(srv, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRc == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("bind", errno, "Failed to bind \(socketPath)")
        }
        chmod(socketPath, 0o666)
        guard Darwin.listen(srv, 16) == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("listen", errno, "Failed to listen on \(socketPath)")
        }
        fputs("[opd-updaterd] listening on \(socketPath) (Team \(OPDUpdaterConstants.expectedTeamID) peer-verified)\n", stderr)

        while running {
            let cfd = Darwin.accept(srv, nil, nil)
            if cfd < 0 { continue }
            DispatchQueue.global(qos: .userInitiated).async {
                handleClient(cfd)
            }
        }
        Darwin.close(srv)
        exit(0)
    }
}
