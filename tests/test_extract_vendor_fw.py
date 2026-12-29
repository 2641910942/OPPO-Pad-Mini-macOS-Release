#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/extract_vendor_fw.sh (Issue #317: KernelSU single-line su -c & ELF validation)."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
SRC_SCRIPT = REPO_ROOT / "scripts/extract_vendor_fw.sh"
VIDEO_PINS = REPO_ROOT / "board/opd2515/configs/video-firmware.pins"
FIRMWARE_PINS_PY = REPO_ROOT / "scripts/firmware_pins.py"

# Authentic KernelSU usage banner (~1221 B) emitted when multi-line arguments break `su -c`.
KERNELSU_USAGE_BLOB = (
    "KernelSU\n\n"
    "Usage: su [options] [-] [user [argument...]]\n\n"
    "Options:\n"
    "  -c, --command COMMAND         pass COMMAND to the invoked shell\n"
    "  -h, --help                    display this help message and exit\n"
).ljust(1221, " ").encode("utf-8")

MOCK_PACK_SENSORS = """#!/usr/bin/env python3
import argparse
from pathlib import Path
ap = argparse.ArgumentParser()
ap.add_argument("--capture-root", required=True)
ap.add_argument("--out", required=True)
args = ap.parse_args()
Path(args.out).write_bytes(b"SNSR" + b"\\x00" * 64)
"""

# Python-backed mock `adb` that strictly enforces KernelSU single-line `su -c '...'` quoting.
MOCK_ADB_PY = r"""#!/usr/bin/env python3
import io
import os
import sys
import tarfile
from pathlib import Path

args = sys.argv[1:]
mode = os.environ.get("MOCK_VPU_MODE", "valid_elf")
gpu_mode = os.environ.get("MOCK_GPU_MODE", "valid")
log_file = Path(os.environ["MOCK_ADB_LOG"])
with log_file.open("a", encoding="utf-8") as fh:
    fh.write(repr(args) + "\n")

if args == ["devices"]:
    print("List of devices attached")
    print("mockpad\tdevice")
    sys.exit(0)

if args[:2] == ["shell", "getprop"]:
    prop = args[2] if len(args) > 2 else ""
    if prop == "ro.product.model":
        print("OPD2515")
    elif prop == "ro.product.device":
        print("OP6548L1")
    sys.exit(0)

if args and args[0] == "shell":
    joined = " ".join(args[1:])
    # Simulate KernelSU breaking on multi-line `su -c` or unquoted multi-arg `su -c`
    if "\n" in joined:
        sys.stdout.buffer.write(Path(os.environ["MOCK_KSU_USAGE"]).read_bytes())
        sys.exit(0)
    if "su -c" in joined:
        if len(args) != 2:
            sys.stdout.buffer.write(Path(os.environ["MOCK_KSU_USAGE"]).read_bytes())
            sys.exit(0)
    if "id" in joined and "su -c" in joined:
        print("uid=0(root) gid=0(root)")
        sys.exit(0)
    if "vpu40_1v.mbn" in joined:
        if mode == "usage_in_lookup":
            sys.stdout.buffer.write(Path(os.environ["MOCK_KSU_USAGE"]).read_bytes())
            sys.exit(0)
        if mode == "evil_path":
            print("/tmp/evil; id")
            sys.exit(0)
        if mode == "missing":
            sys.exit(0)
        print("/vendor/firmware_mnt/image/vpu40_1v.mbn")
        sys.exit(0)
    for g in ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn"):
        if g in joined:
            if gpu_mode == "bad_path":
                print("Usage: su [options]")
                sys.exit(0)
            if gpu_mode == "missing_real_sh":
                # Execute the real `su -c '...'` body in /bin/sh against an empty directory so
                # POSIX exit status bugs (e.g. `[ -f ... ] && ...` exiting 1 under set -e) fail loudly.
                import shlex, subprocess
                parts = shlex.split(args[1])
                inner = parts[-1]
                r = subprocess.run(["/bin/sh", "-c", inner], capture_output=True, text=True)
                sys.stdout.write(r.stdout)
                sys.stderr.write(r.stderr)
                sys.exit(r.returncode)
            print(f"/vendor/firmware/{g}")
            sys.exit(0)
    if "[ -f " in joined and ("bdwlan.elf" in joined or "regdb.bin" in joined):
        sys.exit(0)
    sys.exit(0)

if args and args[0] == "exec-out":
    cmd = " ".join(args[1:])
    if "vpu40_1v.mbn" in cmd:
        if mode == "usage_1221b":
            sys.stdout.buffer.write(Path(os.environ["MOCK_KSU_USAGE"]).read_bytes())
        elif mode == "non_elf_large":
            sys.stdout.buffer.write(b"NOT_AN_ELF" + b"\x00" * (1048576 + 64))
        else:
            sys.stdout.buffer.write(b"\x7fELF" + b"\x00" * (1048576 + 128))
        sys.exit(0)
    if "tar -cf -" in cmd:
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w") as tf:
            info = tarfile.TarInfo("dummy.txt")
            data = b"ok\n"
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
        sys.stdout.buffer.write(buf.getvalue())
        sys.exit(0)
    if "/sys/devices/soc0/" in cmd:
        sys.stdout.write("1\n")
        sys.exit(0)
    if "gen80900_" in cmd or "bdwlan.elf" in cmd or "regdb.bin" in cmd:
        sys.stdout.buffer.write(b"\x7fELF" + b"\x00" * 64)
        sys.exit(0)
    sys.exit(0)

sys.exit(1)
"""


@unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "requires Bash")
class ExtractVendorFwTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for rel in ("scripts", "board/opd2515/configs", "bin", "out"):
            (self.root / rel).mkdir(parents=True, exist_ok=True)
        shutil.copyfile(SRC_SCRIPT, self.root / "scripts/extract_vendor_fw.sh")
        shutil.copyfile(FIRMWARE_PINS_PY, self.root / "scripts/firmware_pins.py")
        shutil.copyfile(VIDEO_PINS, self.root / "board/opd2515/configs/video-firmware.pins")
        for pins_name in ("gpu-firmware.pins", "wifi-bdf.pins"):
            shutil.copyfile(
                REPO_ROOT / "board/opd2515/configs" / pins_name,
                self.root / "board/opd2515/configs" / pins_name,
            )
        (self.root / "scripts/pack_sensors_registry.py").write_text(MOCK_PACK_SENSORS, encoding="utf-8")

        self.usage_file = self.root / "ksu_usage.bin"
        self.usage_file.write_bytes(KERNELSU_USAGE_BLOB)
        self.adb_log = self.root / "adb.log"
        self.adb_log.write_text("", encoding="utf-8")

        tools = self.root / "bin"
        for name in ("awk", "cat", "cp", "dirname", "grep", "ls", "mkdir", "mv", "rm", "sed", "tar", "tr", "wc"):
            found = shutil.which(name)
            if found:
                (tools / name).symlink_to(found)
        for hash_tool in ("shasum", "sha256sum"):
            found = shutil.which(hash_tool)
            if found:
                (tools / hash_tool).symlink_to(found)
        (tools / "python3").symlink_to(sys.executable)

        mock_adb = tools / "adb"
        mock_adb.write_text(f"#!{sys.executable}\n" + MOCK_ADB_PY.split("\n", 1)[1], encoding="utf-8")
        mock_adb.chmod(0o755)

    def _run(self, extra_args: list[str] | None = None, *, vpu_mode: str = "valid_elf", gpu_mode: str = "valid"):
        out_dir = self.root / "out"
        cmd = [shutil.which("bash"), "scripts/extract_vendor_fw.sh", *(extra_args or []), str(out_dir)]
        env = {
            "PATH": str(self.root / "bin"),
            "MOCK_VPU_MODE": vpu_mode,
            "MOCK_GPU_MODE": gpu_mode,
            "MOCK_KSU_USAGE": str(self.usage_file),
            "MOCK_ADB_LOG": str(self.adb_log),
        }
        return subprocess.run(cmd, cwd=self.root, env=env, text=True, encoding="utf-8", capture_output=True, timeout=20)

    def test_kernelsu_single_line_vpu_extraction_succeeds(self) -> None:
        res = self._run()
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        vpu = self.root / "out/vpu40_1v.mbn"
        self.assertTrue(vpu.is_file())
        self.assertEqual(vpu.read_bytes()[:4], b"\x7fELF")
        self.assertGreaterEqual(vpu.stat().st_size, 1048576)
        self.assertFalse((self.root / "out/.vpu40_1v.mbn.tmp").exists())
        # Verify no adb shell invocation contained newlines.
        for line in self.adb_log.read_text(encoding="utf-8").splitlines():
            self.assertNotIn("\\n", line)

    def test_corrupt_vpu_payload_rejected_and_temp_cleaned(self) -> None:
        for mode in ("usage_1221b", "non_elf_large"):
            with self.subTest(mode=mode):
                res = self._run(vpu_mode=mode)
                self.assertNotEqual(res.returncode, 0)
                self.assertIn("is corrupt", res.stderr)
                self.assertFalse((self.root / "out/vpu40_1v.mbn").exists())
                self.assertFalse((self.root / "out/.vpu40_1v.mbn.tmp").exists())

    def test_unexpected_vpu_lookup_rejected_by_whitelist(self) -> None:
        for mode in ("usage_in_lookup", "evil_path"):
            with self.subTest(mode=mode):
                self.adb_log.write_text("", encoding="utf-8")
                res = self._run(vpu_mode=mode)
                self.assertNotEqual(res.returncode, 0)
                self.assertIn("expected whitelisted firmware path", res.stderr)
                # Must never reach exec-out cat when path whitelist fails!
                self.assertNotIn("exec-out", self.adb_log.read_text(encoding="utf-8"))
                self.assertFalse((self.root / "out/vpu40_1v.mbn").exists())

    def test_for_build_gpu_lookup_is_single_line_and_whitelisted(self) -> None:
        ok = self._run(["--for-build"])
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        for g in ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn"):
            self.assertTrue((self.root / "inputs/gpu-firmware" / g).is_file())
        bad = self._run(["--for-build"], gpu_mode="bad_path")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("Could not find gen80900_gmu.bin", bad.stderr)
        missing = self._run(["--for-build"], gpu_mode="missing_real_sh")
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("Could not find gen80900_gmu.bin", missing.stderr)


if __name__ == "__main__":
    unittest.main()
