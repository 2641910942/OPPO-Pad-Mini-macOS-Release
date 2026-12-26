#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""NativeRamBlock's direct requests against a plain model of a disk: tests/ramblock_direct_host_test.cpp.

The code under test is what build-opd2515-drivers.py makes of NativeRamBlock.cpp, so this needs work/UniXNU with its submodules.
"""

from __future__ import annotations

import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
RAMBLOCK = ROOT / "work/UniXNU/drivers/RamBlock"
PACKAGE = ROOT / "board/opd2515/package"


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def patched_source() -> str:
    """NativeRamBlock.cpp as it is compiled: the replacements of the build script, run on their own."""
    script = (ROOT / "board/opd2515/scripts/build-opd2515-drivers.py").read_text(encoding="utf-8")
    begin, end = script.index("ram_block_patches = ["), script.index("ram_block_src = STOR_OUT / 'NativeRamBlock.cpp'")
    names = {"ram_block_orig": (RAMBLOCK / "NativeRamBlock.cpp").read_text(encoding="utf-8"), "require": _require}
    exec(compile(script[begin:end], "build-opd2515-drivers.py", "exec"), names)
    return names["ram_block_patched"]


def cut(text: str, begin: str, end: str) -> str:
    _require(text.count(begin) == 1, f"NativeRamBlock.cpp: {begin!r}")
    at = text.index(begin)
    return text[at:text.index(end, at)]


class RamBlockDirectTests(unittest.TestCase):
    def test_against_a_plain_disk(self) -> None:
        if not (RAMBLOCK / "DirectDisk.h").is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        source = patched_source()
        workers = (PACKAGE / "Opd2515DiskWorkers.h").read_text(encoding="utf-8")
        test = (ROOT / "tests/ramblock_direct_host_test.cpp").read_text(encoding="utf-8")
        for name, text in {
            "RAMBLOCK_PAGES\n": cut(workers, "inline bool opd2515_disk_pages(", "struct Opd2515DiskJob"),
            "RAMBLOCK_CONSTANTS\n": cut(source, "  static constexpr uint64_t kNoStage", "  uint8_t *stagePool"),
            "RAMBLOCK_STORE\n": cut(source, "  struct StoreOps {", "  static bool fuaRequested") + cut(source, "  struct BitCommit {", "  IOReturn directReadWrite"),
            "RAMBLOCK_DIRECT\n": cut(source, "IOReturn NativeRamBlock::directReadWrite(", "\nvoid NativeRamBlock::drainIO("),
        }.items():
            self.assertEqual(test.count("\n" + name), 1, name)
            test = test.replace("\n" + name, "\n" + text)
        with tempfile.TemporaryDirectory() as folder:
            cpp, exe = pathlib.Path(folder) / "test.cpp", pathlib.Path(folder) / "test"
            cpp.write_text(test, encoding="utf-8")
            build = subprocess.run([cxx, "-std=gnu++20", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wno-address",
                                    "-Wno-unused-function", "-I", str(RAMBLOCK), "-I", str(PACKAGE), str(cpp), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
