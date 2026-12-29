#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source checks for the WPSS vote, AWDL quiesce and restart notice wiring in the kernel drivers.

The decisions live in Opd2515RprocProto.h and Opd2515WifiRecoveryProto.h and are tested by the host suites.
These checks cut the calling functions out of the .cpp files and pin where those helpers are used.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

PKG = Path(__file__).resolve().parents[1] / "board/opd2515/package"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(f"unbalanced braces after {signature}")


class WpssVoteWiringTests(unittest.TestCase):
    rproc = (PKG / "Opd2515Rproc.cpp").read_text(encoding="utf-8")
    wifi = (PKG / "Opd2515Wifi.cpp").read_text(encoding="utf-8")
    net = (PKG / "Opd2515WifiNet.cpp").read_text(encoding="utf-8")

    def test_votes_are_released_only_through_the_tracker(self) -> None:
        drop = function_body(self.rproc, "void dropWpssVotes() {")
        self.assertIn("if (!gWpssVotes.drop()) return;", drop)
        rest = self.rproc.replace(drop, "")
        self.assertNotIn("voteWpssRails(0, 0)", rest)
        lines = rest.splitlines()
        releases = [i for i, line in enumerate(lines) if 'voteBcm("CE0", gCe0.address, false);' in line]
        self.assertTrue(releases)
        for i in releases:  # what is left is the ADSP's own release, next to its rails
            self.assertIn("voteAdspRails(0, 0);", "\n".join(lines[max(0, i - 2):i + 1]), lines[i])

    def test_every_failed_start_after_the_vote_drops_it(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        taken = start.index("if (gWpssVotes.take()) voteBcm(\"CE0\", gCe0.address, true);")
        ready = start.index("WPSS READY")
        failing = start[taken:ready]
        wait = failing.index("const bool ready = waitUntil(8000")
        failing = failing[:wait] + failing[failing.index("});", wait):]  # the boot wait's own return false
        returns = failing.count("return false;")
        self.assertGreaterEqual(returns, 5)  # AOSS open, AOSS wait, auth/load, AUTH_AND_RESET, boot FAILED
        self.assertEqual(failing.count("dropWpssVotes();"), returns)
        boot_failed = failing[failing.index("WPSS boot FAILED"):]
        self.assertLess(boot_failed.index("dropWpssVotes();"), boot_failed.index("return false;"))

    def test_no_handover_release_between_the_vote_and_the_snapshot(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        guard = start.index("e.handedOver = true;")
        taken = start.index("gWpssVotes.take()")
        snapshot = start.index("const uint32_t preResetSlave = e.slaveBits;")
        reopened = start.index("e.handedOver = false;")
        reset = start.index("QCOM_SCM_PAS_AUTH_AND_RESET")
        self.assertLess(guard, taken)
        self.assertLess(snapshot, reopened)
        self.assertLess(reopened, reset)
        self.assertEqual(start.count("e.handedOver = false;"), 1)

    def test_handover_stop_and_restart(self) -> None:
        service = function_body(self.rproc, "void serviceEdgeSmp2p(EdgeState &e) {")
        self.assertRegex(service, r"OPD_EDGE_WPSS &&\s+opd2515_rproc::shouldReleaseHandover\([^)]*\)\) \{\s+"
                                  r"e\.handedOver = true;\s+dropWpssVotes\(\);")
        stop = function_body(self.rproc, "void runWpssStop() {")
        self.assertLess(stop.index("QCOM_SCM_PAS_SHUTDOWN"), stop.index("dropWpssVotes();"))
        restart = function_body(self.rproc, "void runWpssRestart() {")
        self.assertLess(restart.index("runWpssStop();"), restart.index("runWpssBringup();"))

    def test_missed_zero_is_recognised_in_the_boot_wait(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        wait = start[start.index("const bool ready = waitUntil(8000"):start.index("e.booting = false;\n    uint64_t ns")]
        self.assertIn("opd2515_rproc::isNewWpssSlave(e.slaveBits, preResetSlave)", wait)
        self.assertIn("dumpEdgeFatal(e);", wait)

    def test_awdl_quiesce_always_queues_a_stop(self) -> None:
        quiesce = function_body(self.wifi, 'extern "C" void opd2515_wifi_awdl_sleep_quiesce_hw(void) {')
        self.assertIn("opdAwdlQuiesce(gWifi.awdlEnabled || gWifi.awdlVdevUp,", quiesce)
        self.assertIn("opd2515_wifi_awdl_configure(enable, mode, nullptr);", quiesce)
        self.assertNotRegex(quiesce, re.escape("if (!gWifi.awdlEnabled && !gWifi.awdlVdevUp) return;"))

    def test_airportd_hears_of_a_restart_before_the_link_goes_down(self) -> None:
        begin = function_body(self.net, 'extern "C" uint32_t opd2515_wifi_net_begin_recovery(void) {')
        self.assertLess(begin.index("gNet.recovery.begin();"),
                        begin.index("if (gNet.recovery.sayGone(gNet.power, gNet.attached, gNet.sleeping)) postDriverAvailable(false);"))
        recover = function_body(self.wifi, "void recoverWifi() {")
        self.assertLess(recover.index("opd2515_wifi_net_begin_recovery();"), recover.index("gWifi.cb.onLinkLost(1);"))
        self.assertIn("gNet.recovery.gone = !avail;", function_body(self.net, "void postDriverAvailable("))
        end = function_body(self.net, 'extern "C" void opd2515_wifi_net_end_recovery(uint32_t epoch, bool ready) {')
        self.assertIn("opdWifiNotify(announce, ready, [](bool up) { postDriverAvailable(up); },", end)

    def test_the_switch_reaches_the_rule(self) -> None:
        self.assertIn("if (tell >= 0) gNet.recovery.tell = tell != 0;",
                      function_body(self.net, 'extern "C" void opd2515_wifi_net_rejoin(int tell) {'))
        self.assertIn("opd2515_wifi_net_rejoin(subcmd[6] ? subcmd[7] - '0' : -1);", self.wifi)


if __name__ == "__main__":
    unittest.main()
