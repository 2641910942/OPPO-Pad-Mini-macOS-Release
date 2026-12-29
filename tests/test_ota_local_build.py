#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side regression tests for on-device OTA defconfig and kernelcache download."""
from __future__ import annotations

import hashlib
import io
import json
import os
import plistlib
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import uuid
import zipfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import ota_local_build as olb

REAL_RUN = subprocess.run


class RangeResponse(io.BytesIO):
    def __init__(self, body: bytes, status: int, headers: dict[str, str]):
        super().__init__(body)
        self.status = status
        self.headers = headers
        self.read_sizes = []

    def read(self, size: int = -1) -> bytes:
        self.read_sizes.append(size)
        return super().read(size)


class KernelcacheRangeTests(unittest.TestCase):
    url = "https://example.invalid/synthetic.ipsw"

    def test_server_ignoring_range_is_rejected_before_body_read(self) -> None:
        response = RangeResponse(b"whole file", 200, {"Content-Length": "10"})
        with patch.object(olb.urllib.request, "urlopen", return_value=response):
            with self.assertRaisesRegex(RuntimeError, "206"):
                olb._http_range(self.url, 4, 7)
        self.assertEqual(response.read_sizes, [])

    def test_inconsistent_range_headers_are_rejected_before_body_read(self) -> None:
        cases = (
            {},
            {"Content-Range": "bytes 3-6/20"},
            {"Content-Range": "bytes 4-8/20"},
            {"Content-Range": "bytes 4-7/7"},
            {"Content-Range": "bytes 4-7/20", "Content-Length": "5"},
            {"Content-Range": "bytes 4-7/20", "Content-Encoding": "gzip"},
        )
        for headers in cases:
            with self.subTest(headers=headers):
                response = RangeResponse(b"test", 206, headers)
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaises(RuntimeError):
                        olb._http_range(self.url, 4, 7)
                self.assertEqual(response.read_sizes, [])

    def test_short_and_overlong_bodies_are_rejected_with_bounded_read(self) -> None:
        for body in (b"abc", b"abcde" * 100):
            with self.subTest(length=len(body)):
                response = RangeResponse(body, 206, {"Content-Range": "bytes 4-7/20"})
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaisesRegex(RuntimeError, "length"):
                        olb._http_range(self.url, 4, 7)
                self.assertEqual(response.read_sizes, [5])

    def test_range_bounds_and_representation_length_match_head(self) -> None:
        with patch.object(olb.urllib.request, "urlopen") as open_url:
            for start, end in ((-1, 3), (8, 7), (4, 20)):
                with self.subTest(start=start, end=end):
                    with self.assertRaisesRegex(RuntimeError, "Invalid IPSW byte range"):
                        olb._http_range(self.url, start, end, total_length=20)
            open_url.assert_not_called()

        response = RangeResponse(b"test", 206, {"Content-Range": "bytes 4-7/25"})
        with patch.object(olb.urllib.request, "urlopen", return_value=response):
            with self.assertRaisesRegex(RuntimeError, "Content-Range size"):
                olb._http_range(self.url, 4, 7, total_length=20)
        self.assertEqual(response.read_sizes, [])

    def test_head_requires_a_positive_size(self) -> None:
        for length in ("", "0", "not-a-number"):
            with self.subTest(length=length):
                response = RangeResponse(b"", 200, {"Content-Length": length})
                with patch.object(olb.urllib.request, "urlopen", return_value=response):
                    with self.assertRaisesRegex(RuntimeError, "HEAD"):
                        olb._http_content_length(self.url)

    def test_exact_partial_content_is_accepted(self) -> None:
        for content_range in ("bytes 4-7/20", "bytes 4-7/*"):
            with self.subTest(content_range=content_range):
                response = RangeResponse(b"test", 206, {
                    "Content-Range": content_range, "Content-Length": "4",
                })
                with patch.object(olb.urllib.request, "urlopen", return_value=response) as open_url:
                    self.assertEqual(olb._http_range(self.url, 4, 7, total_length=20), b"test")
                request = open_url.call_args.args[0]
                self.assertEqual(request.get_header("Range"), "bytes=4-7")
                self.assertEqual(request.get_header("Accept-encoding"), "identity")
                self.assertEqual(response.read_sizes, [5])

    def test_kernelcache_fetch_uses_ranges_and_publishes_verified_data(self) -> None:
        # A real synthetic ZIP with an independent BuildManifest and IM4P envelope.
        kc_name = "kernelcache.release.synthetic"
        def der(tag: int, content: bytes) -> bytes:
            return bytes((tag, len(content))) + content
        packed = b"synthetic lzfse payload"
        im4p = der(0x30, der(0x16, b"IM4P") + der(0x16, b"krnl")
                   + der(0x16, b"test") + der(4, packed))
        manifest = plistlib.dumps({"BuildIdentities": [
            {"Manifest": {"KernelCache": {"Info": {"Path": kc_name}}}},
        ]})
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as tf:
            tf.writestr("BuildManifest.plist", manifest)
            tf.writestr(kc_name, im4p)
        ipsw = archive.getvalue()
        decoded = b"\xcf\xfa\xed\xfe" + b"synthetic arm64 kernelcache"
        digest = hashlib.sha256(decoded).hexdigest()

        responses = []
        def open_url(request, timeout, **_kwargs):
            if request.get_method() == "HEAD":
                self.assertEqual(request.get_header("Accept-encoding"), "identity")
                return RangeResponse(b"", 200, {"Content-Length": str(len(ipsw))})
            start, end = map(int, request.get_header("Range").removeprefix("bytes=").split("-"))
            data = ipsw[start:end + 1]
            response = RangeResponse(data, 206, {
                "Content-Range": f"bytes {start}-{end}/{len(ipsw)}",
                "Content-Length": str(len(data)),
            })
            responses.append((request, response, len(data)))
            return response

        def decompress(args, *, check):
            self.assertEqual(Path(args[args.index("-i") + 1]).read_bytes(), packed)
            Path(args[args.index("-o") + 1]).write_bytes(decoded)

        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "kernelcache.decompressed"
            with (patch.object(olb.urllib.request, "urlopen", side_effect=open_url),
                  patch.object(olb.subprocess, "run", side_effect=decompress)):
                result = olb.fetch_apple_kernelcache(
                    out_path=out, ipsw_url=self.url, expected_sha256=digest,
                )
            self.assertEqual(out.read_bytes(), decoded)
            self.assertEqual(result["sha256"], digest)
            self.assertFalse(result["cached"])
        self.assertGreaterEqual(len(responses), 3)
        for request, response, expected in responses:
            self.assertEqual(request.get_header("Accept-encoding"), "identity")
            self.assertEqual(response.read_sizes, [expected + 1])


