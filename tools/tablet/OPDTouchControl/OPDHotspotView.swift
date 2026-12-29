// SPDX-License-Identifier: BSD-2-Clause-Patent
// The tablet's own hotspot: section "个人热点" of the page "性能与硬件", and its switch in the menu bar panel.
//
// The service opd-hotspot (../opd-hotspot) does the work and keeps name and passphrase in a file for root only. Here they are asked for over its
// socket; the passphrase only when the user wants to see it, and it is forgotten when the page goes.

import Darwin
import Foundation
import SwiftUI
import notify

// MARK: - The service's socket

enum OPDHotspotClient {
    static let path = "/var/run/org.unixnu.opd-hotspot.sock"

    /// One line there, one line back as "key=value" words. If nothing came back, "error" says why: missing (no service), rights (the socket is for
    /// root and administrators), silent. Blocks for seconds: never on the main thread.
    static func ask(_ line: String) -> [String: String] {
        let silent = ["error": "silent"]
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return silent }
        defer { Darwin.close(fd) }
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var most = timeval(tv_sec: 25, tv_usec: 0)   // it may just be waiting for macOS's address server
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &most, socklen_t(MemoryLayout<timeval>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &most, socklen_t(MemoryLayout<timeval>.size))

        var to = sockaddr_un()
        to.sun_family = sa_family_t(AF_UNIX)
        let bytes = path.utf8CString
        let room = MemoryLayout.size(ofValue: to.sun_path)
        guard bytes.count <= room else { return silent }
        withUnsafeMutablePointer(to: &to.sun_path) { p in
            p.withMemoryRebound(to: CChar.self, capacity: room) { c in
                for i in 0..<bytes.count { c[i] = bytes[i] }
            }
        }
        let why = withUnsafePointer(to: &to) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0 ? 0 : errno }
        }
        guard why == 0 else { return ["error": why == ENOENT ? "missing" : why == EACCES || why == EPERM ? "rights" : "silent"] }

        let out = Array((line + "\n").utf8)
        var sent = 0
        while sent < out.count {
            let n = out.withUnsafeBytes { Darwin.write(fd, $0.baseAddress!.advanced(by: sent), out.count - sent) }
            if n <= 0 { return silent }
            sent += n
        }
        var answer: [UInt8] = []
        var buffer = [UInt8](repeating: 0, count: 1024)
        while !answer.contains(10), answer.count < 4096 {
            let n = Darwin.read(fd, &buffer, buffer.count)
            if n <= 0 { return silent }
            answer.append(contentsOf: buffer[0..<n])
        }
        var words: [String: String] = [:]
        for word in String(decoding: answer, as: UTF8.self).split(whereSeparator: { $0 == " " || $0 == "\n" }) {
            let pair = word.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            if pair.count == 2 { words[String(pair[0])] = String(pair[1]) }
        }
        return words
    }

    static func hex(_ text: String) -> String { text.utf8.map { String(format: "%02x", $0) }.joined() }

    static func unhex(_ text: String) -> String {
        let digits = Array(text.utf8)
        var bytes: [UInt8] = []
        for i in stride(from: 0, to: digits.count - 1, by: 2) {
            guard let byte = UInt8(String(decoding: digits[i...(i + 1)], as: UTF8.self), radix: 16) else { return "" }
            bytes.append(byte)
        }
        return String(decoding: bytes, as: UTF8.self)
    }
}

// MARK: - Store

struct OPDHotspotStatus: Equatable {
    var on = false, keep = false, joined = false
    var state = "off", ended = "none", name = ""
    var idle = 10, clients = 0, most = 0, mhz = 0

    init() {}
    init(_ a: [String: String]) {
        func number(_ key: String) -> Int { Int(a[key] ?? "") ?? 0 }
        on = number("on") == 1
        keep = number("keep") == 1
        joined = number("joined") == 1
        state = a["state"] ?? "off"
        ended = a["ended"] ?? "none"
        name = OPDHotspotClient.unhex(a["name"] ?? "")
        idle = number("idle")
        clients = number("clients")
        most = number("most")
        mhz = number("mhz")
    }

