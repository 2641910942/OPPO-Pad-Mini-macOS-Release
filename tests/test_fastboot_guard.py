#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/fastboot_guard.py (GBL vs ABL Fastboot & A/B slot poison pill)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import fastboot_guard as fg  # noqa: E402

GBL_ABL_SHA = fg.EXPECTED_GBL_ABL_SHA256
OTHER_SHA = "1" * 64
VBMETA_A = "a" * 64
VBMETA_B = "b" * 64


def _make_runner(responses: dict[tuple[str, ...], tuple[int, str, str]]):
    def runner(cmd: list[str], timeout: float) -> tuple[int, str, str]:
        key = tuple(cmd)
        if key in responses:
            return responses[key]
        return 1, "", "getvar:unknown FAILED (remote: 'GetVar Variable Not found')\n"

    return runner


class FastbootGuardProbeTests(unittest.TestCase):
    def test_real_gbl_superfb_passes_stock_and_custom(self) -> None:
        # Real GBL SuperFb (BDS.efi) publishes product=canoe and rejects current-slot/unlocked/is-userspace.
        runner = _make_runner(
            {
                ("fastboot", "devices"): (0, "9d3ace4d\tfastboot\n", ""),
                ("fastboot", "getvar", "product"): (0, "", "(bootloader) product: canoe\r\nFinished. Total time: 0.001s\n"),
                ("fastboot", "getvar", "current-slot"): (
                    1,
                    "",
                    "getvar:current-slot FAILED (remote: 'GetVar Variable Not found')\n",
                ),
                ("fastboot", "getvar", "unlocked"): (
                    0,
                    "",
                    "getvar:unlocked FAILED (remote: 'GetVar Variable Not found')\n",
                ),
                ("fastboot", "getvar", "is-userspace"): (
                    1,
                    "",
                    "getvar:is-userspace FAILED (remote: 'GetVar Variable Not found')\n",
                ),
            }
        )
        res = fg.probe_gbl_fastboot(runner=runner)
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["status"], "gbl_ok")
        self.assertEqual(res["product"], "canoe")
        self.assertEqual(res["abl_markers"], {})

    def test_issue_118_abl_fastboot_false_positive_is_rejected(self) -> None:
        # Exact Issue #118 signature: abl-original-signed.img returns product=canoe PLUS current-slot & unlocked.
        runner = _make_runner(
            {
                ("fastboot", "devices"): (0, "9d3ace4d\tfastboot\n", ""),
                ("fastboot", "getvar", "product"): (0, "", "product: canoe\nFinished.\n"),
                ("fastboot", "getvar", "current-slot"): (0, "", "current-slot: b\nFinished.\n"),
                ("fastboot", "getvar", "unlocked"): (0, "", "unlocked: yes\nFinished.\n"),
                ("fastboot", "getvar", "is-userspace"): (0, "", "is-userspace: no\nFinished.\n"),
            }
        )
        res = fg.probe_gbl_fastboot(runner=runner)
        self.assertFalse(res["ok"])
        self.assertEqual(res["status"], "abl_fastboot")
        self.assertEqual(res["product"], "canoe")
        self.assertEqual(res["abl_markers"]["current-slot"], "b")
        self.assertEqual(res["abl_markers"]["unlocked"], "yes")
        self.assertIn("Android ABL Fastboot", res["message"])

    def test_single_abl_marker_suffices_to_reject(self) -> None:
        for var, val, expected_status in (
            ("current-slot", "a", "abl_fastboot"),
            ("unlocked", "yes", "abl_fastboot"),
            ("unlocked", "no", "abl_fastboot"),
            ("is-userspace", "no", "abl_fastboot"),
            ("is-userspace", "yes", "fastbootd"),
        ):
            with self.subTest(var=var, val=val):
                runner = _make_runner(
                    {
                        ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                        ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                        ("fastboot", "getvar", var): (0, "", f"(bootloader) {var}: {val}\n"),
                    }
                )
                res = fg.probe_gbl_fastboot(runner=runner)
                self.assertFalse(res["ok"])
                self.assertEqual(res["status"], expected_status)
                self.assertEqual(res["abl_markers"], {var: val})

    def test_wrong_product_timeout_and_transport_error_fail_closed(self) -> None:
        # Wrong product
        res = fg.probe_gbl_fastboot(
            runner=_make_runner(
                {
                    ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                    ("fastboot", "getvar", "product"): (0, "", "product: taro\n"),
                }
            )
        )
        self.assertEqual(res["status"], "wrong_product")

        # Timeout on negative fingerprint probe must fail-closed (never pass as GBL!) and reflect timeout value
        res = fg.probe_gbl_fastboot(
            timeout=1.5,
            runner=_make_runner(
                {
                    ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                    ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                    ("fastboot", "getvar", "current-slot"): (124, "", ""),
                }
            ),
        )
        self.assertFalse(res["ok"])
        self.assertEqual(res["status"], "timeout")
        self.assertIn("1.5s", res["message"])

        # Transport & unrecognized client errors on negative fingerprint probe MUST fail-closed!
        for desc, reply in (
            ("write_failed", (1, "", "FAILED (Write to device failed (No such device))\n")),
            ("osx_usb_read", (1, "", "ERROR: usb_read failed with status e00002ed\n")),
            ("broken_pipe", (1, "", "FAILED (command write failed (Broken pipe))\n")),
            ("error_reading", (1, "", "FAILED (Error reading response)\n")),
            ("silent_nonzero", (1, "", "")),
            ("silent_zero_empty", (0, "", "")),
            ("fastboot_error", (1, "", "fastboot: error: Failed to identify current slot\n")),
        ):
            with self.subTest(case=desc):
                res = fg.probe_gbl_fastboot(
                    runner=_make_runner(
                        {
                            ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                            ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                            ("fastboot", "getvar", "current-slot"): reply,
                        }
                    )
                )
                self.assertFalse(res["ok"], desc)
                self.assertEqual(res["status"], "probe_error", desc)

        # Real AOSP fastboot often appends `fastboot: error: Command failed` right after a clean
        # `FAILED (remote: 'GetVar Variable Not found')` or `Unsupported` — MUST still pass as real GBL!
        res = fg.probe_gbl_fastboot(
            runner=_make_runner(
                {
                    ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                    ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                    ("fastboot", "getvar", "current-slot"): (
                        1,
                        "",
                        "getvar:current-slot FAILED (remote: 'GetVar Variable Not found')\nfastboot: error: Command failed\n",
                    ),
                    ("fastboot", "getvar", "unlocked"): (
                        1,
                        "",
                        "getvar:unlocked FAILED (remote: 'Unsupported')\nfastboot: error: Command failed\n",
                    ),
                    ("fastboot", "getvar", "is-userspace"): (
                        0,
                        "",
                        "is-userspace: \nFinished. Total time: 0.001s\n",
                    ),
                }
            )
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["status"], "gbl_ok")

        # Confirmed ABL marker on earlier var MUST NOT be masked by a later var timing out or erroring
        for later_reply in ((124, "", ""), (1, "", "FAILED (remote: 'command failed')\n")):
            with self.subTest(later_reply=later_reply):
                res = fg.probe_gbl_fastboot(
                    runner=_make_runner(
                        {
                            ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                            ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                            ("fastboot", "getvar", "current-slot"): (0, "", "current-slot: b\n"),
                            ("fastboot", "getvar", "unlocked"): (0, "", "unlocked: yes\n"),
                            ("fastboot", "getvar", "is-userspace"): later_reply,
                        }
                    )
                )
                self.assertFalse(res["ok"])
                self.assertEqual(res["status"], "abl_fastboot")
                self.assertEqual(res["abl_markers"]["current-slot"], "b")

        # _default_runner must handle non-UTF-8 bytes and OSError/PermissionError without crashing
        rc, out, err = fg._default_runner(
            [sys.executable, "-c", "import sys; sys.stdout.buffer.write(b'product: \\xffcanoe\\n')"],
            timeout=3.0,
        )
        self.assertEqual(rc, 0)
        self.assertIn("canoe", out)
        rc_perm, _, err_perm = fg._default_runner(["/dev/null"], timeout=3.0)
        self.assertEqual(rc_perm, 126)
        self.assertTrue(err_perm)

        # Clean rc=0 empty `<var>:` or `Finished.` with no errors is accepted as absent
        res = fg.probe_gbl_fastboot(
            runner=_make_runner(
                {
                    ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                    ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                    ("fastboot", "getvar", "current-slot"): (0, "", "current-slot: \nFinished. Total time: 0.001s\n"),
                    ("fastboot", "getvar", "unlocked"): (0, "", "Finished. Total time: 0.001s\n"),
                    ("fastboot", "getvar", "is-userspace"): (
                        1,
                        "",
                        "getvar:is-userspace FAILED (remote: 'GetVar Variable Not found')\n",
                    ),
                }
            )
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["status"], "gbl_ok")

        # Partial value with non-zero rc must fail-closed
        res = fg.probe_gbl_fastboot(
            runner=_make_runner(
                {
                    ("fastboot", "devices"): (0, "dev1\tfastboot\n", ""),
                    ("fastboot", "getvar", "product"): (0, "", "product: canoe\n"),
                    ("fastboot", "getvar", "unlocked"): (1, "", "unlocked: yes\n"),
                }
            )
        )
        self.assertFalse(res["ok"])
        self.assertEqual(res["status"], "probe_error")

    def test_classify_getvar_all_text_detects_canoe_abl_false_positive(self) -> None:
        gbl_all = (
            "(bootloader) max-download-size: 0x20000000\n"
            "(bootloader) product: canoe\n"
            "(bootloader) variant: SM_ UFS\n"
        )
        self.assertEqual(fg.classify_getvar_all_text(gbl_all)["mode"], "gbl")

        # Empty, transport-error, or aborted `getvar all` must NEVER certify as `gbl` even with explicit_product="canoe"
        self.assertEqual(fg.classify_getvar_all_text("", explicit_product="canoe")["mode"], "unknown")
        self.assertFalse(fg.classify_getvar_all_text("", explicit_product="canoe")["is_gbl"])
        for bad_text in (
            "product: canoe\nERROR: usb_read failed with status e00002ed\n",
            "(bootloader) product: canoe\ngetvar:all FAILED (remote: 'aborted')\n",
            "product: canoe\nERROR: truncated\n",
        ):
            with self.subTest(bad_text=bad_text):
                cls = fg.classify_getvar_all_text(bad_text, explicit_product="canoe")
                self.assertEqual(cls["mode"], "unknown")
                self.assertFalse(cls["is_gbl"])

        abl_all = (
            "(bootloader) product: canoe\n"
            "(bootloader) current-slot: b\n"
            "(bootloader) unlocked: yes\n"
            "(bootloader) slot-count: 2\n"
        )
        cls = fg.classify_getvar_all_text(abl_all)
        self.assertEqual(cls["mode"], "abl_fastboot")
        self.assertFalse(cls["is_gbl"])
        self.assertEqual(cls["abl_markers"]["current-slot"], "b")

        fbd_all = "product: canoe\nis-userspace: yes\ncurrent-slot: a\n"
        self.assertEqual(fg.classify_getvar_all_text(fbd_all)["mode"], "fastbootd")