class OtaDefconfigCacheTests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.workspace = self.root / "workspace"
        self.unixnu = self.workspace / "work/UniXNU"
        self.unixnu.mkdir(parents=True)
        (self.unixnu / ".git").mkdir()
        self.upstream_sha = "a" * 40
        self.upstream_dirty = False
        self.config = self.unixnu / olb.RUNTIME_REL.parent / ".config"
        self.stamp = self.config.parent / "tree/.ota_defconfig_sha"
        self.tar = self.root / "source.tar.gz"
        self.write_source(b"CONFIG_TEST=y\n")
        self.llvm_bin = self.root / "llvm/bin"
        self.defconfig_calls = 0
        self.fail_defconfig = False
        self.create_config = True

    def write_source(self, config: bytes) -> None:
        entries = {
            "README.md": b"synthetic source\n",
            "board/opd2515/board.toml": b"[board]\nname = \"opd2515\"\n",
            "board/opd2515/configs/opd2515_macos_defconfig": config,
        }
        with tarfile.open(self.tar, "w:gz") as tf:
            for name, data in entries.items():
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tf.addfile(item, io.BytesIO(data))

    def fake_run(self, cmd, *args, **kwargs):
        if "ota-gpu" in cmd:
            self.gpu_stage = Path(cmd[cmd.index("--stage") + 1])
            return subprocess.CompletedProcess(cmd, 0)
        if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
            if cmd[1] == "defconfig":
                self.defconfig_calls += 1
                if self.create_config:
                    self.config.parent.mkdir(parents=True, exist_ok=True)
                    self.config.write_text(f"CONFIG_MOCK={self.defconfig_calls}\n", encoding="utf-8")
                if self.fail_defconfig:
                    raise subprocess.CalledProcessError(1, cmd)
            elif cmd[1] == "payload":
                self.assertEqual(cmd[cmd.index("--gpu-addon") + 1], str(self.gpu_stage / "gpu.bin"))
                self.assertEqual(cmd[cmd.index("--owner-trust-cache") + 1], str(self.gpu_stage / "trust.bundle"))
                image = self.unixnu / olb.PAYLOAD_IMG_REL
                image.parent.mkdir(parents=True, exist_ok=True)
                image.write_bytes(b"synthetic")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and cmd[-2:] == ["rev-parse", "HEAD"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=self.upstream_sha + "\n", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and "status" in cmd:
            return subprocess.CompletedProcess(cmd, 0, stdout=" M profiles/test.config\n" if self.upstream_dirty else "", stderr="")
        self.fail(f"Unexpected host command: {cmd}")

    def build(self) -> None:
        with (patch.object(olb.os, "environ", dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD="")),
              patch.object(olb.os, "symlink"),
              patch.object(olb, "discover_llvm_bin", return_value=self.llvm_bin),
              patch.object(olb, "discover_dtc", return_value=self.root / "dtc"),
              patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"),
              patch.object(olb, "extract_payloads_from_fat32", return_value=("args", [])),
              patch.object(olb.subprocess, "run", side_effect=self.fake_run)):
            result = olb.build_from_source_tarball(source_tarball=self.tar, workspace=self.workspace,
                                                   out_dir=self.root / "out")
            self.assertTrue(result["ok"])

    def test_reuses_only_when_source_defconfig_unchanged(self) -> None:
        self.build()
        self.build()
        self.assertEqual(self.defconfig_calls, 1)
        self.write_source(b"CONFIG_TEST=n\n")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)

    def test_missing_or_changed_generated_config_invalidates_cache(self) -> None:
        self.build()
        self.config.unlink()
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.config.write_text("CONFIG_MANUAL=y\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_upstream_commit_and_machine_config_invalidate_cache(self) -> None:
        self.build()
        self.upstream_sha = "b" * 40
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.llvm_bin = self.root / "other-llvm/bin"
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_legacy_stamp_and_dirty_checkout_are_not_reused(self) -> None:
        self.build()
        self.stamp.write_text("old-board-only-hash\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.upstream_dirty = True
        self.build()
        self.assertEqual(self.defconfig_calls, 3)
        self.assertFalse(self.stamp.exists())
        self.build()
        self.assertEqual(self.defconfig_calls, 4)

    def test_failed_defconfig_cannot_leave_a_reusable_stamp(self) -> None:
        self.build()
        self.config.unlink()
        self.fail_defconfig = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.build()
        self.assertFalse(self.stamp.exists())
        self.fail_defconfig = False
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_success_without_generated_config_is_rejected(self) -> None:
        self.create_config = False
        with self.assertRaisesRegex(RuntimeError, r"\.config"):
            self.build()
        self.assertFalse(self.stamp.exists())

    def test_ensure_workspace_root_policies_preserves_existing_owner_key(self) -> None:
        first = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(first)
        assert first is not None
        self.assertEqual(
            first["root_content_sha256"],
            "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1",
        )
        second = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(second)
        assert second is not None
        self.assertEqual(first["trusted_key_sha256"], second["trusted_key_sha256"])

    def test_kernel_build_uses_c_locale_and_drops_localized_stamp(self) -> None:
        objs = self.unixnu / olb.RUNTIME_REL.parent / "tree/build/xnu/ios-obj"
        localized_zh = objs / "A/version.c"
        localized_gb = objs / "B/version.c"
        posix = objs / "C/version.c"
        for path, date in (
            (localized_zh, "2026年12月25日 星期五 21时23分50秒 CST"),
            (localized_gb, "Sat 26 Dec 2026 00:15:00 GMT"),
            (posix, "Fri Dec 25 21:23:50 CST 2026"),
        ):
            path.parent.mkdir(parents=True)
            path.write_text(
                f'const char version[] = OSTYPE " Kernel Version 25.5.0: {date}; user:obj";\n',
                encoding="utf-8",
            )
        locales = {}
        original = self.fake_run

        def spy(cmd, *args, **kwargs):
            if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
                locales[cmd[1]] = kwargs["env"].get("LC_ALL")
                if cmd[1] == "kernel":
                    self.assertFalse(localized_zh.exists())
                    self.assertFalse(localized_gb.exists())
                    self.assertTrue(posix.exists())
            return original(cmd, *args, **kwargs)

        with patch.dict(os.environ, {"LC_ALL": "zh_CN.UTF-8"}), patch.object(self, "fake_run", spy):
            self.build()
        expected_payload_lc = olb.otc.mtools_subprocess_env({"LC_ALL": "C"}).get("LC_ALL", "C")
        self.assertEqual(locales, {"defconfig": "C", "kernel": "C", "payload": expected_payload_lc})

    def test_build_env_injects_git_safe_dir_python311_and_clt_xnu_shim(self) -> None:
        py_bin = self.workspace / "toolchain/python/bin/python3"
        py_bin.parent.mkdir(parents=True, exist_ok=True)
        py_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        py_bin.chmod(0o755)
        captured_envs: dict[str, dict[str, str]] = {}
        original = self.fake_run

        def spy(cmd, *args, **kwargs):
            if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
                captured_envs[cmd[1]] = dict(kwargs["env"])
            return original(cmd, *args, **kwargs)

        with patch.object(olb, "discover_python311", return_value=py_bin), \
             patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
             patch.object(olb.otc, "has_clt_xnu_shim", return_value=True), \
             patch.object(self, "fake_run", spy):
            self.build()

        self.assertIn("kernel", captured_envs)
        kenv = captured_envs["kernel"]
        # 1. safe.directory=* injected via GIT_CONFIG_COUNT
        cnt = int(kenv.get("GIT_CONFIG_COUNT", "0"))
        pairs = {(kenv.get(f"GIT_CONFIG_KEY_{i}"), kenv.get(f"GIT_CONFIG_VALUE_{i}")) for i in range(cnt)}
        self.assertIn(("safe.directory", "*"), pairs)
        # 2. Python 3.11+ dir placed ahead of /usr/bin in PATH
        path_parts = kenv["PATH"].split(":")
        self.assertIn(str(py_bin.parent), path_parts)
        self.assertLess(path_parts.index(str(py_bin.parent)), path_parts.index("/usr/bin"))
        # 3. CLT XNU shim env vars activated when full Xcode is absent
        shim = olb.otc.clt_xnu_shim_paths(self.workspace)
        self.assertEqual(Path(kenv["UNIXNU_KERNEL_SDK"]).resolve(), shim["sdk"].resolve())
        self.assertEqual(Path(kenv["UNIXNU_KERNEL_TOOLS"]).resolve(), shim["tools_bin"].resolve())
        resolved_path_parts = [str(Path(p).resolve()) for p in path_parts if p]
        self.assertIn(str(shim["xcodebuild_bin"].resolve()), resolved_path_parts)

    def test_build_fetches_commit_without_unshallow_on_complete_repo(self) -> None:
        # Ensure .git/shallow does NOT exist (complete checkout)
        self.assertFalse((self.unixnu / ".git" / "shallow").exists())
        git_cmds: list[list[str]] = []
        original = self.fake_run
        target_sha = "deadbeef" * 5

        def spy(cmd, *args, **kwargs):
            if isinstance(cmd, list) and cmd[:1] == ["git"]:
                git_cmds.append(list(cmd))
                if "rev-parse" in cmd and "HEAD" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, self.upstream_sha + "\n", "")
                if "rev-parse" in cmd and "--verify" in cmd:
                    return subprocess.CompletedProcess(cmd, 1, "", "fatal: Needed a single revision")
                return subprocess.CompletedProcess(cmd, 0, "", "")
            return original(cmd, *args, **kwargs)

        with patch.object(self, "fake_run", spy), \
             patch.object(olb, "discover_llvm_bin", return_value=self.llvm_bin), \
             patch.object(olb, "discover_dtc", return_value=self.root / "dtc"), \
             patch.object(olb, "write_unixnu_local_toml", return_value=self.unixnu / "unixnu.local.toml"), \
             patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"), \
             patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
             patch.object(olb, "extract_payloads_from_fat32", return_value=("", [])), \
             patch.object(olb.subprocess, "run", side_effect=spy), \
             patch.object(olb.otc.subprocess, "run", side_effect=spy):
            (self.unixnu / "unixnu.local.toml").write_text("", encoding="utf-8")
            olb.build_from_source_tarball(
                source_tarball=self.tar,
                workspace=self.workspace,
                out_dir=self.root / "out-nonshallow",
                unixnu_commit=target_sha,
            )
        self.assertFalse(any("--unshallow" in c for c in git_cmds), f"must never pass --unshallow on complete repo: {git_cmds}")
        self.assertTrue(any(target_sha in c and "fetch" in c for c in git_cmds), f"expected direct commit fetch: {git_cmds}")


class BuilderImportTests(unittest.TestCase):
    def init(self, ws: Path, source: Path, kind: str) -> dict:
        with patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
             patch.object(olb, "discover_llvm_bin", return_value=None), \
             patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
            return olb.init_builder(workspace=ws, repo_dir=None, fw_dir=source / "fw",
                                    esp_dir=source if kind == "esp" else None,
                                    runtime_dir=source if kind == "runtime" else None,
                                    ipsw_url="", kc_pin="", skip_clone=True, skip_kernelcache=True)

    def fixtures(self, root: Path) -> tuple[Path, Path]:
        ws, source = root / "builder", root / "source"
        # Supply every input locally so init never needs the host firmware directory.
        (source / "fw").mkdir(parents=True)
        for name in ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn", "bdwlan.elf", "regdb.bin"):
            (source / "fw" / name).write_bytes(b"fixture")
        return ws, source

    def test_interrupted_copy_is_retried_without_reusing_partial_input(self) -> None:
        runtime = Path("work/UniXNU") / olb.RUNTIME_REL
        for kind, src_rel, dst_rel in (
            ("firmware", "fw/gen80900_gmu.bin", Path("inputs/gpu-firmware/gen80900_gmu.bin")),
            ("runtime", "data-128g.dbr", runtime / "data-128g.dbr"),
            ("esp", "EFI/UniXNU/Payloads/scratch-data.img", runtime / "data-306g.dbr"),
        ):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as td:
                ws, source = self.fixtures(Path(td))
                src, dst = source / src_rel, ws / dst_rel
                src.parent.mkdir(parents=True, exist_ok=True)
                src.write_bytes(b"complete fixture")
                copy = olb.shutil.copy2

                def interrupt(path, target):
                    if path != src:
                        return copy(path, target)
                    Path(target).write_bytes(b"partial")
                    raise OSError("interrupted copy")

                with patch.object(olb.shutil, "copy2", side_effect=interrupt):
                    with self.assertRaisesRegex(OSError, "interrupted copy"):
                        self.init(ws, source, kind)
                self.assertEqual(list(dst.parent.iterdir()), [])
                key = "imported_firmware" if kind == "firmware" else "imported_runtime"
                self.assertIn(dst.name, self.init(ws, source, kind)[key])
                self.assertEqual(dst.read_bytes(), b"complete fixture")
                src.write_bytes(b"different")
                self.assertNotIn(dst.name, self.init(ws, source, kind)[key])
                self.assertEqual(dst.read_bytes(), b"complete fixture")

    def test_publication_does_not_replace_a_concurrent_import(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ws, source = self.fixtures(Path(td))
            src = source / "data-96g.dbr"
            dst = ws / "work/UniXNU" / olb.RUNTIME_REL / src.name
            src.write_bytes(b"this import")
            copy = olb.shutil.copy2

            def competing_copy(path, target):
                result = copy(path, target)
                if path == src:
                    dst.write_bytes(b"other import")
                return result

            with patch.object(olb.shutil, "copy2", side_effect=competing_copy):
                with self.assertRaises(FileExistsError):
                    self.init(ws, source, "runtime")
            self.assertEqual(list(dst.parent.iterdir()), [dst])
            self.assertEqual(dst.read_bytes(), b"other import")


class RuntimeDataSeedTests(unittest.TestCase):
    def init(self, ws: Path, source: Path | None) -> dict:
        # Keep init from copying any firmware from the host's default directory.
        for group, files in (("gpu-firmware", ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn")),
                             ("wifi-bdf", ("bdwlan.elf", "regdb.bin"))):
            folder = ws / "inputs" / group
            folder.mkdir(parents=True, exist_ok=True)
            for name in files:
                (folder / name).touch()
        with patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
             patch.object(olb, "discover_llvm_bin", return_value=ws / "llvm"), \
             patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
            return olb.init_builder(workspace=ws, repo_dir=None, fw_dir=None, esp_dir=None,
                                    runtime_dir=source, ipsw_url="", kc_pin="",
                                    skip_clone=True, skip_kernelcache=True)

    def test_missing_runtime_explains_init_sources(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ws = Path(td) / "Owner's builder"
            status = self.init(ws, None)
            self.assertFalse(status["ready"])
            self.assertIn("runtime:gpu_addon", status["missing"])
            self.assertIn("runtime:owner_trust_cache", status["missing"])
            self.assertIn("runtime:data_ramdisk", status["missing"])
            hint = next(part for part in status["remediation"].split("`") if part.startswith("sudo "))
            command = shlex.split(hint)
            self.assertEqual(command[:3], ["sudo", "opd-updater", "init-builder"])
            self.assertIn("--workspace", command)
            self.assertEqual(command[command.index("--workspace") + 1], str(ws))
            for flag in ("--runtime-dir", "--esp-dir"):
                self.assertIn(flag, status["remediation"])

    def test_init_preserves_final_data_seed_and_reuses_it(self) -> None:
        # BUILD_FROM_SOURCE.md step 4. build-data-seed also leaves a 2 GiB base.
        for size in (96, 128, 306):
            for with_base in (False, True):
                with self.subTest(size=size, with_base=with_base), tempfile.TemporaryDirectory() as td:
                    root = Path(td)
                    ws = root / "builder"
                    name = f"data-{size}g.dbr"
                    (root / name).write_bytes(b"final")
                    if with_base:
                        (root / "data-ram2g.dbr").write_bytes(b"base")
                    status = self.init(ws, root)
                    self.assertNotIn("runtime:data_ramdisk", status["missing"])
                    self.assertIn(name, status["imported_runtime"])
                    unixnu = ws / "work" / "UniXNU"
                    dest = unixnu / olb.RUNTIME_REL / name
                    self.assertEqual(dest.read_bytes(), b"final")
                    self.assertEqual(olb.find_runtime_payloads(ws)["data_ramdisk"], dest)
                    self.assertIn(f'data_ramdisk = "{olb.RUNTIME_REL / name}"',
                                  (unixnu / "unixnu.local.toml").read_text())
                    (root / name).write_bytes(b"changed")
                    self.assertNotIn(name, self.init(ws, root)["imported_runtime"])
                    self.assertEqual(dest.read_bytes(), b"final")

    def test_ambiguous_final_seeds_do_not_fall_back_to_the_base(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for name in ("data-96g.dbr", "data-128g.dbr", "data-ram2g.dbr"):
                (root / name).write_bytes(b"seed")
            with self.assertRaisesRegex(ValueError, "Multiple Data seeds"):
                self.init(root / "builder", root)
            self.assertFalse((root / "builder/work/UniXNU/unixnu.local.toml").exists())
            rt = root / "builder/work/UniXNU" / olb.RUNTIME_REL
            for size in (96, 128):
                (rt / f"data-{size}g.dbr").touch()
            with patch.dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD=""):
                status = olb.check_builder(root / "builder", None)
            self.assertFalse(status["ready"])
            self.assertIn("Multiple Data seeds", str(status["missing"]))


class InstalledCameraRecordTests(unittest.TestCase):
    """init_builder imports the trust bundle from the ESP; the OPDCameras installed on the tablet go into the camera
    record next to it, so the builds made from it keep trusting them."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.workspace = self.root / "builder"
        self.runtime_src = self.root / "runtime-src"
        self.runtime_src.mkdir()
        module = struct.pack("<I16sI", 2, uuid.uuid4().bytes, 1) + b"\x88" * 20 + bytes([2, 0, 0, 0])
        (self.runtime_src / "opd2515-owner-trust-gpu.bundle").write_bytes(struct.pack("<II", 1, 8) + module)
        self.users = self.root / "Users"
        self.camera = self.users / "macos/Library/OPDCamera/OPDCamera.systemextension"
        (self.camera / "Contents/MacOS").mkdir(parents=True)
        (self.camera / "Contents/MacOS/OPDCamera").write_bytes(b"\xcf\xfa\xed\xfe")
        self.rt = self.workspace / "work/UniXNU" / olb.RUNTIME_REL

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def init(self, cdhash: str | None, fw_dir: Path | None = None) -> dict:
        def codesign(cmd, **kwargs):
            if cmd[0] != "codesign":
                return REAL_RUN(cmd, **kwargs)
            if cdhash is None:
                raise subprocess.CalledProcessError(1, cmd, "", "code object is not signed at all")
            return subprocess.CompletedProcess(cmd, 0, "", f"Identifier=org.unixnu.opd-camera\nCDHash={cdhash}\n")

        installed = olb.installed_cameras(self.users)
        with patch.object(subprocess, "run", side_effect=codesign), \
                patch.object(olb, "installed_cameras", return_value=installed), \
                patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
                patch.object(olb, "discover_llvm_bin", return_value=None), \
                patch.object(olb, "check_builder", return_value={}), \
                patch("sys.stderr", new_callable=io.StringIO) as err:
            status = olb.init_builder(workspace=self.workspace, repo_dir=None, fw_dir=fw_dir, esp_dir=None,
                                      runtime_dir=self.runtime_src, ipsw_url="", kc_pin="", skip_clone=True,
                                      skip_kernelcache=True)
        status["stderr"] = err.getvalue()
        return status

    def record(self) -> list[str]:
        return (self.rt / "opd2515-owner-trust-gpu.camera").read_text().split()

    def test_installed_cameras_lists_each_users_extension(self) -> None:
        self.assertEqual(olb.installed_cameras(self.users), [self.camera])
        self.assertEqual(olb.installed_cameras(self.root / "nobody"), [])

    def test_the_installed_camera_is_recorded_with_the_imported_trust_bundle(self) -> None:
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n")
        status = self.init("88" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20])
        self.assertEqual(status["camera_warnings"], [])

        # Another OPDCamera installed later: recorded, and the log says the imported bundle does not trust it.
        status = self.init("e7" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20, "e7" * 20])
        self.assertIn("e7" * 20 + " is not in the imported trust bundle", status["stderr"])

        # The --runtime-dir record gained a camera: merged into the existing record, nothing dropped.
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n" + "bb" * 20 + "\n")
        self.init("88" * 20)
        self.assertEqual(self.record(), ["88" * 20, "aa" * 20, "bb" * 20, "e7" * 20])

    def test_recording_cameras_keeps_the_imported_firmware_in_the_status(self) -> None:
        """The camera records and the firmware files init imports are reported apart: the status lists the firmware
        file names and stays JSON, with or without a camera record in --runtime-dir."""
        fw = self.root / "fw"
        fw.mkdir()
        (fw / "regdb.bin").write_bytes(b"regdb")
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\n")
        status = self.init("88" * 20, fw)
        self.assertEqual(status["imported_firmware"], ["regdb.bin"])
        json.dumps({k: v for k, v in status.items() if k != "stderr"})

        (self.workspace / "inputs/wifi-bdf/regdb.bin").unlink()
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").unlink()
        status = self.init("88" * 20, fw)
        self.assertEqual(status["imported_firmware"], ["regdb.bin"])

    def test_a_malformed_record_is_a_warning_in_the_log(self) -> None:
        self.rt.mkdir(parents=True)
        (self.rt / "opd2515-owner-trust-gpu.camera").write_text("not a hash\n")
        (self.runtime_src / "opd2515-owner-trust-gpu.camera").write_text("aa" * 20 + "\nalso not a hash\n")
        status = self.init("88" * 20)
        self.assertIn("WARNING: ", status["stderr"])
        self.assertIn(":1: not a 40-hex CDHash: 'not a hash'", status["stderr"])
        self.assertNotIn("Traceback", status["stderr"])
        self.assertEqual((self.rt / "opd2515-owner-trust-gpu.camera").read_text(), "not a hash\n")

        (self.rt / "opd2515-owner-trust-gpu.camera").unlink()
        status = self.init("88" * 20)
        self.assertIn(":2: not a 40-hex CDHash: 'also not a hash'", status["stderr"])
        self.assertIn("its cameras are not merged", status["stderr"])
        self.assertEqual(self.record(), ["88" * 20])

    def test_an_unreadable_camera_is_a_warning_in_the_log(self) -> None:
        status = self.init(None)
        self.assertFalse((self.rt / "opd2515-owner-trust-gpu.camera").exists())
        self.assertIn("WARNING: cannot read the CDHash of", status["stderr"])
        self.assertIn("WARNING: no installed OPDCamera found", status["stderr"])
        shutil.rmtree(self.users)
        status = self.init("88" * 20)
        self.assertIn("none in any user's Library/OPDCamera", status["stderr"])


class KernelcacheSelectionTests(unittest.TestCase):
    """Synthetic UniversalMac IPSW with the device order reported in issue #78."""

    def fetch(self, include_target: bool, *, pin_mode: str = "default",
              target_entry: str = "kernelcache.release.mac17j") -> None:
        import hashlib
        import plistlib
        import zipfile

        def der(tag: int, data: bytes) -> bytes:
            return bytes((tag, len(data))) + data

        def im4p(payload: bytes) -> bytes:
            return der(0x30, der(0x16, b"IM4P") + der(0x16, b"krnl")
                       + der(0x16, b"fixture") + der(4, payload))

        def identity(path, device, behavior, chip, board):
            return {
                "Info": {"DeviceClass": device, "RestoreBehavior": behavior},
                "ApChipID": chip, "ApBoardID": board,
                "Manifest": {"KernelCache": {"Info": {"Path": path}}},
            }

        identities = [
            identity("kernelcache.release.mac14j", "j414ap", "Erase", "0x6020", "0x04"),
            identity("kernelcache.release.decoy-update", "k114cap", "Update", "0x6050", "0x04"),
            identity("kernelcache.release.decoy-chip", "k114cap", "Erase", "0x6051", "0x04"),
            identity("kernelcache.release.decoy-board", "k114cap", "Erase", "0x6050", 5),
        ]
        if include_target:
            identities.append(identity(target_entry, "k114cap", "Erase", "0x6050", 4))
        manifest = plistlib.dumps({"BuildIdentities": identities})
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as tf:
            tf.writestr("BuildManifest.plist", manifest)
            for item in identities:
                name = item["Manifest"]["KernelCache"]["Info"]["Path"]
                tf.writestr(name, im4p(name.encode("ascii")))
        ipsw = archive.getvalue()
        target = target_entry if include_target or pin_mode == "default" else "kernelcache.release.mac14j"
        decoded = b"\xcf\xfa\xed\xfe" + target.encode("ascii")
        actual_digest = hashlib.sha256(decoded).hexdigest()
        default_pin = actual_digest if pin_mode == "default" else olb.DEFAULT_KERNELCACHE_PIN
        expected_pin = "" if pin_mode == "none" else actual_digest
        decompressed_entries = []

        def read_range(url, start, end, **kwargs):
            return ipsw[start:end + 1]

        def decompress(args, *, check):
            payload = Path(args[args.index("-i") + 1]).read_bytes()
            decompressed_entries.append(payload.decode("ascii"))
            Path(args[args.index("-o") + 1]).write_bytes(b"\xcf\xfa\xed\xfe" + payload)

        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "kernelcache.decompressed"
            with (patch.object(olb, "DEFAULT_KERNELCACHE_PIN", default_pin),
                  patch.object(olb, "_http_content_length", return_value=len(ipsw)),
                  patch.object(olb, "_http_range", side_effect=read_range),
                  patch.object(olb.subprocess, "run", side_effect=decompress)):
                if not include_target and pin_mode == "default":
                    with self.assertRaisesRegex(RuntimeError, "k114cap"):
                        olb.fetch_apple_kernelcache(
                            out_path=out, ipsw_url="https://example.invalid/fixture.ipsw",
                            expected_sha256=expected_pin,
                        )
                    self.assertFalse(out.exists())
                    self.assertEqual(decompressed_entries, [])
                else:
                    result = olb.fetch_apple_kernelcache(
                        out_path=out, ipsw_url="https://example.invalid/fixture.ipsw",
                        expected_sha256=expected_pin,
                    )
                    self.assertEqual(out.read_bytes(), decoded)
                    self.assertEqual(result["sha256"], actual_digest)
                    self.assertEqual(decompressed_entries, [target])

    def test_default_pin_uses_mac17j_even_when_mac14j_is_first(self) -> None:
        self.fetch(include_target=True)

    def test_default_pin_requires_the_opd2515_kernelcache_entry(self) -> None:
        self.fetch(include_target=False)

    def test_custom_pin_falls_back_when_target_identity_is_absent(self) -> None:
        self.fetch(include_target=False, pin_mode="custom")

    def test_target_metadata_selects_manifest_path_with_custom_or_no_pin(self) -> None:
        for pin_mode in ("custom", "none", "default"):
            with self.subTest(pin_mode=pin_mode):
                self.fetch(include_target=True, pin_mode=pin_mode,
                           target_entry="Firmware/kernelcache.release.mac17j")


class SafeExtractTarballTests(unittest.TestCase):
    def _make_tar(self, path: Path, files: dict[str, bytes]) -> None:
        with tarfile.open(path, "w:gz") as tf:
            for name, data in files.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tf.addfile(info, io.BytesIO(data))

    def test_github_archive_wrapper_clean_extracts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tar = root / "gh-main.tar.gz"
            prefix = "OPPO-Pad-Mini-macOS-Release-14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910"
            self._make_tar(tar, {
                f"{prefix}/LICENSE": b"BSD\n",
                f"{prefix}/board/opd2515/board.toml": b"[board]\nname = \"opd2515\"\n",
                f"{prefix}/scripts/setup_build.sh": b"#!/usr/bin/env bash\n",
            })
            dest = root / "out"
            olb.safe_extract_tarball(tar, dest)
            self.assertTrue((dest / prefix / "board/opd2515/board.toml").is_file())

    def test_github_archive_wrapper_rejects_nested_forbidden_dirs(self) -> None:
        for forbidden in ("inputs/gpu-firmware/gen80900_sqe.fw", "work/UniXNU/x", "out/boot.img", "capture/dump.bin", ".git/HEAD"):
            with self.subTest(forbidden=forbidden), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / "bad-gh.tar.gz"
                prefix = "OPPO-Pad-Mini-macOS-Release-14d30f5a"
                self._make_tar(tar, {
                    f"{prefix}/LICENSE": b"BSD\n",
                    f"{prefix}/{forbidden}": b"nope",
                })
                with self.assertRaisesRegex(ValueError, "Forbidden directory"):
                    olb.safe_extract_tarball(tar, root / "out")

    def test_top_level_dotfile_decoy_cannot_bypass_nested_forbidden_dirs(self) -> None:
        for forbidden in (".git/HEAD", "capture/dump.bin", "inputs/gpu-firmware/gen80900_sqe.fw"):
            with self.subTest(forbidden=forbidden), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / "decoy-gh.tar.gz"
                prefix = "OPPO-Pad-Mini-macOS-Release-14d30f5a"
                self._make_tar(tar, {
                    ".decoy": b"x",
                    f"{prefix}/LICENSE": b"BSD\n",
                    f"{prefix}/board/opd2515/board.toml": b"[board]\n",
                    f"{prefix}/{forbidden}": b"nope",
                })
                with self.assertRaisesRegex(ValueError, "Forbidden directory"):
                    olb.safe_extract_tarball(tar, root / "out")

    def test_hardlink_decoy_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tar = root / "hardlink-decoy.tar.gz"
            prefix = "OPPO-Pad-Mini-macOS-Release-14d30f5a"
            with tarfile.open(tar, "w:gz") as tf:
                lic = tarfile.TarInfo(f"{prefix}/LICENSE")
                lic.size = 4
                tf.addfile(lic, io.BytesIO(b"BSD\n"))
                lnk = tarfile.TarInfo("decoy")
                lnk.type = tarfile.LNKTYPE
                lnk.linkname = f"{prefix}/LICENSE"
                tf.addfile(lnk)
                bad = tarfile.TarInfo(f"{prefix}/.git/HEAD")
                bad.size = 4
                tf.addfile(bad, io.BytesIO(b"ref\n"))
            with self.assertRaisesRegex(ValueError, "Unsupported tar entry type"):
                olb.safe_extract_tarball(tar, root / "out")

    def test_symlink_chain_and_forbidden_bypass_are_rejected(self) -> None:
        cases = (
            ("chain-escape", [("wrapper/s1", ".."), ("wrapper/s1/s2", "..")]),
            ("forbidden-bypass", [("wrapper/sub", "."), ("wrapper/sub/inputs/evil", None)]),
        )
        for label, entries in cases:
            with self.subTest(label=label), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / f"{label}.tar.gz"
                with tarfile.open(tar, "w:gz") as tf:
                    for name, linktarget in entries:
                        ti = tarfile.TarInfo(name)
                        if linktarget is not None:
                            ti.type = tarfile.SYMTYPE
                            ti.linkname = linktarget
                            tf.addfile(ti)
                        else:
                            ti.size = 4
                            tf.addfile(ti, io.BytesIO(b"evil"))
                with self.assertRaisesRegex(ValueError, "Unsupported tar entry type"):
                    olb.safe_extract_tarball(tar, root / "out")

    def test_case_variant_forbidden_dirs_and_raw_dotdot_or_backslash_are_rejected(self) -> None:
        for forbidden in (".GIT/HEAD", ".Git/config", "Inputs/gpu-firmware/gen80900_sqe.fw", "Capture/dump.bin"):
            with self.subTest(forbidden=forbidden), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / "case-bad.tar.gz"
                prefix = "OPPO-Pad-Mini-macOS-Release-14d30f5a"
                self._make_tar(tar, {
                    f"{prefix}/LICENSE": b"BSD\n",
                    f"{prefix}/{forbidden}": b"nope",
                })
                with self.assertRaisesRegex(ValueError, "Forbidden directory"):
                    olb.safe_extract_tarball(tar, root / "out")

        for traversal in ("wrapper/foo/../bar", "wrapper\\evil.txt"):
            with self.subTest(traversal=traversal), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / "raw-bad.tar.gz"
                self._make_tar(tar, {traversal: b"nope"})
                with self.assertRaisesRegex(ValueError, "Tar-slip path traversal"):
                    olb.safe_extract_tarball(tar, root / "out")

        for variant_prefix, forbidden in (
            ("repo-14d30f5a", ".git/config"),
            ("REPO-14D30F5A", "inputs/gpu-firmware/gen80900_sqe.fw"),
            ("repo-14d30f5a", "capture/dump.bin"),
        ):
            with self.subTest(variant_prefix=variant_prefix, forbidden=forbidden), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                tar = root / "case-wrapper-bad.tar.gz"
                self._make_tar(tar, {
                    "Repo-14d30f5a/LICENSE": b"BSD\n",
                    "Repo-14d30f5a/board/opd2515/board.toml": b"[board]\n",
                    f"{variant_prefix}/{forbidden}": b"nope",
                })
                with self.assertRaisesRegex(ValueError, "Forbidden directory"):
                    olb.safe_extract_tarball(tar, root / "out")

    def test_ota_gpu_tar_env_handles_empty_builder_root_and_custom_unixnu(self) -> None:
        import prepare_runtime_inputs as pri

        with tempfile.TemporaryDirectory() as td:
            custom_ws = Path(td) / "custom-builder"
            unixnu_dir = custom_ws / "work" / "UniXNU"
            unixnu_dir.mkdir(parents=True)
            for raw_path in ("", ".:./bin::/usr/bin", "/usr/bin:/bin"):
                with self.subTest(raw_path=raw_path):
                    env = pri._ota_gpu_tar_env(
                        Path("OPDCamera-kit.tar.zst"),
                        unixnu_dir,
                        base_env={"PATH": raw_path, "OPD_OTA_BUILDER_ROOT": ""},
                    )
                    parts = env["PATH"].split(":")
                    for p in parts:
                        self.assertTrue(os.path.isabs(p), f"PATH must not contain relative entry: {p!r}")
                    self.assertIn(str(custom_ws.resolve() / "toolchain/bin"), parts)
                    self.assertIn("/Library/Application Support/OPDUpdater/builder/toolchain/bin", parts)
                    self.assertIn("/opt/homebrew/bin", parts)
                    self.assertIn("/usr/bin", parts)


class OtaToolchainSelfContainedTests(unittest.TestCase):
    def test_git_safe_env_appends_and_is_idempotent(self) -> None:
        import ota_toolchain as otc

        def pairs(env: dict[str, str]) -> list[tuple[str, str]]:
            n = int(env.get("GIT_CONFIG_COUNT", "0"))
            return [(env[f"GIT_CONFIG_KEY_{i}"], env[f"GIT_CONFIG_VALUE_{i}"]) for i in range(n)]

        env1 = otc.git_safe_env({"PATH": "/usr/bin"})
        self.assertIn(("safe.directory", "*"), pairs(env1))
        self.assertIn(("http.version", "HTTP/1.1"), pairs(env1))
        self.assertIn(("http.postBuffer", "524288000"), pairs(env1))

        # Preserves pre-existing entries and increments count without duplicating
        env2 = otc.git_safe_env({
            "GIT_CONFIG_COUNT": "1",
            "GIT_CONFIG_KEY_0": "http.sslVerify",
            "GIT_CONFIG_VALUE_0": "true",
        })
        p2 = pairs(env2)
        self.assertEqual(p2[0], ("http.sslVerify", "true"))
        self.assertIn(("safe.directory", "*"), p2)
        self.assertIn(("http.version", "HTTP/1.1"), p2)

        # Idempotent on repeated calls
        env3 = otc.git_safe_env(env2)
        self.assertEqual(env3["GIT_CONFIG_COUNT"], env2["GIT_CONFIG_COUNT"])

    def test_detect_dbr_seed_name_parses_dbrdisk1_header(self) -> None:
        import struct
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for gib, expected in ((2, "data-ram2g.dbr"), (64, "data-64g.dbr"), (96, "data-96g.dbr"), (128, "data-128g.dbr"), (150, "data-150g.dbr"), (306, "data-306g.dbr")):
                p = root / f"seed-{gib}.img"
                hdr = struct.pack("<8sIIQQ", b"DBRDISK1", 1, 4096, gib * (1024 ** 3), 10)
                p.write_bytes(hdr + b"\x00" * 64)
                got_name = otc.detect_dbr_seed_name(p)
                self.assertEqual(got_name, expected)
                # Round-trip invariant: every detected seed name MUST be accepted by find_runtime_payloads()
                ws = root / f"ws-{gib}"
                rt = ws / "work/UniXNU" / olb.RUNTIME_REL
                rt.mkdir(parents=True)
                (rt / got_name).write_bytes(b"seed")
                self.assertEqual(olb.find_runtime_payloads(ws)["data_ramdisk"], rt / got_name)

            bad = root / "not-dbr.img"
            bad.write_bytes(b"NOTDBR00" + b"\x00" * 64)
            self.assertEqual(otc.detect_dbr_seed_name(bad), "data-306g.dbr")

    def test_extract_firmwares_from_kernel_enforces_exact_pins(self) -> None:
        import firmware_pins as fp
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ws = root / "ws"
            pins_dir = root / "pins"
            pins_dir.mkdir()

            gmu_blob = otc.FIRMWARE_MAGICS["gen80900_gmu.bin"] + b"GMU_PAYLOAD_TEST_BYTES"
            sqe_blob = otc.FIRMWARE_MAGICS["gen80900_sqe.fw"] + b"SQE_PAYLOAD_TEST_BYTES"
            zap_blob = otc.FIRMWARE_MAGICS["gen80900_zap.mbn"] + b"ZAP_PAYLOAD_TEST_BYTES"
            bdf_blob = otc.FIRMWARE_MAGICS["bdwlan.elf"] + b"BDF_PAYLOAD_TEST_BYTES"
            reg_blob = otc.FIRMWARE_MAGICS["regdb.bin"] + b"REG_PAYLOAD_TEST_BYTES"

            def pin_line(name: str, data: bytes) -> str:
                return f"{hashlib.sha256(data).hexdigest()} {len(data)} {name}\n"

            (pins_dir / "gpu-firmware.pins").write_text(
                pin_line("gen80900_gmu.bin", gmu_blob)
                + pin_line("gen80900_sqe.fw", sqe_blob)
                + pin_line("gen80900_zap.mbn", zap_blob),
                encoding="utf-8",
            )
            (pins_dir / "wifi-bdf.pins").write_text(
                pin_line("bdwlan.elf", bdf_blob)
                + pin_line("regdb.bin", reg_blob),
                encoding="utf-8",
            )

            # Build synthetic kernel with a decoy magic prefix + real blobs + tampered regdb
            tampered_reg = otc.FIRMWARE_MAGICS["regdb.bin"] + b"TAMPERED_REGDB_BYTES!!"
            kernel = root / "kernel-stable.macho"
            kernel.write_bytes(
                b"\xcf\xfa\xed\xfe"
                + otc.FIRMWARE_MAGICS["gen80900_gmu.bin"] + b"DECOY_WRONG_HASH______"
                + b"\x00" * 16 + gmu_blob
                + b"\x00" * 16 + sqe_blob
                + b"\x00" * 16 + zap_blob
                + b"\x00" * 16 + bdf_blob
                + b"\x00" * 16 + tampered_reg
                + b"\x00" * 16
            )

            extracted = otc.extract_firmwares_from_kernel(
                kernel, ws, pins_dir,
                read_pins_fn=fp.read_pins,
                matches_pin_fn=fp.matches_pin,
            )
            self.assertEqual(
                sorted(extracted),
                ["bdwlan.elf", "gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn"],
            )
            self.assertEqual((ws / "inputs/gpu-firmware/gen80900_gmu.bin").read_bytes(), gmu_blob)
            self.assertFalse((ws / "inputs/wifi-bdf/regdb.bin").exists(), "tampered blob must be rejected")

    def test_extract_firmwares_from_kernel_supports_coloros_17_sqe_magic(self) -> None:
        import firmware_pins as fp
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ws = root / "ws"
            pins_dir = root / "pins"
            pins_dir.mkdir()

            alt_sqe_magic = otc.FIRMWARE_ALT_MAGICS["gen80900_sqe.fw"][0]
            sqe17_blob = alt_sqe_magic + b"COLOROS17_SQE_PAYLOAD_TEST_BYTES"
            sqe16_dummy = otc.FIRMWARE_MAGICS["gen80900_sqe.fw"] + b"COLOROS16_SQE_UNUSED"

            def pin_line(name: str, data: bytes) -> str:
                return f"{hashlib.sha256(data).hexdigest()} {len(data)} {name}\n"

            (pins_dir / "gpu-firmware.pins").write_text(
                pin_line("gen80900_sqe.fw", sqe16_dummy)
                + pin_line("gen80900_sqe.fw", sqe17_blob),
                encoding="utf-8",
            )

            kernel = root / "kernel-stable.macho"
            kernel.write_bytes(
                b"\xcf\xfa\xed\xfe"
                + alt_sqe_magic + b"DECOY_WRONG_HASH________________"
                + b"\x00" * 16 + sqe17_blob
                + b"\x00" * 16
            )

            extracted = otc.extract_firmwares_from_kernel(
                kernel, ws, pins_dir,
                read_pins_fn=fp.read_pins,
                matches_pin_fn=fp.matches_pin,
            )
            self.assertEqual(extracted, ["gen80900_sqe.fw"])
            self.assertEqual((ws / "inputs/gpu-firmware/gen80900_sqe.fw").read_bytes(), sqe17_blob)

    def test_check_builder_reports_clt_shim_and_missing_deps_honestly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ws = root / "ws"
            # Populate workspace files (UniXNU, kernelcache, firmwares, runtime payloads)
            (ws / "work/UniXNU").mkdir(parents=True)
            (ws / "work/UniXNU/unixnu").write_text("#!/usr/bin/env python3\n", encoding="utf-8")
            (ws / "apple-cache").mkdir(parents=True)
            (ws / "apple-cache/kernelcache.decompressed").write_bytes(b"\xcf\xfa\xed\xfe")
            for sub, names in (
                ("inputs/gpu-firmware", ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn")),
                ("inputs/wifi-bdf", ("bdwlan.elf", "regdb.bin")),
            ):
                (ws / sub).mkdir(parents=True)
                for n in names:
                    (ws / sub / n).write_bytes(b"ok")
            rt_dir = ws / "work/UniXNU" / olb.RUNTIME_REL
            rt_dir.mkdir(parents=True)
            (rt_dir / "opd2515-gpu-addon.bin").write_bytes(b"gpu")
            (rt_dir / "opd2515-owner-trust-gpu.bundle").write_bytes(b"trust")
            (rt_dir / "data-128g.dbr").write_bytes(b"dbr")

            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_tool = fake_bin / "tool"
            fake_tool.write_text("#!/bin/sh\n", encoding="utf-8")
            fake_tool.chmod(0o755)

            # Build matching pin manifests for synthetic fixtures (no size-threshold bypass!)
            pins_dir = root / "pins"
            pins_dir.mkdir()
            ok_sha = hashlib.sha256(b"ok").hexdigest()
            (pins_dir / "gpu-firmware.pins").write_text(
                "".join(f"{ok_sha} 2 {n}\n" for n in ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn")),
                encoding="utf-8",
            )
            (pins_dir / "wifi-bdf.pins").write_text(
                "".join(f"{ok_sha} 2 {n}\n" for n in ("bdwlan.elf", "regdb.bin")),
                encoding="utf-8",
            )

            # 1. Missing python3>=3.11, cmake, ninja, mtools, clt-xnu-sdk must all be reported
            with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}), \
                 patch.object(olb, "discover_python311", return_value=None), \
                 patch.object(olb, "discover_llvm_bin", return_value=fake_bin), \
                 patch.object(olb, "discover_dtc", return_value=fake_tool), \
                 patch.object(olb.otc, "discover_tool", return_value=None), \
                 patch.object(olb.otc, "has_clt_macos_sdk", return_value=(True, "27.3")), \
                 patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
                 patch.object(olb.otc, "has_clt_xnu_shim", return_value=False):
                res_missing = olb.check_builder(ws, pins_dir)
            self.assertFalse(res_missing["ready"])
            for dep in (
                "toolchain:python3>=3.11",
                "toolchain:cmake",
                "toolchain:ninja",
                "toolchain:mtools(mformat/mcopy)",
                "toolchain:clt-xnu-sdk(iig+iphoneos-shim)",
            ):
                self.assertIn(dep, res_missing["missing"])

            # 2. All present with CLT XNU shim (no full Xcode) -> ready=True, xcode_mode="clt-shim"
            with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}), \
                 patch.object(olb, "discover_python311", return_value=fake_tool), \
                 patch.object(olb, "discover_llvm_bin", return_value=fake_bin), \
                 patch.object(olb, "discover_dtc", return_value=fake_tool), \
                 patch.object(olb.otc, "discover_tool", return_value=fake_tool), \
                 patch.object(olb.otc, "has_clt_macos_sdk", return_value=(True, "27.3")), \
                 patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
                 patch.object(olb.otc, "has_clt_xnu_shim", return_value=True):
                res_ready = olb.check_builder(ws, pins_dir)
            self.assertTrue(res_ready["ready"], f"expected ready, missing={res_ready['missing']}")
            self.assertEqual(res_ready["xcode_mode"], "clt-shim")

            # 3. Truncated / 0-byte firmware MUST be rejected even when pins_dir=None (using repo pins)!
            (ws / "inputs/gpu-firmware/gen80900_gmu.bin").write_bytes(b"")
            with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}), \
                 patch.object(olb, "discover_python311", return_value=fake_tool), \
                 patch.object(olb, "discover_llvm_bin", return_value=fake_bin), \
                 patch.object(olb, "discover_dtc", return_value=fake_tool), \
                 patch.object(olb.otc, "discover_tool", return_value=fake_tool), \
                 patch.object(olb.otc, "has_clt_macos_sdk", return_value=(True, "27.3")), \
                 patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
                 patch.object(olb.otc, "has_clt_xnu_shim", return_value=True):
                res_corrupt = olb.check_builder(ws, None)
            self.assertFalse(res_corrupt["ready"])
            self.assertTrue(any("gen80900_gmu.bin" in m for m in res_corrupt["missing"]), res_corrupt["missing"])

    def test_download_verified_resumes_truncated_stream_and_verifies_sha256(self) -> None:
        import ota_toolchain as otc

        full_body = b"OPD2515_RESUMABLE_TOOLCHAIN_ARCHIVE_" * 4096  # ~147 KB
        expected_sha = hashlib.sha256(full_body).hexdigest()
        split_at = 50_000
        seen_ranges: list[str | None] = []

        class FakeResp(io.BytesIO):
            def __init__(self, data: bytes, status: int, headers: dict[str, str]):
                super().__init__(data)
                self.status = status
                self.headers = headers
            def __enter__(self):
                return self
            def __exit__(self, *args):
                return False

        def fake_urlopen(req, timeout=90, **kwargs):
            rng = req.get_header("Range")
            seen_ranges.append(rng)
            if rng is None:
                # Simulate proxy dropping connection mid-stream (EOF before Content-Length)
                return FakeResp(full_body[:split_at], 200, {"Content-Length": str(len(full_body))})
            self.assertEqual(rng, f"bytes={split_at}-")
            rest = full_body[split_at:]
            return FakeResp(
                rest,
                206,
                {
                    "Content-Length": str(len(rest)),
                    "Content-Range": f"bytes {split_at}-{len(full_body) - 1}/{len(full_body)}",
                },
            )

        with tempfile.TemporaryDirectory() as td:
            dst = Path(td) / "llvm.tar.zst"
            with patch.object(otc.urllib.request, "urlopen", side_effect=fake_urlopen), \
                 patch.object(otc.time, "sleep", return_value=None):
                out = otc.download_verified(["https://example.invalid/llvm.tar.zst"], dst, expected_sha, use_curl=False)
            self.assertEqual(out, dst)
            self.assertEqual(dst.read_bytes(), full_body)
            self.assertEqual(seen_ranges, [None, f"bytes={split_at}-"])

            # Tampered complete file MUST fail SHA-256 check and delete partial
            bad_dst = Path(td) / "bad.tar.zst"
            with patch.object(
                otc.urllib.request, "urlopen",
                return_value=FakeResp(b"tampered", 200, {"Content-Length": "8"}),
            ):
                with self.assertRaisesRegex(RuntimeError, "SHA-256 mismatch"):
                    otc.download_verified(["https://example.invalid/bad.tar.zst"], bad_dst, expected_sha, use_curl=False)
            self.assertFalse(bad_dst.exists())
            self.assertFalse((Path(td) / ".bad.tar.zst.part").exists())

    def test_download_verified_curl_falls_back_to_second_mirror_on_sha_mismatch(self) -> None:
        import ota_toolchain as otc

        good_body = b"VALID_ARCHIVE_FROM_MIRROR_2"
        expected_sha = hashlib.sha256(good_body).hexdigest()
        seen_urls: list[str] = []

        def fake_curl(url, part, expected, **_kwargs):
            seen_urls.append(url)
            if "mirror1" in url:
                part.write_bytes(b"<html>502 Bad Gateway</html>")
                return True, ""
            part.write_bytes(good_body)
            return True, ""

        with tempfile.TemporaryDirectory() as td:
            dst = Path(td) / "bison.tar.gz"
            with patch.object(otc, "_download_with_curl", side_effect=fake_curl):
                out = otc.download_verified(
                    ["https://mirror1.invalid/bison.tar.gz", "https://mirror2.invalid/bison.tar.gz"],
                    dst, expected_sha, use_curl=True,
                )
            self.assertEqual(out, dst)
            self.assertEqual(dst.read_bytes(), good_body)
            self.assertEqual(seen_urls, [
                "https://mirror1.invalid/bison.tar.gz",
                "https://mirror2.invalid/bison.tar.gz",
            ])

    def test_gpu_build_env_rejects_old_bison_and_bootstrap_skips_git_repo_and_bad_sdk(self) -> None:
        import prepare_runtime_inputs as pri
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fake_bin = root / "bin"
            fake_bin.mkdir()
            for tool in ("rustup", "cargo", "rustc", "xcrun", "ninja", "bison", "glslangValidator",
                         "glslc", "spirv-val", "llvm-as", "llvm-objcopy"):
                p = fake_bin / tool
                p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                p.chmod(0o755)

            def fake_run(args, **_kwargs):
                a = list(args)
                if a[:2] == ["xcrun", "--sdk"]:
                    return subprocess.CompletedProcess(a, 0, "27.3\n", "")
                if a[:2] == ["bison", "--version"]:
                    return subprocess.CompletedProcess(a, 0, "bison (GNU Bison) 2.3\n", "")
                return subprocess.CompletedProcess(a, 0, "", "")

            with patch.object(pri.subprocess, "run", side_effect=fake_run):
                with self.assertRaisesRegex(RuntimeError, "Bison >= 3.7"):
                    pri.gpu_build_environment({"PATH": str(fake_bin), "HOME": str(root)})

        # Verify bootstrap_gpu_toolchain sets 0o755 on moved glslang directory
        with tempfile.TemporaryDirectory() as td:
            ws = Path(td) / "ws"
            tar_path = Path(td) / "glslang.tar.gz"
            with tarfile.open(tar_path, "w:gz") as tf:
                data = b"#!/bin/sh\nexit 0\n"
                info = tarfile.TarInfo("bin/glslangValidator")
                info.size = len(data)
                info.mode = 0o755
                tf.addfile(info, io.BytesIO(data))
            (ws / "toolchain/bison/bin").mkdir(parents=True)
            bison_p = ws / "toolchain/bison/bin/bison"
            bison_p.write_text("#!/bin/sh\necho 'bison (GNU Bison) 3.8.2'\n", encoding="utf-8")
            bison_p.chmod(0o755)
            (ws / "toolchain/cargo/bin").mkdir(parents=True)
            rustc_p = ws / "toolchain/cargo/bin/rustc"
            sr = ws / "fake-sysroot"
            (sr / "lib/rustlib/src/rust/library/core/src").mkdir(parents=True)
            (sr / "lib/rustlib/src/rust/library/core/src/lib.rs").write_text("", encoding="utf-8")
            rustc_p.write_text(f"#!/bin/sh\necho {shlex.quote(str(sr))}\n", encoding="utf-8")
            rustc_p.chmod(0o755)

            with patch.object(otc, "download_verified", return_value=tar_path), \
                 patch.object(otc, "discover_tool", side_effect=lambda _w, n, **k: bison_p if n == "bison" else None):
                otc.bootstrap_gpu_toolchain(ws)
            mode = (ws / "toolchain/glslang").stat().st_mode & 0o777
            self.assertEqual(mode, 0o755, f"expected 0o755 on toolchain/glslang, got {oct(mode)}")

    def test_scripts_never_write_pycache_into_app_bundle_dir(self) -> None:
        # Running ota_local_build.py or prepare_runtime_inputs.py from a copied app dir must write zero __pycache__.
        with tempfile.TemporaryDirectory() as td:
            ota_dir = Path(td) / "ota"
            ota_dir.mkdir()
            for name in ("ota_local_build.py", "ota_toolchain.py", "firmware_pins.py", "prepare_runtime_inputs.py"):
                shutil.copy2(ROOT / "scripts" / name, ota_dir / name)
            for script in ("ota_local_build.py", "prepare_runtime_inputs.py"):
                res = subprocess.run(
                    [sys.executable, str(ota_dir / script), "--help"],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
            self.assertFalse((ota_dir / "__pycache__").exists(), "signed app ota/ dir must never receive __pycache__")

    def test_init_builder_ensures_clt_before_clone_and_preserves_prestaged_out(self) -> None:
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            ws = Path(td) / "builder"
            # Pre-stage runtime payload & RSA-3072 owner key before UniXNU is cloned
            rt = ws / "work" / "UniXNU" / olb.RUNTIME_REL
            rt.mkdir(parents=True)
            (rt / "opd2515-gpu-addon.bin").write_bytes(b"PRESTAGED_GPU")
            policy_dir = ws / "work" / "UniXNU" / olb.ROOT_POLICY_REL
            policy_dir.mkdir(parents=True)
            (policy_dir / "owner.key").write_bytes(b"RSA3072_OWNER_KEY")

            events: list[str] = []

            def fake_ensure_clt(progress=None):
                events.append("ensure_clt")

            def fake_git_resilient(cmd, **_kwargs):
                if "clone" in cmd:
                    events.append("git_clone")
                    dst = Path(cmd[-1])
                    dst.mkdir(parents=True, exist_ok=True)
                    (dst / "unixnu").write_text("#!/usr/bin/env python3\n", encoding="utf-8")
                    (dst / ".git").mkdir(exist_ok=True)
                elif "submodule" in cmd:
                    events.append("submodule_update")

            def fake_sub_run(cmd, *args, **kwargs):
                if isinstance(cmd, list) and "submodule" in cmd and "status" in cmd:
                    # Simulate DarwinBoot initialized (' ') but AdrenoMetal uninitialized ('-')
                    return subprocess.CompletedProcess(cmd, 0, " abc drivers/DarwinBoot\n-def drivers/AdrenoMetal\n", "")
                return subprocess.CompletedProcess(cmd, 0, "", "")

            with patch.object(otc, "ensure_clt_installed", side_effect=fake_ensure_clt), \
                 patch.object(otc, "run_git_resilient", side_effect=fake_git_resilient), \
                 patch.object(otc, "bootstrap_kernel_toolchain", return_value={}), \
                 patch.object(olb, "ensure_workspace_root_policies", return_value=None), \
                 patch.object(olb, "discover_llvm_bin", return_value=None), \
                 patch.object(olb.subprocess, "run", side_effect=fake_sub_run), \
                 patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}):
                olb.init_builder(
                    workspace=ws, repo_dir=None, fw_dir=None, esp_dir=None, runtime_dir=None,
                    ipsw_url="", kc_pin="", skip_clone=False, skip_kernelcache=True,
                    bootstrap_toolchain=True,
                )

            self.assertEqual(events[:3], ["ensure_clt", "git_clone", "submodule_update"])
            self.assertEqual((ws / "work/UniXNU" / olb.RUNTIME_REL / "opd2515-gpu-addon.bin").read_bytes(), b"PRESTAGED_GPU")
            self.assertEqual((ws / "work/UniXNU" / olb.ROOT_POLICY_REL / "owner.key").read_bytes(), b"RSA3072_OWNER_KEY")

    def test_download_verified_curl_recovers_from_stale_part_exit_22_and_ensure_clt_rejects_symlink(self) -> None:
        import ota_toolchain as otc

        good_body = b"FRESH_ARCHIVE_AFTER_STALE_416"
        expected_sha = hashlib.sha256(good_body).hexdigest()
        attempts: list[bool] = []

        class FakePopen:
            def __init__(self, cmd, **_kwargs):
                part_path = Path(cmd[cmd.index("-o") + 1])
                resumed = "-C" in cmd
                attempts.append(resumed)
                if resumed:
                    # Simulate HTTP 416 / curl exit 22 caused by oversized stale .part
                    self.returncode = 22
                    self.stderr = io.StringIO("curl: (22) The requested URL returned error: 416\n")
                else:
                    part_path.write_bytes(good_body)
                    self.returncode = 0
                    self.stderr = io.StringIO("")
            def poll(self):
                return self.returncode

        with tempfile.TemporaryDirectory() as td:
            dst = Path(td) / "ninja.zip"
            part = Path(td) / ".ninja.zip.part"
            part.write_bytes(b"OVERSIZED_STALE_CORRUPT_BYTES" * 10)
            with patch.object(otc.subprocess, "Popen", side_effect=FakePopen), \
                 patch.object(otc.time, "sleep", return_value=None):
                out = otc.download_verified(["https://single-url.invalid/ninja.zip"], dst, expected_sha, use_curl=True)
            self.assertEqual(out, dst)
            self.assertEqual(dst.read_bytes(), good_body)
            self.assertEqual(attempts, [True, False])

            # Also verify ensure_clt_installed rejects a symlink sentinel via O_NOFOLLOW
            victim = Path(td) / "victim"
            symlink_sentinel = Path(td) / "sentinel-link"
            symlink_sentinel.symlink_to(victim)
            with patch.object(otc, "has_clt_macos_sdk", return_value=(False, "")), \
                 patch.object(otc.os, "geteuid", return_value=0), \
                 patch.object(otc, "Path", return_value=symlink_sentinel):
                with self.assertRaises(OSError):
                    otc.ensure_clt_installed()
            self.assertFalse(victim.exists(), "O_NOFOLLOW must prevent creating symlink target")

    def test_download_verified_curl_preserves_part_on_transient_503_exit_22(self) -> None:
        import ota_toolchain as otc

        prefix = b"A" * 1024
        suffix = b"B" * 1024
        full = prefix + suffix
        expected_sha = hashlib.sha256(full).hexdigest()
        call_idx = 0

        class FakePopen503:
            def __init__(self, cmd, **_kwargs):
                nonlocal call_idx
                call_idx += 1
                part_path = Path(cmd[cmd.index("-o") + 1])
                self.stderr = io.StringIO("")
                if call_idx == 1:
                    # Must resume from pre-existing prefix, hit transient 503 (exit 22 without 416)
                    assert "-C" in cmd and part_path.read_bytes() == prefix
                    self.returncode = 22
                    self.stderr = io.StringIO("curl: (22) The requested URL returned error: 503\n")
                else:
                    # .part MUST STILL contain prefix (NOT deleted on 503!)
                    assert "-C" in cmd and part_path.read_bytes() == prefix
                    part_path.write_bytes(full)
                    self.returncode = 0
            def poll(self):
                return self.returncode

        with tempfile.TemporaryDirectory() as td:
            dst = Path(td) / "llvm.tar.zst"
            part = Path(td) / ".llvm.tar.zst.part"
            part.write_bytes(prefix)
            with patch.object(otc.subprocess, "Popen", side_effect=FakePopen503), \
                 patch.object(otc.time, "sleep", return_value=None):
                out = otc.download_verified(["https://single.invalid/llvm.tar.zst"], dst, expected_sha, use_curl=True)
            self.assertEqual(out, dst)
            self.assertEqual(dst.read_bytes(), full)
            self.assertEqual(call_idx, 2)

    def test_init_builder_swap_failure_restores_prestaged_out_and_owner_key(self) -> None:
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            ws = Path(td) / "builder"
            rt = ws / "work" / "UniXNU" / olb.RUNTIME_REL
            rt.mkdir(parents=True)
            (rt / "opd2515-gpu-addon.bin").write_bytes(b"PRESTAGED_GPU")
            policy_dir = ws / "work" / "UniXNU" / olb.ROOT_POLICY_REL
            policy_dir.mkdir(parents=True)
            (policy_dir / "owner.key").write_bytes(b"RSA3072_OWNER_KEY")

            def fake_git_clone(cmd, **_kwargs):
                dst = Path(cmd[-1])
                dst.mkdir(parents=True, exist_ok=True)
                (dst / "unixnu").write_text("#!/usr/bin/env python3\n", encoding="utf-8")

            real_replace = os.replace
            replace_calls = 0

            def failing_replace(src, dst):
                nonlocal replace_calls
                replace_calls += 1
                # Let backup move (unixnu_dst -> backup_tmp) succeed, fail the clone_tmp -> unixnu_dst swap!
                if replace_calls == 2:
                    raise OSError("simulated cross-device / permission swap failure")
                return real_replace(src, dst)

            with patch.object(otc, "run_git_resilient", side_effect=fake_git_clone), \
                 patch.object(olb.os, "replace", side_effect=failing_replace), \
                 patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}):
                with self.assertRaises(OSError):
                    olb.init_builder(
                        workspace=ws, repo_dir=None, fw_dir=None, esp_dir=None, runtime_dir=None,
                        ipsw_url="", kc_pin="", skip_clone=False, skip_kernelcache=True,
                        bootstrap_toolchain=False,
                    )
            # Rollback MUST restore unixnu_dst with pre-staged runtime + RSA-3072 owner key intact
            self.assertEqual((ws / "work/UniXNU" / olb.RUNTIME_REL / "opd2515-gpu-addon.bin").read_bytes(), b"PRESTAGED_GPU")
            self.assertEqual((ws / "work/UniXNU" / olb.ROOT_POLICY_REL / "owner.key").read_bytes(), b"RSA3072_OWNER_KEY")

    def test_prepare_runtime_inputs_v220_fallback_and_no_bootstrap_in_git_repo_or_bad_sdk(self) -> None:
        import prepare_runtime_inputs as pri
        import ota_toolchain as otc

        # 1. v2.2.0 -> v2.2.1 transition: prepare_runtime_inputs.py in dir without ota_toolchain.py finds app copy
        with tempfile.TemporaryDirectory() as td:
            daemon_dir = Path(td) / "daemon"
            app_ota_dir = Path(td) / "app_ota"
            daemon_dir.mkdir()
            app_ota_dir.mkdir()
            shutil.copy2(ROOT / "scripts/firmware_pins.py", daemon_dir / "firmware_pins.py")
            shutil.copy2(ROOT / "scripts/ota_toolchain.py", app_ota_dir / "ota_toolchain.py")
            with patch.object(sys, "path", []):
                pri._add_ota_helper_search_path(daemon_dir, app_ota_dir)
                self.assertIn(str(app_ota_dir), sys.path)

        # 2. prepare_ota_gpu() MUST NOT call bootstrap_gpu_toolchain when workspace has .git OR SDK is unsupported
        with tempfile.TemporaryDirectory() as td:
            for label, has_git, err_msg in (
                ("git_repo_checkout", True, "Missing GPU tools: rustup"),
                ("unsupported_sdk", False, "Unsupported macOS SDK 26.0"),
            ):
                with self.subTest(label=label):
                    ws = Path(td) / label
                    unixnu = ws / "work" / "UniXNU"
                    rt = unixnu / pri.RUNTIME_REL
                    rt.mkdir(parents=True)
                    (ws / "toolchain").mkdir()
                    if has_git:
                        (ws / ".git").mkdir()
                    (rt / "opd2515-gpu-addon.bin").write_bytes(b"NGPUADD2")
                    (rt / "opd2515-owner-trust-gpu.bundle").write_bytes(b"T")
                    board = ws / "board"
                    board.mkdir()
                    dest = ws / "stage"
                    dest.mkdir()
                    with patch.object(pri, "validate_trust_bundle", return_value=None), \
                         patch.object(pri, "gpu_component", return_value="oldrev"), \
                         patch.object(pri.subprocess, "check_output", return_value="newrev\n"), \
                         patch.object(pri, "gpu_build_environment", side_effect=RuntimeError(err_msg)), \
                         patch.object(otc, "bootstrap_gpu_toolchain") as mock_boot:
                        with self.assertRaisesRegex(RuntimeError, err_msg):
                            pri.prepare_ota_gpu(unixnu, board, dest)
                        mock_boot.assert_not_called()

    def test_fallback_target_conditionals_compiles_under_strict_werror(self) -> None:
        import ota_toolchain as otc

        clang = shutil.which("clang")
        if not clang:
            self.skipTest("clang not available")
        with tempfile.TemporaryDirectory() as td:
            inc = Path(td)
            (inc / "TargetConditionals.h").write_text(otc.FALLBACK_TARGET_CONDITIONALS_H, encoding="utf-8")
            probe_c = (
                '#include "TargetConditionals.h"\n'
                "#if TARGET_CPU_ARM64 || TARGET_CPU_ARM || TARGET_CPU_X86_64 || TARGET_CPU_X86 || TARGET_ABI_USES_IOS_VALUES\n"
                "int ok(void) { return TARGET_CPU_ARM64 + TARGET_CPU_ARM + TARGET_CPU_X86_64 + TARGET_CPU_X86; }\n"
                "#endif\n"
            )
            res = subprocess.run(
                [clang, "-x", "c", "-fsyntax-only", "-Werror", "-Wexpansion-to-defined", f"-I{inc}", "-"],
                input=probe_c, text=True, capture_output=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_download_verified_urllib_mismatched_206_restarts_cleanly_from_zero(self) -> None:
        import ota_toolchain as otc

        good_body = b"CLEAN_FULL_DOWNLOAD_AFTER_BAD_206"
        expected_sha = hashlib.sha256(good_body).hexdigest()
        seen_ranges: list[str | None] = []

        class FakeResp(io.BytesIO):
            def __init__(self, data: bytes, status: int, headers: dict[str, str]):
                super().__init__(data)
                self.status = status
                self.headers = headers
            def __enter__(self):
                return self
            def __exit__(self, *args):
                return False

        def fake_urlopen(req, timeout=90, **_kwargs):
            rng = req.get_header("Range")
            seen_ranges.append(rng)
            if rng is not None:
                # Server returns mismatched Content-Range offset (0 instead of 10)
                return FakeResp(b"WRONG_SLICE", 206, {"Content-Length": "11", "Content-Range": "bytes 0-10/33"})
            return FakeResp(good_body, 200, {"Content-Length": str(len(good_body))})

        with tempfile.TemporaryDirectory() as td:
            dst = Path(td) / "tool.tar.gz"
            (Path(td) / ".tool.tar.gz.part").write_bytes(b"0123456789")
            with patch.object(otc.urllib.request, "urlopen", side_effect=fake_urlopen):
                out = otc.download_verified(["https://example.invalid/tool.tar.gz"], dst, expected_sha, use_curl=False)
            self.assertEqual(out, dst)
            self.assertEqual(dst.read_bytes(), good_body)
            self.assertEqual(seen_ranges, ["bytes=10-", None])

    def test_gpu_build_env_prefers_keg_only_bison_over_usr_bin(self) -> None:
        import prepare_runtime_inputs as pri

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fake_keg = root / "homebrew_bison_bin"
            fake_keg.mkdir()
            fake_usr_tools = root / "other_tools"
            fake_usr_tools.mkdir()
            for tool in ("rustup", "cargo", "rustc", "xcrun", "ninja", "glslangValidator",
                         "glslc", "spirv-val", "llvm-as", "llvm-objcopy"):
                p = fake_usr_tools / tool
                p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                p.chmod(0o755)
            (fake_keg / "bison").write_text("#!/bin/sh\necho 'bison (GNU Bison) 3.8.2'\n", encoding="utf-8")
            (fake_keg / "bison").chmod(0o755)

            sr = root / "sysroot"
            (sr / "lib/rustlib/src/rust/library/core/src").mkdir(parents=True)
            (sr / "lib/rustlib/src/rust/library/core/src/lib.rs").write_text("", encoding="utf-8")

            def fake_run(args, env=None, **_kwargs):
                a = list(args)
                if a[:2] == ["xcrun", "--sdk"]:
                    return subprocess.CompletedProcess(a, 0, "27.3\n", "")
                if a[:2] == ["bison", "--version"]:
                    parts = (env or {}).get("PATH", "").split(":")
                    # Verify keg-only or workspace bison beats /usr/bin in PATH
                    if str(ws / "toolchain/bison/bin") in parts or "/opt/homebrew/opt/bison/bin" in parts:
                        bison_dir = str(ws / "toolchain/bison/bin") if str(ws / "toolchain/bison/bin") in parts else "/opt/homebrew/opt/bison/bin"
                        if "/usr/bin" not in parts or parts.index(bison_dir) < parts.index("/usr/bin"):
                            return subprocess.CompletedProcess(a, 0, "bison (GNU Bison) 3.8.2\n", "")
                    return subprocess.CompletedProcess(a, 0, "bison (GNU Bison) 2.3\n", "")
                if a[:2] == ["rustc", "+1.98.0"]:
                    return subprocess.CompletedProcess(a, 0, f"{sr}\n", "")
                return subprocess.CompletedProcess(a, 0, "", "")

            ws = root / "ws"
            # 1. Keg-only /opt/homebrew/opt/bison/bin MUST appear ahead of /usr/bin even when PATH starts with /usr/bin
            orig_is_dir = Path.is_dir
            def fake_is_dir(self_p):
                if str(self_p) == "/opt/homebrew/opt/bison/bin":
                    return True
                return orig_is_dir(self_p)

            orig_which = pri.shutil.which
            def fake_which(name, path=None):
                if name == "bison" and path and "/opt/homebrew/opt/bison/bin" in path.split(":"):
                    return "/opt/homebrew/opt/bison/bin/bison"
                return orig_which(name, path=path)

            with patch.object(Path, "is_dir", fake_is_dir), \
                 patch.object(pri.shutil, "which", side_effect=fake_which), \
                 patch.object(pri.subprocess, "run", side_effect=fake_run):
                env_out = pri.gpu_build_environment(
                    {"PATH": f"/usr/bin:/bin:{fake_usr_tools}", "HOME": str(root)},
                )
            parts = env_out["PATH"].split(":")
            self.assertIn("/opt/homebrew/opt/bison/bin", parts)
            self.assertLess(parts.index("/opt/homebrew/opt/bison/bin"), parts.index("/usr/bin"))

            # 2. Workspace toolchain/bison/bin MUST also appear ahead of /usr/bin
            (ws / "toolchain/bison/bin").mkdir(parents=True)
            shutil.copy2(fake_keg / "bison", ws / "toolchain/bison/bin/bison")
            with patch.object(pri.subprocess, "run", side_effect=fake_run):
                env_ws = pri.gpu_build_environment(
                    {"PATH": f"/usr/bin:/bin:{fake_usr_tools}", "HOME": str(root)},
                    workspace=ws,
                )
            ws_parts = env_ws["PATH"].split(":")
            self.assertLess(ws_parts.index(str(ws / "toolchain/bison/bin")), ws_parts.index("/usr/bin"))

    def test_autotools_builds_use_space_free_cwd_and_prefix_for_default_spaced_workspace(self) -> None:
        import ota_toolchain as otc

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ws = root / "Application Support" / "OPDUpdater" / "builder"
            dl_dir = ws / "toolchain" / "downloads"
            dl_dir.mkdir(parents=True)

            # Build synthetic mtools & bison archives
            mtools_tar = dl_dir / "mtools.tar.gz"
            with tarfile.open(mtools_tar, "w:gz") as tf:
                ti = tarfile.TarInfo("mtools-4.0.48/configure")
                ti.size = 10
                tf.addfile(ti, io.BytesIO(b"#!/bin/sh\n"))
            bison_tar = dl_dir / "bison.tar.gz"
            with tarfile.open(bison_tar, "w:gz") as tf:
                ti = tarfile.TarInfo("bison-3.8.2/configure")
                ti.size = 10
                tf.addfile(ti, io.BytesIO(b"#!/bin/sh\n"))

            seen_calls: list[tuple[list[str], str]] = []
            real_run = subprocess.run

            def fake_run(cmd, cwd=None, **kwargs):
                if cmd and (str(cmd[0]).endswith("tar") or str(cmd[0]).endswith("rustc")):
                    return real_run(cmd, cwd=cwd, **kwargs)
                seen_calls.append((list(cmd), str(cwd or "")))
                if cmd and cmd[0] == "./configure":
                    self.assertFalse(any(ch.isspace() for ch in str(cwd)), f"configure cwd must be space-free: {cwd!r}")
                    for arg in cmd:
                        if arg.startswith("--prefix="):
                            self.assertFalse(any(ch.isspace() for ch in arg), f"configure prefix must be space-free: {arg!r}")
                if cmd and cmd[0] == "make" and "mtools" in cmd:
                    (Path(cwd) / "mtools").write_bytes(b"#!/bin/sh\nexit 0\n")
                if cmd and cmd[0] == "make" and any(a.startswith("DESTDIR=") for a in cmd):
                    destdir = Path(next(a.split("=", 1)[1] for a in cmd if a.startswith("DESTDIR=")))
                    (destdir / "usr/local/bin").mkdir(parents=True, exist_ok=True)
                    (destdir / "usr/local/share/bison").mkdir(parents=True, exist_ok=True)
                    (destdir / "usr/local/bin/bison").write_bytes(b"#!/bin/sh\necho 'bison 3.8.2'\n")
                    (destdir / "usr/local/share/bison/yacc.c").write_text("/* skel */\n", encoding="utf-8")
                return subprocess.CompletedProcess(cmd, 0, "", "")

            # 1. mtools in spaced workspace
            fake_dtc = ws / "toolchain/bin/dtc"
            fake_dtc.parent.mkdir(parents=True, exist_ok=True)
            fake_dtc.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_dtc.chmod(0o755)
            with patch.object(otc, "download_verified", return_value=mtools_tar), \
                 patch.object(otc, "discover_tool", side_effect=lambda _w, n, **k: fake_dtc if n == "dtc" else None), \
                 patch.object(otc.subprocess, "run", side_effect=fake_run):
                otc._ensure_dtc_and_mtools(ws, dl_dir, None)
            self.assertTrue((ws / "toolchain/bin/mformat").exists())

            # 2. bison in spaced workspace -> wrapper exports BISON_PKGDATADIR pointing to spaced share/bison
            (ws / "toolchain/cargo/bin").mkdir(parents=True)
            sr = root / "sysroot"
            (sr / "lib/rustlib/src/rust/library/core/src").mkdir(parents=True)
            (sr / "lib/rustlib/src/rust/library/core/src/lib.rs").write_text("", encoding="utf-8")
            rustc_p = ws / "toolchain/cargo/bin/rustc"
            rustc_p.write_text(f"#!/bin/sh\necho {shlex.quote(str(sr))}\n", encoding="utf-8")
            rustc_p.chmod(0o755)
            fake_gl = ws / "toolchain/bin/glslangValidator"
            fake_gl.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_gl.chmod(0o755)

            with patch.object(otc, "download_verified", return_value=bison_tar), \
                 patch.object(otc, "discover_tool", side_effect=lambda _w, n, **k: fake_gl if n in ("glslangValidator", "glslc", "spirv-val") else None), \
                 patch.object(otc.subprocess, "run", side_effect=fake_run):
                otc.bootstrap_gpu_toolchain(ws)
            wrapper = (ws / "toolchain/bison/bin/bison").read_text(encoding="utf-8")
            self.assertIn("BISON_PKGDATADIR=", wrapper)
            self.assertIn("Application Support", wrapper)
            self.assertTrue((ws / "toolchain/bison/share/bison/yacc.c").is_file())

    def test_probe_mformat_healthy_and_ensure_mtools_rejects_lc_all_c_bug(self) -> None:
        """Issue #340: probe_mformat_healthy must respect caller env (not silently rewrite LC_ALL=C),
        catch OSError/SubprocessError cleanly, and _ensure_dtc_and_mtools must probe under LC_ALL=C
        so Homebrew mtools 4.0.51 is rejected and replaced by pinned mtools 4.0.48."""
        import ota_toolchain as otc
        import tarfile

        # 1. Missing/unexecutable binary returns (False, reason) instead of raising OSError
        ok_miss, reason_miss = otc.probe_mformat_healthy("/nonexistent/opd-mformat-does-not-exist", env={"LC_ALL": "C"})
        self.assertFalse(ok_miss)
        self.assertTrue(reason_miss)

        # 2. Timeout returns (False, reason) instead of raising TimeoutExpired
        with patch.object(otc.subprocess, "run", side_effect=subprocess.TimeoutExpired(["mformat"], 20)):
            ok_to, reason_to = otc.probe_mformat_healthy("mformat", env={"LC_ALL": "C"})
        self.assertFalse(ok_to)
        self.assertIn("timed out", reason_to)

        # 3. Caller's explicit LC_ALL=C env MUST be passed verbatim (never masked to UTF-8)
        seen_envs: list[dict[str, str]] = []
        def fake_mformat_run(cmd, env=None, **_kwargs):
            seen_envs.append(dict(env or {}))
            if Path(cmd[0]).name == "fsck_msdos":
                # Simulate macOS fsck_msdos failing whenever mformat ran under LC_ALL=C (Homebrew 4.0.51 bug)
                return subprocess.CompletedProcess(cmd, 8 if (env or {}).get("LC_ALL") == "C" else 0, "", "Invalid LFN")
            return subprocess.CompletedProcess(cmd, 0, "", "")

        with patch.object(otc.subprocess, "run", side_effect=fake_mformat_run):
            ok_c, _ = otc.probe_mformat_healthy("/opt/homebrew/bin/mformat", env={"LC_ALL": "C", "LANG": "C"})
        self.assertTrue(seen_envs)
        self.assertEqual(seen_envs[0].get("LC_ALL"), "C")
        if sys.platform == "darwin" and Path("/sbin/fsck_msdos").is_file():
            self.assertFalse(ok_c)

        # 4. _ensure_dtc_and_mtools MUST probe discovered mformat under LC_ALL=C and fall back to pinned 4.0.48
        with tempfile.TemporaryDirectory(prefix="opd-340-ensure-") as td:
            root = Path(td)
            ws = root / "ws"
            dl_dir = root / "dl"
            dl_dir.mkdir()
            fake_dtc = ws / "toolchain/bin/dtc"
            fake_dtc.parent.mkdir(parents=True)
            fake_dtc.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_dtc.chmod(0o755)
            bad_mf = root / "homebrew_mformat"
            bad_mf.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            bad_mf.chmod(0o755)

            mtools_tar = dl_dir / "mtools-4.0.48.tar.bz2"
            with tarfile.open(mtools_tar, "w:bz2") as tf:
                src_dir = root / "mtools-4.0.48"
                src_dir.mkdir()
                (src_dir / "configure").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                (src_dir / "configure").chmod(0o755)
                tf.add(src_dir, arcname="mtools-4.0.48")

            probed_locales: list[str | None] = []
            def fake_probe(mf_bin, env=None):
                probed_locales.append((env or {}).get("LC_ALL"))
                return False, "fsck_msdos rc=8: invalid LFN under LC_ALL=C"

            orig_run = otc.subprocess.run
            def fake_build_run(cmd, cwd=None, **kwargs):
                if cmd and Path(cmd[0]).name == "tar":
                    return orig_run(cmd, cwd=cwd, **kwargs)
                if cmd and cmd[0] == "make" and cwd:
                    out_bin = Path(cwd) / "mtools"
                    out_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                    out_bin.chmod(0o755)
                return subprocess.CompletedProcess(cmd, 0, "", "")

            dl_called = []
            def fake_dl(*args, **kwargs):
                dl_called.append(kwargs.get("label", ""))
                return mtools_tar

            with patch.object(otc, "discover_tool", side_effect=lambda _w, n, **k: fake_dtc if n == "dtc" else bad_mf), \
                 patch.object(otc, "probe_mformat_healthy", side_effect=fake_probe), \
                 patch.object(otc, "download_verified", side_effect=fake_dl), \
                 patch.object(otc.subprocess, "run", side_effect=fake_build_run):
                _dtc, built_mf = otc._ensure_dtc_and_mtools(ws, dl_dir, None)

            self.assertEqual(probed_locales, ["C"])
            self.assertEqual(dl_called, ["mtools 4.0.48"])
            self.assertEqual(built_mf, (ws / "toolchain/bin/mformat").resolve())


if __name__ == "__main__":
    unittest.main()