    /// What it does, or why it does not, in one sentence. The words are those of ../opd-hotspot/hotspot-core.h.
    var sentence: String {
        switch state {
        case "starting": return OPDL10n.s(en: "Turning on…", zh: "正在打开……")
        case "stopping": return OPDL10n.s(en: "Turning off…", zh: "正在关闭……")
        case "no-wifi": return OPDL10n.s(en: "Wi-Fi is off, so the hotspot cannot work. It resumes automatically when Wi-Fi is turned on.", zh: "Wi-Fi 已关闭，热点用不了。打开 Wi-Fi 后热点会自动恢复。")
        case "not-ready": return OPDL10n.s(en: "Wi-Fi is not ready yet. The hotspot turns on automatically once it is.", zh: "Wi-Fi 还没有准备好，准备好后热点会自动打开。")
        case "bad-channel": return OPDL10n.s(en: "The Wi-Fi network the tablet is connected to uses a radar channel (or another channel the hotspot cannot use), so the hotspot cannot turn on. Switch to another network or disconnect, and it turns on automatically.", zh: "平板连接的 Wi-Fi 在雷达信道（或热点不能用的信道）上，热点开不了。换一个 Wi-Fi，或断开它，热点会自动打开。")
        case "up":
            let band = mhz < 3000 ? "2.4 GHz" : mhz < 5925 ? "5 GHz" : "6 GHz"
            let base = OPDL10n.s(en: "On (\(band)), \(clients) device(s) connected, up to \(most).", zh: "已打开（\(band)），已连接 \(clients) 台设备，最多 \(most) 台。")
            return joined ? base : base + OPDL10n.s(en: " The tablet is not connected to Wi-Fi; without another network, these devices have no internet access.", zh: "平板没有连接 Wi-Fi，如果也没有别的网络，这些设备上不了网。")
        default: break
        }
        switch ended {
        case "idle": return OPDL10n.s(en: "No device was connected for a long time, so the hotspot turned off automatically.", zh: "很久没有设备连接，热点已自动关闭。")
        case "kernel": return OPDL10n.s(en: "This system version does not support the hotspot. Please update the system first.", zh: "当前系统版本不支持热点，请先更新系统。")
        case "share": return OPDL10n.s(en: "The hotspot did not turn on: macOS Internet Sharing failed to start. Try again; if it still fails, restart the tablet.", zh: "热点没有打开：macOS 的网络共享启动失败。请再试一次，还不行就重启平板。")
        case "bridge": return OPDL10n.s(en: "The hotspot did not turn on: it could not join macOS Internet Sharing. Please try again.", zh: "热点没有打开：没能接入 macOS 的网络共享。请再试一次。")
        case "refused": return OPDL10n.s(en: "The hotspot did not turn on: the Wi-Fi chip refused. Try again later; if it still fails, restart the tablet.", zh: "热点没有打开：Wi-Fi 芯片拒绝了。请稍后再试，还不行就重启平板。")
        case "restarts": return OPDL10n.s(en: "The Wi-Fi chip kept restarting, so the hotspot was turned off. You can turn it on again later.", zh: "Wi-Fi 芯片连续重启，热点已关闭。可以稍后再打开。")
        case "stuck": return OPDL10n.s(en: "The Wi-Fi chip has not released the previous hotspot yet. Restart the tablet, then turn it on again.", zh: "Wi-Fi 芯片还没有放开上一次的热点。重启平板后再打开。")
        case "interface": return OPDL10n.s(en: "The hotspot did not turn on: macOS did not create its network interface. Restart the tablet and try again.", zh: "热点没有打开：系统没有建好热点的网络接口。请重启平板后再试。")
        case "outside": return OPDL10n.s(en: "Another program turned off the hotspot.", zh: "热点被其他程序关闭了。")
        default: return OPDL10n.s(en: "When on, other devices can go online through the tablet.", zh: "打开后，其他设备可以通过平板上网。")
        }
    }
}

@MainActor
final class OPDHotspotStore: ObservableObject {
    static let shared = OPDHotspotStore()

    @Published private(set) var installed = false
    @Published private(set) var status = OPDHotspotStatus()
    @Published private(set) var trouble: String?
    @Published private(set) var busy = false
    private static let queue = DispatchQueue(label: "org.unixnu.OPDTouchControl.hotspot", qos: .userInitiated)
    private var asking = false, again = false
    private var token: Int32 = 0

