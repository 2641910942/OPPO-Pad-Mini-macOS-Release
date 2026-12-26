# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the optional NativeMetal driver: the route of a boot, and the two runtime files it is added to."""
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import nativemetal as nm
import prepare_runtime_inputs as pri

ENTRY = '[[entry]]\npath = "Payloads/kernel.macho"\n'
TEMPLATE = (ROOT / "board/opd2515/configs/unixnu.toml.template").read_text(encoding="utf-8")
HASH = "76364b6fe14f180c20e172b4115fa3135996bbbc"


def addon(files):
    """An NGPUADD2 file as UniXNU's scripts/make-gpu-addon.py describes it, written here independently of nativemetal.py."""
    pad = lambda b: b + b"\0" * (-len(b) % 8)
    body = b""
    for name, mode, data in files:
        raw, packed = name.encode() + b"\0", zlib.compress(data, 1)
        body += struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)
    return b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body


def trust(modules):
    """A trust bundle: number of modules, their offsets, version-2 modules with entries of 24 bytes."""
    raw = [struct.pack("<I16sI", 2, bytes([i + 1]) * 16, len(hs)) + b"".join(bytes.fromhex(h) + b"\2\0\0\0" for h in sorted(hs))
           for i, hs in enumerate(modules)]
    head = 4 + 4 * len(raw)
    offsets = [head + sum(map(len, raw[:i])) for i in range(len(raw))]
    return struct.pack(f"<{len(raw) + 1}I", len(raw), *offsets) + b"".join(raw)


