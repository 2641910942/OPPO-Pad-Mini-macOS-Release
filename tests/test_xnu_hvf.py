#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/test_xnu_hvf.py."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import test_xnu_hvf as hvf


class TestXnuHvfTests(unittest.TestCase):
    def test_build_hvf_command_modes(self) -> None:
        cmd_armvirt = hvf.build_hvf_command(
            kernel=Path("/tmp/kernel.macho"),
            output_dir=Path("/tmp/out"),
            timeout_sec=30,
            mode="armvirt",
        )
        self.assertIn("--qemu-accel", cmd_armvirt)
        self.assertIn("hvf", cmd_armvirt)
        self.assertIn("--armvirt", cmd_armvirt)
        self.assertIn("--require-crypto14", cmd_armvirt)

        cmd_armdt = hvf.build_hvf_command(
            kernel=Path("/tmp/kernel.macho"),
            output_dir=Path("/tmp/out"),
            mode="armdt",
        )
        self.assertIn("--armdt-platform", cmd_armdt)

    def test_status_structure(self) -> None:
        st = hvf.collect_status()
        for key in ("hvf_supported", "unixnu_present", "ready_for_offline_audit", "ready_for_hvf_boot"):
            self.assertIn(key, st)
        self.assertTrue(st["ready_for_offline_audit"])


if __name__ == "__main__":
    unittest.main()
