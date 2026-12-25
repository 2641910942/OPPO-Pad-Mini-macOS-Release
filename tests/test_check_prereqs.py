#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Exercise the read-only installer check with a synthetic Root ADB device."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/check_prereqs.sh"
PRESENT = b"SHNGDATA\r\n\xff".ljust(4096, b"\0")
ADB = r"""#!/bin/sh
case "$*" in
    devices) printf 'List of devices attached\nfixture\tdevice\n' ;;
    *ro.product.model) echo OPD2515 ;;
    *ro.boot.flash.locked) echo 0 ;;
    *"su -c id") echo 'uid=0(root)' ;;
    *BOOTENTRIES*) echo UniXNU.efi ;;
    *"ls -l /dev/block/by-name/unixnu "*) echo unixnu ;;
    *"blockdev --getsize64 /dev/block/by-name/unixnu "*) echo "$P16_BYTES" ;;
    *"dd if=/dev/block/by-name/unixnu bs=8 count=1"*) echo SHNGROOT ;;
    *"dd if=/dev/block/by-name/unixnu bs=4096 skip=5242880 count=1"*)
        case "$*" in
            *"head -c 8"*) head -c 8 header | tr -cd 'A-Za-z0-9' ;;
            *) cat header ;;
        esac
        exit "$ADB_STATUS" ;;
esac
"""


@unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "requires Bash")
class DataProbeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for name in ("scripts", "releases", "bin"):
            (self.root / name).mkdir()
        shutil.copyfile(SCRIPT, self.root / "scripts/check_prereqs.sh")
        (self.root / "releases/SHA256SUMS.txt").touch()
        # Restrict PATH so no real Android tools can run, even on a developer machine.
        tools = self.root / "bin"
        for name in ("awk", "cat", "dirname", "grep", "head", "tr"):
            (tools / name).symlink_to(shutil.which(name))
        (tools / "python3").symlink_to(sys.executable)
        for name in ("adb", "fastboot", "zstd", "shasum"):
            tool = tools / name
            tool.write_text(ADB if name == "adb" else "#!/bin/sh\nexit 0\n")
            tool.chmod(0o755)

    def check(self, header, *, status=0, p16=328, args=()):
        (self.root / "header").write_bytes(header)
        result = subprocess.run(
            [shutil.which("bash"), "scripts/check_prereqs.sh", *args], cwd=self.root,
            env=dict(PATH=str(self.root / "bin"), P16_BYTES=str(p16 << 30), ADB_STATUS=str(status)),
            text=True, encoding="utf-8", capture_output=True, timeout=15,
        )
        self.assertEqual(result.stderr, "")
        self.assertIn("SHNGROOT", result.stdout)
        self.assertIn("SHNGDATA", result.stdout)
        self.assertNotIn("--init-data", result.stdout)
        return result

    def test_read_errors_do_not_suggest_initialization(self):
        for header, status in ((b"", 1), (b"", 124), (PRESENT, 1), (b"", 0),
                               (PRESENT[:8], 0), (PRESENT[:-1], 0), (PRESENT + b"x", 0)):
            with self.subTest(size=len(header), status=status):
                result = self.check(header, status=status)
                self.assertEqual(result.returncode, 1)
                self.assertRegex(result.stdout, r"\[FAIL\].*SHNGDATA")

    def test_unrecognized_block_does_not_prove_first_install(self):
        for header in (bytes(4096), b"\xff" * 4096, b"PRIVATE!".ljust(4096, b"\0")):
            with self.subTest(prefix=header[:8]):
                result = self.check(header, p16=118, args=("--data-gib", "96"))
                self.assertEqual(result.returncode, 0)
                self.assertRegex(result.stdout, r"\[WARN\].*SHNGDATA")
                self.assertNotIn("尚未初始化", result.stdout)
                self.assertNotIn("PRIVATE", result.stdout)
                self.assertNotIn("boot_macos.sh", result.stdout.split("结论：")[-1])

    def test_default_and_custom_seed_accept_exact_marker(self):
        for p16, args in ((328, ()), (118, ("--data-gib", "96"))):
            with self.subTest(p16=p16):
                result = self.check(PRESENT, p16=p16, args=args)
                self.assertEqual(result.returncode, 0)
                self.assertRegex(result.stdout, r"\[PASS\].*SHNGDATA")
                if args:
                    self.assertIn("--seed", result.stdout.split("结论：")[-1])

    def test_capacity_failure_does_not_offer_reset_for_existing_data(self):
        result = self.check(PRESENT, p16=118)
        self.assertEqual(result.returncode, 1)
        self.assertIn("--data-gib", result.stdout)


if __name__ == "__main__":
    unittest.main()