BASE = [("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"turnip" * 99),
        ("GPUBundles/NativeAdrenoMetal.primelist", 0o644, b"WindowServer\n"), ("sbin/BlueTool", 0o755, b"bt")]


class NativeMetalTests(unittest.TestCase):
    def test_route_replaces_stale_selectors(self):
        # Opd2515AgxAccelerator.cpp: agx_nm_route + agx_nmv2; "/" matches all processes.
        cfg = ENTRY + 'args = "gpuprobe=1 agx-nmone=1 agx-nmv2=Finder autologin=1"\n'
        self.assertEqual(nm.route(cfg), ENTRY + 'args = "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/"\n')

    def test_board_arguments_fit_and_keep_their_order(self):
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8"))
        args = " ".join(board["payload"]["kernel_args"])
        self.assertNotIn("agx-nm", args)  # the default driver stays the default
        cfg = nm.route(ENTRY + f'args = "{args}"\n')
        self.assertEqual(tomllib.loads(cfg)["entry"][0]["args"], args + " agx-nmone=0 agx-nmv2=/")

    def test_ram_only(self):
        with self.assertRaises(ValueError):
            nm.route(TEMPLATE)
        with self.assertRaises(ValueError):
            nm.route('[boot]\n')

    def test_l18_byte_limit_includes_selectors(self):
        suffix = " agx-nmone=0 agx-nmv2=/"
        room = 1019 - len(suffix)
        self.assertIn(suffix, nm.route(ENTRY + 'args = "' + 'x' * room + '"'))
        with self.assertRaises(ValueError):
            nm.route(ENTRY + 'args = "' + 'x' * (room - 1) + 'é"')
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE.replace("@KERNEL_ARGS@", "x" * (room + 1)), True)

    def test_reject_non_pack_modes(self):
        for mode in ("--build-only", "--audit-only"):
            result = subprocess.run(["bash", "scripts/build_and_audit.sh", mode,
                                     "--gpu-backend", "nativemetal"], cwd=ROOT,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("requires packing", result.stderr)

    def test_select_switches_one_entry_and_returns(self):
        for eol in ("\n", "\r\n"):
            cfg = TEMPLATE.replace("@KERNEL_ARGS@", "gpuprobe=1 autologin=1").replace("\n", eol)
            on = nm.select(cfg, True)
            args = {e["id"]: e.get("args") for e in tomllib.loads(on)["entry"]}
            self.assertEqual(args["macos-next"], "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/")
            self.assertEqual(args["macos-stable"], "gpuprobe=1 autologin=1")
            self.assertEqual(nm.select(on, True), on)
            self.assertEqual(nm.select(on, False), cfg)
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "macos-stable")
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "tools")

    def test_added_beside_the_default_driver_and_removed_again(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc, bundle = Path(td) / "gpu", Path(td) / "trust", Path(td) / "NMAdrenoMetal.bundle"
            old_gpu, old_trust = addon(BASE), trust([["11" * 20, "22" * 20], ["33" * 20]])
            gpu.write_bytes(old_gpu)
            tc.write_bytes(old_trust)
            for version, cdhash in ((b"one", HASH), (b"two" * 50, "ab" * 20)):  # the second one takes the place of the first
                (bundle / "Contents/MacOS").mkdir(parents=True, exist_ok=True)
                (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
                (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(version)
                nm.put_beside(gpu, tc, bundle, cdhash)
                meta, tmeta = pri.validate_gpu_addon(gpu), pri.validate_trust_bundle(tc)
                self.assertTrue(meta["has_native_adreno_metal"])
                self.assertEqual(meta["entries"], [f[0] for f in BASE] + ["GPUBundles/NMAdrenoMetal.bundle/Contents/Info.plist",
                                                                          "GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal"])
                self.assertEqual(gpu.read_bytes()[24:len(old_gpu)], old_gpu[24:])  # every other member as it was
                self.assertIn(version, zlib.decompress(gpu.read_bytes()[gpu.read_bytes().rindex(b"\x78\xda"):]))
                self.assertEqual(tmeta["entries_per_module"], [2, 1, 1])
                self.assertEqual(nm.trusted_hash(tc.read_bytes()), cdhash)
                self.assertEqual(tc.read_bytes()[-24:], bytes.fromhex(cdhash) + b"\2\0\0\0")
            self.assertEqual(nm.addon_without(gpu.read_bytes()), old_gpu)
            self.assertEqual(nm.trust_without(tc.read_bytes()), old_trust)
            self.assertEqual(sorted(p.name for p in Path(td).iterdir()), ["NMAdrenoMetal.bundle", "gpu", "trust"])

    def test_no_way_back_no_driver(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc = Path(td) / "gpu", Path(td) / "trust"
            tc.write_bytes(trust([["11" * 20]]))
            for missing in (0, 1):
                gpu.write_bytes(addon(BASE[:missing] + BASE[missing + 1:]))
                before = gpu.read_bytes()
                with self.assertRaisesRegex(ValueError, "way back"):
                    nm.put_beside(gpu, tc, Path(td), HASH)
                self.assertEqual(gpu.read_bytes(), before)
                self.assertIsNone(nm.trusted_hash(tc.read_bytes()))

    def test_unpublished_source_stops_before_any_download(self):
        with mock.patch.object(nm, "REVISION", "NOT-PUBLISHED-YET"), mock.patch.object(nm.subprocess, "run") as run, \
                self.assertRaisesRegex(SystemExit, "not public yet"):
            nm.build_bundle()
        run.assert_not_called()
        self.assertRegex(nm.REVISION, r"^([0-9a-f]{40}|NOT-PUBLISHED-YET)$")  # never a branch or a short id

    def test_documents_name_the_pinned_source(self):
        source = nm.SOURCE.removesuffix(".git")
        for name in ("docs/BUILD_FROM_SOURCE.md", "NOTICE"):
            text = (ROOT / name).read_text(encoding="utf-8")
            self.assertTrue(source in text, f"{name} does not name {source}")
            for commit in re.findall(re.escape(source) + r"/(?:tree|blob|commit)/([0-9A-Za-z-]+)", text):
                self.assertEqual(commit, nm.REVISION, name)


if __name__ == "__main__":
    unittest.main()
