#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only regression tests for sanitized diagnostic archive output."""
from __future__ import annotations

import contextlib
import io
import json
import plistlib
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import collect_logs


class CollectLogsTests(unittest.TestCase):
    def test_ipv6_redaction_handles_compressed_and_mapped_addresses(self) -> None:
        samples = {
            "fe80::abcd:1234%en5": "<LINK_LOCAL_V6%en5>",
            "2001:db8::1234": "<IPV6>",
            "::ffff:192.0.2.10": "<IPV6>",
            "2001:db8:0:0:abcd:0:0:1": "<IPV6>",
        }
        for address, expected in samples.items():
            with self.subTest(address=address):
                self.assertEqual(collect_logs.sanitize_text(f"address=[{address}]"),
                                 f"address=[{expected}]")
        self.assertEqual(collect_logs.sanitize_text("remote 2001:db8::1."), "remote <IPV6>.")
        self.assertEqual(collect_logs.sanitize_text("time=12:34:56.789 kernel=27.3 status=OK"),
                         "time=12:34:56.789 kernel=27.3 status=OK")

    def test_host_home_paths(self) -> None:
        inputs = {
            r"repo=C:\Users\Fixture Owner\Projects\opd": r"repo=C:\Users\<user>\Projects\opd",
            "repo=C:/Users/Fixture Owner/Projects/opd": "repo=C:/Users/<user>/Projects/opd",
            "tool.ssh=/home/fixture-owner/bin/ssh": "tool.ssh=/home/<user>/bin/ssh",
            "repo=/Users/fixture-owner/src/opd": "repo=/Users/<user>/src/opd",
            "repo=/Users/Shared/opd": "repo=/Users/Shared/opd",
        }
        for raw, expected in inputs.items():
            with self.subTest(raw=raw):
                self.assertEqual(collect_logs.sanitize_text(raw), expected)

    def test_archive_omits_ssh_target_and_host_from_error(self) -> None:
        target = "fixture-owner@lab-pad"
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "diag.zip"
            error = f"ssh: connect to host lab-pad port 22: Connection refused\n{target}: Permission denied"
            with patch.object(collect_logs, "discover_serial_ports", return_value=[]), \
                 patch.object(collect_logs.shutil, "which", return_value=None), \
                 patch.object(collect_logs, "collect_host_info", return_value=r"repo=C:\Users\Fixture Owner\opd"), \
                 patch.object(collect_logs, "run_cmd", return_value=(255, "", error)), \
                 contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(collect_logs.main(["--ssh", target, "--out", str(out)]), 0)
            with zipfile.ZipFile(out) as archive:
                members = {Path(name).name: archive.read(name).decode("utf-8") for name in archive.namelist()}
            joined = "\n".join(members.values())
            for private in ("fixture-owner", "Fixture Owner", "lab-pad"):
                self.assertNotIn(private, joined)
            self.assertIn("Connection refused", members["ssh-diag.txt"])
            self.assertIn("Permission denied", members["ssh-diag.txt"])
            self.assertIn("ssh_rc**: `255`", members["SUMMARY.md"])


    def test_successful_ssh_capture_redacts_all_saved_logs(self) -> None:
        target = "fixture-owner@lab-pad"
        reports_payload = (
            '{"summary": "proc=WeChat path=/Users/fixture-owner/app exc=EXC_BAD_ACCESS", '
            '"raw_crashes": {"WeChat-2026.ips": "{\\"procPath\\": \\"/Users/fixture-owner/WeChat\\"}"}}'
        )
        captures = [
            (0, f"macOS 27.3 on {target}", ""),
            (0, "peer=[2001:db8::1234] status=OK", ""),
            (0, "target=lab-pad log=pen-connected", ""),
            (0, "=== ps ===\n100 1 S 1.0 0.5 4096 00:10 /Users/fixture-owner/app", ""),
            (0, "2026-12-21 native-metal: ok on lab-pad", ""),
            (0, "2026-12-21 NativeAdrenoMetal info on lab-pad", ""),
            (0, reports_payload, ""),
        ]
        with tempfile.TemporaryDirectory() as td, patch.object(collect_logs, "run_cmd", side_effect=captures) as run:
            stage = Path(td)
            result = collect_logs.collect_ssh(target, stage)
            self.assertEqual(result["ssh_rc"], "0")
            self.assertEqual(result["ssh_target"], "<SSH_ENDPOINT>")
            self.assertEqual(result["raw_crashes_count"], "1")
            self.assertIn("ls -lan", run.call_args_list[0].args[0][-1])
            self.assertIn("macOS 27.3", (stage / "ssh-diag.txt").read_text(encoding="utf-8"))
            self.assertEqual((stage / "klog-current.log").read_text(encoding="utf-8"),
                             "peer=[<IPV6>] status=OK")
            self.assertEqual((stage / "companion-logs.txt").read_text(encoding="utf-8"),
                             "target=<SSH_ENDPOINT> log=pen-connected")
            self.assertIn("/Users/<user>/app", (stage / "process-snapshot.txt").read_text(encoding="utf-8"))
            self.assertIn("native-metal: ok on <SSH_ENDPOINT>", (stage / "unified-log-5m.txt").read_text(encoding="utf-8"))
            self.assertIn("NativeAdrenoMetal info on <SSH_ENDPOINT>", (stage / "gpu-metal-log.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/app", (stage / "reports-summary.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/WeChat", (stage / "crashes" / "WeChat-2026.ips").read_text(encoding="utf-8"))

    def test_gpu_memory_snapshot_retains_only_allowlisted_numeric_evidence(self) -> None:
        # Synthetic values from the format documented by XNU's
        # IOKitDiagnostics::serialize and OSMetaClass::serializeClassDictionary.
        fixture = plistlib.dumps({
            "IOKitDiagnostics": {
                "Pageable allocation": 8047435968,
                "IOMalloc allocation": 266611910,
                "Classes": {"AGXDeviceUserClient": 24, "AGXBoView": 4953,
                            "IOBufferMemoryDescriptor": 9683, "PrivateClass": 42},
            },
            "private_property": "/Users/fixture-owner/secret",
        }).decode()
        plugin = plistlib.dumps([{"MetalPluginName": "NativeAdrenoMetal",
                                 "private": "fixture-owner"}]).decode()
        system = ("kern.opd2515.build_info: release=v0.5.2 git=974cccd7 build_id=974cccd7-clean\n"
                  "hw.memsize: 11073089536\n"
                  "kern.boottime: { sec = 1760000000, usec = 0 }\n"
                  "kern.memorystatus_level: 7\n"
                  "kern.memorystatus_vm_pressure_level: 2\n")
        vm = 'Mach Virtual Memory Statistics: (page size of 4096 bytes)\nPages wired down: 2223918.\n'
        with patch.object(collect_logs, "_run_remote_or_local", side_effect=[
            (0, system, ""), (0, vm, ""), (0, fixture, ""), (0, plugin, ""),
        ]) as run:
            snapshot = collect_logs._capture_gpu_memory(None)
        self.assertEqual(snapshot["identity"]["build_id"], "974cccd7-clean")
        self.assertEqual(snapshot["sources"]["sysctl"]["status"], "ok")
        self.assertEqual(snapshot["identity"]["reported_metal_plugin"], "NativeAdrenoMetal")
        self.assertEqual(snapshot["metrics"]["wired_bytes"], 2223918 * 4096)
        self.assertEqual(snapshot["metrics"]["iokit_pageable_allocation_bytes"], 8047435968)
        self.assertEqual(snapshot["metrics"]["class_AGXBoView"], 4953)
        self.assertEqual(snapshot["metrics"]["class_AGXDeviceUserClient"], 24)
        self.assertEqual(snapshot["metrics"]["memorystatus_level"], 7)
        self.assertEqual(snapshot["metrics"]["memorystatus_vm_pressure_level"], 2)
        self.assertNotIn("fixture-owner", json.dumps(snapshot))
        self.assertNotIn("PrivateClass", json.dumps(snapshot))
        self.assertEqual(run.call_count, 4)
        self.assertTrue(all(call.args[1] is None for call in run.call_args_list))

    def test_gpu_memory_missing_or_malformed_sources_are_not_zero_or_raw_logs(self) -> None:
        base = ["ssh", "fixture-owner@lab-pad"]
        with patch.object(collect_logs, "_run_remote_or_local", side_effect=[
            (1, "hw.memsize: 1234\nkern.memorystatus_level: unknown", "private token"),
            (124, "Mach Virtual Memory Statistics: (page size of 4096 bytes)", "timeout"),
            (0, '<?xml version="1.0"?><plist><dict><key>fixture-owner</key>', ""), (1, "", "fixture-owner"),
        ]) as run:
            snapshot = collect_logs._capture_gpu_memory(base)
        self.assertNotIn("class_AGXBoView", snapshot["metrics"])
        self.assertNotIn("wired_bytes", snapshot["metrics"])
        self.assertNotIn("memorystatus_level", snapshot["metrics"])
        self.assertNotIn("fixture-owner", json.dumps(snapshot))
        self.assertEqual(snapshot["sources"]["iokit"]["status"], "unavailable")
        self.assertTrue(all(call.args[1] == base for call in run.call_args_list))

    def test_sysctl_partial_results_exclude_failed_transports(self) -> None:
        # Two unsupported pressure keys, three independently successful reads.
        output = ("kern.opd2515.build_info: build_id=974cccd7-clean\n"
                  "hw.memsize: 11073089536\n"
                  "kern.boottime: { sec = 1760000000, usec = 0 }\n")
        for rc in (2, 5, 124, 127, 255, -9):
            replies = [(rc, output, ""), (1, "", ""), (1, "", ""), (1, "", "")]
            with self.subTest(rc=rc), patch.object(collect_logs, "_run_remote_or_local", side_effect=replies):
                sample = collect_logs._capture_gpu_memory(["ssh", "fixture"])
                if rc == 2:
                    self.assertEqual(sample["identity"], {"build_id": "974cccd7-clean",
                                                          "boot_time_seconds": 1760000000})
                    self.assertEqual(sample["metrics"], {"physical_memory_bytes": 11073089536})
                    self.assertEqual(sample["sources"]["sysctl"]["status"], "partial")
                else:
                    self.assertEqual(sample["identity"], {})
                    self.assertEqual(sample["metrics"], {})
                    self.assertEqual(sample["sources"]["sysctl"]["status"], "unavailable")

    def test_ioreg_archive_shapes_and_malformed_plists(self) -> None:
        # Apple ioreg uses archive_scan (dict) by default and archive_search (array) with -r.
        root = {"IOKitDiagnostics": {"Classes": {"AGXBoView": 5}}}
        for shape in (root, [root]):
            self.assertEqual(collect_logs._plist_entries(plistlib.dumps(shape).decode()), [root])
        for malformed in (
            '<?xml version="1.0"?><plist><dict><key>private</key><date>bad-date</date></dict></plist>',
            '<?xml version="1.0"?><plist><key>orphan</key></plist>',
            '<?xml version="1.0" encoding="x-unknown"?><plist><dict/></plist>',
        ):
            with self.subTest(malformed=malformed):
                self.assertEqual(collect_logs._plist_entries(malformed), [])

    def test_gpu_memory_delta_requires_matching_identity_and_intersecting_metrics(self) -> None:
        identity = {"build_id": "974cccd7-clean", "boot_time_seconds": 1760000000,
                    "reported_metal_plugin": "NativeAdrenoMetal"}
        before = {"identity": identity, "metrics": {"wired_bytes": 1000, "class_AGXBoView": 10,
                                                    "class_AGXDeviceUserClient": 1}}
        after = {"identity": identity.copy(), "metrics": {"wired_bytes": 900, "class_AGXBoView": 20}}
        diff = collect_logs._compare_gpu_memory(before, after)
        self.assertEqual(diff["status"], "matched_sample_identity")
        self.assertEqual(diff["delta"], {"wired_bytes": -100, "class_AGXBoView": 10})
        for key, value in (("build_id", "a37fbc5a-clean"), ("boot_time_seconds", 1760000010),
                           ("reported_metal_plugin", "NMAdrenoMetal")):
            changed = {**after, "identity": {**identity, key: value}}
            self.assertEqual(collect_logs._compare_gpu_memory(before, changed)["status"], "identity_mismatch")
            self.assertNotIn("delta", collect_logs._compare_gpu_memory(before, changed))
        unknown = {**after, "identity": {"build_id": identity["build_id"]}}
        self.assertEqual(collect_logs._compare_gpu_memory(before, unknown)["status"], "identity_unavailable")

    def test_gpu_memory_archive_cli_local_and_ssh_repro(self) -> None:
        count = 0

        def fake_run(cmd, timeout=8.0):
            nonlocal count
            command = cmd[-1]
            if command.startswith("sysctl kern.opd2515.build_info"):
                return 0, ("kern.opd2515.build_info: build_id=974cccd7-clean\n"
                           "kern.boottime: { sec = 1760000000, usec = 0 }\n"), ""
            if command == "vm_stat":
                return 0, "Mach Virtual Memory Statistics: (page size of 4096 bytes)\nPages wired down: 3.\n", ""
            if command == "ioreg -a -l -d 1 -p IOService":
                count += 1
                return 0, plistlib.dumps({"IOKitDiagnostics": {
                    "Classes": {"AGXDeviceUserClient": 1, "AGXBoView": count},
                }, "private": "/Users/fixture-owner"}).decode(), ""
            if command == "ioreg -a -l -r -c IOAccelerator -d 1":
                return 0, plistlib.dumps([{"MetalPluginName": "NativeAdrenoMetal"}]).decode(), ""
            return 0, "", ""

        for args, expected_file in ((["--local"], "gpu-memory.json"),
                                    (["--ssh", "fixture-owner@lab-pad", "--repro", "--repro-wait", "0.001"],
                                     "gpu-memory-repro.json")):
            with self.subTest(args=args), tempfile.TemporaryDirectory() as td:
                out = Path(td) / "diag.zip"
                with patch.object(collect_logs, "discover_serial_ports", return_value=[]), \
                     patch.object(collect_logs.shutil, "which", return_value=None), \
                     patch.object(collect_logs, "collect_host_info", return_value="host"), \
                     patch.object(collect_logs, "run_cmd", side_effect=fake_run), \
                     contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(collect_logs.main(args + ["--topic", "gpu", "--out", str(out)]), 0)
                with zipfile.ZipFile(out) as archive:
                    members = {Path(name).name: archive.read(name).decode("utf-8") for name in archive.namelist()}
                self.assertIn(expected_file, members)
                self.assertNotIn("fixture-owner", members[expected_file])
                payload = json.loads(members[expected_file])
                if "--repro" in args:
                    self.assertNotIn("gpu-memory.json", members)
                    self.assertEqual(payload["comparison"]["delta"]["class_AGXBoView"], 1)
                else:
                    self.assertEqual(payload["metrics"]["wired_bytes"], 3 * 4096)
                    self.assertIn("class_AGXBoView", payload["metrics"])

    def test_link_local_ssh_cmd_uses_ipv6_and_skips_known_hosts(self) -> None:
        cmd = collect_logs._build_ssh_base_cmd("macos@fe80::1234%en18")
        self.assertIn("-6", cmd)
        self.assertIn("StrictHostKeyChecking=no", cmd)
        self.assertIn("UserKnownHostsFile=/dev/null", cmd)
        self.assertNotIn("composedMessage", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("eventMessage CONTAINS", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("NativeAdrenoMetal", collect_logs.GPU_METAL_LOG_PREDICATE)


if __name__ == "__main__":
    unittest.main(verbosity=2)
