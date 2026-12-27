// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDInputSourcePolicy, compiled against the production file:
//   1. Every enabled typing source is offered, third-party Chinese input methods included,
//      with and without OPD Pinyin installed
//   2. A Globe short press moves to the next offered source, never to OPD Pinyin by itself

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func item(_ id: String, chinese: Bool, selected: Bool = false) -> OPDInputSourceItem {
    OPDInputSourceItem(id: id, localizedName: id, shortName: id, isChinese: chinese, isSelected: selected)
}

private let abc = "com.apple.keylayout.ABC"
private let opdPinyin = "org.unixnu.inputmethod.OPDRime.Pinyin"
private let weChat = "com.tencent.inputmethod.wetype.pinyin"
private let sogou = "com.sogou.inputmethod.sogou.pinyin"
private let applePinyin = "com.apple.inputmethod.SCIM.ITABC"
private let pressAndHold = "com.apple.PressAndHold"

private func testOfferedSources() {
    let withOPD = [
        item(abc, chinese: false),
        item(opdPinyin, chinese: true),
        item(weChat, chinese: true, selected: true),
        item(sogou, chinese: true),
        item(applePinyin, chinese: true),
        item(pressAndHold, chinese: false),
    ]
    let offered = OPDInputSourcePolicy.offeredSources(withOPD).map(\.id)
    check(offered == [abc, opdPinyin, weChat, sogou, applePinyin],
          "with OPD Pinyin installed every typing source stays, in order: \(offered)")

    let withoutOPD = withOPD.filter { $0.id != opdPinyin }
    let offeredWithout = OPDInputSourcePolicy.offeredSources(withoutOPD).map(\.id)
    check(offeredWithout == [abc, weChat, sogou, applePinyin],
          "without OPD Pinyin every typing source stays, in order: \(offeredWithout)")

    check(OPDInputSourcePolicy.offeredSources([]).isEmpty, "no enabled sources")
}

private func testGlobeNext() {
    let offered = OPDInputSourcePolicy.offeredSources([
        item(abc, chinese: false),
        item(opdPinyin, chinese: true),
        item(weChat, chinese: true),
        item(sogou, chinese: true),
    ])
    check(OPDInputSourcePolicy.nextSourceID(after: weChat, in: offered) == sogou,
          "Globe from WeChat Input Method moves to the next source")
    check(OPDInputSourcePolicy.nextSourceID(after: abc, in: offered) == opdPinyin, "Globe from ABC")
    check(OPDInputSourcePolicy.nextSourceID(after: sogou, in: offered) == abc, "Globe wraps around")
    check(OPDInputSourcePolicy.nextSourceID(after: pressAndHold, in: offered) == abc,
          "a source outside the list moves to the first source")
    check(OPDInputSourcePolicy.nextSourceID(after: abc, in: []) == nil, "no sources, no target")
}

@main
struct KbdInputSourceSwiftTest {
    static func main() {
        testOfferedSources()
        testGlobeNext()
        if failures > 0 {
            fputs("kbd_input_source_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: kbd_input_source_swift_test (offered sources, Globe next)")
    }
}
