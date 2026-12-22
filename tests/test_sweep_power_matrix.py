#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/sweep_power_matrix.py."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import sweep_power_matrix as spm


class SweepPowerMatrixTests(unittest.TestCase):
    def test_parse_sys_snap_and_cooldown_gate(self) -> None:
        ln = "[sys] snap: uptime_ms=102400 tsens_max_c=37.4 shell_c=32.8 power_mw=2450 gpu_mhz=310 smmu_err=0"
        s = spm.parse_sys_snap_line(ln)
        self.assertIsNotNone(s)
        self.assertAlmostEqual(s.tsens_max_c, 37.4)
        self.assertAlmostEqual(s.shell_c, 32.8)
        self.assertAlmostEqual(s.power_mw, 2450.0)
        self.assertEqual(s.smmu_err, 0)
        self.assertTrue(spm.is_thermally_cooled(s, max_tsens_c=38.0, max_shell_c=34.0))
        self.assertFalse(spm.is_thermally_cooled(s, max_tsens_c=36.0, max_shell_c=34.0))

    def test_summarize_fails_on_smmu_err(self) -> None:
        s1 = spm.parse_sys_snap_line("[sys] snap: tsens_max_c=40.0 power_mw=3000 gpu_mhz=403 smmu_err=0")
        s2 = spm.parse_sys_snap_line("[sys] snap: tsens_max_c=42.0 power_mw=3200 gpu_mhz=495 smmu_err=1")
        assert s1 is not None and s2 is not None
        rep = spm.summarize_samples("bad_cfg", [s1, s2])
        self.assertFalse(rep["ok"])
        self.assertEqual(rep["smmu_err_total"], 1)

        rep_ok = spm.summarize_samples("good_cfg", [s1])
        self.assertTrue(rep_ok["ok"])
        md = spm.format_matrix_markdown([rep_ok, rep], cool_tsens_c=38.0, cool_shell_c=34.0)
        self.assertIn("good_cfg", md)
        self.assertIn("**PASS**", md)
        self.assertIn("**FAIL**", md)


if __name__ == "__main__":
    unittest.main()
