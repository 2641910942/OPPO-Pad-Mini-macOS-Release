#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Exercise the read-only installer check with synthetic ADB and Fastboot devices."""
from __future__ import annotations

import hashlib
import importlib.util
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/check_prereqs.sh"
_spec = importlib.util.spec_from_file_location("seed_tools", SCRIPT.with_name("patch_bootimg_args.py"))
seed_tools = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(seed_tools)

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
    *"dd if=/dev/block/by-name/unixnu bs=8 count=1"*)
        head -c 8 root | tr -cd 'A-Za-z0-9'; exit "$ROOT_RC" ;;
    *"dd if=/dev/block/by-name/unixnu bs=4096 count=1"*)
        cat root; exit "$ROOT_RC" ;;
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
        shutil.copyfile(SCRIPT.with_name("patch_bootimg_args.py"), self.root / "scripts/patch_bootimg_args.py")
        (self.root / "releases/SHA256SUMS.txt").touch()
        # Restrict PATH so no real Android tools can run, even on a developer machine.
        tools = self.root / "bin"
        for name in ("awk", "basename", "cat", "dirname", "grep", "head", "tr"):
            (tools / name).symlink_to(shutil.which(name))
        (tools / "python3").symlink_to(sys.executable)
        for name in ("adb", "fastboot", "zstd", "shasum"):
            tool = tools / name
            tool.write_text(ADB if name == "adb" else "#!/bin/sh\nexit 0\n")
            tool.chmod(0o755)

    def fastboot_probe(self, script, product, *, devices="printf 'fixture\\tfastboot\\n'", unlocked="exit 1"):
        tools = self.root / "bin"
        for name in ("wc", "sleep"):
            if not (tools / name).exists():
                (tools / name).symlink_to(shutil.which(name))
        (tools / "adb").write_text("#!/bin/sh\nexit 0\n")
        (tools / "fastboot").write_text(
            '#!/bin/sh\necho "$*" >> calls\ncase "$*" in\n'
            f'  devices) {devices} ;;\n  "getvar product") {product} ;;\n'
            f'  "getvar unlocked") {unlocked} ;;\n  *) exit 99 ;;\nesac\n'
        )
        calls = self.root / "calls"
        calls.write_text("")
        args = []
        if script == "boot_macos.sh":
            shutil.copyfile(SCRIPT.with_name(script), self.root / "scripts" / script)
            (self.root / "fixture.img").write_bytes(b"fixture")
            args = ["--image", "fixture.img", "--dry-run"]
        result = subprocess.run(
            [shutil.which("bash"), "scripts/" + script, *args], cwd=self.root,
            env={"PATH": str(tools)}, text=True, encoding="utf-8", capture_output=True, timeout=12,
        )
        self.assertLessEqual(set(calls.read_text().splitlines()), {"devices", "getvar product", "getvar unlocked"})
        return result

    def test_fastboot_requires_successful_readiness_probes(self):
        for script in ("check_prereqs.sh", "boot_macos.sh"):
            for product, devices in (
                ("echo 'product: canoe' >&2; exit 1", "echo 'fixture fastboot'"),
                ("echo 'product: canoe' >&2", "echo 'fixture fastboot'; exit 1"),
                ("echo '< waiting for any device >' >&2; exit 124", "echo 'no permissions  fastboot'"),
                ("exit 0", "echo 'fixture fastboot'"),
                ("echo 'product: other'", "echo 'fixture fastboot'"),
                ("echo 'other-product: canoe'", "echo 'fixture fastboot'"),
            ):
                with self.subTest(script=script, product=product, devices=devices):
                    result = self.fastboot_probe(script, product, devices=devices)
                    self.assertNotIn("前置条件已满足", result.stdout)
                    self.assertNotIn("Dry-run OK", result.stdout)
                    self.assertNotEqual(result.returncode, 0)

    def test_fastboot_product_timeout_discards_partial_output(self):
        result = self.fastboot_probe("boot_macos.sh", "echo 'product: canoe' >&2; exec sleep 7")
        self.assertNotIn("Dry-run OK", result.stdout)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("timed out", result.stderr)

    def test_fastboot_unlock_timeout_or_failed_value_is_not_a_pass(self):
        for reply in ("exit 124", "echo 'unlocked: yes'; exit 1", "echo 'unlocked: no'; exit 1"):
            with self.subTest(reply=reply):
                result = self.fastboot_probe("check_prereqs.sh", "echo 'product: canoe'", unlocked=reply)
                self.assertNotIn("前置条件已满足", result.stdout)
                self.assertNotEqual(result.returncode, 0)

    def test_fastboot_custom_interface_and_optional_unlocked(self):
        for script, ready in (("check_prereqs.sh", "前置条件已满足"), ("boot_macos.sh", "Dry-run OK")):
            result = self.fastboot_probe(
                script, "printf '(bootloader) product: canoe\\r\\nFinished.\\n' >&2",
                devices="printf 'fixture\\tAndroid Bootloader Interface\\n'",
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(ready, result.stdout)
        locked = self.fastboot_probe("check_prereqs.sh", "echo 'product: canoe'", unlocked="echo 'unlocked: no'")
        self.assertNotEqual(locked.returncode, 0)
        self.assertNotIn("前置条件已满足", locked.stdout)

    @staticmethod
    def root_header(version=2, count=6, magic=b"SHNGROOT"):
        # Opd2515RootWindows.cpp checks the envelope before parsing entries.
        block = bytearray(4096)
        struct.pack_into("<8sII", block, 0, magic, version, count)
        block[4064:] = hashlib.sha256(block[:4064]).digest()
        return bytes(block)

    def run_check(self, header, *, status=0, p16=328, args=(), root=None, root_rc=0):
        (self.root / "root").write_bytes(self.root_header() if root is None else root)
        (self.root / "header").write_bytes(header)
        return subprocess.run(
            [shutil.which("bash"), "scripts/check_prereqs.sh", *args], cwd=self.root,
            env=dict(PATH=str(self.root / "bin"), P16_BYTES=str(p16 << 30),
                     ADB_STATUS=str(status), ROOT_RC=str(root_rc)),
            text=True, encoding="utf-8", capture_output=True, timeout=15,
        )

    def check(self, *args, **kwargs):
        result = self.run_check(*args, **kwargs)
        self.assertEqual(result.stderr, "")
        self.assertIn("SHNGROOT", result.stdout)
        self.assertIn("SHNGDATA", result.stdout)
        self.assertNotIn("--init-data", result.stdout)
        return result

    @staticmethod
    def seed():
        # Two non-contiguous extents. The only matching APSB is on the last page.
        table = struct.pack("<8sIIQQQQQQ", b"DBRDISK1", 1, 4096, 96 << 30, 2,
                            0, 4096, 8192, 4096)
        pages = bytearray(8192)
        pages[4128:4132] = b"APSB"
        pages[4336:4352] = bytes.fromhex("5D3CFD95EC1B400C9CB958D9ADC72197")
        return table + pages

    def test_seed_reader_never_requests_the_whole_file(self):
        class BoundedReader(io.BytesIO):
            def read(self, size=-1):
                if not 0 <= size <= 1024**2:
                    raise AssertionError(f"unbounded seed read of {size}")
                return super().read(size)

        seed = self.seed()
        with mock.patch.object(Path, "open", return_value=BoundedReader(seed)):
            meta = seed_tools.inspect_dbr(Path("data.dbr"))
        self.assertEqual(meta["encoded_sha256"], hashlib.sha256(seed).hexdigest())
        self.assertEqual(meta["encoded_bytes"], len(seed))
        self.assertEqual(meta["logical_bytes"], 96 << 30)

    def test_seed_validation_rejects_corruption(self):
        seed = self.seed()
        path = self.root / "seed.dbr"
        for name, data in (
            ("truncated", seed[:-1]), ("extra", seed + b"x"),
            ("overlap", seed[:48] + bytes(8) + seed[56:]),
            ("wrong UUID", seed[:4400] + bytes(16) + seed[4416:]),
        ):
            with self.subTest(case=name):
                path.write_bytes(data)
                with self.assertRaises(RuntimeError):
                    seed_tools.inspect_dbr(path)
        path.write_bytes(seed)
        # Use a complete, valid file to isolate the cumulative encoded size limit.
        with mock.patch.object(seed_tools, "MAX_DBR_INPUT", len(seed) - 1):
            with self.assertRaises(RuntimeError):
                seed_tools.inspect_dbr(path)
        with mock.patch.object(seed_tools, "MAX_DBR_INPUT", len(seed)):
            self.assertEqual(seed_tools.inspect_dbr(path)["encoded_bytes"], len(seed))
        result = self.check(PRESENT, p16=118, args=("--seed", str(path)))
        self.assertEqual(result.returncode, 0)
        self.assertIn("96 GiB", result.stdout)

    def test_compressed_seed_checked_once_and_decoder_must_succeed(self):
        (self.root / "decoded").write_bytes(self.seed())
        calls = self.root / "decodes"
        for filename, prefix, status in (("data file.zst", b"stub", 0),
                                         ("data.dbr", b"\x28\xb5\x2f\xfd", 0),
                                         ("bad.zst", b"stub", 1)):
            with self.subTest(filename=filename):
                calls.write_bytes(b"")
                (self.root / filename).write_bytes(prefix)
                (self.root / "bin/zstd").write_text(
                    "#!/bin/sh\necho decode >> decodes\ncat decoded\nexit %d\n" % status
                )
                result = self.run_check(PRESENT, p16=118, args=("--seed", filename))
                self.assertEqual(calls.read_text().splitlines(), ["decode"])
                self.assertEqual(result.returncode == 0, status == 0)
                self.assertEqual("自定义种子校验通过" in result.stdout, status == 0)
                self.assertNotIn("Traceback", result.stderr)

    def test_boot_preparation_validates_before_reporting_and_decodes_once(self):
        # Non-bootable local fixture. Only emulate seed copy and readback.
        tools = self.root / "bin"
        for name in ("wc", "mktemp", "rm"):
            (tools / name).symlink_to(shutil.which(name))
        for name, body in {
            "zstd": 'echo decode >> calls\nif [ "$5" = -o ]; then cat decoded > "$6"; else cat decoded; fi\nexit "$DECODER_STATUS"',
            "mcopy": 'if [ "$1" = -o ]; then cat "$4" > copied; else cat copied > "$4"; fi',
            "fastboot": 'echo unexpected >> calls\nexit 99',
        }.items():
            target = tools / name
            target.write_text("#!/bin/sh\n" + body + "\n")
            target.chmod(0o755)
        shutil.copyfile(SCRIPT.with_name("boot_macos.sh"), self.root / "scripts/boot_macos.sh")
        header = struct.pack("<8s9I", b"ANDROID!", 4, 0, 4096, 0, 0, 0, 0, 4096, 0)
        image = header.ljust(3 * 4096, b"\0")
        (self.root / "fixture.img").write_bytes(image)
        (self.root / "input.dbr.zst").write_bytes(b"stub")
        tmp = self.root / "scratch"
        tmp.mkdir()
        seed = self.seed()
        for data, status in ((seed, 0), (seed, 1), (seed[:-1], 0), (seed.replace(b"APSB", b"xxxx"), 0)):
            with self.subTest(size=len(data), status=status, uuid=b"APSB" in data):
                (self.root / "calls").write_bytes(b"")
                (self.root / "decoded").write_bytes(data)
                result = subprocess.run(
                    [shutil.which("bash"), "scripts/boot_macos.sh", "--decompress-only",
                     "--image", "fixture.img", "--seed", "input.dbr.zst"], cwd=self.root,
                    env=dict(PATH=str(tools), TMPDIR=str(tmp), DECODER_STATUS=str(status)),
                    capture_output=True, text=True, timeout=15,
                )
                good = data == seed and status == 0
                self.assertEqual((self.root / "calls").read_text().splitlines(), ["decode"])
                self.assertEqual(result.returncode == 0, good, result.stderr)
                self.assertEqual("Custom Data seed:" in result.stdout, good)
                self.assertEqual((self.root / "fixture.img").read_bytes(), image)
                self.assertEqual(list(tmp.iterdir()), [])
                if good:
                    self.assertEqual((self.root / "copied").read_bytes(), seed)

    def test_materialize_limits_plain_seed(self):
        path = self.root / "data.dbr"
        seed = self.seed()
        path.write_bytes(seed)
        with mock.patch.object(seed_tools, "MAX_DBR_INPUT", len(seed) - 1):
            with self.assertRaises(RuntimeError):
                seed_tools.materialize_seed(path, self.root)

    @unittest.skipUnless(shutil.which("zstd"), "requires zstd")
    def test_materialize_limits_compressed_seed_and_cleans_up(self):
        path = self.root / "data.dbr"
        seed = self.seed()
        path.write_bytes(subprocess.check_output(["zstd", "-q", "-c"], input=seed))
        with mock.patch.object(seed_tools, "MAX_DBR_INPUT", len(seed) - 1):
            with self.assertRaises(RuntimeError):
                seed_tools.materialize_seed(path, self.root)
        self.assertFalse((self.root / "seed.dbr").exists())
        with mock.patch.object(seed_tools, "MAX_DBR_INPUT", len(seed)):
            plain = seed_tools.materialize_seed(path, self.root)
        self.assertEqual(plain.read_bytes(), seed)

    def test_root_probe_accepts_kernel_header_versions_only_as_header(self):
        for version, count in ((1, 1), (2, 6), (2, 8)):
            with self.subTest(version=version, count=count):
                result = self.check(PRESENT, root=self.root_header(version, count))
                self.assertEqual(result.returncode, 0)
                self.assertRegex(result.stdout, rf"\[PASS\].*SHNGROOT v{version}.*未校验完整镜像")
                self.assertNotIn("镜像校验正常", result.stdout)

    def test_root_probe_rejects_failed_transfer_or_bad_header(self):
        good = self.root_header()
        for name, data, rc in (
            ("only magic", good[:8], 0), ("short", good[:-1], 0), ("extra", good + b"x", 0),
            ("failed", good, 1), ("timeout", good, 124), ("empty", b"", 0),
            ("other", self.root_header(magic=b"PRIVATE!"), 0), ("version", self.root_header(3), 0),
            ("empty list", self.root_header(count=0), 0), ("too many", self.root_header(count=9), 0),
            ("damaged entry", good[:24] + b"x" + good[25:], 0),
            ("damaged digest", good[:-1] + bytes([good[-1] ^ 1]), 0),
        ):
            with self.subTest(case=name):
                result = self.check(PRESENT, root=data, root_rc=rc)
                self.assertEqual(result.returncode, 1)
                self.assertRegex(result.stdout, r"\[FAIL\].*SHNGROOT")
                self.assertNotRegex(result.stdout, r"\[PASS\].*SHNGROOT")
                self.assertNotIn("PRIVATE", result.stdout)
                self.assertNotIn("boot_macos.sh", result.stdout.split("结论：")[-1])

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
