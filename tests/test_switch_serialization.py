#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only switch writer tests. All devices and the reboot command are fixtures."""

from __future__ import annotations

import fcntl
import hashlib
import importlib.util
import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

# Gate C loads suites by filename, without putting tests/ on sys.path.
_fixture = Path(__file__).resolve().with_name("test_android_os_switch.py")
_spec = importlib.util.spec_from_file_location("opd_switch_fixture", _fixture)
if _spec is None or _spec.loader is None:
    raise ImportError(f"Cannot load switch fixtures from {_fixture}")
_android = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_android)
CORE_SH = _android.CORE_SH
MockAndroidEnv = _android.MockAndroidEnv


class SwitchSerializationTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="opd-writer-test-")
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.m = MockAndroidEnv(self.tmp)
        self.lock = self.tmp / "opd-sw-rmw.lock"
        self.pid = self.lock / "pid"
        self.v2 = self.lock / "v2"

    def snapshot(self) -> tuple[bytes, ...]:
        return tuple(
            hashlib.sha256(p.read_bytes()).digest()
            for p in (self.m.efisp, self.m.sdam_file, self.m.unbind_file)
        )

    def assert_writer_refused(self, target: str, *, code: int = 75) -> None:
        # A busy lock must fail well before the v1 25-second retry deadline.
        before = self.snapshot()
        res = subprocess.run(
            ["sh", str(CORE_SH), "set-default", target],
            env=self.m.env(), capture_output=True, text=True, timeout=3,
        )
        self.assertEqual(res.returncode, code, res.stdout + res.stderr)
        self.assertEqual(self.snapshot(), before, "rejected writer modified a mock device")

    def assert_write_succeeds(self, target: str) -> None:
        res = self.m.run("set-default", target)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        slot = self.m.efisp.read_bytes()[-2048:-1024].rstrip(b"\0")
        expected = b"Normal Boot" if target == "android" else b"macOS 27.3"
        self.assertEqual(slot.split(b"|")[-1], expected)
        self.assertFalse(self.lock.exists(), "owner did not clean up its lock")

    def test_directory_flock_without_pid_excludes_writes(self) -> None:
        # Cover the interval before the winner has populated the compatibility marker.
        fd = os.open(self.tmp, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.assert_writer_refused("macos")
            self.assertFalse(self.lock.exists())
        finally:
            os.close(fd)
        self.assert_write_succeeds("macos")
        self.assertFalse(self.m.reboot_marker.exists())

    def test_second_process_cannot_steal_lock_during_mock_reboot(self) -> None:
        # A marker synchronizes the test with the simulated reboot, not with
        # process creation. Release it as soon as the competing writer exits.
        wait_at_reboot = """
            echo MOCK > "$OPD_SW_TMP_DIR/reboot_called.txt"
            ticks=0
            while [ ! -f "$OPD_SW_TMP_DIR/release" ] && [ "$ticks" -lt 120 ]; do
                sleep 0.05
                ticks=$((ticks + 1))
            done
        """
        with subprocess.Popen(
            ["sh", str(CORE_SH), "to-macos"],
            env=self.m.env({"OPD_SW_REBOOT_CMD": wait_at_reboot}),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as first:
            try:
                deadline = time.monotonic() + 10
                while not self.m.reboot_marker.exists() and first.poll() is None:
                    if time.monotonic() >= deadline:
                        self.fail("first writer never reached the simulated reboot")
                    time.sleep(0.02)
                if first.poll() is not None:
                    out, err = first.communicate()
                    self.fail(f"first writer exited before release: {out}{err}")
                self.assertEqual(self.pid.read_text().strip(), str(first.pid))
                marker = self.v2.read_text().splitlines()
                self.assertEqual(marker, [f"v2:{first.pid}"])
                self.assert_writer_refused("android")
                self.assertIsNone(first.poll(), "first writer was interrupted")
                self.assertEqual(self.pid.read_text().strip(), str(first.pid))
                self.assertEqual(self.v2.read_text().splitlines(), marker)
            finally:
                (self.tmp / "release").touch()
                try:
                    out, err = first.communicate(timeout=10)
                except subprocess.TimeoutExpired:
                    first.kill()
                    first.communicate()
                    self.fail("mock writer did not exit after release")
            self.assertEqual(first.returncode, 0, out + err)
        self.assertFalse(self.lock.exists())
        self.assert_write_succeeds("android")

    def test_legacy_live_pid_is_preserved_without_v2_marker(self) -> None:
        # v1 holds no kernel lock, so the live legacy PID must still be respected.
        self.lock.mkdir()
        holder = f"{os.getpid()}\n"
        self.pid.write_text(holder)
        original_inode = self.lock.stat().st_ino
        self.assert_writer_refused("macos")
        self.assertEqual(self.lock.stat().st_ino, original_inode)
        self.assertEqual(self.pid.read_text(), holder)
        self.assertFalse(self.v2.exists())
        self.assertFalse(self.m.reboot_marker.exists())

    def test_v2_crash_with_reused_pid_does_not_block_next_writer(self) -> None:
        # Simulate a previous boot's leftover files, with its PID now reused
        # by this live test process. No process holds a flock on the directory.
        self.lock.mkdir()
        self.pid.write_text(f"{os.getpid()}\n")
        self.v2.write_text(f"v2:{os.getpid()}\n")
        self.assert_write_succeeds("macos")
        self.assert_write_succeeds("android")
        self.assertFalse(self.m.reboot_marker.exists())

    def test_legacy_writer_between_mkdir_and_pid_is_preserved(self) -> None:
        self.lock.mkdir()
        inode = self.lock.stat().st_ino
        self.assert_writer_refused("macos")
        self.assertEqual(self.lock.stat().st_ino, inode)
        self.assertEqual(list(self.lock.iterdir()), [])
        self.assertFalse(self.m.reboot_marker.exists())

    def test_legacy_writer_with_empty_pid_is_preserved(self) -> None:
        self.lock.mkdir()
        self.pid.touch()
        inode = self.pid.stat().st_ino
        self.assert_writer_refused("macos")
        self.assertEqual(self.pid.stat().st_ino, inode)
        self.assertEqual(self.pid.read_bytes(), b"")
        self.assertFalse(self.v2.exists())
        self.assertFalse(self.m.reboot_marker.exists())

    def test_v2_interrupted_before_pid_write_is_recoverable(self) -> None:
        self.lock.mkdir()
        self.v2.write_text(f"v2:{os.getpid()}\n")
        self.pid.touch()
        self.assert_write_succeeds("macos")
        self.assertFalse(self.m.reboot_marker.exists())

    def test_term_between_write_and_readback_still_verifies(self) -> None:
        # The mock sync runs after the sector write but before readback.
        # Only signal its own parent, the shell holding this fixture's lock.
        before = self.m.efisp.read_bytes()
        mock_bin = self.tmp / "mock_bin"
        mock_bin.mkdir()
        sync = mock_bin / "sync"
        sync.write_text("""#!/bin/sh
set -eu
[ "$OPD_SW_EFISP_DEV" = "$OPD_SW_TMP_DIR/efisp.img" ]
[ -f "$OPD_SW_EFISP_DEV" ]
read -r owner < "$OPD_SW_TMP_DIR/opd-sw-rmw.lock/pid"
[ "$PPID" -gt 1 ] && [ "$PPID" = "$owner" ] || exit 91
kill -TERM "$PPID"
echo sent > "$OPD_SW_TMP_DIR/term-sent"
""")
        sync.chmod(0o700)
        res = self.m.run(
            "set-default", "macos",
            extra_env={"PATH": f"{mock_bin}{os.pathsep}{os.environ['PATH']}"},
        )
        self.assertTrue((self.tmp / "term-sent").is_file(), res.stdout + res.stderr)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("efisp tail slot 0 verified", res.stdout)
        after = self.m.efisp.read_bytes()
        self.assertEqual(after[:-2048], before[:-2048])
        self.assertEqual(after[-2048:-1024].rstrip(b"\0"), b"SFB1||\\efisp\\UniXNU.efi|macOS 27.3")
        self.assertEqual(after[-1024:], before[-1024:])
        self.assertFalse(self.lock.exists())
        self.assertFalse(self.m.reboot_marker.exists())

    def test_mismatched_v2_marker_does_not_retire_live_pid(self) -> None:
        self.lock.mkdir()
        holder = f"{os.getpid()}\n"
        self.pid.write_text(holder)
        version = f"v2:{os.getpid() + 1}\n"
        self.v2.write_text(version)
        self.assert_writer_refused("macos")
        self.assertEqual(self.pid.read_text(), holder)
        self.assertEqual(self.v2.read_text(), version)

    def test_unrecognized_lock_contents_are_preserved(self) -> None:
        self.lock.mkdir()
        note = self.lock / "unexpected"
        note.write_text("retain")
        self.assert_writer_refused("macos", code=74)
        self.assertEqual(note.read_text(), "retain")

    def interrupt_marker_move(self, phase: str) -> subprocess.CompletedProcess[str]:
        # Inject an I/O failure at the rename boundary in a fixture copy.
        # Both files must already be present before either directory move.
        probe = """
  if { [ "$FAIL_MOVE" = publish ] && [ "$2" = "$TMP_BASE/opd-sw-rmw.lock" ]; } ||
     { [ "$FAIL_MOVE" = withdraw ] && [ "$1" = "$TMP_BASE/opd-sw-rmw.lock" ]; }; then
    [ "$(cat "$1/pid")" = "$$" ] && [ "$(cat "$1/v2")" = "v2:$$" ] || return 74
    printf '%s' "$$" > "$TMP_BASE/move-attempt"
    return 74
  fi
"""
        script = self.tmp / "move-test.sh"
        script.write_text(re.sub(
            r"(?m)^move_marker\(\)\s*\{", lambda match: match.group() + probe,
            CORE_SH.read_text(), count=1,
        ))
        return subprocess.run(
            ["sh", str(script), "set-default", "macos"],
            env=self.m.env({"FAIL_MOVE": phase}), capture_output=True, text=True, timeout=10,
        )

    def test_failed_marker_publication_exposes_no_public_lock(self) -> None:
        before = self.snapshot()
        res = self.interrupt_marker_move("publish")
        self.assertTrue((self.tmp / "move-attempt").is_file(), res.stdout + res.stderr)
        self.assertNotEqual(res.returncode, 0)
        self.assertEqual(self.snapshot(), before)
        self.assertFalse(self.lock.exists())
        self.assert_write_succeeds("macos")

    def test_failed_marker_withdrawal_leaves_recoverable_pair(self) -> None:
        res = self.interrupt_marker_move("withdraw")
        self.assertTrue((self.tmp / "move-attempt").is_file(), res.stdout + res.stderr)
        holder = (self.tmp / "move-attempt").read_text()
        self.assertEqual(self.pid.read_text().strip(), holder)
        self.assertEqual(self.v2.read_text().strip(), f"v2:{holder}")
        self.assertIn("efisp tail slot 0 verified", res.stdout)
        self.assert_write_succeeds("android")

    def test_writing_dd_inherits_the_directory_guard(self) -> None:
        # A separate open of the same directory could not re-acquire the
        # parent's flock. An inherited duplicate of its descriptor can.
        real_dd = shutil.which("dd")
        self.assertIsNotNone(real_dd)
        mock_bin = self.tmp / "mock_bin"
        mock_bin.mkdir()
        dd = mock_bin / "dd"
        dd.write_text("""#!/bin/sh
set -eu
for arg in "$@"; do
  if [ "$arg" = "of=$OPD_SW_EFISP_DEV" ]; then
    python3 -c '
import fcntl, os
base = os.environ["OPD_SW_TMP_DIR"]
if not os.path.samestat(os.fstat(8), os.stat(base)):
    raise SystemExit(1)
fcntl.flock(8, fcntl.LOCK_EX | fcntl.LOCK_NB)
'
    echo held > "$OPD_SW_TMP_DIR/dd-guard"
  fi
done
exec "$REAL_DD" "$@"
""")
        dd.chmod(0o700)
        res = self.m.run("set-default", "macos", extra_env={
            "PATH": f"{mock_bin}{os.pathsep}{os.environ['PATH']}", "REAL_DD": real_dd,
        })
        self.assertTrue((self.tmp / "dd-guard").is_file(), res.stdout + res.stderr)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertFalse(self.lock.exists())


class SwitchRunnerHostTests(unittest.TestCase):
    def test_late_su_result_survives_new_runner(self) -> None:
        javac, java = shutil.which("javac"), shutil.which("java")
        if not javac or not java:
            self.skipTest("JDK (javac/java) not available on host")
        # The command builder checks the canonical script path, including its parents.
        with tempfile.TemporaryDirectory(prefix="opd-runner-", dir="/tmp") as root:
            work = Path(root)
            context = work / "Context.java"
            context.write_text(r"""
package android.content;
import java.io.*;
public class Context {
    public Context getApplicationContext() { return this; }
    public File getFilesDir() { return new File("."); }
    public Context getAssets() { return this; }
    public InputStream open(String name) { return new ByteArrayInputStream(new byte[]{0}); }
}
""")
            # Shadow java.lang.ProcessBuilder inside the test package only.
            probe = work / "RunnerProbe.java"
            probe.write_text(r"""
package org.opd2515.osswitch;
import java.io.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;

class ProcessBuilder {
    static final AtomicInteger starts = new AtomicInteger();
    static final AtomicReference<FakeSu> next = new AtomicReference<>();
    ProcessBuilder(String... cmd) {
        if (!cmd[0].equals("su") || !cmd[1].equals("-c")) throw new AssertionError();
    }
    Process start() throws IOException {
        starts.incrementAndGet();
        FakeSu su = next.getAndSet(null);
        if (su == null) throw new IOException("simulated spawn failure");
        return su;
    }
}

class FakeSu extends Process {
    final CountDownLatch waiting = new CountDownLatch(1), expire = new CountDownLatch(1);
    final CountDownLatch watched = new CountDownLatch(1), exited = new CountDownLatch(1);
    Thread watcher;
    int code;
    public InputStream getInputStream() { return InputStream.nullInputStream(); }
    public InputStream getErrorStream() { return InputStream.nullInputStream(); }
    public OutputStream getOutputStream() { return OutputStream.nullOutputStream(); }
    public void destroy() { throw new AssertionError("writer killed"); }
    public int exitValue() {
        if (exited.getCount() != 0) throw new IllegalThreadStateException();
        return code;
    }
    public boolean waitFor(long t, TimeUnit unit) throws InterruptedException {
        if (unit.toSeconds(t) != 30) throw new AssertionError("unexpected deadline");
        waiting.countDown();
        if (!expire.await(5, TimeUnit.SECONDS)) throw new AssertionError("no timeout trigger");
        return false; // Deterministic timeout; the writer is still alive.
    }
    public int waitFor() throws InterruptedException {
        watcher = Thread.currentThread();
        watched.countDown();
        exited.await();
        return code;
    }
}

public class RunnerProbe {
    static SwitchRunner fresh() { return new SwitchRunner(new android.content.Context()); }
    static void blocked() {
        int before = ProcessBuilder.starts.get();
        assert SwitchRunner.writePending();
        assert fresh().run("to-macos").exitCode == 75;
        assert fresh().run("to-gbl").exitCode == 75;
        assert fresh().run("set-default", "android").exitCode == 75;
        assert ProcessBuilder.starts.get() == before : "duplicate writer started";
    }
    static void delayed(int code) throws Exception {
        FakeSu su = new FakeSu();
        ProcessBuilder.next.set(su);
        FutureTask<SwitchRunner.ExecResult> task = new FutureTask<>(() -> fresh().run("to-macos"));
        new Thread(task).start();
        assert su.waiting.await(5, TimeUnit.SECONDS);
        blocked();
        su.expire.countDown();
        SwitchRunner.ExecResult result = task.get(5, TimeUnit.SECONDS);
        assert result.timedOut && result.exitCode == 124;
        assert su.watched.await(5, TimeUnit.SECONDS);
        blocked();
        su.code = code;
        su.exited.countDown();
        su.watcher.join(5000);
        assert !su.watcher.isAlive() : "exit was not processed";
    }
    public static void main(String[] args) throws Exception {
        assert fresh().run("to-gbl").exitCode == 127;
        assert !SwitchRunner.writePending() : "spawn failure leaked the guard";
        delayed(13);
        assert !SwitchRunner.writePending() : "denial leaked the guard";
        delayed(0); // A new write is allowed after the previous denial.
        blocked(); // Successful reboot must not reopen the gate.
        assert ProcessBuilder.starts.get() == 3;
    }
}
""")
            core = _android.APP_CORE_JAVA
            subprocess.run([
                javac, "--release", "11", "-encoding", "UTF-8", "-proc:none", "-d", root,
                str(core), str(core.with_name("SwitchRunner.java")), str(context), str(probe),
            ], cwd=root, check=True, timeout=30)
            # Fail closed if an import or a qualified reference bypasses the mock.
            runner = (work / "org/opd2515/osswitch/SwitchRunner.class").read_bytes()
            self.assertIn(b"org/opd2515/osswitch/ProcessBuilder", runner)
            for bytecode in work.rglob("*.class"):
                self.assertNotIn(b"java/lang/ProcessBuilder", bytecode.read_bytes())
                self.assertNotIn(b"java/lang/Runtime", bytecode.read_bytes())
            empty = work / "empty"
            empty.mkdir()
            subprocess.run([
                str(Path(java).absolute()), "-ea", "-cp", root, "org.opd2515.osswitch.RunnerProbe",
            ], cwd=root, env={**os.environ, "PATH": str(empty)}, check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
