#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Where the Wi-Fi driver uses Opd2515WifiFollow.h: the event of the firmware, the turn in the worker loop, the switch, the test command."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Wifi.cpp"


def code(text: str) -> str:
    """Without comments: a call that is commented out is none. No string in the parts looked at has two slashes."""
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def body(text: str, head: str) -> str:
    start = text.index(head)
    return text[start:text.index("\n}\n", start)]


class FollowWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = code(SOURCE.read_text(encoding="utf-8"))
        cls.tick = body(cls.text, "void wifiFollowTick() {")

    def order(self, text: str, *parts: str) -> None:
        at = -1
        for part in parts:
            found = text.find(part, at + 1)
            self.assertGreater(found, at, part)
            at = found

    def test_event(self) -> None:
        start = self.text.index("evtId == opd2515_follow::kWmiEvtCsaHandling")
        self.order(self.text[start:self.text.index("} else if", start)], "gWifi.staState == OPD_STA_UP", "parseSwitchEvent(tlvs, tlvLen, gWifi.connBssid)",
                   "if (!opd2515_follow::believable(tlvs, tlvLen, gWifi.connPmf)) an.present = false;", "gFollow.announced(an, gWifi.connBssid, wifiNowMs())")

    def test_turn_in_the_loop(self) -> None:
        self.assertEqual(self.text.count("wifiFollowTick("), 2, "one definition, one call")
        self.order(self.text, "void wifiFollowTick() {", "wmiDrainEvents(16u, false)", "wifiPollDp()", "wifiFollowTick();", "wifiAwdlTickWorker(nowMs);")

    def test_switch_and_test_command(self) -> None:
        self.order(self.tick, "gFollow.linkDown();", "want = gFollow.wants();", "if (gFollow.mustTell(want))", "buildCsaOffload(cmd, 0u, want)",
                   "gFollow.hasTold(want);", "if (!gFollow.on) gFollow.forgetDoubts();", "wifiFollowSayNo();", "ask = __atomic_exchange_n(&gFollow.ask, 0u, __ATOMIC_ACQUIRE);", "wifiFollowMadeUp(ask)", "gFollow.take()", "gFollow.silence(")
        made_up = body(self.text, "bool wifiFollowMadeUp(uint32_t channel) {")
        self.order(made_up, "gFollow.on && channel ==", "gFollow.announced(", "true);")

    def test_the_rest_of_the_state(self) -> None:
        self.assertIn("gFollow.counts = opd2515_follow::firmwareCounts(tlvs + off, len);", body(self.text, "void parseServiceReadyEvent("))
        self.assertIn("gFollow.linkUp(gWifi.connBwMhz);", body(self.text, "void wifiApplyPostConnectParams() {"))
        self.assertIn("gFollow.firmwareStarts();", body(self.text, "void opd2515_wifi_reset_state(void) {"))
        self.assertIn("if (chInfo.primaryFreqMhz == gWifi.connFreqMhz) gFollow.heard();", self.text)
        self.order(self.tick, "gFollow.move(io)", "if (o != kMoved)", "gWifi.connFreqMhz = ", "gFollow.moved(end);")

    def test_no_and_doubt(self) -> None:
        for what in ("g.what == kStay", "g.what == kLeave"):
            start = self.tick.index(what)
            self.order(self.tick[start:self.tick.index("return;", start)], "gFollow.nothing();", "wifiFollowSayNo();")
        self.order(self.tick, "apMakeRoom(g.mhz);", "gFollow.move(io)")
        self.order(body(self.text, "void wifiFollowGiveUp("), "gFollow.ledNowhere(gWifi.connBssid, wifiNowMs());", "wifiInvalidateBss(OPD_STA_UP);", "wifiQueueLinkLoss(")


if __name__ == "__main__":
    unittest.main()