    /// The service posts this when its state or the number of clients has changed: no polling here.
    private init() {
        notify_register_dispatch("org.unixnu.opd.hotspot", &token, DispatchQueue.main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.refresh() }
        }
    }

    /// What is typed on the page and not saved. It lives here, for the page to clear it: a Section hands onDisappear down to its rows.
    struct Draft {
        var name: String?          // nil: not touched, the service's name is shown
        var password = ""
        var known = ""             // the passphrase as the service told it, empty while it has not been asked for
        var visible = false
    }
    @Published var draft = Draft()

    var newName: String? { draft.name == status.name ? nil : draft.name }
    var newPassword: String? { draft.password.isEmpty || draft.password == draft.known ? nil : draft.password }
    var wrong: String? { newName.flatMap { Self.wrong(name: $0) } ?? newPassword.flatMap { Self.wrong(password: $0) } }

    /// For the panel, where a sentence has no room
    var hint: String? {
        if status.state == "up" { return OPDL10n.s(en: "\(status.clients) device(s)", zh: "\(status.clients) 台") }
        if trouble != nil || !["none", "idle"].contains(status.ended) { return OPDL10n.s(en: "Error, see Performance & Hardware", zh: "出错，见「性能与硬件」") }
        return ["no-wifi", "not-ready", "bad-channel"].contains(status.state) ? OPDL10n.s(en: "Waiting for Wi-Fi", zh: "等待 Wi-Fi") : nil
    }

    func refresh() {
        let there = FileManager.default.fileExists(atPath: OPDHotspotClient.path)
        if there != installed { installed = there }
        guard installed else { return }
        if asking { again = true; return }
        send("status", quiet: true)
    }

    func turn(_ on: Bool) { send(on ? "on" : "off") }
    func setKeep(_ keep: Bool) { send("set keep=\(keep ? 1 : 0)") }
    func setIdle(_ minutes: Int) { send("set idle=\(minutes)") }

    func save() {
        var line = "set"
        if let newName { line += " name=" + OPDHotspotClient.hex(newName) }
        if let newPassword { line += " pass=" + OPDHotspotClient.hex(newPassword) }
        send(line) { if $0 != nil { self.forget() } }
    }

    func forget() { draft = Draft(); forgotten += 1 }
    private var forgotten = 0   // an answer to "show" that was asked for before the page went is not kept

    func showOrHide() {
        if draft.visible {
            draft.visible = false
            if draft.password == draft.known { draft.password = ""; draft.known = "" }
        } else if draft.password.isEmpty {
            let asked = forgotten
            send("show") { answer in
                guard self.forgotten == asked, let pass = answer?["pass"] else { return }
                self.draft.known = OPDHotspotClient.unhex(pass)
                self.draft.password = self.draft.known
                self.draft.visible = true
            }
        } else {
            draft.visible = true
        }
    }

    private func send(_ line: String, quiet: Bool = false, done: (([String: String]?) -> Void)? = nil) {
        asking = true
        if !quiet { busy = true }
        Self.queue.async {
            let answer = OPDHotspotClient.ask(line)
            Task { @MainActor in
                self.asking = false
                if !quiet { self.busy = false }
                let good = answer["ok"] == "1" ? answer : nil
                if let good {
                    let now = OPDHotspotStatus(good)
                    if now != self.status { self.status = now }
                    if self.trouble != nil { self.trouble = nil }
                } else {
                    self.trouble = Self.sentence(answer["error"])
                    if answer["error"] == "missing" { self.installed = false }
                }
                done?(good)
                if self.again { self.again = false; self.refresh() }
            }
        }
    }

    private static func sentence(_ error: String?) -> String {
        switch error {
        case "missing": return OPDL10n.s(en: "The hotspot service is not installed.", zh: "热点服务没有安装。")
        case "silent": return OPDL10n.s(en: "The hotspot service did not answer. Please try again later.", zh: "热点服务没有回答，请稍后再试。")
        case "rights": return OPDL10n.s(en: "Only administrators can use the hotspot settings.", zh: "只有管理员可以使用热点设置。")
        case "name": return OPDL10n.s(en: "Invalid hotspot name.", zh: "热点名称无效。")
        case "pass": return OPDL10n.s(en: "Invalid hotspot password.", zh: "热点密码无效。")
        case "leaving": return OPDL10n.s(en: "The hotspot service is restarting. Try again in a few seconds.", zh: "热点服务正在重新启动，请过几秒再打开。")
        default: return OPDL10n.s(en: "The hotspot service does not know this request; it may be an older version.", zh: "热点服务不认识这个请求，它可能是旧版本。")
        }
    }

    /// nil: fine. The service checks both once more.
    static func wrong(name: String) -> String? {
        if name.allSatisfy({ $0 == " " }) { return OPDL10n.s(en: "Enter a hotspot name.", zh: "请输入热点名称。") }
        return name.utf8.count > 32 ? OPDL10n.s(en: "Name too long: at most 32 English letters or 10 Chinese characters.", zh: "名称太长：最多 32 个英文字母，或 10 个汉字。") : nil
    }

    static func wrong(password: String) -> String? {
        if password.utf8.contains(where: { $0 < 32 || $0 > 126 }) { return OPDL10n.s(en: "The password may only contain English letters, digits and ASCII symbols.", zh: "密码只能用英文字母、数字和英文符号。") }
        return (8...63).contains(password.utf8.count) ? nil : OPDL10n.s(en: "The password must have 8 to 63 characters.", zh: "密码要 8 到 63 个字符。")
    }
}

