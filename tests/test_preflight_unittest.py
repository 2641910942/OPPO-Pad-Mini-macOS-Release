#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for Gate C's Python test runner on arbitrary checkout paths."""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import preflight_audit as audit


class PreflightUnittestTests(unittest.TestCase):
    def _fixture(self, workspace: Path, name: str, source: str) -> Path:
        test_dir = workspace / name / "tests"
        test_dir.mkdir(parents=True)
        test_file = test_dir / "test_probe.py"
        test_file.write_text(source, encoding="utf-8")
        return test_file

    def _run(self, workspace: Path, test_file: Path):
        return audit._run_python_unittest("fixture", test_file, [],
                                           use_cache=False, workspace_root=workspace)

    def test_runs_test_from_dotted_checkout_without_changing_workspace_cwd(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", f"""
import os
import unittest

class Probe(unittest.TestCase):
    def test_workspace_cwd(self):
        self.assertEqual(os.path.realpath(os.getcwd()), {str(workspace.resolve())!r})
""")
            (fixture.parent / "test_unselected.py").write_text(
                "raise RuntimeError('unselected test file must not load')\n", encoding="utf-8")
            label, status, detail, cached = self._run(workspace, fixture)
            self.assertEqual((label, status, cached), ("fixture", "PASS", False), detail)
            self.assertIn("Ran 1 test", detail)

    def test_test_module_does_not_shadow_same_named_production_script(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", """
import sys
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import test_probe as production
class Probe(unittest.TestCase):
    def test_production(self):
        self.assertEqual(production.answer(), 42)
""")
            scripts = fixture.parents[1] / "scripts"
            scripts.mkdir()
            (scripts / "test_probe.py").write_text("def answer(): return 42\n", encoding="utf-8")
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "PASS", detail)
            self.assertIn("Ran 1 test", detail)

    def test_failed_test_remains_failed(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", """
import unittest
class Probe(unittest.TestCase):
    def test_failure(self):
        self.fail("fixture failure")
""")
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")
            self.assertIn("fixture failure", detail)

    def test_missing_test_file_does_not_pass(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", "# empty\n")
            fixture.unlink()
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")
            self.assertIn("missing Python test", detail)

    def test_empty_test_file_does_not_pass(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad", "# no tests\n")
            _, status, _, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")

    def test_kpatch_watched_invalidates_on_board_toml_and_legacy_display_abi(self):
        watched_real = audit._kpatch_watched_files(audit.ROOT)
        self.assertIn(audit.ROOT / "board/opd2515/board.toml", watched_real)
        self.assertIn(audit.ROOT / "board/opd2515/scripts/legacy-display-26C5035r.json", watched_real)
        self.assertIn(audit.ROOT / "board/opd2515/scripts/build-opd2515-drivers.py", watched_real)
        self.assertIn(audit.ROOT / "work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp", watched_real)

        with tempfile.TemporaryDirectory() as td:
            ws = Path(td)
            board_toml = ws / "board/opd2515/board.toml"
            abi_json = ws / "board/opd2515/scripts/legacy-display-26C5035r.json"
            nld_cpp = ws / "work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp"
            board_toml.parent.mkdir(parents=True, exist_ok=True)
            abi_json.parent.mkdir(parents=True, exist_ok=True)
            nld_cpp.parent.mkdir(parents=True, exist_ok=True)
            board_toml.write_text('text_fixups = ["MenuBarAgent,436410,0000a041,0000f841"]\n', encoding="utf-8")
            abi_json.write_text('{"methods": {"getProtectionOptions": 301, "protectionBits": 367}}\n', encoding="utf-8")
            nld_cpp.write_text("// NativeLegacyDisplay v1\n", encoding="utf-8")

            k0 = audit._compute_cache_key("test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), [])
            board_toml.write_text("text_fixups = []\n", encoding="utf-8")
            k1 = audit._compute_cache_key("test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), [])
            self.assertNotEqual(k0, k1, "Gate C cache key must invalidate when board/opd2515/board.toml changes")

            abi_json.write_text('{"methods": {}}\n', encoding="utf-8")
            k2 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k1, k2, "Gate C cache key must invalidate when legacy-display-26C5035r.json changes")

            nld_cpp.write_text("// NativeLegacyDisplay v2\n", encoding="utf-8")
            k3 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k2, k3, "Gate C cache key must invalidate when NativeLegacyDisplay.cpp changes")

            xp_py = ws / "work/UniXNU/kits/XnuPrelink/emit_prelink.py"
            xp_py.parent.mkdir(parents=True, exist_ok=True)
            xp_py.write_text("# emit_prelink v1\n", encoding="utf-8")
            k4 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k3, k4, "Gate C cache key must invalidate when XnuPrelink kit files change")
            xp_py.write_text("# emit_prelink v2\n", encoding="utf-8")
            k5 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k4, k5, "Gate C cache key must invalidate when XnuPrelink kit files update")

            gbl_c = ws / "work/gbl_root_canoe/submodules/uefi/edk2/QcomModulePkg/Application/LinuxLoader/LinuxLoader.c"
            gbl_c.parent.mkdir(parents=True, exist_ok=True)
            gbl_c.write_text("/* LinuxLoader v1 */\n", encoding="utf-8")
            k6 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k5, k6, "Gate C cache key must invalidate when gbl_root_canoe sources appear")
            gbl_c.write_text("/* LinuxLoader v2 */\n", encoding="utf-8")
            k7 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k6, k7, "Gate C cache key must invalidate when gbl_root_canoe sources change")

            forbidden_dir = ws / "board/opd2515/patches/unixnu"
            forbidden_dir.mkdir(parents=True, exist_ok=True)
            k8 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k7, k8, "Gate C cache key must invalidate when an empty forbidden patch dir appears")
            (forbidden_dir / "series").write_text("0001-bad.patch\n", encoding="utf-8")
            k9 = audit._compute_cache_key(
                "test_unixnu_kernel_patches", audit._kpatch_watched_files(ws), []
            )
            self.assertNotEqual(k8, k9, "Gate C cache key must invalidate when files appear in forbidden patch dirs")


if __name__ == "__main__":
    unittest.main(verbosity=2)
