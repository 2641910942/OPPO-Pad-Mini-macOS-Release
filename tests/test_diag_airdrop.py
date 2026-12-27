#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Offline AirDrop dashboard tests using the read-only console's record formats."""
from __future__ import annotations

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import diag_airdrop as diag


# Opd2515Wifi.cpp (s6 wifi status / awdl status) and Opd2515HwMon.cpp (sys health).
RADIO = (
    "[wifi] diag: v=1 st=4 h=0xffff att=1\r\n"
    "[awdl] en=1 vdev1(cr=1 st=1 up=1) freq=5745(ch149,bw=80) mac=02:00:00:00:00:01 tsfCal=1\r\n"
)
HEALTH = "[sys] health: uptime=120ms subsys=5 fault_mask=0x0 smmu_err={} cb=[0:0x0 3:0x0]\r\n"


class AirDropTests(unittest.TestCase):
    def dashboard(self, console):
        with tempfile.TemporaryDirectory() as td, patch.object(diag, "_run", side_effect=console), \
             patch.object(diag, "collect_host_snapshot", return_value={}), redirect_stdout(io.StringIO()), \
             patch.object(sys, "argv", ["diag_airdrop.py", "--skip-ssh", "--out-dir", td]):
            code = diag.main()
            result = json.loads((Path(td) / "diag_summary.json").read_text())
            return code, result["verdicts"][0]

    def test_dashboard_requests_health_and_reports_fault(self) -> None:
        def console(cmd, timeout):
            self.assertEqual(Path(cmd[1]).name, "usb_console.py")
            # Only the command handled by the production console emits this ledger.
            reply = HEALTH.format(1) if "send:sys health" in cmd else ""
            return 0, RADIO + reply, ""

        code, layer = self.dashboard(console)
        self.assertEqual((code, layer["status"]), (2, "RED"))
        self.assertEqual(layer["metrics"]["smmu_err"], 1)

    def test_high_error_rate_does_not_mask_a_firmware_assert(self) -> None:
        # AWDL stats may arrive without a status line. A warning must never lower a hard failure.
        stats = ("[awdl] stats: rx_psf=1 rx_mif=1 tx_psf=1 tx_mif=1 "
                 "tx_data=1 rx_data=1 comp=20/5 rec=0\r\n")
        for prefix, expected in (("", (0, "YELLOW")), ("cmnos_assert\r\n", (2, "RED"))):
            def console(cmd, timeout):
                return 0, prefix + stats + HEALTH.format(0), ""

            code, layer = self.dashboard(console)
            self.assertEqual((code, layer["status"]), expected)
            self.assertTrue(any("High AWDL" in msg for msg in layer["findings"]))

    def test_health_alone_cannot_establish_awdl_state(self) -> None:
        for count, status in ((0, "YELLOW"), (1, "RED")):
            layer = diag.parse_serial_layers(HEALTH.format(count))[0]
            self.assertEqual(layer.status, status)
            self.assertNotIn("AWDL vdev1 inactive", " ".join(layer.findings))

    def test_keep_peak_and_require_a_system_sample_for_green(self) -> None:
        trace = RADIO + HEALTH.format(0) + "[sys] snap: uptime_ms=121 smmu_err=2\r\n" + HEALTH.format(0)
        layer = diag.parse_serial_layers(trace)[0]
        self.assertEqual(layer.status, "RED")
        self.assertEqual(layer.metrics["smmu_err"], 2)
        self.assertEqual(diag.parse_serial_layers(RADIO + HEALTH.format(0))[0].status, "GREEN")
        for extra in ("", "[wifi] ssid='smmu_err=1'\n", HEALTH.format("0x1"),
                      HEALTH.format("-1"), HEALTH.format(2**32), HEALTH.format("9" * 5000)):
            layer = diag.parse_serial_layers(RADIO + extra)[0]
            self.assertEqual(layer.status, "YELLOW")
            self.assertNotIn("smmu_err", layer.metrics)
        self.assertEqual(diag.parse_serial_layers(RADIO.replace("up=1", "up=0"))[0].status, "RED")
        self.assertEqual(diag.parse_serial_layers("")[0].status, "SKIP")


if __name__ == "__main__":
    unittest.main()
