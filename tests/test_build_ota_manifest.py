#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-only tests for compliant source-build OTA release snapshots."""
from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
from contextlib import contextmanager, redirect_stderr
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_ota_manifest as bom


class SourceArchiveTests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.git("init", "-q")
        self.git("config", "user.name", "Synthetic test")
        self.git("config", "user.email", "test@example.invalid")
        self.git("config", "core.autocrlf", "false")
        self.write("LICENSE", "committed license\n")
        self.write("NOTICE", "committed notice\n")
        self.write("THIRD_PARTY_NOTICES.md", "committed notices\n")
        self.write("scripts/setup_build.sh", 'UNIXNU_COMMIT="aaaaaaaa"\n')
        self.write("board/opd2515/board.toml", "committed board\n")
        self.write("scripts/deleted.py", "# committed script\n")
        self.write("releases/efi/LICENSE", "committed EFI license\n")
        for name in ("OPDTouchControl.app", "OPDCamera-kit", "OPDUnlock-kit", "OPDPenBridge-kit", "opd-hw-check"):
            kit = f"releases/companion/{name}.tar.zst"
            target = self.repo / kit
            target.parent.mkdir(exist_ok=True)
            target.write_bytes((ROOT / kit).read_bytes())
        self.write("releases/excluded.txt", "excluded\n")
        self.write("assets/screenshots/excluded.txt", "excluded\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Synthetic source tree")
        self.revision = self.git("rev-parse", "HEAD").strip()

    def git(self, *args: str) -> str:
        return subprocess.check_output(["git", "-C", str(self.repo), *args], text=True)

    def write(self, relative: str, content: str) -> None:
        target = self.repo / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8", newline="\n")

    def read_archive(self, archive: Path) -> dict[str, bytes]:
        with tarfile.open(archive, "r:gz") as tf:
            return {member.name: tf.extractfile(member).read()
                    for member in tf.getmembers() if member.isfile()}

    def test_archive_comes_from_head_even_with_dirty_index_and_worktree(self) -> None:
        self.write("board/opd2515/board.toml", "unreviewed board change\n")
        self.git("add", "board/opd2515/board.toml")
        self.write("scripts/local_only.py", "# uncommitted local source\n")
        self.git("add", "scripts/local_only.py")
        (self.repo / "scripts/deleted.py").unlink()
        self.write("untracked.py", "# untracked\n")

        archive = self.root / "source.tar.gz"
        size, digest = bom.pack_compliant_source_tarball(self.repo, archive)
        contents = self.read_archive(archive)
        self.assertEqual(contents["board/opd2515/board.toml"], b"committed board\n")
        self.assertEqual(contents["scripts/deleted.py"], b"# committed script\n")
        self.assertNotIn("scripts/local_only.py", contents)
        self.assertNotIn("untracked.py", contents)
        self.assertNotIn("releases/excluded.txt", contents)
        self.assertNotIn("assets/screenshots/excluded.txt", contents)
        self.assertEqual(size, archive.stat().st_size)
        self.assertEqual(digest, bom.sha256_file(archive))

    def test_manifest_pins_and_notices_use_the_same_commit_as_archive(self) -> None:
        self.write("scripts/setup_build.sh", 'UNIXNU_COMMIT="bbbbbbbb"\n')
        self.write("LICENSE", "uncommitted license\n")
        self.write("releases/efi/LICENSE", "uncommitted EFI license\n")
        key = self.root / "test.key"
        key.write_bytes(b"t" * 32)
        self.write("releases/companion/OPDUnlock-kit.tar.zst", "dirty")
        out = self.root / "release"
        with patch.object(bom, "ed25519_sign_and_pubkey", return_value=(b"s" * 64, b"p" * 32)) as sign:
            manifest_path, _, _ = bom.build_compliant_ota_release(
                mode="source-build", repo_root=self.repo, out_dir=out,
                release="v1.2.3", channel="stable", git_sha=self.revision[:8],
                abi_epoch=1, breaking_level="none", min_updater_version="",
                min_efi_version="", required_vroot_sha256="", required_firmware=[],
                changelog_md="", unixnu_efi=None, darwinboot_efi=None,
                companions=[], signing_key_path=key,
            )
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.assertEqual({item["id"] for item in manifest["companions"]},
                         {"OPDTouchControl", "OPDCamera", "OPDUnlock", "OPDPenBridge", "opd-hw-check"})
        self.assertEqual(manifest["min_updater_version"], "2.1.0")
        for item in manifest["companions"]:
            kit = out / item["asset_name"]
            self.assertEqual(bom.sha256_file(kit), item["sha256"])
            with tarfile.open(kit, "r:gz") as tf:
                self.assertIn(Path(item["install_path"]).name, tf.getnames())
        source = manifest["source_build"]
        archive = out / source["source_tarball_asset"]
        contents = self.read_archive(archive)
        self.assertEqual(source["commit"], self.revision)
        self.assertEqual(source["unixnu_commit"], "aaaaaaaa")
        self.assertEqual(contents["scripts/setup_build.sh"], b'UNIXNU_COMMIT="aaaaaaaa"\n')
        self.assertEqual(contents["LICENSE"], b"committed license\n")
        self.assertEqual((out / "LICENSE").read_bytes(), contents["LICENSE"])
        self.assertEqual((out / "EFI-LICENSE.txt").read_bytes(), b"committed EFI license\n")
        self.assertEqual(source["source_tarball_size"], archive.stat().st_size)
        self.assertEqual(source["source_tarball_sha256"], bom.sha256_file(archive))
        self.assertEqual(sign.call_args.args[0], manifest_path.read_bytes())

    def write_checksums(self) -> None:
        kits = (self.repo / "releases/companion").glob("*.tar.zst")
        self.write("releases/SHA256SUMS.txt", "".join(
            f"{hashlib.sha256(p.read_bytes()).hexdigest()}  companion/{p.name}\n" for p in kits))

    def run_manifest(self, out: str, *args: str, mode: str = "source-build") -> str | None:
        key = self.root / "test.key"
        key.write_bytes(b"t" * 32)
        dest = self.root / out
        argv = ["build_ota_manifest.py", "--mode", mode, "--release", "v1.2.3",
                "--key", str(key), "--out", str(dest), *args]
        with patch.object(bom, "__file__", str(self.repo / "scripts" / argv[0])), \
             patch.object(sys, "argv", argv), \
             patch.object(bom, "ed25519_sign_and_pubkey", return_value=(b"s" * 64, b"p" * 32)) as sign:
            rc = bom.main()
        if rc:
            self.assertEqual(rc, 2)
            sign.assert_not_called()
            self.assertFalse((dest / "manifest.json").exists())
            self.assertFalse((dest / "manifest.json.sig").exists())
            return None
        sign.assert_called_once()
        manifest = json.loads((dest / "manifest.json").read_text())
        item = next(c for c in manifest["companions"] if c["id"] == "opd-hw-check")
        asset = dest / item["asset_name"]
        self.assertEqual(item["sha256"], bom.sha256_file(asset))
        return hashlib.sha256(gzip.decompress(asset.read_bytes())).hexdigest()

    def test_source_gate_checks_the_kit_that_will_be_signed(self) -> None:
        kit = self.repo / "releases/companion/opd-hw-check.tar.zst"
        old = subprocess.check_output(["zstd", "-dc", str(kit)])
        self.write_checksums()
        self.git("add", "releases")
        self.git("commit", "-qm", "Record checksums for the fresh snapshot")
        self.assertEqual(self.run_manifest("fresh"), hashlib.sha256(old).hexdigest())
        # Keep source history fresh: only the differing archive digest should reject this release.
        # An extra tar padding block distinguishes the rebuilt archive without changing its layout.
        rebuilt = old + bytes(512)
        rebuilt_sha = hashlib.sha256(rebuilt).hexdigest()
        kit.write_bytes(subprocess.check_output(["zstd", "-c"], input=rebuilt))
        self.write_checksums()
        self.assertFalse(any(s.stale for s in bom.comp_fresh.check_companions(self.repo)))
        self.assertIsNone(self.run_manifest("default"))
        self.git("add", "releases")
        self.assertIsNone(self.run_manifest("staged", "--companion", str(kit)))
        self.assertEqual(self.run_manifest("auto", "--auto-repack-companions"), rebuilt_sha)
        self.assertEqual(self.run_manifest("override", "--allow-stale-companions"), hashlib.sha256(old).hexdigest())
        self.assertEqual(self.run_manifest("bridge", "--companion", str(kit), mode="oss-only"), rebuilt_sha)
        self.git("commit", "-qm", "Publish rebuilt kit and checksums")
        self.assertEqual(self.run_manifest("committed"), rebuilt_sha)

    def test_same_named_path_cannot_skip_the_committed_kit_check(self) -> None:
        kit = self.repo / "releases/companion/opd-hw-check.tar.zst"
        self.write_checksums()
        self.write("tools/tablet/opd-hw-check.c", "// updated\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Change kit source without repacking")
        other = self.root / kit.name
        other.write_bytes(kit.read_bytes())
        self.assertIsNone(self.run_manifest("external", "--companion", str(other)))

    def test_staged_repack_with_old_worktree_bytes_does_not_skip_history(self) -> None:
        kit = self.repo / "releases/companion/opd-hw-check.tar.zst"
        old = kit.read_bytes()
        self.write("tools/tablet/opd-hw-check.c", "// updated\n")
        self.write_checksums()
        self.git("add", ".")
        self.git("commit", "-qm", "Change source without repacking")
        kit.write_bytes(subprocess.check_output(["zstd", "-c"], input=b"staged"))
        self.write_checksums()
        self.git("add", "releases")
        kit.write_bytes(old)
        self.write_checksums()
        self.assertTrue(self.git("status", "--porcelain", "--", str(kit)).startswith("MM "))
        self.assertIsNone(self.run_manifest("mixed-index"))

    def test_source_history_uses_the_selected_commit_if_head_moves(self) -> None:
        self.write_checksums()
        self.git("add", ".")
        self.git("commit", "-qm", "Fresh snapshot")
        fresh = self.git("rev-parse", "HEAD").strip()
        self.write("tools/tablet/opd-hw-check.c", "// updated\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Change source without repacking")

        def select_then_switch(repo: Path) -> str:
            selected = self.git("rev-parse", "HEAD").strip()
            self.git("checkout", "-q", "--detach", fresh)
            return selected

        with patch.object(bom, "_resolve_head", side_effect=select_then_switch):
            self.assertIsNone(self.run_manifest("moved-head"))

    def test_source_history_failure_does_not_count_as_fresh(self) -> None:
        self.write_checksums()
        run_git = bom.comp_fresh._run_git
        for command in ("rev-parse", "log", "rev-list"):
            def unavailable(repo, args):
                return None if args[0] == command else run_git(repo, args)

            with self.subTest(command=command), patch.object(bom.comp_fresh, "_run_git", side_effect=unavailable):
                self.assertIsNone(self.run_manifest(f"missing-{command}"))

    def test_shallow_boundary_is_not_proof_that_a_kit_was_repacked(self) -> None:
        self.write_checksums()
        self.git("add", ".")
        self.git("commit", "-qm", "Record checksums")
        self.write("tools/tablet/opd-hw-check.c", "// updated\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Change source without repacking")
        upstream = self.repo
        self.repo = self.root / "shallow"
        subprocess.run(["git", "clone", "-q", "--depth=1", upstream.as_uri(), str(self.repo)], check=True)
        self.assertEqual(self.git("rev-parse", "--is-shallow-repository").strip(), "true")
        with redirect_stderr(io.StringIO()) as error:
            self.assertIsNone(self.run_manifest("truncated"))
        self.assertIn("fetch full history", error.getvalue())
        self.assertNotIn("--auto-repack-companions", error.getvalue())
        self.assertNotIn("--allow-stale-companions", error.getvalue())
        self.assertIsNotNone(self.run_manifest("explicit", "--allow-stale-companions"))
        self.git("fetch", "-q", "--unshallow")
        self.assertIsNone(self.run_manifest("stale-after-fetch"))
        for kit in (self.repo / "releases/companion").glob("*.tar.zst"):
            raw = subprocess.check_output(["zstd", "-dc", str(kit)]) + bytes(512)
            kit.write_bytes(subprocess.check_output(["zstd", "-c"], input=raw))
        self.write_checksums()
        self.git("add", "releases")
        self.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid", "commit", "-qm", "Repack")
        complete = self.run_manifest("complete")
        self.assertIsNotNone(complete)
        # With the repack and its parent both visible, a shallow checkout is sufficient.
        repacked = self.repo
        self.repo = self.root / "depth-two"
        subprocess.run(["git", "clone", "-q", "--depth=2", repacked.as_uri(), str(self.repo)], check=True)
        self.assertEqual(self.git("rev-parse", "--is-shallow-repository").strip(), "true")
        self.assertEqual(self.run_manifest("enough-history"), complete)

    def test_touch_only_bridge_accepts_the_v052_updater(self) -> None:
        key = self.root / "test.key"
        key.write_bytes(b"t" * 32)
        kit = self.repo / "releases/companion/OPDTouchControl.app.tar.zst"
        with patch.object(bom, "ed25519_sign_and_pubkey", return_value=(b"s" * 64, b"p" * 32)):
            path, _, _ = bom.build_compliant_ota_release(
                mode="oss-only", repo_root=self.repo, out_dir=self.root / "bootstrap",
                release="v1.0.0", channel="stable", git_sha=self.revision[:8], abi_epoch=1,
                breaking_level="none", min_updater_version="2.0.1", min_efi_version="",
                required_vroot_sha256="", required_firmware=[], changelog_md="",
                unixnu_efi=None, darwinboot_efi=None,
                companions=[bom.parse_companion_spec(str(kit))], signing_key_path=key,
            )
        manifest = json.loads(path.read_text())
        self.assertEqual(manifest["min_updater_version"], "2.0.1")
        self.assertEqual([item["id"] for item in manifest["companions"]], ["OPDTouchControl"])
        self.assertFalse(manifest["components"])
        self.assertNotIn("source_build", manifest)

    def test_relative_output_uses_caller_directory(self) -> None:
        caller = self.root / "caller"
        (caller / "out").mkdir(parents=True)
        temp_directory = tempfile.TemporaryDirectory

        @contextmanager
        def legacy_temp_directory(*args, **kwargs):
            # Python <3.12 could return a relative temp path for a relative dir.
            with temp_directory(*args, **kwargs) as td:
                directory = kwargs.get("dir")
                yield os.path.relpath(td) if directory is not None and not Path(directory).is_absolute() else td

        cwd = Path.cwd()
        try:
            os.chdir(caller)
            with patch.object(bom.tempfile, "TemporaryDirectory", side_effect=legacy_temp_directory):
                bom.pack_compliant_source_tarball(self.repo, Path("out/source.tar.gz"))
        finally:
            os.chdir(cwd)
        self.assertIn("LICENSE", self.read_archive(caller / "out/source.tar.gz"))
        self.assertFalse((self.repo / "out").exists())

    def test_committed_forbidden_blob_still_rejected(self) -> None:
        # Synthetic bytes in a temporary repo only; no firmware is used.
        self.write("board/opd2515/forbidden.mbn", "synthetic fixture\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Synthetic forbidden path")
        with self.assertRaisesRegex(RuntimeError, "Forbidden binary extension"):
            bom.pack_compliant_source_tarball(self.repo, self.root / "source.tar.gz")


if __name__ == "__main__":
    unittest.main()
