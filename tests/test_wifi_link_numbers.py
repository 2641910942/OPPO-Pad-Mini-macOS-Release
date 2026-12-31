#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The driver has to hand the right things to Opd2515WifiRate.h, and ask the firmware only when it may. This looks at the text of the driver; what happens
with the things handed over is run in wifi_rate_host_test."""
import re
import unittest
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / "board/opd2515/package"
HEADER = (PACKAGE / "Opd2515WifiRate.h").read_text(encoding="utf-8") if (PACKAGE / "Opd2515WifiRate.h").exists() else ""
DRIVER = (PACKAGE / "Opd2515Wifi.cpp").read_text(encoding="utf-8")
NET = (PACKAGE / "Opd2515WifiNet.cpp").read_text(encoding="utf-8")
CONSOLE = (PACKAGE / "Opd2515Stage6.cpp").read_text(encoding="utf-8")


def body(text: str, head: str) -> str:
    found = re.search(r"^" + re.escape(head) + r" \{\n(.*?)^\}", text, re.S | re.M)
    assert found, head
    return found.group(1)


class LinkNumbers(unittest.TestCase):
    def test_every_source_is_connected(self) -> None:
        reap = body(DRIVER, "void dpReapTxCompLocked()")
        take = "\n            gWifi.radio.rate.take(desc, gWifi.txSlotBusy[idx] && !gWifi.txSlotIsAwdl[idx] && gWifi.txSlotAp[idx] == 0u);"   # not a device of the own hotspot
        self.assertIn(take, reap)
        self.assertLess(reap.index(take), reap.index("gWifi.txSlotBusy[idx] = false;"))
        self.assertIn("\n    gWifi.radio.noise.take(tlvs, len0, frm, frmAvail, gWifi.connBssid, freqMhz == gWifi.connFreqMhz);\n",
                      body(DRIVER, "void parseMgmtRxEvent(const uint8_t *tlvs, uint32_t tlvLen)"))
        self.assertRegex(body(DRIVER, "void wmiProcessOneEvent(bool verboseEvents)"),
                         r"evtId == kWmiEvtUpdateStats\) \{\s+if \(!gWifi\.radio\.power\.take\(tlvs, tlvLen, wifiNowMs\(\)\)\) wifiDumpUpdateStats\(")
        self.assertIn("\n    opd2515_rate::Radio radio;", DRIVER)

    def test_a_join_starts_with_an_empty_ring(self) -> None:
        connect = body(DRIVER, "void wifiDoConnect(const PendingConnectReq &req)")
        steps = ["if (replacingLink && wifiDoDisconnect()) return failEarly();\n",
                 "\n        if (gWifi.dpReady && gWifi.txLock) {\n            IOLockLock(gWifi.txLock);\n"
                 "            for (uint32_t n = 0u; n < kDpTxCount; n += 256u) dpReapTxCompLocked();\n            IOLockUnlock(gWifi.txLock);\n        }\n"
                 "        if (gWifi.lock) IOLockLock(gWifi.lock);\n",
                 "\n            gWifi.radio.join(sec.oldKind);\n"]
        for step in steps:
            self.assertEqual(connect.count(step), 1, step)
        self.assertEqual(sorted(steps, key=connect.index), steps)
        self.assertIn("while (r.tp != hwHp && reaped < 256u) {", body(DRIVER, "void dpReapTxCompLocked()"))

    def test_macos_gets_the_answers(self) -> None:
        self.assertRegex(body(NET, "int handleApple80211(bool isSet, Apple80211Req &rq)"),
                         r"\n    \} else if \(!answerRadio\(rq, st\.state == OPD_STA_UP, w, &rc\)\) \{\s+switch \(type\) \{\s+case kPower:")
        answer = body(NET, "bool answerRadio(Apple80211Req &rq, bool up, uint32_t *w, int *rc)")
        self.assertIn("switch (opd2515_wifi_tell(rq.req_type, up, w, &count)) {", answer)
        self.assertRegex(answer, r"kNumber: +\*rc = answerValue\(rq, w\[0\]\); return true;")
        self.assertRegex(answer, r"kWords: +\*rc = copyOutReq\(rq, w, count \* 4u\); return true;")
        self.assertRegex(answer, r"kUnknown: +\*rc = ENOENT; return true;")
        self.assertIn("return gWifi.radio.tell(type, up, wifiNowMs(), w, count);",
                      body(DRIVER, 'extern "C" int opd2515_wifi_tell(int32_t type, bool up, uint32_t *w, uint32_t *count)'))

    def test_not_with_a_dark_screen_or_a_sleeping_radio(self) -> None:
        self.assertEqual(body(DRIVER, "bool wifiMayAskPower()").strip(),
                         "return gWifi.radio.on && gWifi.staState == OPD_STA_UP && !recovering() && !socAsleep() && opd2515_buttons_is_screen_off() == 0;")
        self.assertTrue(body(DRIVER, 'extern "C" void opd2515_wifi_ask_power(void)').startswith("    if (!wifiMayAskPower()) return;\n"))
        loop = DRIVER[DRIVER.index("\nvoid wifiWorkerLoop("):DRIVER.index("\nvoid wifiDumpEventStats()")]
        tick = "\n        gWifi.radio.power.tick(wifiNowMs(), wifiMayAskPower, wifiAskPower);\n"
        self.assertIn(tick, loop)
        self.assertLess(loop.index("if (wifiSocTick()) {"), loop.index(tick))

    def test_only_a_program_or_the_console_asks(self) -> None:
        self.assertEqual(len(re.findall(r"wmiSendCmd\(kWmiCmdRequestStats", DRIVER)), 2)
        self.assertIn("return wmiSendCmd(kWmiCmdRequestStats, cmd, buildWmiRequestStatsCmd(cmd, 0x04u, 0u, gWifi.vdevPdevId));",   # 4 = the radio
                      body(DRIVER, "bool wifiAskPower()"))
        self.assertEqual(len(re.findall(r"\bwifiAskPower\b", DRIVER)), 2)
        self.assertEqual(NET.count("opd2515_wifi_ask_power("), 1)

    def test_the_wait_is_outside_the_lock(self) -> None:
        handler = body(NET, "int handleApple80211(bool isSet, Apple80211Req &rq)")
        self.assertRegex(handler, r"if \(!isSet && rq\.req_type == kTxPower\) opd2515_wifi_ask_power\(\);")
        self.assertLess(handler.index("opd2515_wifi_ask_power();"), handler.index("IOLockLock(gNet.ioctlLock);"))

    def test_a_question_is_waited_for_and_not_lost(self) -> None:
        ask = body(DRIVER, 'extern "C" void opd2515_wifi_ask_power(void)')
        self.assertIn("    IOLockLock(gWifi.lock);\n    const bool coming = p.want(wifiNowMs());\n    IOLockUnlock(gWifi.lock);\n"
                      "    for (uint32_t ms = 0u; coming && !p.idle() && ms < opd2515_rate::kWaitMs; ms += 2u) IOSleep(2);\n", ask)
        # The driver drops a question without the lock: the time after the step, or a program that asks in between blocks the next ones
        self.assertIn("void forget() { go(kIdle); __atomic_store_n(&askedMs, 0u, __ATOMIC_RELEASE); }", HEADER)

    def test_the_switch_can_be_reached(self) -> None:
        self.assertRegex(DRIVER, r'strcmp\(subcmd, "rate 0"\) == 0 \|\| strcmp\(subcmd, "rate 1"\) == 0\) gWifi\.radio\.on = subcmd\[5\] == \'1\';')
        self.assertIn('strncmp(arg, "wifi rate ", 10) == 0', CONSOLE)


if __name__ == "__main__":
    unittest.main()
