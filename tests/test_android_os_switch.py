#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Gate C host unit tests for Android 0-button OS switcher (opd_switch_core.sh + KSU module builder)."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CORE_SH = ROOT / "tools" / "android" / "opd-switch" / "opd_switch_core.sh"
BUILD_KSU_SH = ROOT / "tools" / "android" / "build_ksu_module.sh"
BUILD_APK_SH = ROOT / "tools" / "android" / "build_companion_apk.sh"
APP_CORE_JAVA = ROOT / "tools" / "android" / "opd-switch-app" / "src" / "org" / "opd2515" / "osswitch" / "OpdSwitchCore.java"
APP_HOST_TEST_JAVA = ROOT / "tests" / "OpdSwitchCoreHostTest.java"
REBOOT_MACOS_SH = ROOT / "scripts" / "reboot_to_macos.sh"

GUID_BASIC_0700 = bytes([
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7,
])
GUID_EFI_EF00 = bytes([
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
])


def make_fat32_vbr() -> bytes:
    b = bytearray(4096)
    b[0:3] = b"\xeb\x58\x90"
    struct.pack_into("<H", b, 11, 4096)
    b[13] = 1
    struct.pack_into("<H", b, 14, 32)
    b[16] = 2
    struct.pack_into("<I", b, 32, 131072)
    struct.pack_into("<I", b, 36, 1024)
    b[82:90] = b"FAT32   "
    b[510:512] = b"\x55\xaa"
    return bytes(b)


def make_gpt_lun0(p17_guid: bytes | None = GUID_BASIC_0700, extra_ef00: bool = False) -> bytes:
    img = bytearray(12 * 4096)
    # LBA 1: GPT Header
    hdr = bytearray(4096)
    hdr[0:8] = b"EFI PART"
    struct.pack_into("<I", hdr, 12, 92)
    struct.pack_into("<Q", hdr, 72, 2)    # entries LBA
    struct.pack_into("<I", hdr, 80, 32)   # num entries
    struct.pack_into("<I", hdr, 84, 128)  # entry size
    img[4096:8192] = hdr

    def put_ent(slot: int, guid: bytes, first: int, last: int, name: str) -> None:
        off = 2 * 4096 + slot * 128
        img[off : off + 16] = guid
        struct.pack_into("<Q", img, off + 32, first)
        struct.pack_into("<Q", img, off + 40, last)
        enc = name.encode("utf-16le")[:72]
        img[off + 56 : off + 56 + len(enc)] = enc

    put_ent(0, GUID_BASIC_0700, 100, 1000, "unixnu")
    if p17_guid is not None:
        put_ent(1, p17_guid, 1001, 2000, "unixnu_esp")
    if extra_ef00:
        put_ent(2, GUID_EFI_EF00, 2001, 2500, "bad_esp")
    return bytes(img)


def make_efisp(
    *,
    bds_kind: str = "stock",
    slot0: bytes | None = b"SFB1||\\efisp\\ABL_normal.efi|Normal Boot",
    slot1: bytes = b"SFB1|USB|\\EFI\\CUSTOM.EFI|Custom",
    prefix_byte: int = 0x00,
    size_blocks: int = 768,
) -> bytes:
    img = bytearray(size_blocks * 4096)
    # Block 0..70: BDS.efi PE/COFF mock
    img[0:2] = b"MZ"
    img[4096 : 4096 + 4] = b"SFB1"
    if bds_kind in ("0x3d", "0x3e"):
        img[8192 : 8192 + 11] = b"sfb-oneshot"
    if bds_kind == "0x3e":
        img[12288 : 12288 + 17] = b"0x3d,0x3e-74ed59f"

    tail_off = (size_blocks - 1) * 4096
    if prefix_byte:
        img[tail_off : tail_off + 2048] = bytes([prefix_byte]) * 2048
    if slot0 is not None:
        img[tail_off + 2048 : tail_off + 2048 + len(slot0)] = slot0
    if slot1:
        img[tail_off + 3072 : tail_off + 3072 + len(slot1)] = slot1
    return bytes(img)


