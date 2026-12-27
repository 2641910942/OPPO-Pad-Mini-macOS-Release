#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-side unit tests for the OPD2515 daily workload testing framework."""
from __future__ import annotations

import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT_DIR = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = ROOT_DIR / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from daily_workload_assets import get_fixture_files  # noqa: E402
from daily_workload_lib import (  # noqa: E402
    SpikeConfig,
    SpikeDetector,
    aggregate_abba_runs,
    aggregate_app_trees,
    aggregate_fb_perf_slices,
    audit_background_noise_from_ps,
    compute_kernel_thread_deltas,
    compute_soak_trend,
    diagnose_run,
    diff_pm_idle,
    diff_runs,
    distill_scenario_from_run,
    estimate_power_mw,
    evaluate_battery_isolation,
    evaluate_slo_gates,
    extract_preconditions,
    load_scenario,
    parse_agx_rtnc,
    parse_assertions_summary,
    parse_bootargs_flags,
    parse_colorspace_status,
    parse_ddr_status,
    parse_fb_idle_fps,
    parse_fb_perf,
    parse_gpu_idle_util,
    parse_gpu_ifpc_status,
    parse_gpu_status,
    parse_lsappinfo_block,
    parse_netstat_en0,
    parse_pm_idle,
    parse_ps_lines,
    parse_spindump_kernel,
    parse_sys_snap,
    parse_sys_trace,
    parse_taskinfo_threads,
    parse_thermal_gov,
    parse_tick_block,
    parse_top_frame,
    parse_vm_stat,
    parse_wifi_status,
    summarize_fb_perf,
    summarize_phase,
    summarize_sys_trace,
)
import daily_workload as dw_mod  # noqa: E402
from daily_workload_report import (  # noqa: E402
    render_abba_md,
    render_diff_md,
    render_kernel_profile_md,
    render_report_html,
    render_summary_md,
)


SAMPLE_TOP = """\
Processes: 412 total, 2 running, 410 sleeping, 1890 threads
Load Avg: 1.65, 2.39, 4.56
CPU usage: 13.19% user, 0.0% sys, 86.80% idle
PhysMem: 10G used (4131M wired, 1027M compressor), 461M unused.
VM: 231T vsize, 0B framework vsize, 0(0) swapins, 2(0) swapouts.
Networks: packets: 5/4357B in, 9/4678B out.
Disks: 0/0B read, 2/8192B written.

PID   COMMAND          %CPU TIME     CSW   IDLEW POWER MEM    CMPRS
0     kernel_task      48.4 10:04.37 15547 2446  0.0   -136K  0B
1471  Electron         5.4  01:30.50 662   104   7.4   86016B 0B
1495  SampleApp Helper 22.5 00:45.10 900   300   25.0  4M     1M
199   WindowServer     1.8  01:51.69 679   219   6.2   0B     0B
"""

SAMPLE_PS = """\
  199     1   1.3 151908   1:49.93 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer -daemon
 1471     1   5.4 245944   1:24.20 /Applications/SampleApp.app/Contents/MacOS/Electron
 1476  1471   0.0  85496   0:02.64 /Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (GPU).app/Contents/MacOS/SampleApp Helper (GPU) --type=gpu-process
 1495  1471  10.0 272788   0:18.13 /Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (Renderer).app/Contents/MacOS/SampleApp Helper (Renderer) --type=renderer
 1496  1471   0.1 249832   0:36.57 /Applications/SampleApp.app/Contents/MacOS/Electron /Applications/SampleApp.app/Contents/Resources/app.asar/main/daemon-app-server-entry.js --stdio
 1551  1471   0.1   5944   0:04.17 /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/cli/vendor/sandbox/5.13.15/sandbox-center
 1568  1551   0.0  12300   0:00.19 /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/cli/vendor/sandbox/5.13.15/betterleaks serve
 1569  1496   2.0 100940   0:02.56 /usr/local/bin/node /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/resources/extensions/edge-sync/server/index.cjs
"""


