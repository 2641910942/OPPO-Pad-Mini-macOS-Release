#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host Gate C tests for tools/tablet/opd-sleepd/install.sh default replacement of caffeinate."""
from __future__ import annotations

import json
import os
import plistlib
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INSTALL_SH = ROOT / "tools/tablet/opd-sleepd/install.sh"

FAKE_LAUNCHCTL = """#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

state_path = Path(os.environ["FAKE_LAUNCHD_STATE"])
log_path = Path(os.environ["FAKE_LAUNCHD_LOG"])
fail_start = os.environ.get("FAKE_FAIL_SLEEPD_START", "")
fail_on_content = os.environ.get("FAKE_FAIL_ON_BINARY_TEXT", "")
crash_after_first = os.environ.get("FAKE_CRASH_AFTER_FIRST_POLL", "")
kickstart_noop = os.environ.get("FAKE_KICKSTART_STALE_PID", "")
slow_print = float(os.environ.get("FAKE_SLOW_PRINT", "0") or "0")
root = Path(os.environ["OPD_SLEEPD_TEST_ROOT"])

def load():
    if state_path.is_file():
        return json.loads(state_path.read_text(encoding="utf-8"))
    return {"running": {}, "pids": {}, "disabled": {}, "next_pid": 2000, "polls": {}}

def save(st):
    state_path.write_text(json.dumps(st), encoding="utf-8")

def log(entry):
    with log_path.open("a", encoding="utf-8") as f:
        f.write(entry + "\\n")

args = sys.argv[1:]
log(" ".join(args))
st = load()
cmd = args[0] if args else ""

def should_fail_sleepd():
    if fail_start == "1":
        return True
    if fail_on_content:
        b = root / "usr/local/libexec/opd-sleepd"
        if b.is_file() and fail_on_content in b.read_text(encoding="utf-8", errors="replace"):
            return True
    return False

def alloc_pid(st):
    pid = st.get("next_pid", 2000)
    st["next_pid"] = pid + 1
    return pid

if cmd == "print":
    if slow_print > 0:
        import time as _t
        _t.sleep(slow_print)
    svc = args[1].split("/", 1)[1]
    if svc in st["running"]:
        polls = st.setdefault("polls", {})
        count = polls.get(svc, 0) + 1
        polls[svc] = count
        if svc == "org.unixnu.opd-sleepd" and crash_after_first == "1" and count >= 2:
            st["running"][svc] = "spawn scheduled"
        save(st)
        # Realistic macOS launchctl print output containing nested/prefixed pid & state fields.
        print(f"system/{svc} = {{")
        print("    active count = 1")
        print(f"    state = {st['running'][svc]}")
        pid = st.setdefault("pids", {}).get(svc, 1000)
        if st["running"][svc] == "running":
            print(f"    pid = {pid}")
        print("    parent pid = 1")
        print("    responsible pid = 1")
        print("    endpoints = {")
        print("        state = running")
        print("        nested state = waiting")
        print("    }")
        print("}")
        sys.exit(0)
    sys.exit(113)
elif cmd == "enable":
    svc = args[1].split("/", 1)[1]
    st["disabled"][svc] = False
    save(st)
    sys.exit(0)
elif cmd == "disable":
    svc = args[1].split("/", 1)[1]
    st["disabled"][svc] = True
    save(st)
    sys.exit(0)
elif cmd == "bootout":
    svc = args[1].split("/", 1)[1]
    st["running"].pop(svc, None)
    st.setdefault("pids", {}).pop(svc, None)
    st.setdefault("polls", {}).pop(svc, None)
    save(st)
    sys.exit(0)
elif cmd == "bootstrap":
    plist = Path(args[2])
    name = plist.stem
    st.setdefault("polls", {})[name] = 0
    if name == "org.unixnu.opd-sleepd" and should_fail_sleepd():
        st["running"][name] = "spawn scheduled"
        st.setdefault("pids", {}).pop(name, None)
    else:
        st["running"][name] = "running"
        st.setdefault("pids", {})[name] = alloc_pid(st)
    save(st)
    sys.exit(0)
elif cmd == "kickstart":
    svc = args[-1].split("/", 1)[1]
    if svc == "org.unixnu.opd-sleepd" and kickstart_noop == "1":
        sys.exit(0)
    st.setdefault("polls", {})[svc] = 0
    if svc == "org.unixnu.opd-sleepd" and should_fail_sleepd():
        st["running"][svc] = "spawn scheduled"
        st.setdefault("pids", {}).pop(svc, None)
    else:
        st["running"][svc] = "running"
        st.setdefault("pids", {})[svc] = alloc_pid(st)
    save(st)
    sys.exit(0)
sys.exit(0)
"""


