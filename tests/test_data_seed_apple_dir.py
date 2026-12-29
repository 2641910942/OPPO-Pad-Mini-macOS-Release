#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for writable Library/Application Support/Apple in Data seeds (Issue #243)."""
from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
SEED_SCRIPT = REPO_ROOT / "board/opd2515/scripts/make-opd2515-ram-data-seed.py"

_spec = importlib.util.spec_from_file_location("opd_ram_data_seed", SEED_SCRIPT)
seed_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(seed_mod)


class WritableAppleSupportDirTests(unittest.TestCase):
    def test_replaces_readonly_symlink_with_real_dir_and_child_symlinks(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-243-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            tmpl_apple = template / "Library/Application Support/Apple"
            for name in ("Automator", "BezelServices", "Grapher", "ParentalControls", "Photos", "Remote Desktop"):
                (tmpl_apple / name).mkdir(parents=True)

            # Simulate upstream.link_template_directories(mount) creating a read-only symlink
            (mount / "Library/Application Support").mkdir(parents=True)
            apple_link = mount / "Library/Application Support/Apple"
            os.symlink("/System/Library/Templates/Data/Library/Application Support/Apple", apple_link)
            self.assertTrue(apple_link.is_symlink())

            created = seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)
            self.assertEqual(created, 6)

            # Parent directory must now be a real writable directory, NOT a symlink
            self.assertTrue(apple_link.is_dir())
            self.assertFalse(apple_link.is_symlink())

            # Every template child must be symlinked back to the OS template
            for name in ("Automator", "BezelServices", "Grapher", "ParentalControls", "Photos", "Remote Desktop"):
                child = apple_link / name
                self.assertTrue(child.is_symlink(), name)
                self.assertEqual(
                    os.readlink(child),
                    f"/System/Library/Templates/Data/Library/Application Support/Apple/{name}",
                )

            # Simulate screensharingd creating Screen Sharing/Keys and Shared Settings
            ss_keys = apple_link / "Screen Sharing" / "Keys"
            ss_keys.mkdir(parents=True)
            (ss_keys / "server.key").write_bytes(b"PRIVATE-KEY-MOCK")
            (apple_link / "Screen Sharing" / "Shared Settings").write_bytes(b"PLIST-MOCK")
            self.assertTrue((ss_keys / "server.key").is_file())

    def test_idempotent_and_preserves_existing_user_keys(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-243-idem-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            tmpl_apple = template / "Library/Application Support/Apple"
            (tmpl_apple / "Automator").mkdir(parents=True)
            (tmpl_apple / "Photos").mkdir(parents=True)

            # Pre-existing real directory with existing Screen Sharing keys and custom Automator file
            apple_dir = mount / "Library/Application Support/Apple"
            (apple_dir / "Screen Sharing" / "Keys").mkdir(parents=True)
            key_file = apple_dir / "Screen Sharing" / "Keys" / "existing.key"
            key_file.write_bytes(b"KEEP-ME")
            (apple_dir / "Automator").mkdir(parents=True)
            (apple_dir / "Automator" / "user.workflow").write_text("custom", encoding="utf-8")

            created = seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)
            self.assertEqual(created, 1)  # Only missing Photos linked
            self.assertEqual(key_file.read_bytes(), b"KEEP-ME")
            self.assertFalse((apple_dir / "Automator").is_symlink())
            self.assertTrue((apple_dir / "Photos").is_symlink())

            # Second run is a no-op
            created_again = seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)
            self.assertEqual(created_again, 0)

    def test_template_with_screen_sharing_subdir_keeps_it_writable(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-243-ss-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            tmpl_apple = template / "Library/Application Support/Apple"
            (tmpl_apple / "Screen Sharing" / "DefaultAsset").mkdir(parents=True)
            (tmpl_apple / "Photos").mkdir(parents=True)

            (mount / "Library/Application Support").mkdir(parents=True)
            os.symlink(
                "/System/Library/Templates/Data/Library/Application Support/Apple",
                mount / "Library/Application Support/Apple",
            )

            created = seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)
            self.assertEqual(created, 2)  # Photos + Screen Sharing/DefaultAsset
            ss_dir = mount / "Library/Application Support/Apple/Screen Sharing"
            self.assertTrue(ss_dir.is_dir())
            self.assertFalse(ss_dir.is_symlink())
            self.assertTrue((ss_dir / "DefaultAsset").is_symlink())
            (ss_dir / "Keys").mkdir()
            self.assertTrue((ss_dir / "Keys").is_dir())

    def test_rejects_non_directory_file_at_apple_support_path(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-243-err-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            (mount / "Library/Application Support").mkdir(parents=True)
            (mount / "Library/Application Support/Apple").write_text("not-a-dir", encoding="utf-8")
            with self.assertRaises(RuntimeError):
                seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)

    def test_rejects_non_directory_file_at_screen_sharing_path(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-243-sserr-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            (template / "Library/Application Support/Apple/Screen Sharing").mkdir(parents=True)
            (mount / "Library/Application Support/Apple").mkdir(parents=True)
            (mount / "Library/Application Support/Apple/Screen Sharing").write_text("file", encoding="utf-8")
            with self.assertRaises(RuntimeError):
                seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=False)

    def test_set_owner_true_preserves_directory_and_symlink_ownership(self) -> None:
        from unittest import mock

        with tempfile.TemporaryDirectory(prefix="opd-243-own-") as td:
            root = Path(td)
            template = root / "template"
            mount = root / "mount"
            tmpl_apple = template / "Library/Application Support/Apple"
            (tmpl_apple / "Photos").mkdir(parents=True)
            (tmpl_apple / "Screen Sharing" / "Asset").mkdir(parents=True)
            (mount / "Library/Application Support").mkdir(parents=True)
            os.symlink(
                "/System/Library/Templates/Data/Library/Application Support/Apple",
                mount / "Library/Application Support/Apple",
            )
            with mock.patch("os.chown") as m_chown, mock.patch("os.lchown") as m_lchown, mock.patch("os.chmod") as m_chmod:
                created = seed_mod.materialize_writable_apple_support_dir(template, mount, set_owner=True)
            self.assertEqual(created, 2)
            # Parent Apple dir and materialized Screen Sharing dir both got chown+chmod
            self.assertEqual(m_chown.call_count, 2)
            self.assertEqual(m_chmod.call_count, 2)
            # Both created child symlinks (Photos + Screen Sharing/Asset) got lchown
            self.assertEqual(m_lchown.call_count, 2)


if __name__ == "__main__":
    unittest.main()
