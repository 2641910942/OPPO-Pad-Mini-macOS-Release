#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""When a Bluetooth controller that refuses every legacy LE command is started anew is in Opd2515BtProto.h and tested by bt_host_test. This looks
at the driver's side of it: that the worker asks, and does it. Comments do not count as code."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Bluetooth.c"


def code(text: str) -> str:
    return re.sub(r"\s+", " ", re.sub(r"/\*.*?\*/|//[^\n]*", " ", text, flags=re.S))


class RefuseWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = code(SOURCE.read_text(encoding="utf-8"))

    def test_the_worker_starts_it_anew(self) -> None:
        self.assertEqual(self.text.count("opd_bt_le_refused_take("), 1)
        found = re.findall(r"if \(([^{}]*)opd_bt_le_refused_take\(&gEngine, bt_now_ms\(\)\)\) \{(.*?)\}", self.text)
        self.assertEqual(len(found), 1)
        when, then = found[0]
        for part in ("gCtrlUp", "gHwReady", "!gStopReq"):   # a controller that is up and is to stay so
            self.assertIn(part, when.split(" && "))
        self.assertRegex(then, r'^ sm8845_usbcon_printf\([^;]*; bt_hw_recover\("[^"]*", true\); continue; $')
        worker = self.text.index("static void bt_worker_thread(")
        self.assertGreater(self.text.index("opd_bt_le_refused_take("), worker)

    def test_commands(self) -> None:
        wake = r" gResetReq = true; (?:wakeup\(&gWorkerWake\)|bt_worker_wake\(\));"
        self.assertRegex(self.text, r'strcmp\(arg, "refuse"\) == 0\) \{ gEngine\.le_provoke = OPD_BT_LE_PROVOKE_RESETS;' + wake)
        self.assertRegex(self.text, r'strcmp\(arg, "reset"\) == 0\) \{ gEngine\.le_provoke = 0u; gEngine\.le_resets = 0u;' + wake)


if __name__ == "__main__":
    unittest.main()