class OpdSleepdInstallTests(unittest.TestCase):
    def setUp(self):
        if os.geteuid() == 0:
            self.skipTest("sandbox tests require non-root euid so real host /Library/LaunchDaemons is never touched")
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.root = self.tmp / "root"
        self.bin_dir = self.tmp / "bin"
        self.bin_dir.mkdir(parents=True)
        (self.root / "Library/LaunchDaemons").mkdir(parents=True)
        (self.root / "usr/local/libexec").mkdir(parents=True)
        (self.root / "var/log").mkdir(parents=True)
        (self.root / "var/run").mkdir(parents=True)

        # Seed existing legacy desktop-awake (caffeinate) daemon.
        self.old_plist = self.root / "Library/LaunchDaemons/org.unixnu.desktop-awake.plist"
        self.old_plist.write_bytes(plistlib.dumps({
            "Label": "org.unixnu.desktop-awake",
            "ProgramArguments": ["/usr/bin/caffeinate", "-d", "-i", "-s"],
            "RunAtLoad": True,
            "KeepAlive": True,
        }))
        self.sleepd_plist = self.root / "Library/LaunchDaemons/org.unixnu.opd-sleepd.plist"
        self.sleepd_bin = self.root / "usr/local/libexec/opd-sleepd"
        self.opt_out = self.root / "Library/Application Support/org.unixnu.opd-sleepd/disabled"
        self.lock_dir = self.root / "var/run/opd-sleepd.install.lock"

        self.state_path = self.tmp / "launchd_state.json"
        self.log_path = self.tmp / "launchd.log"
        self.state_path.write_text(json.dumps({
            "running": {"org.unixnu.desktop-awake": "running"},
            "pids": {"org.unixnu.desktop-awake": 326},
            "disabled": {"org.unixnu.desktop-awake": False},
            "next_pid": 2000,
            "polls": {},
        }), encoding="utf-8")

        self._write_tool("launchctl", FAKE_LAUNCHCTL)
        self._write_tool(
            "sysctl",
            "#!/bin/sh\nprintf '%s\\n' \"${FAKE_SLEEP_STATUS:-stage=2 sleeping=0 depth=3}\"\n",
        )
        self._write_tool(
            "plutil",
            "#!/usr/bin/env python3\nimport plistlib, sys\nplistlib.loads(open(sys.argv[2], 'rb').read())\n",
        )
        # The installer runs on macOS and asks for the age of a lock with BSD's `stat -f %m`. GNU stat reads the same words as
        # "the file system of these files", so elsewhere the sandbox brings a stat that answers as macOS does.
        if sys.platform != "darwin":
            self._write_tool(
                "stat",
                "#!/usr/bin/env python3\nimport os, sys\nassert sys.argv[1:3] == ['-f', '%m'], sys.argv\nprint(int(os.stat(sys.argv[3]).st_mtime))\n",
            )

        self.src_v1 = self.tmp / "opd-sleepd-v1"
        self.src_v1.write_text("#!/bin/sh\n# sleepd-v1\n", encoding="utf-8")
        self.src_v1.chmod(0o755)
        self.src_v2 = self.tmp / "opd-sleepd-v2"
        self.src_v2.write_text("#!/bin/sh\n# sleepd-v2\n", encoding="utf-8")
        self.src_v2.chmod(0o755)

    def _write_tool(self, name: str, content: str):
        p = self.bin_dir / name
        p.write_text(content, encoding="utf-8")
        p.chmod(0o755)

    def _state(self) -> dict:
        return json.loads(self.state_path.read_text(encoding="utf-8"))

    def _env(self, extra_env: dict[str, str] | None = None) -> dict[str, str]:
        env = dict(os.environ)
        env.update({
            "OPD_SLEEPD_TEST_ROOT": str(self.root),
            "OPD_SLEEPD_TEST_BIN": str(self.bin_dir),
            "OPD_SLEEPD_TEST_DWELL": "0.05",
            "FAKE_LAUNCHD_STATE": str(self.state_path),
            "FAKE_LAUNCHD_LOG": str(self.log_path),
        })
        if sys.platform != "darwin":
            env["PATH"] = f"{self.bin_dir}{os.pathsep}{env.get('PATH', os.defpath)}"
        if extra_env:
            env.update(extra_env)
        return env

    def _run(self, *args: str, extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["/bin/sh", str(INSTALL_SH), *args],
            env=self._env(extra_env),
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )

    def test_requires_root_without_test_sandbox(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("OPD_SLEEPD_TEST_")}
        r = subprocess.run(
            ["/bin/sh", str(INSTALL_SH), "status"],
            env=env,
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertEqual(r.returncode, 1)
        self.assertIn("needs root", r.stderr)

    def test_rejects_directory_and_symlink_without_disturbing_existing_daemon(self):
        self.assertEqual(self._run("ensure", str(self.src_v1)).returncode, 0)
        pid_before = self._state()["pids"]["org.unixnu.opd-sleepd"]
        a_dir = self.tmp / "a_dir"
        a_dir.mkdir()
        a_link = self.tmp / "a_link"
        a_link.symlink_to(self.src_v2)

        for bad in (a_dir, a_link):
            for sub in ("install", "ensure"):
                r = self._run(sub, str(bad))
                self.assertEqual(r.returncode, 1, f"{sub} {bad}: {r.stdout} {r.stderr}")
                self.assertIn("no executable file", r.stderr)
                self.assertTrue(self.sleepd_plist.is_file())
                self.assertEqual(self._state()["pids"]["org.unixnu.opd-sleepd"], pid_before)

    def test_ensure_fresh_replaces_caffeinate_with_realistic_launchctl_output(self):
        r = self._run("ensure", str(self.src_v1))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep is on", r.stdout)
        self.assertTrue(self.sleepd_plist.is_file())
        self.assertEqual(self.sleepd_bin.read_text(encoding="utf-8"), self.src_v1.read_text(encoding="utf-8"))
        plist = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist["ProgramArguments"], ["/usr/local/libexec/opd-sleepd"])
        st = self._state()
        self.assertEqual(st["running"].get("org.unixnu.opd-sleepd"), "running")
        self.assertNotIn("org.unixnu.desktop-awake", st["running"])
        self.assertTrue(st["disabled"]["org.unixnu.desktop-awake"])
        self.assertFalse(self.lock_dir.exists())

    def test_warm_reinstall_replaces_running_daemon_with_new_pid(self):
        self.assertEqual(self._run("install", str(self.src_v1)).returncode, 0)
        pid_v1 = self._state()["pids"]["org.unixnu.opd-sleepd"]
        r = self._run("install", str(self.src_v2), "-a")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotEqual(self._state()["pids"]["org.unixnu.opd-sleepd"], pid_v1)
        plist = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist["ProgramArguments"], ["/usr/local/libexec/opd-sleepd", "-a"])

    def test_ensure_noop_on_non_stage2_kernel(self):
        r = self._run("ensure", str(self.src_v1), extra_env={"FAKE_SLEEP_STATUS": "stage=0 (off)"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("deep sleep not ready", r.stdout)
        self.assertFalse(self.sleepd_plist.exists())
        st = self._state()
        self.assertEqual(st["running"].get("org.unixnu.desktop-awake"), "running")
        self.assertFalse(st["disabled"]["org.unixnu.desktop-awake"])

    def test_ensure_idempotent_when_already_up_to_date(self):
        self.assertEqual(self._run("ensure", str(self.src_v1)).returncode, 0)
        self.log_path.write_text("", encoding="utf-8")
        r = self._run("ensure", str(self.src_v1))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("already up to date", r.stdout)
        log = self.log_path.read_text(encoding="utf-8")
        self.assertNotIn("kickstart", log)
        self.assertNotIn("bootstrap", log)

    def test_ensure_self_heals_stopped_service_with_matching_binary(self):
        self.assertEqual(self._run("ensure", str(self.src_v1)).returncode, 0)
        st = self._state()
        st["running"]["org.unixnu.opd-sleepd"] = "waiting"
        self.state_path.write_text(json.dumps(st), encoding="utf-8")
        r = self._run("ensure", str(self.src_v1))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep updated", r.stdout)
        self.assertEqual(self._state()["running"].get("org.unixnu.opd-sleepd"), "running")

    def test_ensure_upgrade_preserves_custom_args_and_changes_pid(self):
        r1 = self._run("install", str(self.src_v1), "-a", "-g", "15")
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        pid_v1 = self._state()["pids"]["org.unixnu.opd-sleepd"]
        plist_before = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist_before["ProgramArguments"], ["/usr/local/libexec/opd-sleepd", "-a", "-g", "15"])

        r2 = self._run("ensure", str(self.src_v2))
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn("automatic sleep updated", r2.stdout)
        self.assertEqual(self.sleepd_bin.read_text(encoding="utf-8"), self.src_v2.read_text(encoding="utf-8"))
        self.assertNotEqual(self._state()["pids"]["org.unixnu.opd-sleepd"], pid_v1)
        plist_after = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist_after["ProgramArguments"], ["/usr/local/libexec/opd-sleepd", "-a", "-g", "15"])
        self.assertNotIn("org.unixnu.desktop-awake", self._state()["running"])

    def test_ensure_upgrade_install_binary_failure_keeps_running_v1_and_plist(self):
        self.assertEqual(self._run("install", str(self.src_v1), "-a").returncode, 0)
        pid_v1 = self._state()["pids"]["org.unixnu.opd-sleepd"]
        self._write_tool("install", "#!/bin/sh\nexit 1\n")

        r = self._run("ensure", str(self.src_v2))
        self.assertEqual(r.returncode, 1)
        self.assertIn("keeping existing opd-sleepd running", r.stderr)
        self.assertTrue(self.sleepd_plist.is_file())
        self.assertEqual(self.sleepd_bin.read_text(encoding="utf-8"), self.src_v1.read_text(encoding="utf-8"))
        self.assertEqual(self._state()["running"].get("org.unixnu.opd-sleepd"), "running")
        self.assertEqual(self._state()["pids"].get("org.unixnu.opd-sleepd"), pid_v1)

    def test_ensure_upgrade_rolls_back_previous_binary_on_start_failure(self):
        self.assertEqual(self._run("install", str(self.src_v1)).returncode, 0)
        r = self._run("ensure", str(self.src_v2), extra_env={"FAKE_FAIL_ON_BINARY_TEXT": "sleepd-v2"})
        self.assertEqual(r.returncode, 1)
        self.assertIn("rolled back to previous binary", r.stderr)
        self.assertEqual(self.sleepd_bin.read_text(encoding="utf-8"), self.src_v1.read_text(encoding="utf-8"))
        self.assertEqual(self._state()["running"].get("org.unixnu.opd-sleepd"), "running")

    def test_ensure_upgrade_double_failure_falls_back_to_caffeinate(self):
        self.assertEqual(self._run("install", str(self.src_v1)).returncode, 0)
        r = self._run("ensure", str(self.src_v2), extra_env={"FAKE_FAIL_SLEEPD_START": "1"})
        self.assertEqual(r.returncode, 1)
        self.assertIn("the tablet stays awake", r.stderr)
        self.assertFalse(self.sleepd_plist.exists())
        self.assertEqual(self._state()["running"].get("org.unixnu.desktop-awake"), "running")

    def test_crash_after_first_poll_caught_by_dwell_and_restores_caffeinate(self):
        r = self._run("ensure", str(self.src_v1), extra_env={"FAKE_CRASH_AFTER_FIRST_POLL": "1"})
        self.assertEqual(r.returncode, 1)
        self.assertIn("the tablet stays awake", r.stderr)
        self.assertFalse(self.sleepd_plist.exists())
        self.assertEqual(self._state()["running"].get("org.unixnu.desktop-awake"), "running")

    def test_stale_pid_on_broken_kickstart_not_mistaken_for_upgrade(self):
        self.assertEqual(self._run("install", str(self.src_v1)).returncode, 0)
        r = self._run("ensure", str(self.src_v2), extra_env={"FAKE_KICKSTART_STALE_PID": "1"})
        self.assertEqual(r.returncode, 1)
        self.assertIn("rolled back to previous binary", r.stderr)
        self.assertEqual(self.sleepd_bin.read_text(encoding="utf-8"), self.src_v1.read_text(encoding="utf-8"))

    def test_ensure_self_heals_corrupt_plist(self):
        self.sleepd_plist.write_text("<not valid xml", encoding="utf-8")
        r = self._run("ensure", str(self.src_v1))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep is on", r.stdout)
        plist = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist["Label"], "org.unixnu.opd-sleepd")

    def test_xml_special_chars_in_args_are_escaped(self):
        r = self._run("install", str(self.src_v1), "-g", "10&<>")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        plist = plistlib.loads(self.sleepd_plist.read_bytes())
        self.assertEqual(plist["ProgramArguments"], ["/usr/local/libexec/opd-sleepd", "-g", "10&<>"])

    def test_stale_lock_with_dead_pid_is_reclaimed(self):
        self.lock_dir.mkdir(parents=True)
        (self.lock_dir / "pid").write_text("999999\n", encoding="utf-8")
        r = self._run("ensure", str(self.src_v1))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep is on", r.stdout)
        self.assertFalse(self.lock_dir.exists())

    def test_live_lock_blocks_concurrent_mutation(self):
        self.lock_dir.mkdir(parents=True)
        (self.lock_dir / "pid").write_text(f"{os.getpid()}\n", encoding="utf-8")
        r = self._run("ensure", str(self.src_v1), extra_env={"OPD_SLEEPD_LOCK_TRIES": "3"})
        self.assertEqual(r.returncode, 1)
        self.assertIn("in progress", r.stderr)
        self.assertTrue(self.lock_dir.exists())

    def test_fresh_empty_or_missing_pid_lock_is_not_stolen(self):
        self.lock_dir.mkdir(parents=True)
        (self.lock_dir / "pid").write_text("", encoding="utf-8")
        r = self._run("ensure", str(self.src_v1), extra_env={
            "OPD_SLEEPD_LOCK_TRIES": "3",
            "OPD_SLEEPD_TEST_LOCK_AGE": "10",
        })
        self.assertEqual(r.returncode, 1)
        self.assertIn("in progress", r.stderr)
        self.assertTrue(self.lock_dir.exists())

    def test_aged_missing_pid_lock_is_reclaimed_without_wedging(self):
        self.lock_dir.mkdir(parents=True)
        old_ts = time.time() - 30
        os.utime(self.lock_dir, (old_ts, old_ts))
        r = self._run("ensure", str(self.src_v1), extra_env={"OPD_SLEEPD_TEST_LOCK_AGE": "2"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep is on", r.stdout)
        self.assertFalse(self.lock_dir.exists())

    def test_zero_pid_lock_does_not_wedge_and_is_reclaimed_after_age(self):
        self.lock_dir.mkdir(parents=True)
        (self.lock_dir / "pid").write_text("0\n", encoding="utf-8")
        old_ts = time.time() - 30
        os.utime(self.lock_dir, (old_ts, old_ts))
        r = self._run("ensure", str(self.src_v1), extra_env={"OPD_SLEEPD_TEST_LOCK_AGE": "2"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("automatic sleep is on", r.stdout)
        self.assertFalse(self.lock_dir.exists())

    def test_sigterm_exits_and_releases_lock(self):
        proc = subprocess.Popen(
            ["/bin/sh", str(INSTALL_SH), "ensure", str(self.src_v1)],
            env=self._env({"FAKE_SLOW_PRINT": "0.6"}),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        # Wait until acquire_lock finished trap registration and do_ensure entered launchctl print.
        deadline = time.monotonic() + 5.0
        while (not (self.lock_dir / "pid").is_file() or not self.log_path.is_file()) and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertTrue((self.lock_dir / "pid").is_file(), "lock pid never written")
        self.assertTrue(self.log_path.is_file(), "install.sh never reached launchctl")
        proc.send_signal(signal.SIGTERM)
        try:
            proc.communicate(timeout=5)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()
        self.assertNotEqual(proc.returncode, 0)
        self.assertFalse(self.lock_dir.exists(), "lock leaked after SIGTERM")

    def test_remove_still_restores_caffeinate_when_opt_out_write_fails(self):
        self.assertEqual(self._run("ensure", str(self.src_v1)).returncode, 0)
        # Block STATE_DIR creation by placing a regular file where STATE_DIR should be.
        state_dir = self.opt_out.parent
        state_dir.parent.mkdir(parents=True, exist_ok=True)
        state_dir.write_text("blocker", encoding="utf-8")

        r = self._run("remove")
        self.assertEqual(r.returncode, 1)
        self.assertIn("could not create state directory", r.stderr)
        # Tablet must still have caffeinate running rather than neither daemon!
        self.assertEqual(self._state()["running"].get("org.unixnu.desktop-awake"), "running")
        self.assertFalse(self._state()["disabled"]["org.unixnu.desktop-awake"])

    def test_remove_sets_opt_out_and_restores_loaded_but_stopped_caffeinate(self):
        self.assertEqual(self._run("ensure", str(self.src_v1)).returncode, 0)
        st = self._state()
        st["running"]["org.unixnu.desktop-awake"] = "waiting"
        self.state_path.write_text(json.dumps(st), encoding="utf-8")

        r_rem = self._run("remove")
        self.assertEqual(r_rem.returncode, 0, r_rem.stdout + r_rem.stderr)
        self.assertTrue(self.opt_out.is_file())
        self.assertFalse(self.sleepd_plist.exists())
        st = self._state()
        self.assertEqual(st["running"].get("org.unixnu.desktop-awake"), "running")
        self.assertFalse(st["disabled"]["org.unixnu.desktop-awake"])

        # Subsequent ensure must respect explicit opt-out.
        r_ens = self._run("ensure", str(self.src_v2))
        self.assertEqual(r_ens.returncode, 0, r_ens.stdout + r_ens.stderr)
        self.assertIn("opted out", r_ens.stdout)
        self.assertFalse(self.sleepd_plist.exists())
        self.assertEqual(self._state()["running"].get("org.unixnu.desktop-awake"), "running")

        # Explicit install clears opt-out and re-enables opd-sleepd.
        r_inst = self._run("install", str(self.src_v2))
        self.assertEqual(r_inst.returncode, 0, r_inst.stdout + r_inst.stderr)
        self.assertFalse(self.opt_out.exists())
        self.assertEqual(self._state()["running"].get("org.unixnu.opd-sleepd"), "running")
        self.assertNotIn("org.unixnu.desktop-awake", self._state()["running"])


if __name__ == "__main__":
    unittest.main()
