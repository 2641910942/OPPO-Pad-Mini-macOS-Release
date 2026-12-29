#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Gate C host test: the kernel's storage driver, put together from board/opd2515/patches/xnu, runs against a simulated UFS controller.

bsd/dev/sm8845_ufs.c exists only as patches, so it is built here the way setup_build.sh does it: from nothing, in the order of the series. Only the
few machine instructions in it are replaced; tests/ufs_driver_sim.c has the kernel's side and the controller. OPD_UFS_LAST_PATCH=0044 leaves out
every later patch, to see what a change is for.
"""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "board" / "opd2515" / "package"
XNU = ROOT / "board" / "opd2515" / "patches" / "xnu"
SIM = ROOT / "tests" / "ufs_driver_sim.c"
FILES = ("sm8845_ufs.c", "opd2515_ufs_queue.h", "opd2515_efisp_switch.h")


def assemble(out: Path) -> None:
    last = os.environ.get("OPD_UFS_LAST_PATCH", "9999")
    env = {**os.environ, "GIT_CEILING_DIRECTORIES": str(out.parent)}
    for name in (XNU / "series").read_text(encoding="utf-8").split():
        text = (XNU / name).read_text(encoding="utf-8") if name.endswith(".patch") else ""
        if name[:4] > last or not re.search(r"^\+\+\+ b/bsd/dev/(sm8845_ufs\.c|opd2515_ufs_queue\.h|opd2515_efisp_switch\.h)", text, re.M):
            continue
        r = subprocess.run(["git", "apply", *(f"--include=bsd/dev/{f}" for f in FILES), str(XNU / name)], cwd=out, env=env, capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(f"{name} does not apply:\n{r.stderr}")
    text = (out / "bsd/dev" / FILES[0]).read_text(encoding="utf-8")
    text = re.sub(r"^(?:#include <.*>|extern .*;)\n", "", text, flags=re.M)     # the simulation has its own
    for asm, host in (
        (r'__asm__ volatile \("ldr %w0, \[%1\]"[^;]*;', "v = sim_rd32(a);"),
        (r'__asm__ volatile \("str %w0, \[%1\]"[^;]*;', "sim_wr32(a, v);"),
        (r'__asm__ volatile \("dc civac, %0"[^;]*;', "sim_civac(p);"),
        (r'__asm__ volatile \("dsb sy"[^;]*;', "__atomic_thread_fence(__ATOMIC_SEQ_CST);"),
        (r'__asm__ volatile \("(?:yield|isb)"[^;]*;', "sched_yield();"),
    ):
        text, n = re.subn(asm, host, text)
        if not n:
            raise AssertionError(f"the driver has no {asm} any more: look at it again")
    if "__asm__" in text:
        raise AssertionError("an instruction the simulation does not know")
    if "sm8845_ufs_write_pages" in text:
        text = "#define HAVE_PAGES 1\n" + text
    if "\nsm8845_ufs_coherent_check(void)" in text:
        text = "#define HAVE_SLEEP 1\n" + text
    if "\nsm8845_ufs_efisp_switch_to_android(void)" in text:
        text = "#define HAVE_EFISP_SWITCH 1\n" + text
    if "\nsm8845_ufs_ah8_set(" in text:
        text = "#define HAVE_AH8 1\n" + text
    (out / "sm8845_ufs.host.c").write_text(text, encoding="utf-8")


class UfsDriverSimTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.dir = Path(tempfile.mkdtemp(prefix="ufs-sim-"))
        cls.addClassCleanup(shutil.rmtree, cls.dir, True)
        assemble(cls.dir)
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc") or "cc"
        cls.exe = cls.dir / "sim"
        r = subprocess.run([cc, "-std=gnu11", "-w", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-pthread",
                            "-I", str(cls.dir), "-I", str(cls.dir / "bsd/dev"), str(SIM), "-o", str(cls.exe)], capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(r.stderr)

    def run_sim(self, *args: str, log: bool = False) -> str:
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0", **({"UFS_SIM_LOG": "1"} if log else {})}
        r = subprocess.run([str(self.exe), *args], capture_output=True, text=True, env=env, timeout=180)
        self.assertEqual(r.returncode, 0, f"{' '.join(args)}\n{r.stderr[-3000:]}")
        return r.stderr

    def test_kernel_and_package_have_the_same_header(self) -> None:
        self.assertEqual((self.dir / "bsd/dev" / FILES[1]).read_bytes(), (PKG / "Opd2515UfsQueue.h").read_bytes())
        efisp_hdr = self.dir / "bsd/dev" / FILES[2]
        if efisp_hdr.exists():
            self.assertEqual(efisp_hdr.read_bytes(), (PKG / "Opd2515EfispSwitch.h").read_bytes())

    def test_efisp_tail_switch_stock_conflict_and_foreign(self) -> None:
        for extra in ((), ("plain-controller",), ("opd-ufs-coh=0", "opd-ufs-wb=0")):
            self.run_sim("efisp_switch_stock", "efisp-1", *extra)
        self.run_sim("efisp_lun0_ef00", "efisp-2", "opd-ufs-coh=0", "opd-ufs-wb=0")
        self.run_sim("efisp_foreign_slot0", "efisp-3", "opd-ufs-coh=0", "opd-ufs-wb=0")
        self.run_sim("efisp_bad_lun4_crc", "efisp-4", "opd-ufs-coh=0", "opd-ufs-wb=0")
        self.run_sim("efisp_bad_lun0_gpt", "efisp-5", "opd-ufs-coh=0", "opd-ufs-wb=0")
        self.run_sim("efisp_write_error", "efisp-1", "opd-ufs-coh=0", "opd-ufs-wb=0")

    def test_data_is_what_was_written(self) -> None:
        self.run_sim("plain")
        self.run_sim("plain", "plain-controller")

    def test_errors_are_reported(self) -> None:
        self.run_sim("real_errors")

    def test_force_unit_access(self) -> None:
        self.run_sim("fua")

    def test_sync_that_was_refused_is_sent_again(self) -> None:
        self.run_sim("sync")

    def test_errors_do_not_reach_the_disk(self) -> None:
        self.run_sim("errors")

    def test_device_that_is_busy_for_seconds(self) -> None:
        self.run_sim("busy")

    def test_write_without_an_answer_is_not_sent_again(self) -> None:
        # Without a reset because it is switched off, because no slot is left for it, or because the settings of the link are not known.
        for args in (("opd_ufs_recover=0", "opd-ufs-coh=0"), ("opd_ufs_recover=0", "opd-ufs-coh=1"), ("one-slot",), ("unknown-link",),
                     ("unknown-link", "opd-ufs-coh=0")):
            self.run_sim("silent_write", *args)

    def test_every_slot_lost(self) -> None:
        self.run_sim("few_slots", "ufs-qd=4", "opd_ufs_recover=0")

    def test_link_settings_are_read_at_the_start(self) -> None:
        # Every attribute of the list was readable; gear 4, fast mode both ways, as the simulated boot firmware left them.
        self.assertRegex(self.run_sim("plain", log=True), r"link snapshot: attributes (0x1ffffff) of \1, peer 0x3, gear 4/4 mode 0x11")

    def test_controller_that_stops_answering(self) -> None:
        self.run_sim("silent")
        self.run_sim("silent_sync")

    def test_resets_under_load_lose_nothing(self) -> None:
        self.run_sim("resets")

    def test_resets_of_others_do_not_count(self) -> None:
        self.run_sim("bystander", "opd-ufs-coh=0")

    def test_one_reset_is_enough_for_all(self) -> None:
        self.run_sim("one_reset")
        for depth in ("16", "32"):              # 32: all that the controller has; one is kept for the reset
            self.run_sim("silent_more", f"ufs-qd={depth}", "opd-ufs-coh=0")

    def test_a_reset_keeps_the_settings(self) -> None:
        self.run_sim("keeps", "opd-ufs-wb=0")

    def test_device_that_is_busy_after_a_reset(self) -> None:
        self.run_sim("slow_start")

    def test_link_that_does_not_come_back(self) -> None:
        self.run_sim("no_link")

    def test_recovery_switched_off(self) -> None:
        self.run_sim("old_ways", "opd_ufs_recover=1")

    def test_waiting_as_before(self) -> None:
        for scenario in ("plain", "errors", "resets"):
            self.run_sim(scenario, "opd_ufs_no_early_poll=0", "opd_ufs_spin_us=0")

    def test_one_read_has_several_commands_on_their_way(self) -> None:
        self.run_sim("parallel")
        for depth in ("1", "8"):
            self.run_sim("errors", f"opd_ufs_read_pipe={depth}")
        self.run_sim("resets", "ufs-qd=4")

    def test_kernel_and_package_agree_on_a_run(self) -> None:
        def members(text: str) -> list[str]:
            body = re.search(r"struct sm8845_ufs_run \{[^\n]*\n(.*?)\n\};", text, re.S)
            self.assertIsNotNone(body)
            return [line.split(";")[0].strip() for line in body[1].splitlines()]
        kernel = members((self.dir / "sm8845_ufs.host.c").read_text(encoding="utf-8"))
        self.assertEqual(kernel, members((PKG / "Opd2515RootWindows.cpp").read_text(encoding="utf-8")))

    def test_one_write_has_several_commands_on_their_way(self) -> None:
        self.run_sim("parallel_write")
        for depth in ("1", "8"):
            self.run_sim("errors", f"opd_ufs_write_pipe={depth}")

    def test_a_call_waits_for_all_its_commands(self) -> None:
        self.run_sim("waits_for_all")

    def test_memory_of_a_request_is_let_go(self) -> None:
        # Without an answer the controller has to forget the request before its memory is given back, or there is a panic instead.
        self.run_sim("old_ways", "opd_ufs_recover=1", "opd_ufs_direct=1")
        for first in ("opd-ufs-coh=0", "opd-ufs-coh=1"):
            self.run_sim("silent_many", "opd_ufs_recover=0", first)
            self.run_sim("no_stop_many", first)
        self.run_sim("no_stop")
        self.run_sim("no_clear", "opd_ufs_recover=0")
        for scenario in ("plain", "errors", "resets"):
            self.run_sim(scenario, "opd_ufs_direct=0")

    def test_coherent_only_when_it_is_true(self) -> None:
        self.run_sim("coherent")
        self.run_sim("coherent", "plain-controller")
        self.run_sim("coherent", "half-controller")     # sees the caches when it writes, not when it reads: old data would reach the disk
        self.run_sim("coherent", "data-controller")     # not for the data of a write, which no read can show
        self.run_sim("plain", "opd-ufs-coh=0")
        for stream in ("stream-2", "stream-3", "stream-5"):     # not as expected: another stream, a shared bank, a translation
            self.run_sim("preconditions", stream)

    def test_a_reset_during_the_proof(self) -> None:
        for args in ((), ("plain-controller",), ("plain-controller", "opd_ufs_recover=0")):
            self.run_sim("proof_reset", *args)

    def test_a_platform_sleep_proves_it_again(self) -> None:
        # Such a sleep takes the settings of the translation unit away: whoever adds one has to repeat the proof before the first request after it.
        if any("UfsPark" in p.name for p in PKG.iterdir()):
            self.assertIn("\nsm8845_ufs_coherent_check(void)", (self.dir / "sm8845_ufs.host.c").read_text(encoding="utf-8"))

    def test_disk_is_given_up_when_a_sleep_takes_the_proof_away(self) -> None:
        # 1-8: stream entry, S2CR, CBAR, CBA2R, SCTLR, a translation, the unit passed by, another stream on the bank. Without the proof they do not matter.
        for lost in range(9):
            for args in ((), ("plain-controller",), ("opd-ufs-coh=0",)):
                self.run_sim("sleep", *([f"forgets-{lost}"] if lost else []), *args)

    def test_switches_under_load(self) -> None:
        for args in ((), ("ufs-qd=4",), ("plain-controller",)):
            self.run_sim("switches", *args)
        self.run_sim("switch_load")

    def test_write_booster(self) -> None:
        self.run_sim("booster")
        self.run_sim("plain", "opd-ufs-wb=0")

    def test_every_transfer_raises_the_memory_bandwidth(self) -> None:
        quiet = ("opd-ufs-coh=0", "opd-ufs-wb=0")   # start-up sends requests of its own for these, at any time
        self.run_sim("boost", *quiet)
        self.run_sim("boost", *quiet, "opd_ufs_coherent=1")

    def test_transfers_from_a_list_of_pages(self) -> None:
        for controller in ((), ("plain-controller",)):
            for scenario in ("pages", "errors_pages", "resets_pages"):
                self.run_sim(scenario, *controller)
        self.run_sim("silent_pages", "opd_ufs_recover=0")

    def test_auto_hibern8_basic_and_reset_preserves_ahit(self) -> None:
        for extra in ((), ("plain-controller",)):
            self.run_sim("ah8_basic", *extra)

    def test_auto_hibern8_rejects_unsupported_and_zero_hclkdiv(self) -> None:
        self.run_sim("ah8_reject", "no-autoh8")
        self.run_sim("ah8_reject", "no-hclkdiv")

    def test_auto_hibern8_serialized_under_load_and_resets(self) -> None:
        for extra in ((), ("ufs-qd=4",), ("plain-controller",)):
            self.run_sim("ah8_load", *extra)
            self.run_sim("ah8_resets", *extra)

    def test_auto_hibern8_drain_timeout_recovers_cleanly(self) -> None:
        self.run_sim("ah8_timeout")


class EspBlockDeviceTests(unittest.TestCase):
    def test_disk_arbitration_does_not_mount_the_esp_by_itself(self) -> None:
        # DiskArbitration reads autodiskmount from the IOMedia and its parents when the IOMedia appears, which happens when
        # IOBlockStorageDriver matches the registered device; a value set after registerService() can come too late.
        text = (PKG / "Opd2515UfsBlockStorage.cpp").read_text(encoding="utf-8")
        start = re.search(r"^bool Opd2515EspBlockDevice::start\(IOService \*provider\)\n\{\n(.*?)^\}\n", text, re.S | re.M)
        self.assertIsNotNone(start)
        body = start.group(1)
        prop = body.find('setProperty("autodiskmount", kOSBooleanFalse);')
        self.assertGreaterEqual(prop, 0)
        self.assertEqual(body.count("registerService()"), 1)
        self.assertLess(prop, body.find("registerService()"))
        # IOBlockStorageDriver makes the IOMedia with its own empty Content Hint, so one on the device never reaches it.
        self.assertNotIn('"Content Hint"', body)


if __name__ == "__main__":
    unittest.main()
