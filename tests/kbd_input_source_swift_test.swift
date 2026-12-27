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

private func testDeduplicateByID() {
    let abcItem = OPDInputSourceItem(id: abc, localizedName: "ABC",
                                     shortName: "ABC", isChinese: false, isSelected: false)
    let pinyinItem = OPDInputSourceItem(id: opdPinyin, localizedName: "OPD Pinyin",
                                        shortName: "OPD", isChinese: true, isSelected: true)
    // Observed on OPD2515: the Globe picker showed ABC followed by six checked OPD Pinyin rows.
    let repeated = [abcItem] + Array(repeating: pinyinItem, count: 6)
    check(OPDInputSourceItem.uniqueByID(repeated) == [abcItem, pinyinItem],
          "uniqueByID must offer selected Pinyin once")
    check(OPDInputSourcePolicy.offeredSources(repeated) == [abcItem, pinyinItem],
          "offeredSources must offer selected Pinyin once")

    let other = OPDInputSourceItem(id: "example.other", localizedName: pinyinItem.localizedName,
                                   shortName: "Other", isChinese: true, isSelected: false)
    let renamed = OPDInputSourceItem(id: abcItem.id, localizedName: "Later name",
                                     shortName: "ABC", isChinese: false, isSelected: false)
    check(OPDInputSourceItem.uniqueByID([pinyinItem, abcItem, pinyinItem, other, renamed]) == [pinyinItem, abcItem, other],
          "Keep first occurrence and system order, even when distinct IDs share a name")
    check(OPDInputSourcePolicy.offeredSources([pinyinItem, abcItem, pinyinItem, other, renamed]) == [pinyinItem, abcItem, other],
          "offeredSources keeps first occurrence and system order")
    check(OPDInputSourceItem.uniqueByID([]).isEmpty, "An empty refresh must clear prior sources")
}

@main
struct KbdInputSourceSwiftTest {
    static func main() {
        testOfferedSources()
        testGlobeNext()
        testDeduplicateByID()
        if failures > 0 {
            fputs("kbd_input_source_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: kbd_input_source_swift_test (offered sources, Globe next, uniqueByID)")
    }
}
