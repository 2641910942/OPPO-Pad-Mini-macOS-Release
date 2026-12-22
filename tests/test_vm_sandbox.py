#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/vm_sandbox.py."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import vm_sandbox as vs


class VmSandboxTests(unittest.TestCase):
    def test_snap_name_sanitization(self) -> None:
        self.assertEqual(vs.snap_vm_name("opd2515-sandbox", "clean"), "opd2515-sandbox-snap-clean")
        self.assertEqual(vs.snap_vm_name("opd", "pre unlock/1"), "opd-snap-pre-unlock-1")
        with self.assertRaises(ValueError):
            vs.snap_vm_name("opd", "///")

    def test_detect_default_base_prefers_cached_macos(self) -> None:
        vms = [
            {"Source": "OCI", "Name": "ghcr.io/cirruslabs/ubuntu:24.04", "State": "stopped"},
            {"Source": "OCI", "Name": "ghcr.io/cirruslabs/macos-tahoe-vanilla:26.6.2", "State": "stopped"},
        ]
        self.assertEqual(vs.detect_default_base(vms), "ghcr.io/cirruslabs/macos-tahoe-vanilla:26.6.2")
        self.assertEqual(vs.detect_default_base([]), vs.DEFAULT_BASE_IMAGE)

    def test_status_without_tart_reports_not_ready(self) -> None:
        st = vs.build_status(None)
        self.assertFalse(st["ready"])
        self.assertIn("hint", st)


if __name__ == "__main__":
    unittest.main()