class DualSlotAuditTests(unittest.TestCase):
    def test_dual_slot_armed_passes_for_both_a_and_b(self) -> None:
        for slot in ("_a", "_b"):
            table = (
                f"abl_a 1048576 {GBL_ABL_SHA}\n"
                f"abl_b 1048576 {GBL_ABL_SHA}\n"
                f"vbmeta_a 65536 {VBMETA_A}\n"
                f"vbmeta_b 65536 {VBMETA_B}\n"
            )
            res = fg.audit_slots(slot, table)
            self.assertEqual(res["status"], "dual_slot_armed")
            self.assertEqual(res["severity"], "pass")
            self.assertTrue(res["vbmeta_mismatch"])

    def test_single_slot_poison_pill_detected_with_mismatched_vbmeta(self) -> None:
        # Active slot _b has GBL ABL + .310 vbmeta; inactive slot _a has ColorOS 17 ABL + vbmeta (Issue #118!)
        table = (
            f"abl_a 1048576 {OTHER_SHA}\n"
            f"abl_b 1048576 {GBL_ABL_SHA}\n"
            f"vbmeta_a 65536 {VBMETA_A}\n"
            f"vbmeta_b 65536 {VBMETA_B}\n"
        )
        res = fg.audit_slots("_b", table)
        self.assertEqual(res["status"], "single_slot_poison_pill")
        self.assertEqual(res["severity"], "warn")
        self.assertEqual(res["active_slot"], "b")
        self.assertEqual(res["other_slot"], "a")
        self.assertIn("单槽毒丸", res["message"])

    def test_single_slot_abl_only_warns_even_when_vbmeta_matches(self) -> None:
        table = (
            f"abl_a 1048576 {GBL_ABL_SHA}\n"
            f"abl_b 1048576 {OTHER_SHA}\n"
            f"vbmeta_a 65536 {VBMETA_A}\n"
            f"vbmeta_b 65536 {VBMETA_A}\n"
        )
        res = fg.audit_slots("_a", table)
        self.assertEqual(res["status"], "single_slot_abl_only")
        self.assertEqual(res["severity"], "warn")

    def test_active_abl_not_gbl_or_wrong_size_fails(self) -> None:
        for sz, digest in ((1048576, OTHER_SHA), (524288, GBL_ABL_SHA)):
            table = f"abl_a {sz} {digest}\nabl_b 1048576 {GBL_ABL_SHA}\n"
            res = fg.audit_slots("_a", table)
            self.assertEqual(res["status"], "active_abl_not_gbl")
            self.assertEqual(res["severity"], "fail")

    def test_unreadable_or_unknown_slot_degrades_safely(self) -> None:
        self.assertEqual(fg.audit_slots("_a", "")["status"], "unreadable")
        self.assertEqual(fg.audit_slots("", "abl_a 1048576 " + GBL_ABL_SHA)["status"], "unknown_slot")
        # Non-ASCII Unicode digits in size column must not raise ValueError
        self.assertEqual(fg.audit_slots("_a", f"abl_a ² {GBL_ABL_SHA}\nabl_b 1048576 {GBL_ABL_SHA}\n")["status"], "unreadable")

    def test_inactive_slot_all_zero_not_misclassified_as_poison_pill(self) -> None:
        # Issue #341: newly flashed/unpopulated inactive slot is all-zero, not residual old OS.
        import hashlib

        zero_1m = hashlib.sha256(b"\x00" * 1048576).hexdigest()
        zero_64k = hashlib.sha256(b"\x00" * 65536).hexdigest()
        for active_slot, act, oth in (("_a", "a", "b"), ("_b", "b", "a")):
            with self.subTest(active_slot=active_slot):
                table = (
                    f"abl_{act} 1048576 {GBL_ABL_SHA}\n"
                    f"abl_{oth} 1048576 {zero_1m}\n"
                    f"vbmeta_{act} 65536 {VBMETA_A}\n"
                    f"vbmeta_{oth} 65536 {zero_64k}\n"
                )
                res = fg.audit_slots(active_slot, table)
                self.assertEqual(res["status"], "inactive_slot_blank")
                self.assertEqual(res["severity"], "warn")
                self.assertTrue(res["other_abl_zero"])
                self.assertTrue(res["other_vbmeta_zero"])
                self.assertNotIn("单槽毒丸", res["message"])
                self.assertIn("全零", res["message"])
                self.assertIn(f"_{oth}", res["message"])

        # Omitted vbmeta_other with all-zero abl_other still classifies as inactive_slot_blank
        res_no_vb = fg.audit_slots("_a", f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 1048576 {zero_1m}\n")
        self.assertEqual(res_no_vb["status"], "inactive_slot_blank")
        self.assertEqual(res_no_vb["severity"], "warn")

    def test_inactive_slot_partial_zero_and_boundary_sizes(self) -> None:
        import hashlib

        zero_1m = hashlib.sha256(b"\x00" * 1048576).hexdigest()
        zero_64k = hashlib.sha256(b"\x00" * 65536).hexdigest()

        # abl_b all-zero + vbmeta_b non-zero -> inactive_slot_incomplete (NOT poison pill)
        res1 = fg.audit_slots(
            "_a",
            f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 1048576 {zero_1m}\nvbmeta_a 65536 {VBMETA_A}\nvbmeta_b 65536 {VBMETA_B}\n",
        )
        self.assertEqual(res1["status"], "inactive_slot_incomplete")
        self.assertEqual(res1["severity"], "warn")
        self.assertNotIn("单槽毒丸", res1["message"])

        # abl_b non-GBL + vbmeta_b all-zero -> inactive_slot_incomplete
        res2 = fg.audit_slots(
            "_a",
            f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 1048576 {OTHER_SHA}\nvbmeta_a 65536 {VBMETA_A}\nvbmeta_b 65536 {zero_64k}\n",
        )
        self.assertEqual(res2["status"], "inactive_slot_incomplete")
        self.assertEqual(res2["severity"], "warn")

        # Dual-slot GBL abl_a/abl_b with all-zero vbmeta_b -> dual_slot_armed (pass) with note
        res3 = fg.audit_slots(
            "_a",
            f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 1048576 {GBL_ABL_SHA}\nvbmeta_a 65536 {VBMETA_A}\nvbmeta_b 65536 {zero_64k}\n",
        )
        self.assertEqual(res3["status"], "dual_slot_armed")
        self.assertEqual(res3["severity"], "pass")
        self.assertIn("vbmeta_b", res3["message"])
        self.assertIn("全零", res3["message"])

        # Zero-size or > 4 MiB partition never triggers zero-buffer allocation or blank classification
        empty_sha = hashlib.sha256(b"").hexdigest()
        res_zero_sz = fg.audit_slots("_a", f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 0 {empty_sha}\n")
        self.assertFalse(res_zero_sz.get("other_abl_zero", False))
        self.assertNotEqual(res_zero_sz["status"], "inactive_slot_blank")
        res_huge = fg.audit_slots("_a", f"abl_a 1048576 {GBL_ABL_SHA}\nabl_b 1073741824 {OTHER_SHA}\n")
        self.assertFalse(res_huge.get("other_abl_zero", False))


if __name__ == "__main__":
    unittest.main()
