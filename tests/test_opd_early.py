#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host Gate C tests for tools/tablet/opd-early with a made-up launchd, login and clock (nothing is started, nobody waits)."""
from __future__ import annotations

import os
import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EARLY = ROOT / "tools/tablet/opd-early"
MAC_SH = ("/bin/bash", "--posix")   # what /bin/sh is on a Mac
TOUCH, PEN = "org.unixnu.opd-touch-ui", "org.unixnu.opd-pen-bridge"

# Time only passes in `sleep`. The files hold the millisecond at which somebody signs in and at which each agent is loaded.
NOW = 'd=$(dirname "$0"); now=$(cat "$d/now"); '
FAKES = {
    "sleep": NOW + 'case "$1" in 0.25) s=250;; 1) s=1000;; *) exit 9;; esac; echo $((now + s)) > "$d/now"',
    "stat": NOW + '[ "$*" = "-f %u /dev/console" ] || exit 9; if [ "$now" -ge "$(cat "$d/login")" ]; then echo 501; else echo 0; fi',
    "date": "echo 01-01 00:00:00",
    "launchctl": NOW + """
agent=${2#gui/501/}; f="$d/agent.$agent"
case "$1" in
print) [ -f "$f" ] && [ "$now" -ge "$(cat "$f")" ];;
kickstart) echo "$now $2" >> "$d/started"; exit "$(cat "$d/kickstart-says" 2>/dev/null || echo 0)";;
*) exit 9;;
esac""",
}


class OpdEarlyTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = Path(self._tmp.name)

    def _fake(self, name: str, text: str) -> None:
        path = self.dir / name
        path.write_text("#!/bin/sh\n" + text + "\n", encoding="utf-8")
        path.chmod(0o755)

    def _start(self, login: int, agents: dict[str, int], kickstart_says: int = 0) -> tuple[list[tuple[int, str]], str, int]:
        """One start of the tablet: (ms, service) of each start by name, the log, and when the script was done."""
        for name, text in FAKES.items():
            self._fake(name, text)
        text = (EARLY / "opd-early.sh").read_text(encoding="utf-8")
        for real in ("/bin/launchctl", "/usr/bin/stat", "/bin/date", "/bin/sleep"):
            self.assertIn(real, text)
            text = text.replace(real, f'"{self.dir}/{real.rsplit("/", 1)[1]}"')
        (self.dir / "early.sh").write_text(text, encoding="utf-8")
        for name, value in {"now": 0, "login": login, "kickstart-says": kickstart_says, **{f"agent.{a}": ms for a, ms in agents.items()}}.items():
            (self.dir / name).write_text(f"{value}\n", encoding="utf-8")
        done = subprocess.run([*MAC_SH, str(self.dir / "early.sh")], capture_output=True, text=True, timeout=60)
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        started = self.dir / "started"
        lines = started.read_text(encoding="utf-8").split("\n")[:-1] if started.exists() else []
        return [(int(line.split()[0]), line.split()[1]) for line in lines], done.stdout, int((self.dir / "now").read_text())

    def test_both_start_with_the_desktop(self) -> None:
        started, _, end = self._start(login=5000, agents={TOUCH: 5600, PEN: 5600})
        self.assertEqual({service for _, service in started}, {f"gui/501/{TOUCH}", f"gui/501/{PEN}"})
        self.assertEqual({ms for ms, _ in started[:2]}, {5750})   # the first look after launchd has them, not 15 s later
        self.assertLess(end, 8000)                                # and it does not go on looking

    def test_an_agent_that_is_loaded_a_moment_later(self) -> None:
        started, _, _ = self._start(login=1000, agents={TOUCH: 1000, PEN: 1400})
        self.assertIn(f"gui/501/{PEN}", {service for _, service in started})

    def test_only_one_is_installed(self) -> None:
        for agent in (TOUCH, PEN):
            (self.dir / "started").unlink(missing_ok=True)
            for old in self.dir.glob("agent.*"):
                old.unlink()
            started, _, _ = self._start(login=0, agents={agent: 0})
            self.assertEqual({service for _, service in started}, {f"gui/501/{agent}"})

    def test_none_is_installed_or_nobody_signs_in(self) -> None:
        for login, agents in ((0, {}), (10**9, {TOUCH: 0, PEN: 0})):
            started, log, end = self._start(login, agents)
            self.assertEqual((started, end), ([], 60000))
            self.assertIn("no desktop with one of the two agents", log)

    def test_the_log_has_the_answer_of_launchctl(self) -> None:
        _, log, _ = self._start(login=0, agents={TOUCH: 0}, kickstart_says=113)
        self.assertIn("opd-touch-ui: 113\n", log)

    def test_names_and_paths_fit_together(self) -> None:
        for plist, label in (("OPDTouchControl/" + TOUCH, TOUCH), ("OPDPenBridge/" + PEN, PEN)):
            agent = plistlib.loads((ROOT / f"tools/tablet/{plist}.plist").read_bytes())
            self.assertEqual(agent["Label"], label)
            self.assertIn(label.removeprefix("org.unixnu."), (EARLY / "opd-early.sh").read_text(encoding="utf-8"))
        job = plistlib.loads((EARLY / "org.unixnu.opd-early.plist").read_bytes())
        self.assertEqual(job["Label"], "org.unixnu.opd-early")
        self.assertIn(f"B={job['ProgramArguments'][1]}\n", (EARLY / "install.sh").read_text(encoding="utf-8"))
        self.assertTrue(job["RunAtLoad"])
        self.assertNotIn("KeepAlive", job)   # once in a start

    def test_install_and_remove(self) -> None:
        self._fake("id", 'cat "$(dirname "$0")/uid"')
        self._fake("launchctl", 'echo "$*" >> "$(dirname "$0")/calls"')
        self._fake("plutil", '[ "$1" = -lint ] && [ -s "$2" ]')
        self._fake("install", '[ "$1 $2 $3 $4 $5" = "-o root -g wheel -m" ] && cp "$7" "$8" && chmod "$6" "$8"')
        daemons, libexec = self.dir / "LaunchDaemons", self.dir / "libexec"
        daemons.mkdir()
        text = (EARLY / "install.sh").read_text(encoding="utf-8")
        for real, ours in (("/Library/LaunchDaemons", daemons), ("/usr/local/libexec", libexec)):
            self.assertIn(real, text)
            text = text.replace(real, str(ours))
        kit = self.dir / "kit"
        kit.mkdir()
        (kit / "install.sh").write_text(text, encoding="utf-8")
        for name in ("opd-early.sh", "org.unixnu.opd-early.plist"):
            (kit / name).write_bytes((EARLY / name).read_bytes())

        def run(uid: int, *args: str) -> subprocess.CompletedProcess[str]:
            (self.dir / "uid").write_text(f"{uid}\n", encoding="utf-8")
            env = {**os.environ, "PATH": f"{self.dir}:/usr/bin:/bin"}
            return subprocess.run([*MAC_SH, str(kit / "install.sh"), *args], capture_output=True, text=True, env=env, timeout=60)

        placed = [libexec / "opd-early.sh", daemons / "org.unixnu.opd-early.plist"]
        self.assertEqual(run(501).returncode, 1)
        self.assertFalse(any(path.exists() for path in placed) or (self.dir / "calls").exists())
        for _ in range(2):   # also over itself
            done = run(0)
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertEqual([path.stat().st_mode & 0o777 for path in placed], [0o755, 0o644])
        self.assertEqual(run(0, "remove").returncode, 0)
        self.assertFalse(any(path.exists() for path in placed))


if __name__ == "__main__":
    unittest.main(verbosity=2 if "-v" in sys.argv else 1)
