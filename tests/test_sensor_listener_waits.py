#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The thread that serves the sensor processor's file requests waits for as long as the tablet is on. It sleeps until a message has come: it must
not look every few milliseconds, and it must not sleep through a message that comes just before it falls asleep."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Sensors.cpp"


class ListenerWaits(unittest.TestCase):
    def setUp(self) -> None:
        self.text = SOURCE.read_text(encoding="utf-8")

    def body(self, name: str) -> str:
        found = re.search(rf"^static [^;{{}}]*\b{name}\([^;{{}}]*\) \{{\n(.*?)^\}}", self.text, re.S | re.M)
        self.assertIsNotNone(found, name)
        return found.group(1)

    def test_an_answer_wakes_the_one_who_waits(self) -> None:
        body = self.body("frpcRecvCb")
        self.assertRegex(body[body.index("frpcRsp[pd].seq, 1u"):], r"thread_wakeup\([^;]*frpcRsp\[pd\]\.seq")

    def test_the_wait_is_no_poll(self) -> None:
        body = self.body("frpcInvokePd")
        self.assertNotIn("IOSleep", body)
        listener = int(re.search(r"assert_wait_timeout\(come, THREAD_UNINT, keepWaitingOnStop \? (\d+)", body).group(1))
        self.assertGreaterEqual(listener, 100)

    def test_no_message_is_slept_through(self) -> None:
        body = self.body("frpcInvokePd")
        waits, looks, sleeps = body.index("assert_wait_timeout("), body.rindex("__atomic_load_n(&rsp.seq"), body.index("thread_block(")
        self.assertTrue(waits < looks < sleeps)
        self.assertRegex(body[looks:sleeps], r"!= seq\) \{[^}]*clear_wait\(current_thread\(\), THREAD_AWAKENED\);\s*continue;")


if __name__ == "__main__":
    unittest.main()