class DailyWorkloadTests(unittest.TestCase):
    def _start_capture(self, parent: Path, *args: str) -> tuple[int, str]:
        # Stop fresh captures at the first device boundary. A collision must exit earlier.
        offline = dw_mod.PadUIError("offline fixture")
        with (
            mock.patch.object(sys, "argv", ["daily_workload.py", *args, "--out-dir", str(parent)]),
            mock.patch.object(dw_mod.signal, "signal"),
            mock.patch.object(dw_mod, "PadUI", side_effect=offline),
            mock.patch.object(dw_mod, "DeviceLease", side_effect=offline),
            mock.patch.object(dw_mod, "resolve_ssh_target", side_effect=AssertionError("unexpected SSH")),
            mock.patch.object(sys, "stderr", new_callable=io.StringIO) as err,
        ):
            return dw_mod.main(), err.getvalue()

    def test_capture_rejects_old_run_before_writing_or_acquiring_device(self) -> None:
        for args in (("run", "baseline_light"), ("watch",)):
            with self.subTest(args=args), tempfile.TemporaryDirectory() as td:
                run = Path(td) / "manual-run"
                run.mkdir()
                original = {
                    "scenario_resolved.json": b'{"name":"old"}\n',
                    "ticks.jsonl": b'{"host_ts":123}\n',
                    "report.json": b'{"meta":{"sample_count":1}}\n',
                }
                for name, data in original.items():
                    (run / name).write_bytes(data)
                rc, err = self._start_capture(Path(td), *args, "--tag", run.name)
                self.assertEqual({p.name: p.read_bytes() for p in run.iterdir()}, original)
                self.assertEqual(rc, 2)
                self.assertIn(str(run), err)
                self.assertIn("--tag", err)
                self.assertIn("--out-dir", err)

    def test_capture_reserves_even_empty_directory_after_failed_start(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            parent = Path(td) / "new-parent"
            rc, err = self._start_capture(parent, "watch", "--tag", "first")
            self.assertEqual(rc, dw_mod.PadUIError.exit_code)
            self.assertIn("offline fixture", err)
            self.assertEqual(list((parent / "first").iterdir()), [])
            self.assertEqual(self._start_capture(parent, "watch", "--tag", "first")[0], 2)
            rc, err = self._start_capture(parent, "run", "baseline_light", "--tag", "second")
            self.assertEqual(rc, dw_mod.PadUIError.exit_code)
            self.assertIn("offline fixture", err)
            self.assertTrue((parent / "second" / "scenario_resolved.json").is_file())

    def test_abba_rejects_existing_parent_before_setup(self) -> None:
        import argparse

        with tempfile.TemporaryDirectory() as td:
            parent = Path(td) / "prior"
            child = parent / "01_A_A"
            child.mkdir(parents=True)
            (child / "report.json").write_bytes(b'{"tag":"old"}')
            (parent / "abba_report.json").write_bytes(b"original aggregate")
            (parent / "abba_summary.md").write_bytes(b"original summary")
            (Path(td) / "empty").mkdir()
            (Path(td) / "file").write_bytes(b"original file")

            def files():
                return {p.relative_to(td): p.read_bytes() for p in Path(td).rglob("*") if p.is_file()}

            original = files()
            for tag in ("empty", "file", "prior"):
                args = argparse.Namespace(
                    tag=tag, out_dir=td, pairs=1, a_name="A", b_name="B", a_cmd="fixture-a", b_cmd="fixture-b",
                    allow_diff_key=[], no_serial=True, host=None, no_lease=False, lease_wait=0, strict=False,
                )
                with (
                    self.subTest(tag=tag),
                    mock.patch.object(dw_mod, "DeviceLease") as lease,
                    mock.patch.object(dw_mod, "_apply_variant_cmd") as setup,
                    mock.patch.object(dw_mod, "time"),
                    mock.patch.object(dw_mod, "cmd_run_or_watch", return_value=2) as run,
                    mock.patch.object(sys, "stderr", new_callable=io.StringIO) as err,
                ):
                    self.assertEqual(dw_mod.cmd_abba(args), 2)
                    self.assertEqual(files(), original)
                    lease.assert_not_called()
                    setup.assert_not_called()
                    run.assert_not_called()
                    self.assertIn(str(Path(td) / tag), err.getvalue())
                    self.assertIn("--tag", err.getvalue())

    def test_abba_rejects_busy_even_with_report(self) -> None:
        import argparse

        def busy(ns, mode):
            child = Path(ns.out_dir) / ns.tag
            child.mkdir()
            (child / "report.json").write_bytes(b'{"tag":"unusable"}')
            return dw_mod.EXIT_BUSY

        with tempfile.TemporaryDirectory() as td:
            args = argparse.Namespace(
                tag="fresh", out_dir=td, pairs=1, a_name="A", b_name="B", a_cmd="", b_cmd="",
                allow_diff_key=[], no_lease=True, strict=False,
            )
            with mock.patch.object(dw_mod, "cmd_run_or_watch", side_effect=busy) as run, \
                 mock.patch.object(dw_mod, "aggregate_abba_runs") as aggregate:
                self.assertEqual(dw_mod.cmd_abba(args), dw_mod.EXIT_BUSY)
                run.assert_called_once()
                aggregate.assert_not_called()
            self.assertFalse((Path(td) / "fresh" / "abba_report.json").exists())

    def test_serial_parsers(self) -> None:
        ss = parse_sys_snap(
            "[sys] snap: uptime_ms=1261799 battery_mv=4338 battery_ma=-3 tsens_max_c=44.4 cb3_fsr=0x400 smmu_err=0"
        )
        self.assertEqual(ss["uptime_ms"], 1261799)
        self.assertEqual(ss["battery_ma"], -3)
        self.assertAlmostEqual(ss["tsens_max_c"], 44.4)
        self.assertEqual(ss["cb3_fsr"], 0x400)

        p0 = parse_pm_idle(
            "[pm] idle mode=1 (0=wfi,1=c4,2=cl5,3=ss3) osi=0 wfi=100(20%) c4=400(80%) cl5=0(0%) ss3=0(0%) ui_skip=10 fail=0 err=0"
        )
        p1 = parse_pm_idle(
            "[pm] idle mode=1 (0=wfi,1=c4,2=cl5,3=ss3) osi=0 wfi=300(50%) c4=500(50%) cl5=0(0%) ss3=0(0%) ui_skip=190 fail=0 err=0"
        )
        pd = diff_pm_idle(p0, p1)
        self.assertEqual(pd["wfi"], 200)
        self.assertEqual(pd["ui_skip"], 180)
        self.assertAlmostEqual(pd["ui_skip_of_wfi_pct"], 90.0)

        tg = parse_thermal_gov(
            "[thermal] gov=1 running=1 pressure=0(die=0,shell=0) shell_gear=4 shell=33.0C peak_die=86.9C ceil=d0:23/23 d1:20/20 sd_latch=0"
        )
        self.assertEqual(tg["peak_die_c"], 86.9)
        self.assertEqual(tg["ceil_d0"], 23)

        # Wave 3B T3.1 regression test: trailing profile=... ntc=... must not break _THERMAL_GOV_RE
        tg_w3b = parse_thermal_gov(
            "[thermal] gov=1 running=1 pressure=0(die=0,shell=0) shell_gear=2 shell=32.7C peak_die=81.4C "
            "ceil=d0:23/23 d1:20/20 sd_latch=0 profile=balanced ntc=1(src=ntc,b=32.7,o=31.7,err=0)"
        )
        self.assertEqual(tg_w3b["shell_gear"], 2)
        self.assertAlmostEqual(tg_w3b["shell_c"], 32.7)
        self.assertAlmostEqual(tg_w3b["peak_die_c"], 81.4)
        self.assertEqual(tg_w3b["sd_latch"], 0)

        gs = parse_gpu_status(
            "[gpu] up=1 chip=0x44030a20 gpu_mhz=589 opp=5 gx=1 busy=1 busy_pct=42% dcvs=1 ifpc=1(54%) bw=0K issued=17592 retired=17592 irqs=17577 lost=0\n"
            "[gpu] dwake=9394 cc=7"
        )
        self.assertEqual(gs["gpu_mhz"], 589)
        self.assertEqual(gs["dwake"], 9394)

        fp = parse_fb_perf("[fb] perf: active=1 win=15000ms flips=1796 distinct=1794 fps=119.7 fps_p99_ms=8.58 scan_ovl=0")
        self.assertEqual(fp["flips"], 1796)
        self.assertAlmostEqual(fp["fps_p99_ms"], 8.58)

        ws = parse_wifi_status(
            "[wifi] state=6 ce=1 ssid='TP-LINK_5G_4A33' freq=5745 bw=80 rssi=-34 aid=1 tx=10/10 rx=20\n"
            "[wifi] RX stats: ce2=100 ep0=1 otherEp=0 short=0 bundle=0 scan=4 mgmt=50 unkWmi=2\n"
            "[wifi]   unk[0] id=0x0001d011 cnt=150 len=12\n"
        )
        self.assertEqual(ws["scan"], 4)
        self.assertEqual(ws["unk_by_id"]["0x0001d011"], 150)

        tr = parse_sys_trace("[sys] T 1000 2189 2227 589 45 72.3 -850 4000 24\n")
        self.assertEqual(len(tr), 1)
        self.assertEqual(tr[0]["tsens_max_c"], 72.3)

    def test_top_ps_and_electron_rollup(self) -> None:
        top = parse_top_frame(SAMPLE_TOP)
        self.assertEqual(top["header"]["mem_compressor_mb"], 1027.0)
        self.assertEqual(top["header"]["swapouts"], 2)
        wb_h = next(p for p in top["procs"] if p["pid"] == 1495)
        self.assertEqual(wb_h["command"], "SampleApp Helper")
        self.assertAlmostEqual(wb_h["cpu_pct"], 22.5)

        ps = parse_ps_lines(SAMPLE_PS)
        groups = aggregate_app_trees(ps, top["procs"])
        self.assertIn("SampleApp", groups)
        wb = groups["SampleApp"]
        self.assertEqual(wb["proc_count"], 7)
        # 1471 uses top 5.4, 1495 uses top 22.5, 1496 0.1, 1551 0.1, 1569 2.0 => 30.1
        self.assertAlmostEqual(wb["cpu_pct"], 30.1, places=1)
        self.assertIn("renderer", wb["roles"])
        self.assertIn("gpu-helper", wb["roles"])
        self.assertIn("daemon-server", wb["roles"])
        self.assertIn("node:edge-sync", wb["roles"])
        self.assertIn("sandbox-center", wb["roles"])

    def test_power_estimate(self) -> None:
        # USB plugged + discharging 1A at 4V + USB 5V 0.8A = 8000 mW
        p = estimate_power_mw({"vbatMv": 4000, "ibatMa": -1000, "vbusMv": 5000, "ibusMa": 800, "usbOnline": 1, "chgSusp": 0})
        self.assertEqual(p["est_total_mw"], 8000.0)
        self.assertEqual(p["source"], "usb+bat")
        # Charging 0.5A at 4V while USB 5V 1A = 3000 mW net system
        p2 = estimate_power_mw({"vbatMv": 4000, "ibatMa": 500, "vbusMv": 5000, "ibusMa": 1000, "usbOnline": 1, "chgSusp": 0})
        self.assertEqual(p2["est_total_mw"], 3000.0)
        # Battery only (INPUT_SUSPEND)
        p3 = estimate_power_mw({"vbatMv": 4200, "ibatMa": -500, "vbusMv": 5000, "ibusMa": 0, "usbOnline": 1, "chgSusp": 1})
        self.assertEqual(p3["est_total_mw"], 2100.0)
        self.assertEqual(p3["source"], "battery-only")

    def test_tick_block_and_diagnosis_and_reports(self) -> None:
        hw = {
            "uptimeMs": 10000,
            "cpu": {"perfMhz": 2500, "primeMhz": 2800, "thermalPressure": 1, "c4Pct": 25},
            "thermal": {"maxC": 89.0, "zonesC": {"perf": 89.0, "prime": 82.0, "gpu": 78.0}},
            "gpu": {"mhz": 1200, "busyPct": 70, "ifpcPct": 20},
            "display": {"blPct": 55, "rotDeg": 270},
            "battery": {"socPct": 90, "vbatMv": 4200, "ibatMa": -1500, "vbusMv": 5000, "ibusMa": 600, "usbOnline": 1, "chgSusp": 0, "tempC": 38.0},
            "health": {"smmuErrCount": 0},
            "subsystems": [{"id": "display", "kv": [{"k": "flips", "v": "100"}]}],
        }
        ticks = []
        prev = None
        for i in range(6):
            hw_i = json.loads(json.dumps(hw))
            hw_i["subsystems"][0]["kv"][0]["v"] = str(100 + i * 50)
            tk = parse_tick_block(
                {
                    "HW": json.dumps(hw_i),
                    "TOP": SAMPLE_TOP,
                    "PS": SAMPLE_PS,
                    "VM": "Pages free: 1000.\nCompressions: 100.\nDecompressions: 50.\n",
                    "MEMP": "System-wide memory free percentage: 16%",
                    "NET": "en0 1500 <Link#4> aa:bb 100 0 10000 50 0 5000 0",
                    "APPS": 'ASN:0x0-0x3c-"SampleApp"\n---\nASN:0x0-0x3c-"SampleApp":',
                },
                host_ts=1000.0 + i * 2.0,
                phase="task_execution",
                prev_tick=prev,
            )
            ticks.append(tk)
            prev = tk

        ph = summarize_phase("task_execution", ticks)
        meta = {
            "tag": "unit-test",
            "mode": "run",
            "scenario": "daily_mix",
            "started_utc": "2026-12-18T18:00:00Z",
            "duration_s": 10.0,
            "sample_count": 6,
            "interval_s": 2,
            "build_info": "v0.2.3-test",
            "invariants": {
                "ok": True,
                "smmu_err_delta": 0,
                "new_ips": 0,
                "pid_drift": {},
                "touch_mode": ["touch", "touch"],
                "pm_idle_delta": {"ui_skip": 900, "wfi": 1000, "c4": 200, "ui_skip_of_wfi_pct": 90.0},
                "wifi_delta": {"scan": 8, "dbglog_0x1d011": 500},
            },
            "assertions_summary": parse_assertions_summary("pid 296(caffeinate): PreventSystemSleep"),
        }
        findings = diagnose_run(ticks, [ph], meta)
        codes = {f["code"] for f in findings}
        self.assertIn("THERMAL_HIGH_DIE", codes)
        self.assertIn("THERMAL_PRESSURE_LAG", codes)
        self.assertIn("C4_SUPPRESSION_UI_SKIP", codes)
        self.assertIn("KERNEL_TASK_HIGH_CPU", codes)
        self.assertIn("GPU_HIGH_UTILIZATION", codes)
        self.assertIn("MEMORY_PRESSURE_LOW_FREE", codes)
        self.assertIn("WIFI_DBGLOG_STORM", codes)

        rep = {"meta": meta, "phases": [ph], "findings": findings, "spikes": []}
        md = render_summary_md(rep)
        self.assertIn("THERMAL_HIGH_DIE", md)
        self.assertIn("SampleApp", md)
        ht = render_report_html(rep, ticks)
        self.assertIn("<canvas id=\"cTemp\">", ht)
        self.assertIn("unit-test", ht)

        diff = diff_runs(rep, rep)
        dmd = render_diff_md(diff)
        self.assertIn("task_execution", dmd)

    def test_spike_detector(self) -> None:
        det = SpikeDetector(SpikeConfig(temp_warn_c=75.0, cooldown_s=30.0))
        self.assertIsNone(det.check({"host_ts": 100.0, "thermal": {"max_c": 50.0}}))
        r1 = det.check({"host_ts": 102.0, "thermal": {"max_c": 78.0}})
        self.assertIsNotNone(r1)
        # Cooldown suppresses immediate re-trigger
        self.assertIsNone(det.check({"host_ts": 110.0, "thermal": {"max_c": 80.0}}))
        # After cooldown triggers again
        self.assertIsNotNone(det.check({"host_ts": 135.0, "thermal": {"max_c": 80.0}}))

    def test_scenarios_load(self) -> None:
        sc_dir = SCRIPTS_DIR / "scenarios"
        files = sorted(sc_dir.glob("*.json"))
        self.assertGreaterEqual(len(files), 3)
        for f in files:
            sc = load_scenario(f, {})
            self.assertIn("phases", sc)

    def test_aux_parsers(self) -> None:
        vm = parse_vm_stat("Pages free: 61143.\nSwapouts: 0.\nCompressions: 808404.\n")
        self.assertEqual(vm["free"], 61143)
        self.assertEqual(vm["compressions"], 808404)
        net = parse_netstat_en0("en0 1500 <Link#4> d2:a4 7225 0 5577587 5521 2 2331235 0\n")
        self.assertEqual(net["ibytes"], 5577587)
        front, vis = parse_lsappinfo_block('ASN:0x0-0x3c-"SampleApp"\n---\nASN:0x0-0x1-"Finder": ASN:0x0-0x3c-"SampleApp":')
        self.assertEqual(front, "SampleApp")
        self.assertEqual(vis, ["Finder", "SampleApp"])
        ddr = parse_ddr_status("[ddr] auto=0 cur_kbps=16500000 state=-1 changes=4")
        self.assertEqual(ddr["auto"], 0)
        self.assertEqual(ddr["cur_kbps"], 16500000)

    def test_diff_precondition_guard_and_duration_skew(self) -> None:
        base = {
            "meta": {"tag": "b1", "build_info": "v1", "invariants": {"gpu_start": {"dcvs": 0, "ifpc": 0}}},
            "phases": [{"name": "task", "duration_s": 24.0, "tsens_max_c": {"mean": 69.0, "max": 76.0}}],
        }
        curr = {
            "meta": {"tag": "c1", "build_info": "v1", "invariants": {"gpu_start": {"dcvs": 1, "ifpc": 1}}},
            "phases": [{"name": "task", "duration_s": 8.0, "tsens_max_c": {"mean": 63.0, "max": 67.0}}],
        }
        self.assertEqual(extract_preconditions(base)["gpu_dcvs"], 0)
        d = diff_runs(base, curr)
        self.assertFalse(d["comparable"])
        codes = {w["code"] for w in d["warnings"]}
        self.assertIn("PRECONDITION_MISMATCH", codes)
        self.assertIn("DURATION_SKEW", codes)
        md = render_diff_md(d)
        self.assertIn("NOT COMPARABLE", md)
        self.assertIn("gpu_dcvs", md)

    def test_kernel_profile_parsers_and_closure(self) -> None:
        ti0 = (
            "\tthread ID: 0x66 / 102\n\tthread name: \"idle #0\"\n\tuser/system time: 100.0 s / 0.0 s\n"
            "\tthread ID: 0xf9 / 249\n\tuser/system time: 300.0 s / 0.0 s\n"
            "\tthread ID: 0x163 / 355\n\tthread name: \"wifi\"\n\tuser/system time: 30.0 s / 0.0 s\n"
        )
        ti1 = (
            "\tthread ID: 0x66 / 102\n\tthread name: \"idle #0\"\n\tuser/system time: 104.0 s / 0.0 s\n"
            "\tthread ID: 0xf9 / 249\n\tuser/system time: 302.0 s / 0.0 s\n"
            "\tthread ID: 0x163 / 355\n\tuser/system time: 30.2 s / 0.0 s\n"
        )
        res = compute_kernel_thread_deltas(parse_taskinfo_threads(ti0), parse_taskinfo_threads(ti1), elapsed_s=5.0, top_n=5)
        self.assertEqual(res["idle_threads"], 1)
        self.assertEqual(res["non_idle_threads"], 2)
        self.assertAlmostEqual(res["total_non_idle_delta_s"], 2.2, places=2)
        self.assertTrue(res["closed_80pct"])
        self.assertEqual(res["threads"][0]["tid"], "0xf9")
        self.assertAlmostEqual(res["threads"][0]["cpu_pct"], 40.0, places=1)

        sd = (
            "  Thread 0xf9    100 samples (1-100)    priority 81    cpu time 0.396s\n"
            " *100  ??? (__kernel__ + 10555624) [0xfffffff00c3350e8]\n"
            "   *30   ??? (__kernel__ + 10527856) [0xfffffff00c32e470] (running)\n\n"
            "Binary Images:\n"
            "  *0xfffffff00b924000 - 0xfffffff00c42bfff  __kernel__ (25.5.0) <2FE72A8A-0FEC-3EF5-84CD-F05907037452>__TEXT_EXEC  __kernel__\n"
        )
        sdp = parse_spindump_kernel(sd, target_tids={"0xf9"})
        self.assertEqual(sdp["uuid"], "2FE72A8A-0FEC-3EF5-84CD-F05907037452")
        self.assertEqual(sdp["threads"]["0xf9"]["frames"][0]["offset"], 10527856)
        self.assertEqual(sdp["threads"]["0xf9"]["frames"][0]["state"], "running")

        md = render_kernel_profile_md({
            "tag": "t1",
            "taskinfo": res,
            "spindump": sdp,
            "symbolication": {"status": "UUID_MATCHED", "runtime_uuid": sdp["uuid"], "local_uuid": sdp["uuid"], "resolved": {"10527856": "geni_spi_transfer (GeniSpi.c:301)"}},
        })
        self.assertIn("PASS (≥80% E2 闭合)", md)
        self.assertIn("geni_spi_transfer", md)

    def test_phase2_precondition_parsers(self) -> None:
        self.assertEqual(
            parse_fb_idle_fps("[fb] idle_fps=0 (0=off/120Hz, 24..90=non-touch pacing)"),
            0,
        )
        self.assertEqual(parse_fb_idle_fps("[fb] idle_fps=30 (0=off/120Hz)"), 30)
        self.assertIsNone(parse_fb_idle_fps("no match"))

        ifpc = parse_gpu_ifpc_status(
            "[gpu] ifpc armed=1 on=1 mode=fast oob=0 gx=0 collapses=51 wakeups=50 fast_wakes=8174 retries=76666 fb=0 win=20% cum=46%"
        )
        self.assertEqual(ifpc["armed"], 1)
        self.assertEqual(ifpc["on"], 1)
        self.assertEqual(ifpc["mode"], "fast")
        self.assertEqual(ifpc["fast_wakes"], 8174)
        self.assertEqual(ifpc["fb"], 0)
        self.assertEqual(ifpc["win_pct"], 20)
        self.assertEqual(ifpc["cum_pct"], 46)

        self.assertEqual(parse_gpu_idle_util("[gpu] idle_util=85% (50..90%)"), 85)
        self.assertEqual(parse_agx_rtnc("[agx] rtnc=1"), 1)
        self.assertEqual(parse_agx_rtnc("[agx] nolock=1 impclean=1 impinval=1 rtnc=0"), 0)
        self.assertEqual(parse_colorspace_status("did=1 cs_name=kCGColorSpaceDisplayP3"), "kCGColorSpaceDisplayP3")
        self.assertEqual(parse_colorspace_status("did=1 cs_name=(null)"), "(null)")

    def test_phase2_five_critical_preconditions_strict_exit3(self) -> None:
        base_pre = {
            "opd2515_fb_idle_fps": 0,
            "gpu_ifpc_mode": "fast",
            "gpu_idle_util": 85,
            "agx_rtnc": 1,
            "colorspace": "kCGColorSpaceDisplayP3",
            "gpu_dcvs": 1,
            "gpu_ifpc": 1,
            "freq_gov": 1,
            "thermal_gov": 1,
            "ddr_auto": 0,
            "chg_susp": 1,
        }
        clean_iso = {
            "total_ticks": 14,
            "chg_susp_ticks": 14,
            "usb_zero_ticks": 14,
            "pure_battery_ticks": 14,
            "all_chg_susp": True,
            "all_usb_zero": True,
            "all_pure_battery": True,
            "mixed_chg_susp": False,
            "chg_susp_pct": 100.0,
            "max_usb_in_mw": 0.0,
            "contaminated_tick_indices": [],
        }
        def make_report(tag: str, pre: dict[str, object], iso: dict[str, object] | None = None) -> dict[str, object]:
            return {
                "meta": {
                    "tag": tag,
                    "build_info": "v0.2.3",
                    "preconditions": dict(pre),
                    "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
                    "battery_isolation": dict(iso or clean_iso),
                },
                "phases": [{"name": "idle_light", "duration_s": 28.0, "est_total_mw": {"mean": 2800.0, "max": 3000.0}}],
            }

        # Identical preconditions + clean pure battery => COMPARABLE (exit 0)
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "base.json"
            cp = Path(td) / "curr.json"
            bp.write_text(json.dumps(make_report("base", base_pre)), encoding="utf-8")
            cp.write_text(json.dumps(make_report("curr", base_pre)), encoding="utf-8")
            rc_ok = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
            self.assertEqual(rc_ok, 0)

            # Each of the 5 new fields must independently fail --strict with exit 3
            mutations = [
                ("opd2515_fb_idle_fps", 30),
                ("gpu_ifpc_mode", "legacy"),
                ("gpu_idle_util", 75),
                ("agx_rtnc", 0),
                ("colorspace", "(null)"),
            ]
            for key, bad_val in mutations:
                mut_pre = dict(base_pre)
                mut_pre[key] = bad_val
                r_base = make_report("base", base_pre)
                r_curr = make_report("curr", mut_pre)
                d = diff_runs(r_base, r_curr)
                self.assertFalse(d["comparable"], f"expected mismatch for {key}")
                err_keys = {w["key"] for w in d["warnings"] if w["severity"] == "ERROR"}
                self.assertIn(key, err_keys)
                cp.write_text(json.dumps(r_curr), encoding="utf-8")
                rc = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
                self.assertEqual(rc, 3, f"expected strict exit 3 when {key} mismatches")

    def test_battery_isolation_guard_and_strict_diff(self) -> None:
        # 14 clean pure-battery ticks
        clean_ticks = [
            {"host_ts": 100.0 + i * 2, "phase": "idle", "battery": {"chg_susp": 1}, "power": {"usb_in_mw": 0.0, "est_total_mw": 2700.0}}
            for i in range(14)
        ]
        iso_ok = evaluate_battery_isolation(clean_ticks)
        self.assertTrue(iso_ok["all_pure_battery"])
        self.assertEqual(iso_ok["chg_susp_ticks"], 14)
        self.assertEqual(iso_ok["usb_zero_ticks"], 14)
        self.assertEqual(iso_ok["max_usb_in_mw"], 0.0)

        meta_ok = {
            "tag": "clean",
            "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
            "battery_isolation": iso_ok,
            "preconditions": {"chg_susp": 1},
        }
        findings_ok = diagnose_run(clean_ticks, [], meta_ok)
        self.assertNotIn("BATTERY_SUSPEND_CONTAMINATED", {f["code"] for f in findings_ok})
        md_ok = render_summary_md({"meta": meta_ok, "phases": [], "findings": findings_ok, "spikes": []})
        self.assertIn("纯电池隔离", md_ok)
        self.assertIn("`PASS` (`chg_susp=1`: `14/14`", md_ok)

        # Tail-expired batt suspend: last 3 ticks fall back to chg_susp=0 & usb_in_mw=3500 mW
        expired_ticks = clean_ticks[:11] + [
            {"host_ts": 122.0 + i * 2, "phase": "idle", "battery": {"chg_susp": 0}, "power": {"usb_in_mw": 3500.0, "est_total_mw": 6200.0}}
            for i in range(3)
        ]
        iso_bad = evaluate_battery_isolation(expired_ticks)
        self.assertFalse(iso_bad["all_pure_battery"])
        self.assertTrue(iso_bad["mixed_chg_susp"])
        self.assertEqual(iso_bad["chg_susp_ticks"], 11)
        self.assertEqual(iso_bad["max_usb_in_mw"], 3500.0)
        self.assertEqual(iso_bad["contaminated_tick_indices"], [11, 12, 13])

        meta_bad = {
            "tag": "expired",
            "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
            "battery_isolation": iso_bad,
            "preconditions": {"chg_susp": 1},
        }
        findings_bad = diagnose_run(expired_ticks, [], meta_bad)
        self.assertIn("BATTERY_SUSPEND_CONTAMINATED", {f["code"] for f in findings_bad})
        md_bad = render_summary_md({"meta": meta_bad, "phases": [], "findings": findings_bad, "spikes": []})
        self.assertIn("`FAIL` (`chg_susp=1`: `11/14`", md_bad)

        # Subtle USB bleed even if chg_susp==1 (usb_in_mw > 0.0)
        bleed_ticks = clean_ticks[:13] + [
            {"host_ts": 126.0, "phase": "idle", "battery": {"chg_susp": 1}, "power": {"usb_in_mw": 150.0, "est_total_mw": 2850.0}}
        ]
        iso_bleed = evaluate_battery_isolation(bleed_ticks)
        self.assertFalse(iso_bleed["all_pure_battery"])
        self.assertEqual(iso_bleed["max_usb_in_mw"], 150.0)

        # diff --strict must return exit 3 if either side has broken battery isolation
        rep_ok = {"meta": meta_ok, "phases": [{"name": "idle", "duration_s": 28.0}]}
        rep_bad = {"meta": meta_bad, "phases": [{"name": "idle", "duration_s": 28.0}]}
        d_bad = diff_runs(rep_ok, rep_bad)
        self.assertFalse(d_bad["comparable"])
        self.assertIn("BATTERY_ISOLATION_BROKEN", {w["code"] for w in d_bad["warnings"]})
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "ok.json"
            cp = Path(td) / "bad.json"
            bp.write_text(json.dumps(rep_ok), encoding="utf-8")
            cp.write_text(json.dumps(rep_bad), encoding="utf-8")
            rc = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
            self.assertEqual(rc, 3)

    def test_harness_renew_batt_suspend_mock(self) -> None:
        class FakePad:
            def __init__(self, responses: list[str]) -> None:
                self.cmds: list[str] = []
                self._resps = list(responses)

            def serial_exec(self, cmd: str, expect_re: str | None = None, timeout: float = 6.0) -> str:
                self.cmds.append(cmd)
                return self._resps.pop(0)

        with tempfile.TemporaryDirectory() as td:
            pad = FakePad([
                "[bat] INPUT_SUSPEND guard timer armed for 120s (discard first 10s settle)",
                "[bat] INPUT_SUSPEND REFUSED (rc=-22 valid=1 soc=15% min=20%)",
            ])
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td),
                target="macos@fe80::1%en0",
                is_ipv6=True,
                pad=pad,  # type: ignore[arg-type]
                with_serial=True,
                sample_on_spike=False,
                log_on_spike=False,
            )
            r1 = ctx.renew_batt_suspend(sec=120, reason="pre_run")
            self.assertTrue(r1["ok"])
            self.assertFalse(r1["refused"])
            self.assertEqual(r1["armed_sec"], 120)
            self.assertEqual(pad.cmds[0], "batt suspend 120")

            r2 = ctx.renew_batt_suspend(sec=120, reason="auto_renew")
            self.assertFalse(r2["ok"])
            self.assertTrue(r2["refused"])
            self.assertTrue(ctx.batt_suspend_refused)
            self.assertEqual(len(ctx.batt_suspend_renewals), 2)

    def test_fluency_and_sys_trace_summaries(self) -> None:
        raw = (
            "[fb] perf: active=1 win=20000ms flips=2000 distinct=1950 distinct_fps=97.5 "
            "intf=2400 fps=100.0 frame_p50_ms=8.33 frame_p95_ms=11.40 fps_p99_ms=16.00 "
            "idle_gaps=2 jank12ms=80 jank16ms=20 lag_late=3 fence_max_us=9200 latch_max_us=850 "
            "in2photon_p95_ms=18.50 scan_ovl=0 drop=1 cb3_fsr=0x400"
        )
        fb = parse_fb_perf(raw)
        fl = summarize_fb_perf(fb)
        self.assertAlmostEqual(fl["fps"], 100.0)
        self.assertAlmostEqual(fl["p99_equiv_fps"], 62.5)
        self.assertAlmostEqual(fl["jank12_pct"], 4.0)
        self.assertAlmostEqual(fl["jank16_pct"], 1.0)
        self.assertEqual(fl["hitch_count"], 21)
        self.assertAlmostEqual(fl["in2photon_p95_ms"], 18.5)

        rows = [
            {"uptime_ms": 1000, "cpu_perf_mhz": 2362, "cpu_prime_mhz": 2227, "gpu_mhz": 589, "gpu_busy_pct": 40, "tsens_max_c": 72.0, "bat_ma": -900, "ddr_mb_s": 16500, "flips_delta": 12},
            {"uptime_ms": 1100, "cpu_perf_mhz": 1400, "cpu_prime_mhz": 1800, "gpu_mhz": 400, "gpu_busy_pct": 30, "tsens_max_c": 75.0, "bat_ma": -800, "ddr_mb_s": 4800, "flips_delta": 8},
        ]
        ts = summarize_sys_trace(rows, interval_ms=100)
        self.assertEqual(ts["samples"], 2)
        self.assertAlmostEqual(ts["low_perf_clock_pct"], 50.0)
        self.assertAlmostEqual(ts["active_flips_fps"]["max"], 120.0)
        self.assertAlmostEqual(ts["ddr_mb_s"]["mean"], 10650.0)

    def test_phase_memory_gate_requires_its_own_sample(self) -> None:
        key = "min_mem_free_pct"
        prior = summarize_phase("prior", [{"host_ts": 0, "mem_free_pct": 12}])
        for kind in ("sustain", "interactive_loop", "idle"):
            with self.subTest(kind=kind):
                phase = summarize_phase("target", [{"host_ts": 1}], {"type": kind, "slo": {key: 5}})
                result = evaluate_slo_gates({"meta": {"slo": {key: 1}}, "phases": [prior, phase]})
                self.assertFalse(result["passed"])
                failures = [c for c in result["checks"] if c["name"] == key and not c["passed"]]
                self.assertEqual([(c["phase"], c["actual"], c["severity"]) for c in failures], [("target", "MISSING", "P0")])

    def test_memory_gate_scope_and_boundaries(self) -> None:
        key = "min_mem_free_pct"
        for scenario, local, value, expected in (
            ({}, {key: 0}, None, [("target", "MISSING", False)]),
            ({key: 5}, {}, None, [("overall", "MISSING", False)]),
            ({key: 5}, {key: 0}, 0, [("target", 0, True)]),
            ({}, {key: 5}, 5, [("target", 5, True)]),
            ({}, {key: 5}, 0, [("target", 0, False)]),
            ({}, {key: None}, None, []),
            ({key: 5}, {key: None}, 0, [("overall", "MISSING", False)]),
        ):
            with self.subTest(scenario=scenario, local=local, value=value):
                ticks = [] if value is None else [{"host_ts": 1, "mem_free_pct": value}]
                phase = summarize_phase("target", ticks, {"slo": local})
                result = evaluate_slo_gates({"meta": {"slo": scenario}, "phases": [phase]})
                checks = [(c["phase"], c["actual"], c["passed"]) for c in result["checks"] if c["name"] == key]
                self.assertEqual(checks, expected)
                self.assertEqual(result["passed"], all(passed for _, _, passed in expected))

    def test_profile_aware_diagnosis_and_slo_gates(self) -> None:
        # Build stress-profile ticks with high app CPU, 82C die, low perf clock, and swapins
        ticks = []
        prev = None
        for i in range(6):
            hw = {
                "uptimeMs": 10000 + i * 2000,
                "cpu": {"perfMhz": 1350, "primeMhz": 1800, "thermalPressure": 1, "c4Pct": 5},
                "thermal": {"maxC": 82.0, "zonesC": {"perf": 82.0}},
                "gpu": {"mhz": 589, "busyPct": 65, "ifpcPct": 5},
                "display": {"blPct": 50, "rotDeg": 270},
                "battery": {"socPct": 80, "vbatMv": 4100, "ibatMa": -1400, "vbusMv": 5000, "ibusMa": 0, "usbOnline": 1, "chgSusp": 1, "tempC": 36.0},
                "health": {"smmuErrCount": 0},
                "subsystems": [{"id": "display", "kv": [{"k": "flips", "v": str(100 + i * 160)}]}],
            }
            tk = parse_tick_block(
                {
                    "HW": json.dumps(hw),
                    "TOP": SAMPLE_TOP,
                    "PS": SAMPLE_PS,
                    "VM": f"Pages free: 2000.\nCompressions: {100 + i * 40}.\nDecompressions: {50 + i * 20}.\nSwapins: {i * 180}.\nPageins: {i * 200}.\n",
                    "MEMP": "System-wide memory free percentage: 22%",
                    "NET": "en0 1500 <Link#4> aa:bb 100 0 10000 50 0 5000 0",
                    "APPS": 'ASN:0x0-0x3c-"Safari"\n---\nASN:0x0-0x3c-"Safari":',
                },
                host_ts=1000.0 + i * 2.0,
                phase="multiapp_loop",
                prev_tick=prev,
            )
            ticks.append(tk)
            prev = tk

        fb_bad = parse_fb_perf(
            "[fb] perf: active=1 win=10000ms flips=700 distinct=680 distinct_fps=68.0 intf=1200 "
            "fps=70.0 frame_p50_ms=9.50 frame_p95_ms=15.00 fps_p99_ms=22.00 jank12ms=120 jank16ms=45 "
            "fence_max_us=5000 latch_max_us=600 in2photon_p95_ms=28.00 scan_ovl=0 drop=2"
        )
        ph = summarize_phase("multiapp_loop", ticks, {"type": "interactive_loop", "fb_perf": fb_bad, "ui_hangs": 1})
        meta = {
            "tag": "stress-fail",
            "mode": "run",
            "scenario": "l2_multiapp_heavy",
            "profile": "interactive_perf",
            "slo": {
                "min_fps": 85.0,
                "max_p99_ms": 15.0,
                "max_jank16_pct": 3.0,
                "min_perf_mhz_mean": 1700.0,
                "max_swapins_per_s": 50.0,
                "max_ui_hangs": 0,
            },
            "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
        }
        findings = diagnose_run(ticks, [ph], meta)
        codes = {f["code"] for f in findings}
        # Must NOT raise idle-power false positives on an intentional stress workload
        self.assertNotIn("APP_TREE_HIGH_CPU", codes)
        self.assertNotIn("GPU_HIGH_UTILIZATION", codes)
        self.assertNotIn("THERMAL_HIGH_DIE", codes)
        # Must raise perf/stability root causes
        self.assertIn("DISPLAY_JANK_120HZ", codes)
        self.assertIn("MEMORY_SWAPIN_STORM", codes)
        self.assertIn("CPU_SEVERE_THROTTLE", codes)
        self.assertIn("UI_HANG_DETECTED", codes)

        rep = {"meta": meta, "phases": [ph], "findings": findings, "spikes": []}
        slo_res = evaluate_slo_gates(rep)
        self.assertTrue(slo_res["enabled"])
        self.assertFalse(slo_res["passed"])
        failed_names = {c["name"] for c in slo_res["checks"] if not c["passed"]}
        self.assertTrue({"min_fps", "max_p99_ms", "max_jank16_pct", "min_perf_mhz_mean", "max_swapins_per_s", "ui_hangs"} <= failed_names)
        rep["slo_result"] = slo_res
        md = render_summary_md(rep)
        self.assertIn("SLO 门禁总判定", md)
        self.assertIn("120 Hz 流畅度与交互延迟", md)

    def test_new_preconditions_thermal_skew_and_fluency_diff(self) -> None:
        base_pre = {
            "power_mode": 0,
            "thermal_profile": 0,
            "amp_busy": 1,
            "opd_dispidle": 1,
            "opd_quiet": 1,
            "opd_tuned_active": 1,
            "start_shell_c": 31.5,
            "bg_noise_detected": False,
            "gpu_dcvs": 1,
            "chg_susp": 1,
        }
        fb_a = parse_fb_perf("[fb] perf: active=1 win=10000ms flips=800 distinct=790 distinct_fps=79.0 intf=1200 fps=80.0 frame_p50_ms=9.00 frame_p95_ms=14.00 fps_p99_ms=20.00 jank12ms=80 jank16ms=32 in2photon_p95_ms=24.00 scan_ovl=0 drop=0")
        fb_b = parse_fb_perf("[fb] perf: active=1 win=10000ms flips=1150 distinct=1140 distinct_fps=114.0 intf=1200 fps=115.0 frame_p50_ms=8.33 frame_p95_ms=9.10 fps_p99_ms=10.50 jank12ms=10 jank16ms=2 in2photon_p95_ms=13.00 scan_ovl=0 drop=0")

        def make_rep(tag: str, pre: dict[str, object], fb: dict[str, object], perf_mhz: float) -> dict[str, object]:
            return {
                "meta": {"tag": tag, "build_info": "v0.5.3", "preconditions": dict(pre)},
                "phases": [
                    {
                        "name": "scroll",
                        "duration_s": 25.0,
                        "fluency": summarize_fb_perf(fb),
                        "cpu_perf_mhz": {"mean": perf_mhz, "max": perf_mhz},
                        "cpu_prime_mhz": {"mean": perf_mhz + 100, "max": perf_mhz + 100},
                        "gpu_mhz": {"mean": 589.0, "max": 589.0},
                        "swapins_per_s": {"mean": 0.0, "max": 2.0},
                        "extra": {"fb_perf": fb},
                    }
                ],
            }

        # Intentional power_mode change fails strict without allow_diff_keys, passes with it
        r_a = make_rep("a", base_pre, fb_a, 1450.0)
        pre_b = dict(base_pre, power_mode=2)
        r_b = make_rep("b", pre_b, fb_b, 2600.0)
        self.assertFalse(diff_runs(r_a, r_b)["comparable"])
        d_ok = diff_runs(r_a, r_b, allow_diff_keys={"power_mode"})
        self.assertTrue(d_ok["comparable"])
        pm = d_ok["phases"][0]["metrics"]
        self.assertAlmostEqual(pm["fb_fps"]["delta"], 35.0)
        self.assertAlmostEqual(pm["fb_p99_ms"]["delta"], -9.5)
        self.assertAlmostEqual(pm["cpu_perf_mhz_mean"]["delta"], 1150.0)

        # Thermal start skew >= 4.0C and bg_noise mismatch must independently mark NOT COMPARABLE
        for bad_pre, expected_code in (
            (dict(base_pre, start_shell_c=37.0), "THERMAL_START_SKEW"),
            (dict(base_pre, bg_noise_detected=True), "BG_NOISE_MISMATCH"),
            (dict(base_pre, amp_busy=0), "PRECONDITION_MISMATCH"),
        ):
            d_bad = diff_runs(r_a, make_rep("bad", bad_pre, fb_b, 2000.0))
            self.assertFalse(d_bad["comparable"])
            self.assertIn(expected_code, {w["code"] for w in d_bad["warnings"]})

    def test_soak_trend_leak_and_degradation(self) -> None:
        # 10-minute synthetic soak (61 ticks every 10s): wired +10 MB/min, WS RSS +6 MB/min, perf 2400 -> 1500 MHz
        ticks = []
        for i in range(61):
            t_min = (i * 10.0) / 60.0
            ticks.append(
                {
                    "host_ts": 1000.0 + i * 10.0,
                    "phase": "soak",
                    "thermal": {"max_c": 65.0 + 1.5 * t_min},
                    "cpu": {"perf_mhz": int(2400 - 90 * t_min), "prime_mhz": int(2500 - 80 * t_min), "pressure": 0},
                    "gpu": {"mhz": 589, "busy_pct": 35},
                    "power": {"est_total_mw": 5200.0},
                    "top_header": {"mem_wired_mb": 3000.0 + 10.0 * t_min, "mem_compressor_mb": 500.0},
                    "app_trees": [{"app": "WindowServer", "cpu_pct": 25.0, "rss_mb": 200.0 + 6.0 * t_min, "proc_count": 1, "roles": {}}],
                    "mem_free_pct": 35.0 - 0.5 * t_min,
                    "deltas": {"swapins_per_s": 0.0, "swaps_per_s": 90.0},
                    "smmu_err": 0,
                }
            )
        trend = compute_soak_trend(ticks, slice_s=180.0)
        self.assertGreaterEqual(trend["slice_count"], 3)
        self.assertAlmostEqual(trend["wired_mb_slope_per_min"], 10.0, delta=0.5)
        self.assertAlmostEqual(trend["windowserver_rss_slope_per_min"], 6.0, delta=0.5)
        self.assertGreater(trend["perf_mhz_degradation_pct"], 25.0)

        meta = {
            "tag": "soak-test",
            "profile": "soak_stability",
            "soak_trend": trend,
            "slo": {"max_wired_slope_mb_per_min": 8.0, "max_windowserver_slope_mb_per_min": 5.0, "max_perf_degradation_pct": 25.0},
            "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
        }
        findings = diagnose_run(ticks, [summarize_phase("soak", ticks)], meta)
        codes = {f["code"] for f in findings}
        self.assertIn("WIRED_MEMORY_LEAK_TREND", codes)
        self.assertIn("WINDOWSERVER_RSS_LEAK_TREND", codes)
        self.assertIn("SOAK_PERF_DEGRADATION", codes)
        slo_res = evaluate_slo_gates({"meta": meta, "phases": [summarize_phase("soak", ticks)]})
        self.assertFalse(slo_res["passed"])

    def test_abba_aggregation_and_distill_and_fixtures(self) -> None:
        def mk(variant: str, tag: str, amp: int, shell: float, fps: float, p99: float) -> dict[str, object]:
            return {
                "variant": variant,
                "tag": tag,
                "report": {
                    "meta": {"tag": tag, "preconditions": {"amp_busy": amp, "power_mode": 0, "start_shell_c": shell}},
                    "phases": [
                        {
                            "name": "scroll",
                            "duration_s": 25.0,
                            "fluency": {"fps": fps, "fps_p99_ms": p99, "jank16_pct": 1.0},
                            "cpu_perf_mhz": {"mean": 2200.0 if variant == "B" else 1800.0},
                            "tsens_max_c": {"max": 78.0},
                        }
                    ],
                },
            }

        runs = [
            mk("A", "01_A", 1, 32.0, 82.0, 16.0),
            mk("B", "02_B", 0, 32.5, 114.0, 9.8),
            mk("B", "03_B", 0, 33.0, 112.0, 10.2),
            mk("A", "04_A", 1, 33.2, 80.0, 17.0),
        ]
        abba = aggregate_abba_runs(runs, a_name="amp1", b_name="amp0", allow_diff_keys={"amp_busy"})
        self.assertTrue(abba["comparable"])
        self.assertEqual(abba["a_count"], 2)
        self.assertEqual(abba["b_count"], 2)
        m = abba["phases"][0]["metrics"]
        self.assertAlmostEqual(m["fb_fps"]["a"]["median"], 81.0)
        self.assertAlmostEqual(m["fb_fps"]["b"]["median"], 113.0)
        self.assertAlmostEqual(m["fb_fps"]["delta_median"], 32.0)
        md = render_abba_md(abba)
        self.assertIn("ABBA 交叉压测统计报告", md)
        self.assertIn("amp1", md)
        self.assertIn("amp0", md)

        # Distill watch run -> reproducible L2 scenario
        watch_ticks = [
            {"host_ts": 100.0 + i * 2, "phase": "watch", "frontmost": "Safari" if i % 2 == 0 else "Notes", "top_header": {"cpu_user_pct": 48.0, "mem_used_mb": 7800.0, "mem_compressor_mb": 700.0, "disk_write_ops": 35}}
            for i in range(5)
        ]
        sc = distill_scenario_from_run({"meta": {"tag": "manual-01"}}, watch_ticks, name="distilled_test", duration_s=90)
        self.assertEqual(sc["profile"], "interactive_perf")
        self.assertGreaterEqual(len(sc["background_workloads"]), 2)
        self.assertIn("scroll_feed.html", sc["fixtures"])

        # Local HTML fixtures must be zero-network (no external http/https URLs)
        fxs = get_fixture_files()
        self.assertEqual(set(fxs.keys()), {"scroll_feed.html", "glass_dashboard.html", "multitab_worker.html", "video_4k60.html"})
        for fn, body in fxs.items():
            self.assertIn("<!doctype html>", body.lower(), fn)
            self.assertNotIn("http://", body, fn)
            self.assertNotIn("https://", body, fn)

    def test_bg_noise_bootargs_cool_spec_and_harness_guards(self) -> None:
        ps_dirty = parse_ps_lines(
            "  501     1  42.5 180000 0:30.00 /System/Library/PrivateFrameworks/MediaAnalysis.framework/Versions/A/mediaanalysisd\n"
            "  502     1  15.0  90000 0:12.00 /System/Library/Frameworks/CoreServices.framework/Frameworks/Metadata.framework/Support/mds_stores\n"
            "  503     1   2.0  40000 0:05.00 /Applications/Safari.app/Contents/MacOS/Safari\n"
        )
        audit = audit_background_noise_from_ps(ps_dirty, threshold_cpu=10.0)
        self.assertFalse(audit["clean"])
        self.assertEqual([o["name"] for o in audit["offenders"]], ["mediaanalysisd", "mds_stores"])

        flags = parse_bootargs_flags("debug=0x144 platform-sleep=1 opd-gpu-restart=1 opd-dispidle=1 opd-quiet=0")
        self.assertEqual(flags["opd_dispidle"], 1)
        self.assertEqual(flags["opd_quiet"], 0)
        self.assertEqual(flags["platform_sleep"], 1)

        self.assertEqual(dw_mod.parse_cool_spec("shell<=33.5,die<=52"), (33.5, 52.0))
        with self.assertRaises(ValueError):
            dw_mod.parse_cool_spec("badtoken")

        # Lightweight collector omits top/mkfifo/memory_pressure
        lw_script = dw_mod._build_remote_collector_script(3, 15, "sid1", lightweight=True)
        self.assertNotIn("mkfifo", lw_script)
        self.assertNotIn("memory_pressure", lw_script)
        self.assertIn("opd-hw-check", lw_script)

        # Lightweight spikes record marker without launching heavy dump threads
        with tempfile.TemporaryDirectory() as td:
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td),
                target="macos@fe80::1%en0",
                is_ipv6=True,
                pad=None,
                with_serial=False,
                sample_on_spike=True,
                log_on_spike=True,
                lightweight_spikes=True,
            )
            ctx.trigger_flight_recorder({"host_ts": ctx.start_ts + 5.0, "phase": "scroll"}, "tsens_max_c=78.0")
            self.assertEqual(len(ctx.spikes), 1)
            self.assertTrue(ctx.spikes[0]["lightweight"])
            self.assertEqual(len(ctx._spike_threads), 0)

            # BackgroundWorkloadManager starts, uses unique io files, and reaps children on stop
            ssh_cmds: list[str] = []
            ctx.ssh = lambda cmd, timeout=15.0: (ssh_cmds.append(cmd) or (0, "", ""))  # type: ignore[method-assign]
            mgr = dw_mod.BackgroundWorkloadManager(ctx, scope="ut")
            mgr.start([
                {"type": "cpu_pulse", "workers": 2, "duty_pct": 50},
                {"type": "io_burst", "mb": 8, "interval_s": 5},
                {"type": "io_burst", "mb": 4, "interval_s": 7},
            ])
            self.assertEqual(len(mgr.started), 3)
            self.assertIn("/usr/bin/perl", ssh_cmds[0])
            self.assertIn("_1.bin", ssh_cmds[0])
            self.assertIn("_2.bin", ssh_cmds[0])
            mgr.stop_all()
            self.assertEqual(len(mgr.started), 0)
            self.assertIn("pkill -TERM -P", ssh_cmds[-1])
            self.assertIn("kill -TERM", ssh_cmds[-1])

        # Interactive loop: real PadUI.frontmost() schema ("app" key), hang_check_apps filtering,
        # and unidirectional motion freeze detection
        class FrozenPad:
            def __init__(self) -> None:
                self.cur_app = "Safari"

            def fb_hash(self) -> dict[str, object]:
                return {"hash": "0xdeadbeef"}

            def run_actions(self, actions, stop_on_error=False):
                return {"ok": True, "count": len(actions)}

            def open_target(self, app, as_app=True):
                self.cur_app = app
                return None

            def frontmost(self) -> dict[str, object]:
                return {"app": self.cur_app, "bundle_id": f"com.test.{self.cur_app.replace(' ', '')}", "pid": 42, "window": "Main"}

        with tempfile.TemporaryDirectory() as td:
            fpad = FrozenPad()
            ctx2 = dw_mod.HarnessContext(
                out_dir=Path(td),
                target="macos@fe80::1%en0",
                is_ipv6=True,
                pad=fpad,  # type: ignore[arg-type]
                with_serial=True,
                sample_on_spike=False,
                log_on_spike=False,
            )
            import threading
            # Non-scrollable Notes/Terminal must NOT trigger false hangs when hang_check_apps=["Safari"]
            res_notes = dw_mod._exec_interactive_loop(
                ctx2,
                fpad,  # type: ignore[arg-type]
                {
                    "iterations": 3,
                    "hang_check": True,
                    "hang_check_apps": ["Safari"],
                    "switch_apps": ["Notes", "Terminal"],
                    "actions": [{"op": "swipe", "direction": "up", "distance": 0.4, "ms": 150}],
                },
                threading.Event(),
            )
            self.assertEqual(res_notes["ui_hangs"], 0)
            self.assertEqual(res_notes["switch_latency_ms"]["count"], 3)

            # Scrollable Safari (and multi-word "Google Chrome" matched via real "app" key)
            res = dw_mod._exec_interactive_loop(
                ctx2,
                fpad,  # type: ignore[arg-type]
                {
                    "iterations": 3,
                    "hang_check": True,
                    "hang_check_apps": ["Google Chrome"],
                    "switch_apps": ["Google Chrome"],
                    "actions": [
                        {"op": "swipe", "direction": "up", "distance": 0.4, "ms": 150},
                        {"op": "swipe", "direction": "down", "distance": 0.4, "ms": 150},
                    ],
                },
                threading.Event(),
            )
            self.assertEqual(res["iterations"], 3)
            self.assertGreaterEqual(res["ui_hangs"], 1)
            self.assertEqual(res["switch_latency_ms"]["count"], 3)

        # Verify all 7 scenarios (3 legacy + 4 L1/L2/L3) load cleanly & propagate L3 slice_s
        sc_files = sorted((SCRIPTS_DIR / "scenarios").glob("*.json"))
        self.assertGreaterEqual(len(sc_files), 7)
        for sf in sc_files:
            loaded = load_scenario(sf, {})
            self.assertIn("phases", loaded)
            self.assertGreater(len(loaded["phases"]), 0)
        l3 = load_scenario(SCRIPTS_DIR / "scenarios" / "l3_thermal_soak_battery.json", {"duration_s": "300", "slice_s": "60"})
        self.assertEqual(l3["soak_slice_s"], 60)
        self.assertEqual(l3["phases"][1]["duration_s"], 300)
        self.assertEqual(l3["phases"][1]["slice_s"], 60)

    def test_cold_review_regressions(self) -> None:
        # 1. quit_app AppleScript + shell quoting (single-word, multi-word, metacharacters)
        q_safari = dw_mod._build_quit_app_cmd("Safari")
        self.assertEqual(q_safari, """osascript -e 'tell application "Safari" to quit' 2>/dev/null || true""")
        q_chrome = dw_mod._build_quit_app_cmd("Google Chrome")
        self.assertEqual(q_chrome, """osascript -e 'tell application "Google Chrome" to quit' 2>/dev/null || true""")
        q_evil = dw_mod._build_quit_app_cmd('Bad "App" $(id)')
        self.assertIn(r'\"App\"', q_evil)
        self.assertIn("$(id)", q_evil)  # safely inside single-quoted shlex token

        # 2. Lightweight collector VM-only ticks backfill mem_wired_mb, mem_compressor_mb, mem_free_pct
        lw_ticks = []
        prev = None
        for i in range(7):
            t_min = i * 1.0  # 0..6 minutes
            wired_pg = int((3000 + 12 * t_min) * 1024 * 1024 / 16384)
            cmprs_pg = int(400 * 1024 * 1024 / 16384)
            free_pg = int(2000 * 1024 * 1024 / 16384)
            active_pg = int(4000 * 1024 * 1024 / 16384)
            vm_txt = (
                "Mach Virtual Memory Statistics: (page size of 16384 bytes)\n"
                f"Pages free: {free_pg}.\nPages active: {active_pg}.\nPages inactive: 10000.\n"
                f"Pages wired down: {wired_pg}.\nPages occupied by compressor: {cmprs_pg}.\n"
                f"Swapins: {i * 10}.\n"
            )
            tk = parse_tick_block(
                {"HW": json.dumps({"cpu": {"perfMhz": 2200, "primeMhz": 2400}, "thermal": {"maxC": 70.0}}), "VM": vm_txt, "PS": SAMPLE_PS, "APPS": 'ASN:0x0-0x1-"Safari"\n---'},
                host_ts=1000.0 + i * 60.0,
                phase="soak_battery_multiapp",
                prev_tick=prev,
            )
            lw_ticks.append(tk)
            prev = tk
        self.assertAlmostEqual(lw_ticks[0]["top_header"]["mem_wired_mb"], 3000.0, delta=1.0)
        self.assertIsNotNone(lw_ticks[0]["mem_free_pct"])
        lw_trend = compute_soak_trend(lw_ticks, slice_s=180.0)
        self.assertAlmostEqual(lw_trend["wired_mb_slope_per_min"], 12.0, delta=0.5)

        # 3. Trailing 1-tick boundary bucket on exact multiple (900s / 180s) is merged into preceding slice
        exact_ticks = [
            {"host_ts": 1000.0 + i * 10.0, "phase": "soak", "thermal": {"max_c": 70.0}, "cpu": {"perf_mhz": 2200 if i < 90 else 900, "prime_mhz": 2400}}
            for i in range(91)  # 0..900s inclusive => tick 90 at 900s would be a 1-tick bucket
        ]
        tr_exact = compute_soak_trend(exact_ticks, slice_s=180.0)
        self.assertEqual(tr_exact["slice_count"], 5)
        self.assertLess(tr_exact["perf_mhz_degradation_pct"], 5.0)

        # 4. aggregate_fb_perf_slices preserves slice-1 scan_ovl, drop, and worst P99
        merged_fb = aggregate_fb_perf_slices([
            {"win": 10000, "flips": 600, "distinct": 590, "fps": 60.0, "fps_p99_ms": 24.5, "jank12ms": 50, "jank16ms": 20, "scan_ovl": 1, "drop": 3, "fence_max_us": 12000, "latch_max_us": 400},
            {"win": 10000, "flips": 1180, "distinct": 1170, "fps": 118.0, "fps_p99_ms": 9.1, "jank12ms": 2, "jank16ms": 0, "scan_ovl": 0, "drop": 0, "fence_max_us": 3000, "latch_max_us": 500},
        ])
        self.assertEqual(merged_fb["scan_ovl"], 1)
        self.assertEqual(merged_fb["drop"], 3)
        self.assertAlmostEqual(merged_fb["fps_p99_ms"], 24.5)
        self.assertEqual(merged_fb["fence_max_us"], 12000)
        self.assertAlmostEqual(merged_fb["fps"], 89.0)

        # 5. SLO gate skips setup phases (open_fixture) & fails closed when required telemetry is MISSING
        setup_ph = summarize_phase("open_scroll_feed", lw_ticks[:2], {"type": "open_fixture"})
        setup_ph["cpu_perf_mhz"] = {"mean": 900.0, "max": 900.0}
        bench_ph = summarize_phase("scroll_loop", lw_ticks[:2], {"type": "interactive_loop", "ui_hangs": 0})
        bench_ph["cpu_perf_mhz"] = {"mean": 2200.0, "max": 2200.0}
        self.assertEqual(bench_ph["ui_hangs"], 0)
        slo_missing = evaluate_slo_gates({
            "meta": {"slo": {"min_fps": 90.0, "min_perf_mhz_mean": 1800.0}, "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}}},
            "phases": [setup_ph, bench_ph],
        })
        self.assertFalse(slo_missing["passed"])
        chk_map = {(c["name"], c["phase"]): c for c in slo_missing["checks"]}
        self.assertNotIn(("min_perf_mhz_mean", "open_scroll_feed"), chk_map)
        self.assertTrue(chk_map[("min_perf_mhz_mean", "scroll_loop")]["passed"])
        self.assertEqual(chk_map[("min_fps", "overall")]["actual"], "MISSING")
        self.assertFalse(chk_map[("min_fps", "overall")]["passed"])

        # 6. ABBA catches within-variant mismatch (B1 vs B2 differ on allowed key amp_busy) + preserves ui_hangs=0
        def mk_run(v: str, tag: str, amp: int, hangs: int) -> dict[str, object]:
            return {
                "variant": v,
                "tag": tag,
                "report": {
                    "meta": {"tag": tag, "preconditions": {"amp_busy": amp, "lightweight": True, "power_source": "battery"}},
                    "phases": [{"name": "scroll", "duration_s": 25.0, "ui_hangs": hangs, "fluency": {"fps": 100.0, "fps_p99_ms": 10.0}}],
                },
            }
        abba_bad = aggregate_abba_runs(
            [mk_run("A", "01_A", 1, 0), mk_run("B", "02_B", 0, 0), mk_run("B", "03_B", 1, 2), mk_run("A", "04_A", 1, 0)],
            allow_diff_keys={"amp_busy"},
        )
        self.assertFalse(abba_bad["comparable"])
        self.assertIn("ABBA_WITHIN_VARIANT_MISMATCH", {w["code"] for w in abba_bad["warnings"]})
        self.assertEqual(abba_bad["phases"][0]["metrics"]["ui_hangs"]["b"]["n"], 2)
        self.assertAlmostEqual(abba_bad["phases"][0]["metrics"]["ui_hangs"]["b"]["median"], 1.0)

        # 7. diff_runs checks lightweight and power_source parity
        r_lw = mk_run("A", "r1", 1, 0)["report"]
        r_full = json.loads(json.dumps(r_lw))
        r_full["meta"]["preconditions"]["lightweight"] = False
        self.assertFalse(diff_runs(r_lw, r_full)["comparable"])

        # 8. load_scenario rejects unresolved template variables
        with tempfile.TemporaryDirectory() as td:
            bad_sc = Path(td) / "bad.json"
            bad_sc.write_text(json.dumps({"name": "bad", "phases": [{"name": "p1", "duration_s": "{{missing_var}}"}]}))
            with self.assertRaises(ValueError):
                load_scenario(bad_sc, {})

        # 9. capture_user_checkpoint empty section regex does not swallow next section
        with tempfile.TemporaryDirectory() as td:
            ctx3 = dw_mod.HarnessContext(out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True, pad=None, with_serial=False, sample_on_spike=False, log_on_spike=False)
            fake_out = "@@BUILD\nv0.5.3\n@@KLOG_HEAD\n123\n@@POWER_MODE\n0\n@@THERM_PROF\n0\n@@DDR_AUTO\n1\n@@AMP_BUSY\n1\n@@BOOTARGS\nopd-dispidle=1\n@@OPD_TUNED\n1\n@@COLORSPACE\n@@AGENT\n{\"ips_count\": 0}\n@@PS\n@@ASSERT\n"
            ctx3.ssh = lambda cmd, timeout=15.0: (0, fake_out, "")  # type: ignore[method-assign]
            u = ctx3.capture_user_checkpoint()
            self.assertEqual(u["colorspace_raw"], "")
            self.assertEqual(u["agent"], {"ips_count": 0})
            self.assertEqual(u["power_mode"], 0)
            self.assertEqual(u["bootargs_flags"]["opd_dispidle"], 1)

    def test_v2_benchmark_yardsticks_and_scenarios(self) -> None:
        # 1. Localized zh-CN app names ("备忘录"/"终端"/"系统设置") match reliably by Bundle ID (zero false UI Hang!)
        self.assertTrue(dw_mod._frontmost_matches({"app": "备忘录", "bundle_id": "com.apple.Notes"}, "Notes"))
        self.assertTrue(dw_mod._frontmost_matches({"app": "终端", "bundle_id": "com.apple.Terminal"}, "Terminal"))
        self.assertTrue(dw_mod._frontmost_matches({"app": "系统设置", "bundle_id": "com.apple.systempreferences"}, "System Settings"))
        self.assertFalse(dw_mod._frontmost_matches({"app": "备忘录", "bundle_id": "com.apple.Notes"}, "Safari"))

        class ZhCnPad:
            def __init__(self) -> None:
                self.cur = ("Safari", "com.apple.Safari")

            def fb_hash(self) -> dict[str, object]:
                return {"hash": "0x1234"}

            def run_actions(self, actions, stop_on_error=False):
                return {"ok": True}

            def open_target(self, app, as_app=True):
                zh_map = {
                    "Safari": ("Safari浏览器", "com.apple.Safari"),
                    "Notes": ("备忘录", "com.apple.Notes"),
                    "Terminal": ("终端", "com.apple.Terminal"),
                    "TextEdit": ("文本编辑", "com.apple.TextEdit"),
                    "System Settings": ("系统设置", "com.apple.systempreferences"),
                }
                self.cur = zh_map[app]

            def frontmost(self) -> dict[str, object]:
                return {"app": self.cur[0], "bundle_id": self.cur[1], "pid": 99, "window": "w"}

        import threading
        with tempfile.TemporaryDirectory() as td:
            zpad = ZhCnPad()
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=zpad, with_serial=True, sample_on_spike=False, log_on_spike=False,  # type: ignore[arg-type]
            )
            res = dw_mod._exec_interactive_loop(
                ctx,
                zpad,  # type: ignore[arg-type]
                {
                    "iterations": 5,
                    "hang_check": False,
                    "switch_apps": [
                        {"app": "Safari", "bundle_id": "com.apple.Safari"},
                        {"app": "Notes", "bundle_id": "com.apple.Notes"},
                        {"app": "Terminal", "bundle_id": "com.apple.Terminal"},
                        {"app": "TextEdit", "bundle_id": "com.apple.TextEdit"},
                        {"app": "System Settings", "bundle_id": "com.apple.systempreferences"},
                    ],
                },
                threading.Event(),
            )
            self.assertEqual(res["ui_hangs"], 0)
            self.assertEqual(res["switch_latency_ms"]["count"], 5)
            self.assertIn("p50", res["switch_latency_ms"])
            self.assertIn("p95", res["switch_latency_ms"])
            self.assertIn("p99", res["switch_latency_ms"])

            # 1b. M3-3: When pad exposes on-device measure_app_switch(), _exec_interactive_loop
            #     uses it directly (zero osascript/SSH polling distortion) and records its exact ms.
            class OnDeviceSwitchPad(ZhCnPad):
                def __init__(self) -> None:
                    super().__init__()
                    self.measured: list[tuple[str, str | None]] = []

                def measure_app_switch(self, app: str, bundle_id: str | None = None, timeout_s: float = 6.0):
                    self.measured.append((app, bundle_id))
                    return {"ok": True, "switch_ms": 112.5, "open_ms": 82.0, "confirm_ms": 30.5}

            opad = OnDeviceSwitchPad()
            ctx_od = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=opad, with_serial=False, sample_on_spike=False, log_on_spike=False,  # type: ignore[arg-type]
            )
            res_od = dw_mod._exec_interactive_loop(
                ctx_od,
                opad,  # type: ignore[arg-type]
                {"iterations": 3, "hang_check": False, "switch_apps": ["Notes", "Terminal", "Safari"]},
                threading.Event(),
            )
            self.assertEqual(res_od["ui_hangs"], 0)
            self.assertEqual(res_od["switch_latency_ms"]["p50"], 112.5)
            self.assertEqual(len(opad.measured), 3)
            self.assertEqual(opad.measured[0], ("Notes", "com.apple.Notes"))

            # 1c. M3-3: PadUI.frontmost(include_window=False) omits osascript System Events call
            import pad_ui as pad_ui_mod
            pui = pad_ui_mod.PadUI.__new__(pad_ui_mod.PadUI)
            seen_scripts: list[str] = []
            pui._ssh_check = lambda cmd, timeout=10.0, desc="": (seen_scripts.append(cmd) or '"备忘录" ASN:0x0-0x1:\n  "CFBundleIdentifier"="com.apple.Notes"\n  "pid"=77\n---WIN---\n')  # type: ignore[method-assign]
            fm_fast = pui.frontmost(include_window=False)
            self.assertEqual(fm_fast["bundle_id"], "com.apple.Notes")
            self.assertNotIn("osascript", seen_scripts[0])

            # 2. Safari cleanup defaults to non-destructive window close (preserves LastSession.plist & defaults),
            #    and only removes Saved Application State / LastSession.plist on opt-in reset_session=True.
            cmds: list[str] = []
            ctx.ssh = lambda cmd, timeout=15.0: (cmds.append(cmd) or (0, "", ""))  # type: ignore[method-assign]
            dw_mod._clean_safari_state(ctx)
            self.assertIn("close every window", cmds[0])
            self.assertNotIn("LastSession.plist", cmds[0])
            self.assertNotIn("defaults write", cmds[0])
            dw_mod._clean_safari_state(ctx, reset_session=True)
            self.assertIn("Saved Application State/com.apple.Safari.savedState", cmds[1])
            self.assertIn("LastSession.plist", cmds[1])

            # 3. Dynamic mem_hog sizing targets 84% of physical RAM safely
            fake_mem = (
                "11064700928\n---\n"
                "Mach Virtual Memory Statistics: (page size of 16384 bytes)\n"
                "Pages active: 100000.\nPages wired down: 80000.\nPages occupied by compressor: 10000.\n"
            )
            ctx.ssh = lambda cmd, timeout=15.0: (0, fake_mem, "")  # type: ignore[method-assign]
            mgr = dw_mod.BackgroundWorkloadManager(ctx, scope="s4")
            mb = mgr._resolve_mem_hog_mb({"type": "mem_hog", "target_used_pct": 84})
            # 10552 MiB * 0.84 - ~2968 MiB used ~= 5895 MiB
            self.assertGreaterEqual(mb, 5500)
            self.assertLessEqual(mb, 8230)

        # 4. Widened V2 fb perf parsing & active_fps / touch_to_first_flip / dt_max_ms (>31.87ms!)
        fb_v2 = parse_fb_perf(
            "[fb] perf: active=2 win=25000ms flips=450 distinct=420 distinct_fps=16.8 intf=3000 fps=18.0 "
            "active_fps=58.6 active_ms=7680 frame_p50_ms=16.62 frame_p95_ms=17.87 fps_p99_ms=45.50 "
            "dt_max_ms=122.50 idle_gaps=16 jank12ms=440 jank16ms=180 jank33ms=6 "
            "lag_late=2 fence_max_us=4200 latch_max_us=850 in2photon_p50_ms=14.50 in2photon_p95_ms=78.50 "
            "scan_ovl=0 drop=0 cb3_fsr=0x0"
        )
        fl = summarize_fb_perf(fb_v2)
        self.assertAlmostEqual(fl["active_fps"], 58.6)
        self.assertAlmostEqual(fl["active_scroll_fps"], 58.6)
        self.assertAlmostEqual(fl["fps_p99_ms"], 45.50)
        self.assertAlmostEqual(fl["dt_max_ms"], 122.50)
        self.assertAlmostEqual(fl["in2photon_p50_ms"], 14.50)
        self.assertAlmostEqual(fl["in2photon_p95_ms"], 78.50)
        self.assertEqual(fl["jank33ms"], 6)

        # 5. Dual-track 60Hz vs 120Hz SLO gate + null override
        ph60 = summarize_phase("safari_60", [], {"type": "interactive_loop", "target_hz": 60, "fb_perf": {**fb_v2, "fps_p99_ms": 18.5, "jank33ms": 1, "in2photon_p95_ms": 22.0}})
        ph120 = summarize_phase(
            "native_120", [],
            {
                "type": "jank_bench", "target_hz": 120,
                "slo": {"min_active_fps": 95.0, "min_native_fps": 95.0, "max_p99_ms": 12.5, "max_in2photon_p95_ms": None},
                "fb_perf": {"flips": 2000, "distinct": 1990, "fps": 115.0, "active_fps": 116.2, "frame_p50_ms": 8.37, "frame_p95_ms": 9.12, "fps_p99_ms": 10.62, "jank12ms": 4, "jank16ms": 1, "jank33ms": 0, "drop": 0, "scan_ovl": 0},
                "jank_bench": {"scenario": "scroll_list", "avg_fps": 116.4, "p99_ms": 10.8},
            },
        )
        slo_dual = evaluate_slo_gates({
            "meta": {
                "slo": {"min_active_fps": 52.0, "max_p99_ms": 22.0, "max_jank33_pct": 2.0, "max_in2photon_p95_ms": 28.0},
                "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
            },
            "phases": [ph60, ph120],
        })
        self.assertTrue(slo_dual["passed"], slo_dual["checks"])

        # 6. Verify all 5 V2 real heavy scenarios load cleanly
        for sc_name in (
            "v2_s1_native_120hz.json",
            "v2_s2_app_switch_matrix.json",
            "v2_s3_dual_burn_interactive.json",
            "v2_s4_mem_pressure_ufs.json",
            "v2_s5_media_soak_sleep.json",
        ):
            sc = load_scenario(SCRIPTS_DIR / "scenarios" / sc_name, {})
            self.assertGreater(len(sc["phases"]), 0, sc_name)
        s5_short = load_scenario(SCRIPTS_DIR / "scenarios" / "v2_s5_media_soak_sleep.json", {"soak_duration_s": "120", "soak_slice_s": "60"})
        self.assertEqual(s5_short["soak_slice_s"], 60)

    def test_cold_diff_regressions_slo_percentiles_abba_cleanup_and_scenarios(self) -> None:
        import argparse
        import subprocess
        import threading
        import daily_workload as dw_mod
        import pad_ui as pad_ui_mod
        from unittest import mock

        # 0. OPEN-5: PadUI.measure_app_switch generates valid Perl (no Python fork_exec EBADF) and parses timed_out
        pui = pad_ui_mod.PadUI.__new__(pad_ui_mod.PadUI)
        captured_cmd: list[str] = []
        pui._ssh_check = lambda cmd, timeout=10.0, desc="": (  # type: ignore[method-assign]
            captured_cmd.append(cmd) or '{"ok":false,"timed_out":true,"switch_ms":6001.0,"open_ms":50.0,"confirm_ms":5951.0,"app":"Finder","bundle_id":"com.apple.finder"}\n'
        )
        sw_out = pui.measure_app_switch("Safari", bundle_id="com.apple.Safari", timeout_s=6.0)
        self.assertFalse(sw_out["ok"])
        self.assertTrue(sw_out["timed_out"])
        self.assertIn("/usr/bin/perl -e", captured_cmd[0])
        self.assertNotIn("python3", captured_cmd[0])
        # Verify the generated Perl snippet passes `perl -c` syntax check on host
        import shlex as _shlex
        argv = _shlex.split(captured_cmd[0])
        perl_src = argv[2]
        cp = subprocess.run(["/usr/bin/perl", "-c", "-e", perl_src], capture_output=True, text=True)
        self.assertEqual(cp.returncode, 0, cp.stderr)

        # 1. OPEN-1: Phase ok=False / non-zero rc / per-phase missing metric MUST fail SLO!
        s5_bad_report = {
            "meta": {
                "slo": {"max_ui_hangs": 0},
                "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
            },
            "phases": [
                summarize_phase("s5_media", [], {"type": "media_play", "media": {"ok": False, "error": "ffmpeg failed"}}),
                summarize_phase("s5_sleep", [], {"type": "pm_sleep_resume", "pm_sleep": {"ok": False, "wake_ok": False, "ssh_ok": False}}),
                summarize_phase(
                    "s5_post_wake",
                    [],
                    {
                        "type": "jank_bench",
                        "fb_perf_expected": True,
                        "slo": {"min_native_fps": 95.0, "min_active_fps": 95.0},
                        "jank_bench": {"scenario": "scroll_list", "rc": 127},
                    },
                ),
            ],
        }
        s5_res = evaluate_slo_gates(s5_bad_report)
        self.assertFalse(s5_res["passed"])
        chk = {(c["name"], c["phase"]): c for c in s5_res["checks"]}
        self.assertFalse(chk[("phase_errors", "overall")]["passed"])
        self.assertEqual(set(chk[("phase_errors", "overall")]["actual"]), {"s5_media", "s5_sleep", "s5_post_wake"})
        self.assertEqual(chk[("min_native_fps", "s5_post_wake")]["actual"], "MISSING")
        self.assertEqual(chk[("min_active_fps", "s5_post_wake")]["actual"], "MISSING")

        # 2. D2: Nearest-rank percentiles for n=2 and n=20 (slowest 5000ms spike MUST hit P99!)
        with tempfile.TemporaryDirectory() as td:
            def _run_switch_latencies(vals: list[float]) -> dict:
                it = iter(vals)
                class _Pad:
                    def measure_app_switch(self, app, bundle_id=None, timeout_s=6.0):
                        return {"ok": True, "timed_out": False, "switch_ms": next(it)}
                ctx = dw_mod.HarnessContext(
                    out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                    pad=_Pad(), with_serial=False, sample_on_spike=False, log_on_spike=False,  # type: ignore[arg-type]
                )
                return dw_mod._exec_interactive_loop(
                    ctx, _Pad(),  # type: ignore[arg-type]
                    {"iterations": len(vals), "hang_check": False, "switch_apps": ["Safari"]},
                    threading.Event(),
                )

            r2 = _run_switch_latencies([100.0, 900.0])["switch_latency_ms"]
            self.assertEqual(r2["p95"], 900.0)
            self.assertEqual(r2["p99"], 900.0)
            r20 = _run_switch_latencies([100.0] * 18 + [250.0, 5000.0])["switch_latency_ms"]
            self.assertEqual(r20["p95"], 250.0)
            self.assertEqual(r20["p99"], 5000.0)

            # 3. OPEN-5: measure_app_switch exception falls back to polling (0 ui_hangs),
            #    while genuine timed_out=True counts as 1 ui_hang.
            class _ErrFallbackPad:
                def __init__(self) -> None:
                    self.opened: list[str] = []
                def measure_app_switch(self, app, bundle_id=None, timeout_s=6.0):
                    raise RuntimeError("SSH EBADF glitch")
                def open_target(self, app, as_app=True):
                    self.opened.append(app)
                def frontmost(self, include_window=False):
                    return {"app": "Safari", "bundle_id": "com.apple.Safari"}

            efp = _ErrFallbackPad()
            ctx_ef = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=efp, with_serial=False, sample_on_spike=False, log_on_spike=False,  # type: ignore[arg-type]
            )
            res_ef = dw_mod._exec_interactive_loop(
                ctx_ef, efp,  # type: ignore[arg-type]
                {"iterations": 2, "hang_check": False, "switch_apps": ["Safari"]},
                threading.Event(),
            )
            self.assertEqual(res_ef["ui_hangs"], 0)
            self.assertEqual(len(efp.opened), 2)

            class _TimeoutPad:
                def measure_app_switch(self, app, bundle_id=None, timeout_s=6.0):
                    return {"ok": False, "timed_out": True, "switch_ms": 6000.0}

            res_to = dw_mod._exec_interactive_loop(
                ctx_ef, _TimeoutPad(),  # type: ignore[arg-type]
                {"iterations": 1, "hang_check": False, "switch_apps": ["Safari"]},
                threading.Event(),
            )
            self.assertEqual(res_to["ui_hangs"], 1)

            # 4. OPEN-6 + D3: stop_all retains `started` on rc=255/exception and succeeds on retry;
            #    worker commands include finite TTL and zsh-safe `/bin/sh -c` cleanup.
            ssh_results = iter([(255, "", "ssh closed"), (0, "", "")])
            seen_cmds: list[str] = []
            ctx_bg = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=None, with_serial=False, sample_on_spike=False, log_on_spike=False,
            )
            ctx_bg.ssh = lambda cmd, timeout=10.0: (seen_cmds.append(cmd) or next(ssh_results))  # type: ignore[method-assign]
            mgr = dw_mod.BackgroundWorkloadManager(ctx_bg, scope="t6")
            cpu_cmd = mgr._build_stressor_cmd({"type": "cpu_pulse", "workers": 1})
            self.assertIn("$dl=time()+", cpu_cmd)
            mgr.started.append({"type": "cpu_pulse"})
            ok1 = mgr.stop_all(retries=1)
            self.assertFalse(ok1)
            self.assertEqual(len(mgr.started), 1)
            self.assertIn("/bin/sh -c", seen_cmds[0])
            ok2 = mgr.stop_all(retries=1)
            self.assertTrue(ok2)
            self.assertEqual(len(mgr.started), 0)

            # 5. D3: Unreadable thermal sensors & failed `ps` MUST NOT pass gates!
            ctx_fail = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=None, with_serial=False, sample_on_spike=False, log_on_spike=False,
            )
            ctx_fail.ssh = lambda cmd, timeout=10.0: (1, "", "err")  # type: ignore[method-assign]
            stop_now = threading.Event()
            with mock.patch.object(dw_mod, "_sleep_interruptible", side_effect=lambda _s, ev: ev.set()):
                cool = dw_mod.wait_for_thermal_cooldown(ctx_fail, 34.0, 54.0, 10.0, stop_now)
            self.assertFalse(cool["passed"])
            self.assertEqual(cool.get("reason"), "sensors_unreadable")
            bg_fail = dw_mod.wait_for_quiet_background(ctx_fail, 0.0, threading.Event())
            self.assertFalse(bg_fail["clean"])

            # 6. OPEN-3: ABBA rejects one-sided --b-cmd.
            abba_ns = argparse.Namespace(
                scenario="l1_fluency_micro", a_name="A", b_name="B", a_cmd="", b_cmd="ssh:echo b",
                pairs=2, tag="t_onesided", out_dir=td, allow_diff_key=[], no_serial=True,
                host="macos@fe80::1%en0", no_lease=True, lease_wait=5.0, strict=False,
            )
            self.assertEqual(dw_mod.cmd_abba(abba_ns), 2)

        # 7. OPEN-2 + D4: Every built-in scenario JSON with 0<coord<=1 MUST set norm=True,
        #    and 60Hz Safari soak scenarios must not demand >60 fps wall-clock min_fps.
        for sc_file in sorted((SCRIPTS_DIR / "scenarios").glob("*.json")):
            sc_data = json.loads(sc_file.read_text(encoding="utf-8"))
            for ph in sc_data.get("phases") or []:
                for act_list_key in ("actions", "touch_actions"):
                    for act in ph.get(act_list_key) or []:
                        if act.get("op") in ("tap", "dblclick", "hold", "drag", "scroll"):
                            coords = [
                                (act.get("x"), act.get("y")),
                                (act.get("x1"), act.get("y1")),
                                (act.get("x2"), act.get("y2")),
                            ]
                            for x, y in coords:
                                if isinstance(x, (int, float)) and isinstance(y, (int, float)) and (0 < x <= 1.0 and 0 < y <= 1.0):
                                    self.assertTrue(act.get("norm") is True, f"{sc_file.name}: {act} missing norm=true")
            if sc_file.name.startswith("l3_thermal_soak_"):
                slo_d = sc_data.get("slo") or {}
                self.assertNotIn("min_fps", slo_d)
                self.assertLessEqual(float(slo_d.get("min_active_fps", 0.0)), 60.0)

        # 8. OPEN-8: `watch` Ctrl-C interrupt returns 0 when invariants are clean (not 130).
        with tempfile.TemporaryDirectory() as td:
            watch_ns = argparse.Namespace(
                duration=0.0, with_serial=False, batt_suspend=False,
                tag="w_ctrlc", out_dir=td, host="macos@fe80::1%en0",
                interval=2, top_n=5, lease_wait=5.0, no_lease=True,
                temp_warn=72.0, temp_ramp=8.0, spike_cooldown=30.0,
                no_flight_recorder=True, no_sample=True, no_oslog=True,
                batt_suspend_sec=120, batt_suspend_renew_s=85.0, batt_settle_s=1.0,
                lightweight=True, force_flight_recorder=False, wait_cool=None,
                cool_timeout=10.0, wait_quiet_bg=0.0, reset_safari_state=False,
                quiet=True, verbose=False,
            )
            class _FakeCollector:
                def __init__(self, *a, **kw):
                    self.ticks = []
                    self.error = None
                def set_phase(self, _p): pass
                def start(self): pass
                def stop(self): pass

            def _trigger_sig(_s, ev):
                ev.set()

            with mock.patch.object(dw_mod, "resolve_ssh_target", return_value=("macos@fe80::1%en0", True)), \
                 mock.patch.object(dw_mod, "StreamCollector", _FakeCollector), \
                 mock.patch.object(dw_mod.HarnessContext, "capture_user_checkpoint", return_value={"klog_head": 0, "pids": {}, "ips": []}), \
                 mock.patch.object(dw_mod.HarnessContext, "capture_kernel_checkpoint", return_value={}), \
                 mock.patch.object(dw_mod.HarnessContext, "close"), \
                 mock.patch.object(dw_mod, "_sleep_interruptible", side_effect=_trigger_sig):
                rc_w = dw_mod.cmd_run_or_watch(watch_ns, "watch")
            self.assertEqual(rc_w, 0)

    def test_cold_diff_rev2_regressions_o1_to_o10_and_d7(self) -> None:
        import argparse
        import signal
        import subprocess
        import threading
        import daily_workload as dw_mod
        import pad_ui as pad_ui_mod
        from unittest import mock

        # O1: shell_task rc=1, launch_app frontmost_ms=None, ui_actions ok=False MUST fail phase_errors!
        o1_rep = {
            "meta": {
                "slo": {"max_ui_hangs": 0},
                "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
            },
            "phases": [
                summarize_phase("sh_fail", [], {"type": "shell_task", "shell": {"rc": 1}}),
                summarize_phase("la_fail", [], {"type": "launch_app", "launch": {"app": "Safari", "frontmost_ms": None}}),
                summarize_phase("ui_fail", [], {"type": "ui_actions", "ui": {"result": {"ok": False, "error": "boom"}}}),
            ],
        }
        o1_res = evaluate_slo_gates(o1_rep)
        self.assertFalse(o1_res["passed"])
        o1_chk = {(c["name"], c["phase"]): c for c in o1_res["checks"]}
        self.assertEqual(set(o1_chk[("phase_errors", "overall")]["actual"]), {"sh_fail", "la_fail", "ui_fail"})

        # O2 + O3: Missing swapins/tsens/mem_free, missing per-phase perf_mhz, collector_error, thermal_gate failed MUST fail SLO!
        o2_rep = {
            "meta": {
                "slo": {"max_swapins_per_s": 50.0, "max_tsens_c": 95.0, "min_mem_free_pct": 5.0, "min_perf_mhz_mean": 1800.0, "require_clean_env": True},
                "invariants": {"ok": True, "smmu_err_delta": 0, "new_ips": 0, "pid_drift": {}},
                "collector_error": "ssh broken pipe",
                "thermal_gate": {"enabled": True, "passed": False, "reason": "sensors_unreadable"},
                "bg_noise_audit": {"clean": False, "error": "ps_unreadable"},
            },
            "phases": [
                summarize_phase("p1", [], {"type": "jank_bench", "fb_perf_expected": True, "fb_perf": {"flips": 100, "fps": 110.0, "active_fps": 110.0, "drop": 0, "scan_ovl": 0}, "jank_bench": {"avg_fps": 110.0}}),
            ],
        }
        o2_res = evaluate_slo_gates(o2_rep)
        self.assertFalse(o2_res["passed"])
        o2_names = {c["name"] for c in o2_res["checks"] if not c["passed"]}
        self.assertTrue({"collector_ok", "thermal_cooldown_gate", "bg_noise_clean", "max_swapins_per_s", "max_tsens_c", "min_mem_free_pct", "min_perf_mhz_mean"} <= o2_names, o2_names)

        # O3: capture_user_checkpoint with empty PS returns clean=False, and check-env with unreadable temps returns 1!
        with tempfile.TemporaryDirectory() as td:
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=None, with_serial=False, sample_on_spike=False, log_on_spike=False,
            )
            ctx.ssh = lambda cmd, timeout=10.0: (1, "", "ssh fail")  # type: ignore[method-assign]
            u = ctx.capture_user_checkpoint()
            self.assertFalse(u["bg_noise_audit"]["clean"])

            ce_ns = argparse.Namespace(no_serial=True, host="macos@fe80::1%en0", no_lease=True, lease_wait=5.0, json=True)
            with mock.patch.object(dw_mod, "resolve_ssh_target", return_value=("macos@fe80::1%en0", True)), \
                 mock.patch.object(dw_mod.HarnessContext, "ssh", return_value=(1, "", "err")), \
                 mock.patch.object(dw_mod.HarnessContext, "close"):
                self.assertEqual(dw_mod.cmd_check_env(ce_ns), 1)

            # O4 & O8: BackgroundWorkloadManager honors long soak TTL (>1200s) and uses process-group kill for shell workers
            mgr_long = dw_mod.BackgroundWorkloadManager(ctx, scope="soak", default_ttl_s=4200)
            c_cpu = mgr_long._build_stressor_cmd({"type": "cpu_pulse", "workers": 1})
            c_sh = mgr_long._build_stressor_cmd({"type": "shell", "cmd": "sleep 30"})
            self.assertIn("$dl=time()+4200", c_cpu)
            self.assertIn("setpgrp(0, 0)", c_sh)
            self.assertIn("alarm(4200)", c_sh)

        # O5: Real firmware serial error strings MUST be rejected by _apply_variant_cmd!
        for fw_err in (
            "[s6] unknown subcommand; try 's6 help'",
            "[dpu] usage: dpu <subcmd>",
            "ERR: bad value",
            "[ddr] auto REFUSED",
            "",
        ):
            class _FakePad:
                def __enter__(self): return self
                def __exit__(self, *a): return False
                def serial_exec(self, _c, _e, timeout=6.0): return fw_err
            with mock.patch.object(dw_mod, "PadUI", return_value=_FakePad()):
                with self.assertRaises(RuntimeError, msg=f"Should reject: {fw_err!r}"):
                    dw_mod._apply_variant_cmd("serial:s6 typo", with_serial=True, host_override=None, use_lease=False)

        # O6 + D7: ABBA restores variant A in finally EVEN WHEN variant B command fails AND uses one outer lease!
        with tempfile.TemporaryDirectory() as td:
            applied: list[str] = []
            leases_entered: list[str] = []
            def _fake_apply(cmd, **_kw):
                applied.append(cmd)
                if cmd == "ssh:set_b":
                    raise RuntimeError("B ssh timeout after apply")
            class _FakeLease:
                def __init__(self, **kw): self.owner = kw.get("owner", "")
                def __enter__(self): leases_entered.append(self.owner); return self
                def __exit__(self, *a): return False
            abba_ns = argparse.Namespace(
                scenario="l1_fluency_micro", a_name="A", b_name="B", a_cmd="ssh:set_a", b_cmd="ssh:set_b",
                pairs=1, tag="t_restore", out_dir=td, allow_diff_key=[], no_serial=True,
                host="macos@fe80::1%en0", no_lease=False, lease_wait=5.0, strict=False,
            )
            def _fake_run(ns, _mode):
                p = Path(ns.out_dir) / ns.tag
                p.mkdir(parents=True, exist_ok=True)
                (p / "report.json").write_text('{"meta":{"tag":"ok","preconditions":{}},"phases":[]}\n', encoding="utf-8")
                return 0
            with mock.patch.object(dw_mod, "DeviceLease", _FakeLease), \
                 mock.patch.object(dw_mod, "_apply_variant_cmd", side_effect=_fake_apply), \
                 mock.patch.object(dw_mod, "cmd_run_or_watch", side_effect=_fake_run):
                with self.assertRaises(RuntimeError):
                    dw_mod.cmd_abba(abba_ns)
            self.assertEqual(len(leases_entered), 1)
            self.assertEqual(applied, ["ssh:set_a", "ssh:set_b", "ssh:set_a"])

        # O7: Generated Perl for measure_app_switch returns error (timed_out=False) when `open -a` fails!
        pui = pad_ui_mod.PadUI.__new__(pad_ui_mod.PadUI)
        captured: list[str] = []
        pui._ssh_check = lambda cmd, timeout=10.0, desc="": (captured.append(cmd) or '{"ok":true,"timed_out":false,"switch_ms":10.0}')  # type: ignore[method-assign]
        pui.measure_app_switch("NonExistentApp_OPD2515_XYZ", bundle_id="com.invalid.none", timeout_s=0.5)
        import shlex as _shlex
        perl_src = _shlex.split(captured[0])[2]
        cp = subprocess.run(["/usr/bin/perl", "-e", perl_src, "--", "NonExistentApp_OPD2515_XYZ_99999", "com.invalid.none", "0.5"], capture_output=True, text=True)
        self.assertEqual(cp.returncode, 0, cp.stderr)
        parsed_o7 = json.loads(cp.stdout.strip().splitlines()[-1])
        self.assertFalse(parsed_o7["ok"])
        self.assertFalse(parsed_o7["timed_out"])
        self.assertIn("open_failed", str(parsed_o7.get("error", "")))

        # O9: distill sets target_hz=60 and hang_check_apps=["Safari"] (no false DISPLAY_JANK_120HZ!)
        distilled = distill_scenario_from_run({"meta": {"tag": "w"}}, [], name="d60", duration_s=60)
        self.assertEqual(distilled["phases"][1]["target_hz"], 60)
        self.assertEqual(distilled["phases"][1]["hang_check_apps"], ["Safari"])

        # O10: SIGHUP SIG_IGN (nohup) is preserved by cmd_run_or_watch!
        if hasattr(signal, "SIGHUP"):
            orig_hup = signal.getsignal(signal.SIGHUP)
            try:
                signal.signal(signal.SIGHUP, signal.SIG_IGN)
                seen_hup = []
                def _check_hup(_s, ev):
                    seen_hup.append(signal.getsignal(signal.SIGHUP))
                    ev.set()
                with tempfile.TemporaryDirectory() as td:
                    w_ns = argparse.Namespace(
                        duration=0.0, with_serial=False, batt_suspend=False,
                        tag="w_nohup", out_dir=td, host="macos@fe80::1%en0",
                        interval=2, top_n=5, lease_wait=5.0, no_lease=True,
                        temp_warn=72.0, temp_ramp=8.0, spike_cooldown=30.0,
                        no_flight_recorder=True, no_sample=True, no_oslog=True,
                        batt_suspend_sec=120, batt_suspend_renew_s=85.0, batt_settle_s=1.0,
                        lightweight=True, force_flight_recorder=False, wait_cool=None,
                        cool_timeout=10.0, wait_quiet_bg=0.0, reset_safari_state=False,
                        quiet=True, verbose=False,
                    )
                    class _FC:
                        def __init__(self, *a, **kw): self.ticks = []; self.error = None
                        def set_phase(self, _p): pass
                        def start(self): pass
                        def stop(self): pass
                    with mock.patch.object(dw_mod, "resolve_ssh_target", return_value=("macos@fe80::1%en0", True)), \
                         mock.patch.object(dw_mod, "StreamCollector", _FC), \
                         mock.patch.object(dw_mod.HarnessContext, "capture_user_checkpoint", return_value={"klog_head": 0, "pids": {}, "ips": [], "bg_noise_audit": {"clean": True}}), \
                         mock.patch.object(dw_mod.HarnessContext, "capture_kernel_checkpoint", return_value={}), \
                         mock.patch.object(dw_mod.HarnessContext, "close"), \
                         mock.patch.object(dw_mod, "_sleep_interruptible", side_effect=_check_hup):
                        dw_mod.cmd_run_or_watch(w_ns, "watch")
                self.assertEqual(seen_hup, [signal.SIG_IGN])
            finally:
                signal.signal(signal.SIGHUP, orig_hup)

        # D7: preflight_audit.py includes daily_workload_assets.py in test_daily_workload cache deps
        pf_txt = (SCRIPTS_DIR / "preflight_audit.py").read_text(encoding="utf-8")
        self.assertIn("scripts/daily_workload_assets.py", pf_txt)

    def test_cold_diff_rev3_real_process_reap_eof_lsappinfo_and_serial_errors(self) -> None:
        import os
        import subprocess
        import threading
        import time
        import daily_workload as dw_mod
        from unittest import mock

        # 1. O8 real Red->Green:
        #    (a) active nested child (`sleep 60 & ...; wait`): assert alive BEFORE stop_all(), dead AFTER!
        #    (b) early-exiting outer shell (`sleep 60 & ...`): assert guard waitpid reaps -$pid cleanly!
        with tempfile.TemporaryDirectory() as td:
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td), target="localhost", is_ipv6=False,
                pad=None, with_serial=False, sample_on_spike=False, log_on_spike=False,
            )
            def _local_sh(cmd: str, timeout: float = 10.0):
                p = subprocess.run(["/bin/sh", "-c", cmd], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout)
                return p.returncode, p.stdout, p.stderr
            ctx.ssh = _local_sh  # type: ignore[method-assign]

            def _pid_alive(pid: int) -> bool:
                try:
                    os.kill(pid, 0)
                    return True
                except ProcessLookupError:
                    return False
                except PermissionError:
                    return True

            # (a) Running nested child must survive until stop_all() and die immediately after stop_all()
            child_pid_file = Path(td) / "nested_child.pid"
            mgr = dw_mod.BackgroundWorkloadManager(ctx, scope="reap_active", default_ttl_s=60)
            mgr.start([{"type": "shell", "cmd": f"sleep 60 & echo $! > {child_pid_file}; wait"}])
            for _ in range(30):
                if child_pid_file.is_file() and child_pid_file.read_text().strip():
                    break
                time.sleep(0.05)
            self.assertTrue(child_pid_file.is_file(), "nested child pid file written")
            nested_pid = int(child_pid_file.read_text().strip())
            self.assertTrue(_pid_alive(nested_pid), "nested child must still be alive before stop_all()")
            self.assertTrue(mgr.stop_all())
            for _ in range(20):
                if not _pid_alive(nested_pid):
                    break
                time.sleep(0.05)
            self.assertFalse(_pid_alive(nested_pid), f"nested child pid {nested_pid} survived stop_all()!")

            # (b) Early-exiting outer shell must also reap its background child via guard waitpid
            early_pid_file = Path(td) / "early_child.pid"
            mgr2 = dw_mod.BackgroundWorkloadManager(ctx, scope="reap_early", default_ttl_s=60)
            mgr2.start([{"type": "shell", "cmd": f"sleep 60 & echo $! > {early_pid_file}"}])
            for _ in range(30):
                if early_pid_file.is_file() and early_pid_file.read_text().strip():
                    break
                time.sleep(0.05)
            self.assertTrue(early_pid_file.is_file(), "early child pid file written")
            early_pid = int(early_pid_file.read_text().strip())
            self.assertTrue(mgr2.stop_all())
            for _ in range(20):
                if not _pid_alive(early_pid):
                    break
                time.sleep(0.05)
            self.assertFalse(_pid_alive(early_pid), f"early-exit child pid {early_pid} survived!")

            # 2. O2 real Red->Green: StreamCollector premature EOF (rc=255) sets collector.error!
            fake_ssh = Path(td) / "fake_ssh.sh"
            fake_ssh.write_text(
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "echo '@@TICK_BEGIN'\n"
                "echo '@@TICK_END'\n"
                "echo 'Connection closed by remote host' >&2\n"
                "exit 255\n",
                encoding="utf-8",
            )
            fake_ssh.chmod(0o755)
            sc = dw_mod.StreamCollector(
                "macos@fe80::1%en0", True, interval_s=1, top_n=5,
                ticks_path=Path(td) / "ticks.jsonl", lightweight=True,
            )
            with mock.patch.object(dw_mod, "ssh_cmd_prefix", return_value=[str(fake_ssh), "ignored"]):
                sc._run()
            self.assertIsNotNone(sc.error)
            self.assertIn("255", str(sc.error))

            # 2b. O2 residual Red->Green: stdout closes while grandchild holds stderr open -> bounded kill + sc.error set!
            hang_sleep_pid_file = Path(td) / "hang_sleep.pid"
            hang_ssh = Path(td) / "hang_ssh.sh"
            hang_ssh.write_text(
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "echo '@@TICK_BEGIN'\n"
                "echo '@@TICK_END'\n"
                "exec 1>&-\n"
                f"sleep 30 & echo $! > {hang_sleep_pid_file}; wait\n",
                encoding="utf-8",
            )
            hang_ssh.chmod(0o755)
            sc_hang = dw_mod.StreamCollector(
                "macos@fe80::1%en0", True, interval_s=1, top_n=5,
                ticks_path=Path(td) / "ticks_hang.jsonl", lightweight=True,
            )
            t0_h = time.monotonic()
            try:
                with mock.patch.object(dw_mod, "ssh_cmd_prefix", return_value=[str(hang_ssh), "ignored"]):
                    sc_hang._run()
                self.assertLess(time.monotonic() - t0_h, 6.0)
                self.assertIsNotNone(sc_hang.error)
            finally:
                if hang_sleep_pid_file.is_file():
                    try:
                        os.kill(int(hang_sleep_pid_file.read_text().strip()), 9)
                    except Exception:
                        pass

            # 3. O7 real Red->Green: measure_app_switch returns lsappinfo_empty AND fallback frontmost() returns None -> 0 ui_hangs!
            class _EmptyLsappinfoPad:
                def measure_app_switch(self, app, bundle_id=None, timeout_s=6.0):
                    return {"ok": False, "timed_out": False, "error": "lsappinfo_empty", "switch_ms": None}
                def open_target(self, app, as_app=True): pass
                def frontmost(self, include_window=False):
                    return {"app": None, "bundle_id": None, "pid": None, "window": None}

            ep = _EmptyLsappinfoPad()
            ctx_ep = dw_mod.HarnessContext(
                out_dir=Path(td), target="macos@fe80::1%en0", is_ipv6=True,
                pad=ep, with_serial=False, sample_on_spike=False, log_on_spike=False,  # type: ignore[arg-type]
            )
            orig_mono = time.monotonic
            calls = [0]
            def _fast_mono():
                calls[0] += 1
                return orig_mono() + (0.0 if calls[0] <= 2 else 10.0)
            with mock.patch.object(dw_mod.time, "monotonic", side_effect=_fast_mono), \
                 mock.patch.object(dw_mod.time, "sleep"):
                res_ep = dw_mod._exec_interactive_loop(
                    ctx_ep, ep,  # type: ignore[arg-type]
                    {"iterations": 1, "hang_check": False, "switch_apps": ["Safari"]},
                    threading.Event(),
                )
            self.assertEqual(res_ep["ui_hangs"], 0)

        # 4. O5 real Red->Green: firmware `[freq] set failed:`, `[s7] busy`, `ok=0`, `worker busy` rejected; `ok=1` & `busy=12% fail=0` accepted!
        for bad_resp in (
            "[freq] set failed: SCMI unavailable",
            "[s7] busy",
            "[freq] set dom=0 lvl=5 ok=0 cur=0",
            "[s6] worker busy\n[sys] info",
        ):
            class _BadPad:
                def __enter__(self): return self
                def __exit__(self, *a): return False
                def serial_exec(self, _c, _e, timeout=6.0): return bad_resp
            with mock.patch.object(dw_mod, "PadUI", return_value=_BadPad()):
                with self.assertRaises(RuntimeError, msg=f"Should reject {bad_resp!r}"):
                    dw_mod._apply_variant_cmd("serial:s6 freq set 0 1000", with_serial=True, host_override=None, use_lease=False)

        for ok_resp in ("[s6] ok busy=12% fail=0", "[freq] set dom=0 lvl=5 ok=1 cur=5"):
            class _OkPad:
                def __enter__(self): return self
                def __exit__(self, *a): return False
                def serial_exec(self, _c, _e, timeout=6.0): return ok_resp
            with mock.patch.object(dw_mod, "PadUI", return_value=_OkPad()):
                dw_mod._apply_variant_cmd("serial:s6 freq burst on", with_serial=True, host_override=None, use_lease=False)


if __name__ == "__main__":
    unittest.main(verbosity=2)
