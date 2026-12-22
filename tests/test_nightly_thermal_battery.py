#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/nightly_thermal_battery.py and calibrate_thermal_model.py."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import calibrate_thermal_model as cal
import nightly_thermal_battery as ntb


class NightlyThermalBatteryTests(unittest.TestCase):
    def test_parse_lpm_stats(self) -> None:
        sample = (
            "[lpm] rpmh-stats@0xc3f0000:\n"
            "  stat 'aosd': cnt=12 accum=4500ms\n"
            "  stat 'cxsd': cnt=18 accum=9200ms\n"
            "[lpm] cnts: wfi=100(10%) c4=900(85%) cl5=50(5%) ss3=0(0%)\n"
        )
        parsed = ntb.parse_lpm_stats(sample)
        self.assertEqual(parsed["rpmh"]["aosd"]["cnt"], 12)
        self.assertEqual(parsed["rpmh"]["cxsd"]["accum_ms"], 9200)
        self.assertEqual(parsed["psci"]["c4"], 900)
        self.assertEqual(parsed["psci"]["c4_pct"], 85)

    def test_regression_guardrails_and_e2_escalation(self) -> None:
        good = {
            "power_idle_mw": 3100.0,
            "sleep_mw": 420.0,
            "tsens_max_c": 82.0,
            "fps_p99_ms": 8.10,
            "smmu_err": 0,
            "sleep_wake_fails": 0,
        }
        base = {"power_idle_mw": 3050.0, "sleep_mw": 400.0}
        v_ok = ntb.evaluate_regressions(good, baseline=base)
        self.assertTrue(v_ok["ok"])
        self.assertFalse(v_ok["escalate_e2"])

        bad = dict(good, power_idle_mw=3350.0, sleep_mw=950.0, smmu_err=1)
        v_bad = ntb.evaluate_regressions(bad, baseline=base)
        self.assertFalse(v_bad["ok"])
        self.assertTrue(v_bad["escalate_e2"])
        self.assertGreaterEqual(len(v_bad["reasons"]), 3)

    def test_reference_model_and_alignment_markdown(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-cal-") as td:
            model = cal.fit_from_android_bench(Path(td) / "nonexistent")
            self.assertEqual(model["source"], "reference_opd2515_calibrated")
            cur = {
                "power_idle_mw": 3200.0,
                "sleep_mw": 450.0,
                "tsens_max_c": 88.0,
                "fps_p99_ms": 8.20,
                "smmu_err": 0,
                "sleep_wake_passed": 30,
                "sleep_wake_total": 30,
                "workloads": {
                    "cpu_multi_180s": {"power_avg_mw": 6500.0, "tsens_max_c": 86.0, "shell_max_c": 38.5},
                },
            }
            verdict = ntb.evaluate_regressions(cur)
            align = ntb.build_alignment_table(cur, model)
            md = ntb.render_nightly_markdown(tag="unit-test", current=cur, verdict=verdict, alignment=align)
            self.assertIn("**PASS**", md)
            self.assertIn("cpu_multi_180s", md)
            self.assertEqual(len(align), 3)


if __name__ == "__main__":
    unittest.main()