// MARK: - Section of the page

@available(macOS 26.0, *)
struct OPDHotspotSection: View {
    @ObservedObject private var hotspot = OPDHotspotStore.shared

    var body: some View {
        Section(OPDL10n.s(en: "Personal Hotspot", zh: "个人热点")) {
            if hotspot.installed {
                Toggle(OPDL10n.s(en: "Turn on hotspot", zh: "打开热点"), isOn: Binding(get: { hotspot.status.on }, set: { hotspot.turn($0) }))
                    .disabled(hotspot.busy)
                note(hotspot.trouble ?? hotspot.status.sentence)
                TextField(OPDL10n.s(en: "Name", zh: "名称"), text: Binding(get: { hotspot.draft.name ?? hotspot.status.name }, set: { hotspot.draft.name = $0 }))
                    .autocorrectionDisabled()
                passwordRow
                if hotspot.newName != nil || hotspot.newPassword != nil { saveRow }
                settings
            } else {
                note(OPDL10n.s(
                    en: "The hotspot service is not installed. See tools/tablet/opd-hotspot/install.sh for how to install it.",
                    zh: "热点服务没有安装。安装方法见 tools/tablet/opd-hotspot/install.sh。"
                ))
            }
        }
    }

    private var passwordRow: some View {
        HStack {
            if hotspot.draft.visible {
                TextField(OPDL10n.s(en: "Password", zh: "密码"), text: $hotspot.draft.password).autocorrectionDisabled()
            } else {
                SecureField(OPDL10n.s(en: "Password", zh: "密码"), text: $hotspot.draft.password, prompt: Text(OPDL10n.s(en: "Set, tap the icon on the right to view", zh: "已设置，点右边查看")))
            }
            Button { hotspot.showOrHide() } label: { Image(systemName: hotspot.draft.visible ? "eye.slash" : "eye") }
                .buttonStyle(.borderless)
                .accessibilityLabel(hotspot.draft.visible ? OPDL10n.s(en: "Hide password", zh: "隐藏密码") : OPDL10n.s(en: "Show password", zh: "显示密码"))
        }
    }

    private var saveRow: some View {
        HStack {
            note(hotspot.wrong ?? (hotspot.status.on ? OPDL10n.s(en: "Saving restarts the hotspot; connected devices have to reconnect.", zh: "保存后热点会重新打开，已连接的设备要重新连接。") : OPDL10n.s(en: "Name or password changed, not saved yet.", zh: "名称或密码已修改，还没有保存。")))
            Spacer()
            Button(OPDL10n.s(en: "Save", zh: "保存")) { hotspot.save() }
                .disabled(hotspot.wrong != nil || hotspot.busy)
        }
    }

    private var settings: some View {
        Group {
            Picker(OPDL10n.s(en: "Turn off automatically when no device is connected", zh: "没有设备连接时自动关闭"), selection: Binding(get: { hotspot.status.idle }, set: { hotspot.setIdle($0) })) {
                ForEach(idleChoices, id: \.self) { Text($0 == 0 ? OPDL10n.s(en: "Never", zh: "从不") : OPDL10n.s(en: "After \($0) min", zh: "\($0) 分钟后")).tag($0) }
            }
            Toggle(OPDL10n.s(en: "Keep on after restarting the tablet", zh: "重启平板后保持打开"), isOn: Binding(get: { hotspot.status.keep }, set: { hotspot.setKeep($0) }))
            note(OPDL10n.s(
                en: "The hotspot uses the same channel as the Wi-Fi network the tablet is connected to, with WPA2 encryption. While it is on, the tablet does not sleep automatically and uses more power. Administrators of this tablet can see the hotspot password.",
                zh: "热点和平板连接的 Wi-Fi 用同一个信道，加密方式是 WPA2。热点打开时平板不会自动睡眠，更耗电。这台平板的管理员能看到热点密码。"
            ))
        }
        .disabled(hotspot.busy)
    }

    private var idleChoices: [Int] { Array(Set([5, 10, 30, 60, 0, hotspot.status.idle])).sorted { ($0 == 0 ? Int.max : $0) < ($1 == 0 ? Int.max : $1) } }

    private func note(_ text: String) -> some View {
        Text(text).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
    }
}
