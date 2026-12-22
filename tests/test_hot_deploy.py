#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/hot_deploy.py (enforcing L-21 atomic swap-before-pkill)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import hot_deploy as hd


class HotDeployTests(unittest.TestCase):
    def test_l21_atomic_swap_precedes_pkill(self) -> None:
        spec = hd.resolve_companion("OPDTouchControl")
        script = hd.build_atomic_swap_shell(spec, "/tmp/opd-hot-OPDTouchControl.tar.gz")
        mv_idx = script.find("mv /tmp/opd-hot-OPDTouchControl.stage/OPDTouchControl.app /Applications/OPDTouchControl.app")
        pkill_idx = script.find("pkill -x OPDTouchControl")
        self.assertGreater(mv_idx, 0)
        self.assertGreater(pkill_idx, mv_idx, "L-21 VIOLATION: atomic mv MUST precede pkill!")

    def test_lsof_audit_rejects_ghost_old_inode(self) -> None:
        expected = "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl"
        good_out = (
            "OPDTouchC 1234 macos txt REG 1,14 234567 999 /Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl\n"
        )
        res_good = hd.parse_lsof_audit(good_out, expected)
        self.assertTrue(res_good["ok"])
        self.assertEqual(res_good["ghost_old_paths"], [])

        ghost_out = (
            "OPDTouchC 1234 macos txt REG 1,14 234567 999 /Applications/OPDTouchControl.app.old/Contents/MacOS/OPDTouchControl\n"
        )
        res_ghost = hd.parse_lsof_audit(ghost_out, expected)
        self.assertFalse(res_ghost["ok"])
        self.assertEqual(len(res_ghost["ghost_old_paths"]), 1)

    def test_all_companions_resolve(self) -> None:
        for name in ("OPDTouchControl", "OPDUnlock", "OPDInputMethod", "OPDPenBridge", "OPDUpdater", "OPDMark"):
            spec = hd.resolve_companion(name)
            self.assertEqual(spec.name, name)
        with self.assertRaises(KeyError):
            hd.resolve_companion("NoSuchApp")


if __name__ == "__main__":
    unittest.main()
