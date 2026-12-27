// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure input source rules for the virtual keyboard's Globe key: which enabled sources it offers
// and where a short press moves. Built into OPDTouchControl and
// tests/kbd_input_source_swift_test.swift.

import Foundation

struct OPDInputSourceItem: Identifiable, Equatable {
    let id: String
    let localizedName: String
    let shortName: String
    let isChinese: Bool
    let isSelected: Bool

    // TIS can repeat an ID. The Globe picker and cycling both need one entry per ID in system order.
    static func uniqueByID(_ items: [Self]) -> [Self] {
        var seen = Set<String>()
        return items.filter { seen.insert($0.id).inserted }
    }
}

enum OPDInputSourcePolicy {
    /// The enabled, select-capable keyboard input sources the manager lists, in system order,
    /// minus the PressAndHold and CharacterPalette modes, deduplicated by ID. Chinese input
    /// methods from any vendor (WeChat Input Method, Sogou, ...) stay in the list whether or not
    /// OPD Pinyin is installed.
    static func offeredSources(_ enabled: [OPDInputSourceItem]) -> [OPDInputSourceItem] {
        OPDInputSourceItem.uniqueByID(
            enabled.filter { !$0.id.contains("PressAndHold") && !$0.id.contains("CharacterPalette") }
        )
    }

    /// Source a Globe short press moves to: the one after the current source, or the first one
    /// when the current source is not offered.
    static func nextSourceID(after currentID: String, in offered: [OPDInputSourceItem]) -> String? {
        guard !offered.isEmpty else { return nil }
        guard let index = offered.firstIndex(where: { $0.id == currentID }) else { return offered[0].id }
        return offered[(index + 1) % offered.count].id
    }
}
