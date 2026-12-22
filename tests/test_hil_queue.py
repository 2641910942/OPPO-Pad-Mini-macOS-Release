#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/hil_queue.py."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import hil_queue as hq


class HilQueueTests(unittest.TestCase):
    def test_priority_fifo_enqueue_cancel_and_mock_run(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-hilq-") as td:
            qdir = Path(td) / "queue"
            j_low = hq.enqueue_job(
                qdir,
                kind="dev_cycle",
                worktree=ROOT,
                tag="low-prio",
                suite="smoke",
                autoreset_sec=300,
                priority=80,
            )
            j_high = hq.enqueue_job(
                qdir,
                kind="hot_deploy",
                worktree=ROOT,
                tag="high-prio",
                app="OPDTouchControl",
                priority=10,
            )
            j_cancel = hq.enqueue_job(
                qdir,
                kind="nightly",
                worktree=ROOT,
                tag="to-cancel",
                priority=90,
            )

            # Cancel third job
            cancelled = hq.cancel_job(qdir, j_cancel["id"])
            self.assertEqual(cancelled["state"], "cancelled")

            # Dry-run sees highest priority job first without mutating state
            dry = hq.run_next_job(qdir, dry_run=True)
            self.assertIsNotNone(dry)
            self.assertEqual(dry["id"], j_high["id"])
            self.assertTrue(dry["dry_run"])

            # Mock-exec executes high-prio job first
            r1 = hq.run_next_job(qdir, mock_exec=True, no_lease=True)
            self.assertIsNotNone(r1)
            self.assertEqual(r1["id"], j_high["id"])
            self.assertEqual(r1["state"], "passed")
            self.assertEqual(r1["exit_code"], 0)
            self.assertTrue(Path(r1["report_md"]).is_file())

            # Next run executes dev_cycle with --suite smoke and --autoreset 300
            dry2 = hq.run_next_job(qdir, dry_run=True)
            self.assertEqual(dry2["id"], j_low["id"])
            argv = dry2["stages"][0]["argv"]
            self.assertIn("--suite", argv)
            self.assertIn("smoke", argv)
            self.assertIn("--autoreset", argv)
            self.assertIn("300", argv)

            r2 = hq.run_next_job(qdir, mock_exec=True, no_lease=True)
            self.assertEqual(r2["state"], "passed")
            res_json = Path(r2["run_dir"]) / "result.json"
            self.assertTrue(res_json.is_file())
            self.assertEqual(json.loads(res_json.read_text(encoding="utf-8"))["job"]["state"], "passed")

            # Queue now empty
            self.assertIsNone(hq.run_next_job(qdir, mock_exec=True))

    def test_custom_command_real_failure_propagation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-hilq-fail-") as td:
            qdir = Path(td) / "queue"
            hq.enqueue_job(
                qdir,
                kind="custom",
                worktree=ROOT,
                tag="fail-case",
                custom_cmd=[sys.executable, "-c", "import sys; sys.exit(7)"],
            )
            res = hq.run_next_job(qdir, mock_exec=False, no_lease=True)
            self.assertIsNotNone(res)
            self.assertEqual(res["state"], "failed")
            self.assertEqual(res["exit_code"], 7)
            self.assertIn("rc=7", res["error"])

    def test_validation_guards(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-hilq-val-") as td:
            qdir = Path(td) / "queue"
            with self.assertRaises(ValueError):
                hq.enqueue_job(qdir, kind="dev_cycle", worktree=ROOT)
            with self.assertRaises(ValueError):
                hq.enqueue_job(qdir, kind="hot_deploy", worktree=ROOT)
            with self.assertRaises(ValueError):
                hq.enqueue_job(qdir, kind="dev_cycle", worktree=ROOT, suite="smoke", autoreset_sec=99999)


if __name__ == "__main__":
    unittest.main()
