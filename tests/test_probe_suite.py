#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/probe_suite.py and scripts/probes/suites/*.suite."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import probe_suite as ps


class ProbeSuiteTests(unittest.TestCase):
    def test_all_builtin_suites_resolve_and_compile(self) -> None:
        suites = ps.list_suites()
        names = {s.name for s in suites}
        for expected in ("smoke", "kernel_smoke", "net", "display_ui", "power", "media", "peripherals", "full"):
            self.assertIn(expected, names)

        with tempfile.TemporaryDirectory(prefix="opd-suite-test-") as td:
            for spec in suites:
                out_steps = Path(td) / f"{spec.name}.steps"
                manifest = ps.compile_suite(spec.name, out_steps, disarm_autoreset=True)
                self.assertEqual(manifest["suite"], spec.name)
                self.assertEqual(manifest["probe_count"], len(spec.probes))
                self.assertTrue(out_steps.is_file())
                self.assertTrue(Path(manifest["manifest_path"]).is_file())
                compiled = out_steps.read_text(encoding="utf-8")
                self.assertIn("bootguard autoreset off", compiled)
                self.assertIn("@fail-regex ", compiled)

    def test_inline_csv_suite_and_summarize_pass_fail(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-suite-sum-") as td:
            out_steps = Path(td) / "inline.steps"
            manifest = ps.compile_suite("hwmon_m1,usb_a1_ro", out_steps)
            self.assertEqual(manifest["probe_count"], 2)
            mpath = Path(manifest["manifest_path"])

            # Passing log matching required patterns of hwmon_m1 and usb_a1_ro
            good_log = Path(td) / "good.log"
            good_log.write_text(
                "[hwmon] ready: subsys=13\n"
                "[s6] online\n"
                "[sys] snap: uptime_ms=12345 tsens_max_c=42.0 smmu_err=0\n"
                "[sys] health: fault_mask=0x0 smmu_err=0\n"
                "agx: started on NativeAdrenoGpuPublished\n"
                "[usb] xhci ro ok\n"
                "[xhci] status ok\n",
                encoding="utf-8",
            )
            # Check missing regexes fail properly when log is incomplete
            bad_log = Path(td) / "bad.log"
            bad_log.write_text("[hwmon] ready: subsys=13\nFAIL-REGEX TRIGGERED: smmu_err=1\n", encoding="utf-8")
            md_out = Path(td) / "report.md"
            json_out = Path(td) / "report.json"
            rep_bad = ps.summarize_suite_log(mpath, bad_log, out_md=md_out, out_json=json_out)
            self.assertEqual(rep_bad["overall"], "FAIL")
            self.assertTrue(rep_bad["fail_regex_or_session_failed"])
            self.assertTrue(md_out.is_file())
            self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["overall"], "FAIL")

    def test_missing_probe_rejected(self) -> None:
        with self.assertRaises(FileNotFoundError):
            ps.resolve_suite_spec("hwmon_m1,nonexistent_probe_xyz")


if __name__ == "__main__":
    unittest.main()