class MockAndroidEnv:
    def __init__(self, tmp: Path) -> None:
        self.tmp = tmp
        self.efisp = tmp / "efisp.img"
        self.sda = tmp / "sda.img"
        self.p17 = tmp / "unixnu_esp.img"
        self.persist = tmp / "persist_efisp"
        self.persist.mkdir(parents=True, exist_ok=True)
        self.nvmem_root = tmp / "nvmem"
        self.sdam_dir = self.nvmem_root / "pmk8550_sdam2"
        (self.sdam_dir / "of_node" / "restart@48").mkdir(parents=True, exist_ok=True)
        self.sdam_file = self.sdam_dir / "nvmem"
        sdam = bytearray(128)
        sdam[68] = 4       # sdam@7144 size = 4 (128B)
        sdam[72] = 0x7D    # reason=0x3e (0x7c) + bit0=1 (MUST preserve bit 0!)
        self.sdam_file.write_bytes(bytes(sdam))

        self.reboot_drv = tmp / "qcom-reboot-reason"
        self.reboot_drv.mkdir(parents=True, exist_ok=True)
        (self.reboot_drv / "c440000.qcom,spmi:qcom,pmk8550@0:reboot_reason").mkdir()
        self.unbind_file = self.reboot_drv / "unbind"
        self.unbind_file.write_text("", encoding="utf-8")

        self.reboot_marker = tmp / "reboot_called.txt"

        # Default valid dual-boot layout
        self.efisp.write_bytes(make_efisp(bds_kind="stock"))
        self.sda.write_bytes(make_gpt_lun0())
        self.p17.write_bytes(make_fat32_vbr())
        self.write_efi("ABL_normal.efi")
        self.write_efi("UniXNU.efi")
        (self.persist / "BOOTENTRIES").write_text(
            "Normal Boot:ABL_normal.efi\n%Android Tools:tools\\ENTRIES\nmacOS 27.3:UniXNU.efi\n",
            encoding="utf-8",
        )

    def write_efi(self, rel: str, size: int = 32768) -> None:
        p = self.persist / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        b = bytearray(size)
        b[0:2] = b"MZ"
        p.write_bytes(bytes(b))

    def env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        e = {
            **os.environ,
            "OPD_SW_EFISP_DEV": str(self.efisp),
            "OPD_SW_SDA_DEV": str(self.sda),
            "OPD_SW_UNIXNU_ESP_DEV": str(self.p17),
            "OPD_SW_PERSIST_EFISP": str(self.persist),
            "OPD_SW_NVMEM_ROOT": str(self.nvmem_root),
            "OPD_SW_REBOOT_DRV": str(self.reboot_drv),
            "OPD_SW_REBOOT_CMD": f"echo REBOOTED > '{self.reboot_marker}'",
            "OPD_SW_MODEL": "OPD2515",
            "OPD_SW_SLOT": "_a",
            "OPD_SW_BUILD_ID": "OPD2515_16.0.8.310(CN01)",
            "OPD_SW_SKIP_ROOT_CHECK": "1",
            "OPD_SW_TMP_DIR": str(self.tmp),
        }
        if extra:
            e.update(extra)
        return e

    def run(self, *args: str, extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["sh", str(CORE_SH), *args],
            env=self.env(extra_env),
            capture_output=True,
            text=True,
            timeout=30,
        )


class AndroidOsSwitchTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="opd-sw-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.m = MockAndroidEnv(self.tmp)

    def test_stock_bds_switch_to_macos_preserves_head_prefix_slot1_and_clears_sdam(self) -> None:
        orig_bytes = make_efisp(bds_kind="stock", prefix_byte=0x5A)
        self.m.efisp.write_bytes(orig_bytes)
        head_sha_before = hashlib.sha256(orig_bytes[:-4096]).hexdigest()

        st_res = self.m.run("status", "--json")
        self.assertEqual(st_res.returncode, 0, st_res.stderr)
        st = json.loads(st_res.stdout)
        self.assertEqual(st["ready_macos"], 1)
        self.assertEqual(st["ready_gbl"], 0)  # stock BDS has no 0x3d
        self.assertEqual(st["cur_kind"], "android")
        self.assertEqual(st["lun0_ef00"], 0)

        res = self.m.run("to-macos")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue(self.m.reboot_marker.exists())

        after = self.m.efisp.read_bytes()
        # Blocks 0..766 (including BDS.efi) MUST be untouched bit-for-bit
        self.assertEqual(hashlib.sha256(after[:-4096]).hexdigest(), head_sha_before)
        # Tail prefix [0..2048) and slot 1 [3072..4096) MUST be untouched bit-for-bit
        self.assertEqual(after[-4096:-2048], orig_bytes[-4096:-2048])
        self.assertEqual(after[-1024:], orig_bytes[-1024:])
        # Slot 0 [2048..3072) MUST be exact NUL-padded macOS SFB1 record
        slot0 = after[-2048:-1024]
        self.assertEqual(slot0.rstrip(b"\x00"), b"SFB1||\\efisp\\UniXNU.efi|macOS 27.3")
        # qcom-reboot-reason unbound and sdam@7148 bits[7:1] cleared while preserving bit 0!
        self.assertIn("reboot_reason", self.m.unbind_file.read_text(encoding="utf-8"))
        self.assertEqual(self.m.sdam_file.read_bytes()[72], 0x01)

    def test_custom_cased_bootentries_preserved_verbatim(self) -> None:
        self.m.write_efi("EFI/unixnu.efi")
        (self.m.persist / "BOOTENTRIES").write_text(
            "Normal Boot:ABL_normal.efi\nMy macOS:EFI/unixnu.efi\n",
            encoding="utf-8",
        )
        res = self.m.run("to-macos", "--no-reboot")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        slot0 = self.m.efisp.read_bytes()[-2048:-1024]
        self.assertEqual(slot0.rstrip(b"\x00"), b"SFB1||\\efisp\\EFI\\unixnu.efi|My macOS")
        self.assertFalse(self.m.reboot_marker.exists())

    def test_patched_0x3e_bds_refuses_reboot_if_qcom_reboot_reason_unbind_fails(self) -> None:
        before = make_efisp(bds_kind="0x3e")
        self.m.efisp.write_bytes(before)
        os.chmod(self.m.unbind_file, 0o444)
        self.addCleanup(os.chmod, self.m.unbind_file, 0o644)
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("qcom_reboot_reason_unbind_unwritable", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)
        self.assertFalse(self.m.reboot_marker.exists())

    def test_patched_0x3e_bds_rolls_back_efisp_if_sdam_unbind_fails_post_write(self) -> None:
        before = make_efisp(bds_kind="0x3e", prefix_byte=0xA5)
        self.m.efisp.write_bytes(before)
        # Replace unbind with a writable directory so preflight `[ -w unbind ]` passes
        # while the actual runtime `printf ... > unbind` fails AFTER write_efisp_slot0.
        self.m.unbind_file.unlink()
        self.m.unbind_file.mkdir()
        res = self.m.run("to-macos")
        self.assertEqual(res.returncode, 11)
        self.assertIn("rolled back efisp", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)
        self.assertFalse(self.m.reboot_marker.exists())

    def test_unreadable_lun0_gpt_fails_closed(self) -> None:
        before = self.m.efisp.read_bytes()
        self.m.sda.write_bytes(b"\x00" * 4096)  # missing EFI PART header
        st = json.loads(self.m.run("status", "--json").stdout)
        self.assertEqual(st["lun0_gpt_ok"], 0)
        self.assertEqual(st["ready_macos"], 0)
        self.assertIn("lun0_gpt_unreadable", st["blockers_macos"])
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("lun0_gpt_unreadable", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)

    def test_bootentries_rejects_traversal_pipe_and_non_ascii(self) -> None:
        before = self.m.efisp.read_bytes()
        (self.m.persist / "BOOTENTRIES").write_text(
            "Normal Boot:ABL_normal.efi\n"
            "BadTraversal:../UniXNU.efi\n"
            "Bad|Pipe:UniXNU.efi\n"
            "macOS 中文:UniXNU.efi\n",
            encoding="utf-8",
        )
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("unixnu_efi_missing", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)

    def test_lun0_ef00_conflict_blocks_switch_without_writing_efisp(self) -> None:
        before = self.m.efisp.read_bytes()
        self.m.sda.write_bytes(make_gpt_lun0(p17_guid=GUID_EFI_EF00))
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("lun0_ef00_conflict", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)
        self.assertFalse(self.m.reboot_marker.exists())

    def test_ramdisk_only_user_missing_unixnu_or_p17_is_refused_cleanly(self) -> None:
        before = self.m.efisp.read_bytes()
        (self.m.persist / "UniXNU.efi").unlink()
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("unixnu_efi_missing", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)

        self.m.write_efi("UniXNU.efi")
        self.m.p17.write_bytes(b"\x00" * 4096)  # not FAT32
        res2 = self.m.run("to-macos")
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("p17_unixnu_esp_not_fat32", res2.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)

    def test_foreign_slot0_bytes_refused_without_touching_efisp(self) -> None:
        foreign = make_efisp(bds_kind="stock", slot0=b"\xde\xad\xbe\xef" * 16)
        self.m.efisp.write_bytes(foreign)
        res = self.m.run("to-macos")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("efisp_slot0_foreign", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), foreign)

    def test_to_gbl_blocked_on_stock_bds_and_works_on_patched_bds(self) -> None:
        res_stock = self.m.run("to-gbl")
        self.assertNotEqual(res_stock.returncode, 0)
        self.assertIn("stock BDS.efi", res_stock.stderr)
        self.assertFalse(self.m.reboot_marker.exists())

        self.m.efisp.write_bytes(make_efisp(bds_kind="0x3e"))
        res_pat = self.m.run("to-gbl")
        self.assertEqual(res_pat.returncode, 0, res_pat.stdout + res_pat.stderr)
        # 0x3d << 1 = 0x7a, preserving bit 0 (=1) -> 0x7b
        self.assertEqual(self.m.sdam_file.read_bytes()[72], 0x7B)
        self.assertTrue(self.m.reboot_marker.exists())

    def test_set_default_idempotent_and_ksu_zip_builder(self) -> None:
        r1 = self.m.run("set-default", "macos")
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        r2 = self.m.run("set-default", "macos")
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn("0 flash writes", r2.stdout)

        r3 = self.m.run("set-default", "android")
        self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
        slot0 = self.m.efisp.read_bytes()[-2048:-1024]
        self.assertEqual(slot0.rstrip(b"\x00"), b"SFB1||\\efisp\\ABL_normal.efi|Normal Boot")

        out_zip = self.tmp / "opd2515-os-switch-ksu.zip"
        bz = subprocess.run(["bash", str(BUILD_KSU_SH), str(out_zip)], capture_output=True, text=True, timeout=30)
        self.assertEqual(bz.returncode, 0, bz.stdout + bz.stderr)
        with zipfile.ZipFile(out_zip) as zf:
            names = set(zf.namelist())
        for req in ("module.prop", "customize.sh", "action.sh", "opd_switch_core.sh", "webroot/index.html"):
            self.assertIn(req, names)

    def test_reboot_to_macos_wrapper_handles_disconnect_vs_refusal(self) -> None:
        bin_dir = self.tmp / "mock_bin"
        bin_dir.mkdir()
        fake_adb = bin_dir / "adb"
        fake_adb.write_text(
            "#!/usr/bin/env bash\n"
            "if [[ \"$1\" == \"devices\" ]]; then\n"
            "  printf 'List of devices attached\\nMOCKSER123\\tdevice\\n'\n"
            "  exit 0\n"
            "fi\n"
            "if [[ \"$3\" == \"push\" ]]; then\n"
            "  exit 0\n"
            "fi\n"
            "if [[ \"$3\" == \"shell\" && \"$4\" == chmod* ]]; then\n"
            "  exit 0\n"
            "fi\n"
            "if [[ \"${MOCK_ADB_MODE:-disconnect}\" == \"disconnect\" ]]; then\n"
            "  echo '==> efisp tail slot 0 verified'\n"
            "  echo '==> Rebooting into macOS (0 buttons)...'\n"
            "  exit 255\n"
            "else\n"
            "  echo 'ERROR: 0-button switch to macOS refused (blockers: lun0_ef00_conflict)' >&2\n"
            "  exit 10\n"
            "fi\n",
            encoding="utf-8",
        )
        fake_adb.chmod(0o755)
        base_env = {
            **os.environ,
            "PATH": f"{bin_dir}:{os.environ.get('PATH', '')}",
            "OPD_LEASE_BYPASS": "1",
        }

        # 1. Expected USB disconnect (rc=255) AFTER reboot banner -> succeeds with --no-wait-boot
        r_ok = subprocess.run(
            ["bash", str(REBOOT_MACOS_SH), "--no-wait-boot"],
            env={**base_env, "MOCK_ADB_MODE": "disconnect"},
            capture_output=True,
            text=True,
            timeout=20,
        )
        self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
        self.assertIn("Android USB disconnected during reboot", r_ok.stdout)

        # 2. Preflight refusal (rc=10) without reboot banner -> propagates failure rc=10
        r_fail = subprocess.run(
            ["bash", str(REBOOT_MACOS_SH), "--no-wait-boot"],
            env={**base_env, "MOCK_ADB_MODE": "refuse"},
            capture_output=True,
            text=True,
            timeout=20,
        )
        self.assertEqual(r_fail.returncode, 10, r_fail.stdout + r_fail.stderr)
        self.assertIn("refused or failed before reboot", r_fail.stderr)

    def test_json_escape_backslashes_quotes_and_control_chars(self) -> None:
        # Ensure json_escape emits valid JSON with properly doubled backslashes (portable across mawk/gawk/bwk/toybox)
        st_res = self.m.run(
            "status", "--json",
            extra_env={"OPD_SW_BUILD_ID": 'OPD"quote\\slash\ttab\x07bell'},
        )
        self.assertEqual(st_res.returncode, 0, st_res.stderr)
        self.assertIn(r'\\efisp\\ABL_normal.efi', st_res.stdout)
        parsed = json.loads(st_res.stdout)
        self.assertEqual(parsed["cur_record"], r"SFB1||\efisp\ABL_normal.efi|Normal Boot")
        self.assertEqual(parsed["macos_record"], r"SFB1||\efisp\UniXNU.efi|macOS 27.3")
        self.assertEqual(parsed["build_id"], 'OPD"quote\\slash\ttab bell')

    def test_non_root_status_valid_json_and_cannot_delete_active_lock(self) -> None:
        # Create an active lock directory with a non-existent PID; a non-root caller MUST fail root check
        # BEFORE touching the lock directory!
        lock_dir = self.tmp / "opd-sw-rmw.lock"
        lock_dir.mkdir()
        (lock_dir / "pid").write_text("999999\n", encoding="utf-8")
        # Make efisp unreadable to test get_dev_size fallback to numeric 0 in JSON
        os.chmod(self.m.efisp, 0o000)
        self.addCleanup(os.chmod, self.m.efisp, 0o644)

        st_res = self.m.run("status", "--json", extra_env={"OPD_SW_SKIP_ROOT_CHECK": "0"})
        self.assertEqual(st_res.returncode, 0, st_res.stderr)
        parsed = json.loads(st_res.stdout)
        self.assertEqual(parsed["efisp_size"], 0)
        if os.geteuid() != 0:
            self.assertEqual(parsed["is_root"], 0)
            w_res = self.m.run("to-macos", extra_env={"OPD_SW_SKIP_ROOT_CHECK": "0"})
            self.assertNotEqual(w_res.returncode, 0)
            self.assertIn("root privileges required", w_res.stderr)
            self.assertTrue(lock_dir.exists(), "non-root caller MUST NOT remove root's lock directory")

    def test_readback_dd_io_error_triggers_rollback_under_set_e(self) -> None:
        before = make_efisp(bds_kind="stock", prefix_byte=0x77)
        self.m.efisp.write_bytes(before)

        # Wrap `dd` so the write to efisp succeeds, then the readback `of=.../rb.bin` fails with rc=1.
        bin_dir = self.tmp / "mock_dd_bin"
        bin_dir.mkdir()
        real_dd = shutil.which("dd") or "/bin/dd"
        fake_dd = bin_dir / "dd"
        fake_dd.write_text(
            f"#!/bin/sh\n"
            f"for a in \"$@\"; do\n"
            f"  case \"$a\" in\n"
            f"    of=*/rb.bin) exit 1 ;;\n"
            f"  esac\n"
            f"done\n"
            f"exec {real_dd} \"$@\"\n",
            encoding="utf-8",
        )
        fake_dd.chmod(0o755)

        res = self.m.run(
            "to-macos", "--no-reboot",
            extra_env={"PATH": f"{bin_dir}:{os.environ.get('PATH', '')}"},
        )
        self.assertEqual(res.returncode, 4, res.stdout + res.stderr)
        self.assertIn("rolling back efisp", res.stderr)
        self.assertEqual(self.m.efisp.read_bytes(), before)

    def test_android_companion_java_core_host_suite(self) -> None:
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("JDK (javac/java) not available on host")
        cls_dir = self.tmp / "java_cls"
        cls_dir.mkdir()
        comp = subprocess.run(
            [javac, "--release", "11", "-Xlint:all", "-Werror", "-d", str(cls_dir), str(APP_CORE_JAVA), str(APP_HOST_TEST_JAVA)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
        run = subprocess.run(
            [java, "-cp", str(cls_dir), "OpdSwitchCoreHostTest"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("PASS: OpdSwitchCoreHostTest", run.stdout)

        # End-to-end schema parity: feed real opd_switch_core.sh status --json output into OpdSwitchCore.java
        sh_json = self.m.run("status", "--json")
        self.assertEqual(sh_json.returncode, 0, sh_json.stderr)
        parity = subprocess.run(
            [java, "-cp", str(cls_dir), "OpdSwitchCoreHostTest", "--parse-stdin"],
            input=sh_json.stdout,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(parity.returncode, 0, parity.stdout + parity.stderr)
        self.assertIn("schema parity", parity.stdout)

    def test_android_companion_apk_builder_bundles_exact_core_script(self) -> None:
        sdk_found = any(
            (Path(cand) / "build-tools").is_dir() and (Path(cand) / "platforms").is_dir()
            for cand in (
                os.environ.get("ANDROID_HOME", ""),
                os.environ.get("ANDROID_SDK_ROOT", ""),
                str(Path.home() / "Library" / "Android" / "sdk"),
                str(Path.home() / "Android" / "Sdk"),
                "/usr/local/lib/android/sdk",
            )
            if cand
        )
        if not sdk_found or not shutil.which("javac") or not shutil.which("keytool"):
            self.skipTest("Android SDK build-tools or JDK not installed on host")
        out_apk = self.tmp / "opd2515-os-switch.apk"
        res = subprocess.run(
            ["bash", str(BUILD_APK_SH), str(out_apk)],
            env={**os.environ, "OPD_APK_KEYSTORE": str(self.tmp / "test.keystore")},
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue(out_apk.is_file())
        with zipfile.ZipFile(out_apk) as zf:
            names = set(zf.namelist())
            self.assertIn("classes.dex", names)
            self.assertIn("AndroidManifest.xml", names)
            self.assertIn("assets/opd_switch_core.sh", names)
            # Android API 30+/35 installability invariant: resources.arsc MUST be uncompressed (ZIP_STORED)
            self.assertEqual(zf.getinfo("resources.arsc").compress_type, zipfile.ZIP_STORED)
            # Single-source invariant: bundled asset MUST be byte-for-byte identical to opd_switch_core.sh
            self.assertEqual(zf.read("assets/opd_switch_core.sh"), CORE_SH.read_bytes())


if __name__ == "__main__":
    unittest.main()
