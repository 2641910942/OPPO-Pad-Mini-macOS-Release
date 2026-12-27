#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The firmware forgets the limits for the body whenever it starts, and it applies none by itself: the driver has to order them in the
part that runs after every start. And no command with a channel in it may go around the limit of the country."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Wifi.cpp"
CONSOLE = SOURCE.with_name("Opd2515Stage6.cpp")


class BodyLimits(unittest.TestCase):
    def setUp(self) -> None:
        self.text = SOURCE.read_text(encoding="utf-8")

    def body(self, head: str) -> str:
        found = re.search(r"^" + re.escape(head) + r" \{\n(.*?)^\}", self.text, re.S | re.M)
        self.assertIsNotNone(found, head)
        return found.group(1)

    def test_ordered_after_every_start(self) -> None:
        self.assertIn("wifiSendSar();", self.body("void wifiSendPostReadyRfConfig()"))
        self.assertRegex(self.body("bool wifiRunWmiInitAndVdev()"), r"if \(!gWifi\.chanListSent\) \{\s*wifiSendPostReadyRfConfig\(\);")
        self.assertIn("gWifi.chanListSent = false;", self.body('extern "C" void opd2515_wifi_reset_state(void)'))

    def test_a_start_goes_back_to_the_pair_for_every_case(self) -> None:
        body = self.body("void wifiSendPostReadyRfConfig()")
        self.assertLess(body.index("gWifi.power.rows = opd2515_txpower::kBody;"), body.index("wifiSendSar();"))

    def test_another_country(self) -> None:
        self.assertRegex(self.text, r"statusCode == 0u &&\s+gWifi\.power\.rules\.take\([^;]*\)\)\s+__atomic_store_n\(&gWifi\.pendChanList, true")
        self.assertRegex(self.text, r"if \(gWifi\.chanListSent && __atomic_exchange_n\(&gWifi\.pendChanList, false, __ATOMIC_ACQ_REL\)\) \(void\)wifiSendChanList\(\);")

    def test_the_console_knows_the_command(self) -> None:
        text = CONSOLE.read_text(encoding="utf-8")
        self.assertRegex(text, r'"wifi sar"\) == 0 \|\| strncmp\(arg, "wifi sar ", 9\)|strncmp\(arg, "wifi ", 5\)')

    def test_every_channel_passes_the_rules(self) -> None:
        send = self.body("bool wmiSendCmd(uint32_t cmdId, const uint8_t *tlvBuf, uint32_t tlvLen)")
        self.assertRegex(send, r"hasChannels\(cmdId\)\) gWifi\.power\.rules\.lower\(")
        self.assertLess(send.index("memcpy(pkt"), send.index("rules.lower("))
        self.assertLess(send.index("rules.lower("), send.index("htcSend("))


if __name__ == "__main__":
    unittest.main()
