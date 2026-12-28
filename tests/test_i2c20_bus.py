#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Two drivers move the wires GPIO 52 and 53 by hand (fast charge switch, speaker amplifiers): their own code on a model of the pins."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"


class I2c20BusTests(unittest.TestCase):
    def test_one_session_at_a_time(self) -> None:
        def span(name: str, start: str, end: str) -> str:
            text = (PACKAGE / name).read_text(encoding="utf-8")
            self.assertEqual(text.count(start), 1, start)
            i = text.index(start)
            return text[i : text.index(end, i) + len(end)]

        charge = span("Opd2515FastChg.cpp", "IOLock *volatile gI2c20Lock", "\n}\n\nnamespace {\n")
        charge += span("Opd2515FastChg.cpp", "struct BbI2cBus {", "\n};\n")
        speaker = span("Opd2515Rproc.cpp", "struct BbI2c {", "\n};\n")
        cxx = "/usr/bin/clang++" if Path("/usr/bin/clang++").is_file() else shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "i2c20_charge.inc").write_text(charge, encoding="utf-8")
            (Path(td) / "i2c20_speaker.inc").write_text(speaker, encoding="utf-8")
            exe = Path(td) / "i2c20_bus_host_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=address,undefined", "-I", td, "-I", str(PACKAGE),
                 str(ROOT / "tests/i2c20_bus_host_test.cpp"), "-lpthread", "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
