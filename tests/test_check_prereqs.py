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
        shutil.copyfile(SCRIPT.with_name("fastboot_guard.py"), self.root / "scripts/fastboot_guard.py")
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

    def fastboot_probe(
        self,
        script,
        product,
        *,
        devices="printf 'fixture\\tfastboot\\n'",
        current_slot="echo \"getvar:current-slot FAILED (remote: 'GetVar Variable Not found')\" >&2; exit 1",
        unlocked="echo \"getvar:unlocked FAILED (remote: 'GetVar Variable Not found')\" >&2; exit 1",
        is_userspace="echo \"getvar:is-userspace FAILED (remote: 'GetVar Variable Not found')\" >&2; exit 1",
        boot_cmd="exit 0",
        extra_args=None,
        extra_env=None,
    ):
        tools = self.root / "bin"
        for name in ("wc", "sleep", "rm"):
            if not (tools / name).exists():
                (tools / name).symlink_to(shutil.which(name))
        (tools / "adb").write_text("#!/bin/sh\nexit 0\n")
        (tools / "fastboot").write_text(
            '#!/bin/sh\necho "$*" >> calls\ncase "$*" in\n'
            f'  devices) {devices} ;;\n  "getvar product") {product} ;;\n'
            f'  "getvar current-slot") {current_slot} ;;\n'
            f'  "getvar unlocked") {unlocked} ;;\n'
            f'  "getvar is-userspace") {is_userspace} ;;\n'
            f'  boot\\ *) {boot_cmd} ;;\n  *) exit 99 ;;\nesac\n'
        )
        calls = self.root / "calls"
        calls.write_text("")
        args = []
        if script == "boot_macos.sh":
            shutil.copyfile(SCRIPT.with_name(script), self.root / "scripts" / script)
            (self.root / "fixture.img").write_bytes(b"fixture")
            args = ["--image", "fixture.img", "--dry-run"] if extra_args is None else list(extra_args)
        env = {"PATH": str(tools)}
        if extra_env:
            env.update(extra_env)
        result = subprocess.run(
            [shutil.which("bash"), "scripts/" + script, *args], cwd=self.root,
            env=env, text=True, encoding="utf-8", capture_output=True, timeout=15,
        )
        allowed = {"devices", "getvar product", "getvar current-slot", "getvar unlocked", "getvar is-userspace"}
        if extra_args is not None:
            for ln in calls.read_text().splitlines():
                if not ln.startswith("boot "):
                    self.assertIn(ln, allowed)
        else:
            self.assertLessEqual(set(calls.read_text().splitlines()), allowed)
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
        for reply in (
            "exit 124",
            "echo 'unlocked: yes'; exit 1",
            "echo 'unlocked: no'; exit 1",
            "echo 'ERROR: usb_read failed with status e00002ed' >&2; exit 1",
            "exit 1",
        ):
            with self.subTest(reply=reply):
                result = self.fastboot_probe("check_prereqs.sh", "echo 'product: canoe'", unlocked=reply)
                self.assertNotIn("前置条件已满足", result.stdout)
                self.assertNotEqual(result.returncode, 0)

    def test_check_prereqs_without_python3_does_not_crash_unbound_variable(self):
        # Under `set -u`, missing python3 must report clean [FAIL] summary instead of unbound variable crash.
        no_py = self.root / "no_py_bin"
        no_py.mkdir()
        for name in ("awk", "basename", "cat", "dirname", "grep", "head", "tr", "zstd", "shasum", "fastboot", "adb"):
            src = self.root / "bin" / name
            if src.exists():
                shutil.copy2(src, no_py / name, follow_symlinks=False)
        (no_py / "fastboot").write_text("#!/bin/sh\nexit 0\n")
        (no_py / "fastboot").chmod(0o755)
        (no_py / "adb").write_text("#!/bin/sh\nexit 0\n")
        (no_py / "adb").chmod(0o755)
        result = subprocess.run(
            [shutil.which("bash"), "scripts/check_prereqs.sh"],
            cwd=self.root,
            env={"PATH": str(no_py)},
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 1)
        self.assertNotIn("unbound variable", result.stderr)
        self.assertIn("缺少必需工具 python3", result.stdout)
        self.assertNotIn("Fastboot 探测失败", result.stdout)
        self.assertIn("体检结果汇总", result.stdout)

        # boot_macos.sh without python3 must exit 1 with a clean error message instead of rc=127.
        shutil.copyfile(SCRIPT.with_name("boot_macos.sh"), self.root / "scripts/boot_macos.sh")
        (self.root / "fixture.img").write_bytes(b"fixture")
        for name in ("wc",):
            if not (no_py / name).exists():
                (no_py / name).symlink_to(shutil.which(name))
        boot_res = subprocess.run(
            [shutil.which("bash"), "scripts/boot_macos.sh", "--image", "fixture.img", "--dry-run"],
            cwd=self.root,
            env={"PATH": str(no_py)},
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=10,
        )
        self.assertEqual(boot_res.returncode, 1)
        self.assertIn("python3 not found", boot_res.stderr)

    def test_fastboot_rejects_abl_canoe_false_positive_and_fastbootd(self):
        # Exact Issue #118 signature: abl-original-signed.img returns product=canoe + current-slot + unlocked.
        for script in ("check_prereqs.sh", "boot_macos.sh"):
            with self.subTest(script=script, mode="abl_issue_118"):
                result = self.fastboot_probe(
                    script,
                    "echo 'product: canoe' >&2",
                    current_slot="echo 'current-slot: b' >&2",
                    unlocked="echo 'unlocked: yes' >&2",
                    is_userspace="echo 'is-userspace: no' >&2",
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("前置条件已满足", result.stdout)
                self.assertNotIn("Dry-run OK", result.stdout)
                combined = result.stdout + result.stderr
                self.assertIn("current-slot=b", combined)
                self.assertIn("ABL", combined)
            with self.subTest(script=script, mode="fastbootd"):
                result = self.fastboot_probe(
                    script,
                    "echo 'product: canoe' >&2",
                    is_userspace="echo 'is-userspace: yes' >&2",
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("fastbootd", result.stdout + result.stderr)

    def test_boot_macos_detects_device_stuck_in_fastboot_after_boot_okay(self):
        # Real GBL disconnects USB immediately after `fastboot boot`; staying enumerated is an error.
        stuck = self.fastboot_probe(
            "boot_macos.sh",
            "echo 'product: canoe' >&2",
            extra_args=["--image", "fixture.img"],
            extra_env={"OPD_POST_BOOT_CHECK_SEC": "0.1"},
        )
        self.assertNotEqual(stuck.returncode, 0)
        self.assertIn("STILL enumerated in Fastboot", stuck.stderr)

        # Simulate real GBL disconnecting after `fastboot boot` by deleting marker file on `boot`.
        marker = self.root / "fb_online"
        marker.write_text("1")
        clean = self.fastboot_probe(
            "boot_macos.sh",
            "echo 'product: canoe' >&2",
            devices=f"if [ -f '{marker}' ]; then printf 'fixture\\tfastboot\\n'; fi",
            boot_cmd=f"rm -f '{marker}'; exit 0",
            extra_args=["--image", "fixture.img"],
            extra_env={"OPD_POST_BOOT_CHECK_SEC": "0.1"},
        )
        self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)

    def test_boot_macos_post_boot_poll_handles_slow_disconnect_errors_and_other_devices(self):
        # Issue #339: slow GBL USB handoff (stays enumerated for first 3 post-boot polls, then disconnects) MUST pass.
        counter = self.root / "fb_polls"
        booted = self.root / "fb_booted"
        counter.write_text("0")
        slow_devices = (
            f"if [ ! -f '{booted}' ]; then printf 'fixture\\tfastboot\\n'; "
            f"else n=$(cat '{counter}'); n=$((n+1)); echo \"$n\" > '{counter}'; "
            f"if [ \"$n\" -le 3 ]; then printf 'fixture\\tfastboot\\n'; fi; fi"
        )
        slow = self.fastboot_probe(
            "boot_macos.sh",
            "echo 'product: canoe' >&2",
            devices=slow_devices,
            boot_cmd=f"echo 1 > '{booted}'; exit 0",
            extra_args=["--image", "fixture.img"],
            extra_env={"OPD_POST_BOOT_CHECK_SEC": "2.0", "OPD_POST_BOOT_POLL_SEC": "0.05"},
        )
        self.assertEqual(slow.returncode, 0, slow.stdout + slow.stderr)
        self.assertGreaterEqual(int(counter.read_text().strip()), 4)

        # Enumeration error after boot MUST fail closed (never treat error as disconnected or re-run boot).
        err_booted = self.root / "fb_err_booted"
        err_res = self.fastboot_probe(
            "boot_macos.sh",
            "echo 'product: canoe' >&2",
            devices=f"if [ ! -f '{err_booted}' ]; then printf 'fixture\\tfastboot\\n'; else echo 'usb err' >&2; exit 1; fi",
            boot_cmd=f"echo 1 > '{err_booted}'; exit 0",
            extra_args=["--image", "fixture.img"],
            extra_env={"OPD_POST_BOOT_CHECK_SEC": "0.2", "OPD_POST_BOOT_POLL_SEC": "0.05"},
        )
        self.assertNotEqual(err_res.returncode, 0)
        self.assertIn("Unable to confirm Fastboot USB disconnect", err_res.stderr)
        boot_calls = [ln for ln in (self.root / "calls").read_text().splitlines() if ln.startswith("boot ")]
        self.assertEqual(len(boot_calls), 1)

        # Target disconnects while an unrelated second fastboot device remains -> MUST pass.
        other_booted = self.root / "fb_other_booted"
        other_res = self.fastboot_probe(
            "boot_macos.sh",
            "echo 'product: canoe' >&2",
            devices=f"if [ ! -f '{other_booted}' ]; then printf 'fixture\\tfastboot\\n'; else printf 'otherdev\\tfastboot\\n'; fi",
            boot_cmd=f"echo 1 > '{other_booted}'; exit 0",
            extra_args=["--image", "fixture.img"],
            extra_env={"OPD_POST_BOOT_CHECK_SEC": "0.5", "OPD_POST_BOOT_POLL_SEC": "0.05"},
        )
        self.assertEqual(other_res.returncode, 0, other_res.stdout + other_res.stderr)

        # Non-finite or invalid env values (nan/inf/bad) must NEVER infinite-loop; cleanly fall back & exit when device disconnects.
        for bad_budget, bad_poll in (("nan", "0.05"), ("inf", "nan"), ("notanumber", "-1")):
            with self.subTest(budget=bad_budget, poll=bad_poll):
                nf_booted = self.root / f"fb_nf_{bad_budget}"
                nf_res = self.fastboot_probe(
                    "boot_macos.sh",
                    "echo 'product: canoe' >&2",
                    devices=f"if [ ! -f '{nf_booted}' ]; then printf 'fixture\\tfastboot\\n'; fi",
                    boot_cmd=f"echo 1 > '{nf_booted}'; exit 0",
                    extra_args=["--image", "fixture.img"],
                    extra_env={"OPD_POST_BOOT_CHECK_SEC": bad_budget, "OPD_POST_BOOT_POLL_SEC": bad_poll},
                )
                self.assertEqual(nf_res.returncode, 0, nf_res.stdout + nf_res.stderr)

    def test_fastboot_custom_interface_and_absent_abl_vars_pass(self):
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

    def test_android_dual_slot_poison_pill_audit(self):
        gbl_sha = "0210487cbc59bdcdb03bb2ee61d9d80fffad8f2ccf35bc7d28d7d9569ad59802"
        other_sha = "9" * 64
        vb_a = "a" * 64
        vb_b = "b" * 64
        adb_slot = ADB.replace(
            "*ro.boot.flash.locked) echo 0 ;;",
            '*ro.boot.flash.locked) echo 0 ;;\n'
            '    *ro.boot.slot_suffix) echo "$MOCK_SLOT" ;;\n'
            '    *"for p in abl_a abl_b vbmeta_a vbmeta_b"*) printf "%b" "$MOCK_SLOT_TABLE" ;;',
        )
        (self.root / "bin/adb").write_text(adb_slot)
        (self.root / "bin/adb").chmod(0o755)
        (self.root / "root").write_bytes(self.root_header())
        (self.root / "header").write_bytes(bytes(4096))

        def run_slot(slot: str, table: str):
            return subprocess.run(
                [shutil.which("bash"), "scripts/check_prereqs.sh"],
                cwd=self.root,
                env=dict(
                    PATH=str(self.root / "bin"),
                    P16_BYTES=str(328 << 30),
                    ADB_STATUS="0",
                    ROOT_RC="0",
                    MOCK_SLOT=slot,
                    MOCK_SLOT_TABLE=table,
                ),
                text=True,
                encoding="utf-8",
                capture_output=True,
                timeout=15,
            )

        # 1. Poison pill (active _b has GBL, inactive _a has old ColorOS 17 abl + mismatched vbmeta)
        #    Must warn both when SHNGDATA is unknown AND when SHNGDATA is already present.
        for hdr in (bytes(4096), PRESENT):
            (self.root / "header").write_bytes(hdr)
            poison = run_slot(
                "_b",
                f"abl_a 1048576 {other_sha}\\nabl_b 1048576 {gbl_sha}\\nvbmeta_a 65536 {vb_a}\\nvbmeta_b 65536 {vb_b}\\n",
            )
            self.assertEqual(poison.returncode, 0, poison.stderr)
            self.assertIn("单槽毒丸", poison.stdout)
            self.assertIn("安全提醒", poison.stdout)

        # 2. Dual-slot armed -> PASS
        armed = run_slot(
            "_a",
            f"abl_a 1048576 {gbl_sha}\\nabl_b 1048576 {gbl_sha}\\nvbmeta_a 65536 {vb_a}\\nvbmeta_b 65536 {vb_b}\\n",
        )
        self.assertEqual(armed.returncode, 0, armed.stderr)
        self.assertRegex(armed.stdout, r"\[PASS\].*双槽 GBL 保底已就绪")

        # 3. Active slot does not have GBL ABL -> FAIL
        bad_act = run_slot(
            "_a",
            f"abl_a 1048576 {other_sha}\\nabl_b 1048576 {gbl_sha}\\nvbmeta_a 65536 {vb_a}\\nvbmeta_b 65536 {vb_b}\\n",
        )
        self.assertEqual(bad_act.returncode, 1)
        self.assertRegex(bad_act.stdout, r"\[FAIL\].*abl_a")

        # 3b. Issue #341: All-zero inactive slot is blank/unpopulated, NOT single-slot poison pill.
        zero_1m = hashlib.sha256(b"\x00" * 1048576).hexdigest()
        zero_64k = hashlib.sha256(b"\x00" * 65536).hexdigest()
        for active_slot, act, oth in (("_a", "a", "b"), ("_b", "b", "a")):
            with self.subTest(blank_active=active_slot):
                blank = run_slot(
                    active_slot,
                    f"abl_{act} 1048576 {gbl_sha}\\nabl_{oth} 1048576 {zero_1m}\\n"
                    f"vbmeta_{act} 65536 {vb_a}\\nvbmeta_{oth} 65536 {zero_64k}\\n",
                )
                self.assertEqual(blank.returncode, 0, blank.stderr)
                self.assertIn("全零", blank.stdout)
                self.assertNotIn("单槽毒丸", blank.stdout)

        # 4. Execute the ACTUAL remote Android slot-hash command in `/bin/sh` with NO `awk` on PATH
        #    (Android toybox /system/bin does not ship awk — verify POSIX `${h%% *}` works standalone).
        android_bin = self.root / "android_no_awk"
        android_bin.mkdir()
        (android_bin / "blockdev").write_text(
            "#!/bin/sh\ncase \"$2\" in *abl_*) echo 1048576 ;; *vbmeta_*) echo 65536 ;; *) echo 0 ;; esac\n"
        )
        (android_bin / "blockdev").chmod(0o755)
        (android_bin / "sha256sum").write_text(
            f"#!/bin/sh\ncase \"$1\" in\n"
            f"  *abl_a) echo '{gbl_sha}  /dev/block/by-name/abl_a' ;;\n"
            f"  *abl_b) echo '{other_sha}  /dev/block/by-name/abl_b' ;;\n"
            f"  *vbmeta_a) echo '{vb_a}  /dev/block/by-name/vbmeta_a' ;;\n"
            f"  *vbmeta_b) echo '{vb_b}  /dev/block/by-name/vbmeta_b' ;;\n"
            f"esac\n"
        )
        (android_bin / "sha256sum").chmod(0o755)
        (android_bin / "su").write_text('#!/bin/sh\n[ "$1" = "-c" ] && shift\nexec /bin/sh -c "$1"\n')
        (android_bin / "su").chmod(0o755)
        # Execute the ACTUAL remote `su -c '...'` command from check_prereqs.sh with NO `awk` on PATH!
        adb_exec = ADB.replace(
            "*ro.boot.flash.locked) echo 0 ;;",
            '*ro.boot.flash.locked) echo 0 ;;\n'
            '    *ro.boot.slot_suffix) echo _a ;;\n'
            '    *"for p in abl_a abl_b vbmeta_a vbmeta_b"*)\n'
            f'        PATH="{android_bin}" /bin/sh -c "$3" ;;',
        )
        (self.root / "bin/adb").write_text(adb_exec)
        (self.root / "bin/adb").chmod(0o755)
        no_awk_res = run_slot("_a", "")
        self.assertEqual(no_awk_res.returncode, 0, no_awk_res.stderr)
        self.assertIn("单槽毒丸", no_awk_res.stdout)
        self.assertNotIn("未能完整读取", no_awk_res.stdout)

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
