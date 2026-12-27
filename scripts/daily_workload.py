#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2515 Daily-Usage Automated Testing & Workload Monitoring Framework.

Zero third-party dependencies (Python 3 stdlib on Mac host; pure POSIX `/bin/sh`
collector on the tablet — avoids tablet CLT Python subprocess EBADF issues).
Reuses `scripts/pad_ui.py` (`PadUI`), `scripts/device_lease.py`, and
`scripts/ui_harness.py` (`discover_en1_ssh_target`).

Modes:
  run             Execute a declarative daily-usage scenario JSON (`exclusive-ui` lease).
  watch           Passive SSH-only live monitor (`shared-ro` lease, zero UI disturbance).
  analyze         Re-run root-cause attribution & regenerate summary.md + report.html.
  diff            Phase-by-phase regression diff between two run directories.
  list-scenarios  List built-in scenarios in `scripts/scenarios/`.

Examples:
  # Passive 60s monitor while using apps normally on the pad
  python3 scripts/daily_workload.py watch --tag app-manual --duration 60

  # Run lightweight idle baseline scenario
  python3 scripts/daily_workload.py run baseline_light --tag idle-01

  # Run app launch matrix scenario
  python3 scripts/daily_workload.py run app_launch_matrix --tag matrix-01

  # Diff two runs (with strict precondition parity check)
  python3 scripts/daily_workload.py diff out/daily-workload/before out/daily-workload/after --strict
"""
from __future__ import annotations

import argparse
import base64
import datetime as dt
import json
import math
import os
import re
import shlex
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = Path(__file__).resolve().parent
SCENARIOS_DIR = SCRIPTS_DIR / "scenarios"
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
    evaluate_battery_isolation,
    evaluate_slo_gates,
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
    parse_pm_idle,
    parse_ps_lines,
    parse_spindump_kernel,
    parse_sys_snap,
    parse_sys_trace,
    parse_taskinfo_threads,
    parse_thermal_gov,
    parse_tick_block,
    parse_vm_stat,
    parse_wifi_status,
    summarize_fb_perf,
    summarize_phase,
    summarize_sys_trace,
)
from daily_workload_report import (  # noqa: E402
    render_abba_md,
    render_diff_md,
    render_kernel_profile_md,
    render_report_html,
    render_summary_md,
)
from device_lease import DeviceLease, EXIT_BUSY, LeaseBusyError  # noqa: E402
from pad_ui import PadUI, PadUIError  # noqa: E402
from ui_harness import discover_en1_ssh_target  # noqa: E402

# ---------------------------------------------------------------------------
# SSH helpers (independent of PadUI so background collector never blocks HID)
# ---------------------------------------------------------------------------


def resolve_ssh_target(host_override: str | None, wait_sec: float = 10.0) -> tuple[str, bool]:
    """Return (ssh_user_at_host, is_ipv6)."""
    if host_override:
        t = host_override if "@" in host_override else f"macos@{host_override}"
        is_v6 = "%" in t or t.count(":") >= 2
        return t, is_v6
    env_host = os.environ.get("OPD2515_SSH_HOST")
    if env_host:
        t = env_host if "@" in env_host else f"macos@{env_host}"
        is_v6 = "%" in t or t.count(":") >= 2
        return t, is_v6
    iface, addr = discover_en1_ssh_target(wait_sec)
    if not addr:
        raise RuntimeError(f"Could not discover tablet USB-C ECM en1 IPv6 SSH target (iface={iface})")
    return f"macos@{addr}", True


def ssh_cmd_prefix(target: str, is_ipv6: bool, ctl_sock: str | None = None) -> list[str]:
    cmd = ["ssh"]
    if is_ipv6:
        cmd.append("-6")
    cmd += [
        "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "ConnectTimeout=6",
        "-o", "LogLevel=ERROR",
    ]
    if ctl_sock:
        cmd += [
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={ctl_sock}",
            "-o", "ControlPersist=60",
        ]
    cmd.append(target)
    return cmd


def ssh_quick(
    target: str,
    is_ipv6: bool,
    remote_cmd: str,
    *,
    ctl_sock: str | None = None,
    timeout: float = 15.0,
) -> tuple[int, str, str]:
    p = subprocess.run(
        ssh_cmd_prefix(target, is_ipv6, ctl_sock) + [remote_cmd],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    return p.returncode, p.stdout, p.stderr


# ---------------------------------------------------------------------------
# Remote persistent POSIX streaming collector
# ---------------------------------------------------------------------------

def _build_remote_collector_script(
    interval_s: int,
    top_n: int,
    session_id: str,
    *,
    lightweight: bool = False,
) -> str:
    # Pure POSIX sh + standard macOS tools; records exact PIDs so both trap cleanup
    # and host-side stop() kill the entire pipeline with zero orphans.
    if lightweight:
        return f"""
set -u
IV={max(2, int(interval_s))}
SID="{session_id}"
PID_FILE="/tmp/opd_dw_${{SID}}.pids"
cleanup() {{
  pkill -P $$ 2>/dev/null || true
  rm -f "$PID_FILE" 2>/dev/null || true
}}
trap cleanup EXIT INT TERM HUP
printf "%s\\n" "$$" > "$PID_FILE"

while true; do
  if ! printf "@@TICK_BEGIN\\n"; then exit 0; fi
  printf "@@HW\\n"
  /Users/macos/bin/opd-hw-check --json 2>/dev/null || /usr/local/bin/opd-hw-check --json 2>/dev/null || echo '{{}}'
  printf "\\n@@PS\\n"
  ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null || true
  printf "@@VM\\n"
  vm_stat 2>/dev/null | grep -E 'Mach Virtual Memory Statistics|Pages (free|active|inactive|wired|stored in compressor|occupied by compressor)|Compressions|Decompressions|Pageins|Pageouts|Swapins|Swapouts' || true
  printf "@@APPS\\n"
  lsappinfo front 2>/dev/null || true
  echo "---"
  if ! printf "@@TICK_END\\n"; then exit 0; fi
  sleep "$IV" || exit 0
done
"""
    return f"""
set -u
IV={max(1, int(interval_s))}
TOPN={max(5, int(top_n))}
SID="{session_id}"
TOP_FILE="/tmp/opd_dw_${{SID}}_top.txt"
TOP_FIFO="/tmp/opd_dw_${{SID}}_top.fifo"
PID_FILE="/tmp/opd_dw_${{SID}}.pids"
TOP_PID=""
AWK_PID=""
cleanup() {{
  [ -n "$TOP_PID" ] && kill -TERM "$TOP_PID" 2>/dev/null || true
  [ -n "$AWK_PID" ] && kill -TERM "$AWK_PID" 2>/dev/null || true
  pkill -P $$ 2>/dev/null || true
  rm -f "$TOP_FILE" "$TOP_FILE.tmp" "$TOP_FIFO" "$PID_FILE" 2>/dev/null || true
}}
trap cleanup EXIT INT TERM HUP

rm -f "$TOP_FIFO" "$TOP_FILE" "$TOP_FILE.tmp" "$PID_FILE"
mkfifo "$TOP_FIFO" || exit 1

awk -v out="$TOP_FILE" '
  /^Processes:/ {{
    if (buf != "") {{
      tmp = out ".tmp"
      printf "%s", buf > tmp
      close(tmp)
      system("mv -f " tmp " " out)
    }}
    buf = $0 "\\n"
    next
  }}
  {{ buf = buf $0 "\\n" }}
' < "$TOP_FIFO" &
AWK_PID=$!

top -R -F -l 0 -s "$IV" -n "$TOPN" -d -stats pid,command,cpu,time,csw,idlew,power,mem,cmprs > "$TOP_FIFO" 2>/dev/null &
TOP_PID=$!

printf "%s %s %s\\n" "$$" "$TOP_PID" "$AWK_PID" > "$PID_FILE"

# Brief warmup so the first tick has a chance to see top's frame 1
sleep 1

while true; do
  if ! printf "@@TICK_BEGIN\\n"; then exit 0; fi
  printf "@@HW\\n"
  /Users/macos/bin/opd-hw-check --json 2>/dev/null || /usr/local/bin/opd-hw-check --json 2>/dev/null || echo '{{}}'
  printf "\\n@@TOP\\n"
  cat "$TOP_FILE" 2>/dev/null || true
  printf "@@PS\\n"
  ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null || true
  printf "@@VM\\n"
  vm_stat 2>/dev/null | grep -E 'Mach Virtual Memory Statistics|Pages (free|active|inactive|wired|stored in compressor|occupied by compressor)|Compressions|Decompressions|Pageins|Pageouts|Swapins|Swapouts' || true
  printf "@@MEMP\\n"
  memory_pressure -Q 2>/dev/null | tail -n 1 || true
  printf "@@NET\\n"
  netstat -ibn -I en0 2>/dev/null | awk 'NR==1 || /Link#/{{print}}' || true
  printf "@@APPS\\n"
  lsappinfo front 2>/dev/null || true
  echo "---"
  lsappinfo visibleProcessList 2>/dev/null || true
  if ! printf "@@TICK_END\\n"; then exit 0; fi
  sleep "$IV" || exit 0
done
"""


class StreamCollector:
    """Background thread consuming framed telemetry ticks over one dedicated SSH stream."""

    def __init__(
        self,
        target: str,
        is_ipv6: bool,
        *,
        interval_s: int,
        top_n: int,
        ticks_path: Path,
        on_tick: Any | None = None,
        lightweight: bool = False,
        verbose: bool = False,
    ) -> None:
        self.target = target
        self.is_ipv6 = is_ipv6
        self.interval_s = max(1, int(interval_s))
        self.top_n = top_n
        self.ticks_path = ticks_path
        self.on_tick = on_tick
        self.lightweight = lightweight
        self.verbose = verbose
        self.session_id = f"{os.getpid()}_{int(time.time())}"

        self._phase = "init"
        self._lock = threading.Lock()
        self._stop_ev = threading.Event()
        self._proc: subprocess.Popen[str] | None = None
        self._thread: threading.Thread | None = None
        self.ticks: list[dict[str, Any]] = []
        self.error: str | None = None

    def set_phase(self, name: str) -> None:
        with self._lock:
            self._phase = name

    def get_phase(self) -> str:
        with self._lock:
            return self._phase

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, name="dw-collector", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop_ev.set()
        proc = self._proc
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                try:
                    proc.kill()
                except OSError:
                    pass
        if self._thread is not None:
            self._thread.join(timeout=5.0)
        # Belt-and-suspenders remote cleanup: ssh -T without a PTY may leave reparented
        # top/awk if terminated abruptly, so kill the recorded PIDs explicitly.
        try:
            ssh_quick(
                self.target,
                self.is_ipv6,
                f'f="/tmp/opd_dw_{self.session_id}.pids"; '
                f'if [ -f "$f" ]; then kill $(cat "$f") 2>/dev/null || true; fi; '
                f'rm -f /tmp/opd_dw_{self.session_id}*',
                timeout=6.0,
            )
        except Exception:
            pass

    def _run(self) -> None:
        script = _build_remote_collector_script(
            self.interval_s,
            self.top_n,
            self.session_id,
            lightweight=self.lightweight,
        )
        cmd = ssh_cmd_prefix(self.target, self.is_ipv6, ctl_sock=None)[:-1] + [
            "-T",
            "-o", "ServerAliveInterval=5",
            "-o", "ServerAliveCountMax=3",
            self.target,
            "/bin/sh -s",
        ]
        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
            )
            self._proc = proc
            assert proc.stdin is not None and proc.stdout is not None
            proc.stdin.write(script)
            proc.stdin.close()

            in_tick = False
            cur_sec: str | None = None
            sections: dict[str, list[str]] = {}
            prev_tick: dict[str, Any] | None = None

            self.ticks_path.parent.mkdir(parents=True, exist_ok=True)
            with self.ticks_path.open("a", encoding="utf-8") as fp:
                for raw in proc.stdout:
                    if self._stop_ev.is_set():
                        break
                    line = raw.rstrip("\r\n")
                    if line == "@@TICK_BEGIN":
                        in_tick = True
                        cur_sec = None
                        sections = {}
                        continue
                    if line == "@@TICK_END" and in_tick:
                        in_tick = False
                        joined = {k: "\n".join(v) for k, v in sections.items()}
                        now = time.time()
                        tick = parse_tick_block(
                            joined,
                            host_ts=now,
                            phase=self.get_phase(),
                            prev_tick=prev_tick,
                        )
                        prev_tick = tick
                        with self._lock:
                            self.ticks.append(tick)
                        fp.write(json.dumps(tick, ensure_ascii=False) + "\n")
                        fp.flush()
                        if self.on_tick is not None:
                            try:
                                self.on_tick(tick)
                            except Exception as exc:
                                if self.verbose:
                                    print(f"[dw] on_tick error: {exc}", file=sys.stderr, flush=True)
                        continue
                    if in_tick and line.startswith("@@"):
                        cur_sec = line[2:].strip()
                        sections[cur_sec] = []
                        continue
                    if in_tick and cur_sec is not None:
                        sections[cur_sec].append(line)
            if not self._stop_ev.is_set():
                self.error = "collector stream ended unexpectedly"
                try:
                    rc = proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    try:
                        proc.kill()
                        rc = proc.wait(timeout=1.0)
                    except Exception:
                        rc = None
                err_tail = ""
                if proc.stderr is not None:
                    try:
                        import select as _select
                        fd = proc.stderr.fileno()
                        rdy, _, _ = _select.select([fd], [], [], 0.2)
                        if rdy:
                            raw_err = os.read(fd, 4096)
                            err_tail = raw_err.decode("utf-8", errors="replace").strip()[-200:]
                    except Exception:
                        pass
                self.error = f"collector stream ended unexpectedly (rc={rc})" + (f": {err_tail}" if err_tail else "")
        except Exception as exc:
            if not self._stop_ev.is_set():
                self.error = str(exc)


# ---------------------------------------------------------------------------
# Serial & SSH checkpoints + Flight Recorder
# ---------------------------------------------------------------------------


class HarnessContext:
    def __init__(
        self,
        *,
        out_dir: Path,
        target: str,
        is_ipv6: bool,
        pad: PadUI | None,
        with_serial: bool,
        sample_on_spike: bool,
        log_on_spike: bool,
        lightweight_spikes: bool = False,
        verbose: bool = False,
    ) -> None:
        self.out_dir = out_dir
        self.target = target
        self.is_ipv6 = is_ipv6
        self.pad = pad
        self.with_serial = with_serial and pad is not None
        self.sample_on_spike = sample_on_spike
        self.log_on_spike = log_on_spike
        self.lightweight_spikes = lightweight_spikes
        self.verbose = verbose
        self.serial_lock = threading.Lock()
        self.ctl_sock = str(Path(tempfile.gettempdir()) / f"opd2515-dw-{os.getpid()}.sock")
        self.session_id = f"{os.getpid()}_{int(time.time())}"
        self.fixture_dir: str | None = None
        self.spikes: list[dict[str, Any]] = []
        self._spike_threads: list[threading.Thread] = []
        self._spike_lock = threading.Lock()
        self.start_ts = time.time()
        self._batt_lock = threading.Lock()
        self.batt_suspend_renewals: list[dict[str, Any]] = []
        self.batt_suspend_last_mono: float = 0.0
        self.batt_suspend_refused: bool = False

    def wait_spikes(self, timeout: float = 15.0) -> None:
        deadline = time.monotonic() + timeout
        with self._spike_lock:
            threads = list(self._spike_threads)
        for th in threads:
            rem = max(0.1, deadline - time.monotonic())
            th.join(timeout=rem)

    def close(self) -> None:
        subprocess.run(
            ["ssh", "-O", "exit", "-o", f"ControlPath={self.ctl_sock}", self.target],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    def ssh(self, cmd: str, timeout: float = 15.0) -> tuple[int, str, str]:
        return ssh_quick(self.target, self.is_ipv6, cmd, ctl_sock=self.ctl_sock, timeout=timeout)

    def serial(self, cmd: str, expect_re: str | None = None, timeout: float = 6.0) -> str:
        if not self.with_serial or self.pad is None:
            return ""
        with self.serial_lock:
            try:
                return self.pad.serial_exec(cmd, expect_re, timeout=timeout)
            except Exception as exc:
                if self.verbose:
                    print(f"[dw] serial '{cmd}' warn: {exc}", file=sys.stderr, flush=True)
                return ""

    def renew_batt_suspend(self, sec: int = 120, reason: str = "pre_run") -> dict[str, Any]:
        """Issue `batt suspend <sec>` over serial to arm/renew the hardware INPUT_SUSPEND guard."""
        req_sec = max(15, min(120, int(sec)))
        with self._batt_lock:
            raw = self.serial(f"batt suspend {req_sec}", r"\[bat\] INPUT_SUSPEND", timeout=6.0)
            refused = "REFUSED" in raw
            m_arm = re.search(r"guard timer armed for (\d+)s", raw)
            armed_sec = int(m_arm.group(1)) if m_arm else (0 if refused else None)
            ok = (not refused) and (armed_sec is not None)
            now_mono = time.monotonic()
            if ok:
                self.batt_suspend_last_mono = now_mono
            if refused:
                self.batt_suspend_refused = True
            rec = {
                "ts": round(time.time(), 3),
                "reason": reason,
                "req_sec": req_sec,
                "armed_sec": armed_sec,
                "ok": ok,
                "refused": refused,
            }
            self.batt_suspend_renewals.append(rec)
            return rec

    def capture_kernel_checkpoint(self, label: str) -> dict[str, Any]:
        snap: dict[str, Any] = {"label": label, "ts": round(time.time(), 3)}
        if not self.with_serial:
            return snap
        snap["sys_snap"] = parse_sys_snap(self.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
        snap["pm_idle"] = parse_pm_idle(self.serial("pm idle", r"\[pm\] idle.*err=", timeout=6.0))
        snap["thermal_gov"] = parse_thermal_gov(self.serial("s6 thermal gov status", r"\[thermal\] gov=", timeout=6.0))
        snap["gpu"] = parse_gpu_status(self.serial("gpu status", r"dwake=", timeout=6.0))
        snap["gpu_ifpc"] = parse_gpu_ifpc_status(self.serial("gpu ifpc status", r"\[gpu\] ifpc ", timeout=5.0))
        snap["gpu_idle_util"] = parse_gpu_idle_util(self.serial("gpu idle_util", r"\[gpu\] idle_util=", timeout=5.0))
        snap["agx_rtnc"] = parse_agx_rtnc(self.serial("gpu rtnc status", r"\[agx\] rtnc=", timeout=5.0))
        snap["fb_idle_fps"] = parse_fb_idle_fps(self.serial("fb idle_fps", r"\[fb\] idle_fps=", timeout=5.0))
        snap["ddr"] = parse_ddr_status(self.serial("ddr status", r"\[ddr\]", timeout=5.0))
        snap["wifi"] = parse_wifi_status(self.serial("s6 wifi status", r"\[wifi\] diag:", timeout=8.0))
        return snap

    def capture_user_checkpoint(self) -> dict[str, Any]:
        rc, out, _ = self.ssh(
            "echo '@@BUILD'; sysctl -n kern.opd2515.build_info 2>/dev/null || uname -v; "
            "echo '@@KLOG_HEAD'; sysctl -n kern.opd2515.klog_head 2>/dev/null || echo 0; "
            "echo '@@POWER_MODE'; sysctl -n kern.opd2515.power_mode 2>/dev/null || echo ''; "
            "echo '@@THERM_PROF'; sysctl -n kern.opd2515.thermal_profile 2>/dev/null || echo ''; "
            "echo '@@DDR_AUTO'; sysctl -n kern.opd2515.ddr_auto 2>/dev/null || echo ''; "
            "echo '@@AMP_BUSY'; sysctl -n kern.opd2515_amp_busy 2>/dev/null || echo ''; "
            "echo '@@BOOTARGS'; sysctl -n kern.bootargs 2>/dev/null || echo ''; "
            "echo '@@OPD_TUNED'; pgrep -x opd-tuned >/dev/null 2>&1 && echo 1 || echo 0; "
            "echo '@@COLORSPACE'; /usr/local/bin/opd-colorspace status 2>/dev/null || true; "
            "echo '@@AGENT'; /Users/macos/bin/opd-agent snap 2>/dev/null || echo '{}'; "
            "echo '@@PS'; ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null || true; "
            "echo '@@ASSERT'; pmset -g assertions 2>/dev/null | head -n 60",
            timeout=15.0,
        )
        res: dict[str, Any] = {"rc": rc}
        def sec(name: str) -> str:
            m = re.search(rf"^@@{name}\n(.*?)(?=^@@[A-Z_]+|\Z)", out, re.S | re.M)
            return m.group(1).strip() if m else ""
        def sec_int(name: str) -> int | None:
            raw = sec(name)
            try:
                return int(raw) if raw != "" else None
            except ValueError:
                return None
        res["build_info"] = sec("BUILD")
        res["klog_head"] = sec_int("KLOG_HEAD") or 0
        res["power_mode"] = sec_int("POWER_MODE")
        res["thermal_profile"] = sec_int("THERM_PROF")
        res["ddr_auto_sysctl"] = sec_int("DDR_AUTO")
        res["amp_busy"] = sec_int("AMP_BUSY")
        res["opd_tuned_active"] = sec_int("OPD_TUNED")
        res["bootargs_flags"] = parse_bootargs_flags(sec("BOOTARGS"))
        res["colorspace_raw"] = sec("COLORSPACE")
        res["colorspace"] = parse_colorspace_status(res["colorspace_raw"])
        ag = sec("AGENT")
        try:
            res["agent"] = json.loads(ag) if ag.startswith("{") else {}
        except json.JSONDecodeError:
            res["agent"] = {}
        ps_raw = sec("PS")
        res["bg_noise_audit"] = (
            audit_background_noise_from_ps(parse_ps_lines(ps_raw))
            if ps_raw
            else {"clean": False, "error": "ps_unreadable", "offenders": [], "total_noise_cpu_pct": 0.0}
        )
        res["assertions_raw"] = sec("ASSERT")
        res["assertions_summary"] = parse_assertions_summary(res["assertions_raw"])
        return res

    def trigger_flight_recorder(self, tick: dict[str, Any], reason: str) -> None:
        """Spawn a non-blocking flight recorder dump for a thermal/CPU/GPU anomaly."""
        with self._spike_lock:
            idx = len(self.spikes) + 1
            rel_s = round(tick["host_ts"] - self.start_ts, 1)
            rel_dir = f"spikes/spike-{idx:03d}"
            entry = {
                "index": idx,
                "ts": tick["host_ts"],
                "rel_s": rel_s,
                "phase": tick.get("phase", ""),
                "reason": reason,
                "dir": rel_dir if not self.lightweight_spikes else None,
                "lightweight": self.lightweight_spikes,
            }
            self.spikes.append(entry)

        print(f"  [SPIKE #{idx}] t=+{rel_s}s phase={tick.get('phase')} reason={reason}", flush=True)
        if self.lightweight_spikes:
            # Zero observer-effect stutter during active performance benchmarks
            return

        def _worker() -> None:
            sdir = self.out_dir / rel_dir
            sdir.mkdir(parents=True, exist_ok=True)
            (sdir / "trigger_tick.json").write_text(json.dumps(tick, ensure_ascii=False, indent=2) + "\n")
            try:
                _, out, _ = self.ssh(
                    "echo '@@HW'; /Users/macos/bin/opd-hw-check --json 2>/dev/null || true; "
                    "echo '@@PS'; ps -Arcwwwxo pid=,ppid=,pcpu=,pmem=,rss=,time=,state=,args= 2>/dev/null | head -n 60; "
                    "echo '@@ASSERT'; pmset -g assertions 2>/dev/null || true; "
                    "echo '@@VM'; vm_stat 2>/dev/null || true; "
                    "echo '@@MEMP'; memory_pressure -Q 2>/dev/null || true; "
                    "echo '@@NET'; netstat -ibn -I en0 2>/dev/null || true",
                    timeout=20.0,
                )
                (sdir / "system_snap.txt").write_text(out, encoding="utf-8", errors="replace")
            except Exception as exc:
                (sdir / "system_snap.err").write_text(str(exc))

            # Optional 1s `/usr/bin/sample` on hottest non-root user process
            if self.sample_on_spike:
                hot_pid = None
                hot_name = ""
                for p in tick.get("top_procs") or []:
                    if p["pid"] > 100 and p["command"] not in ("top", "ps", "sh", "sshd-session", "WindowServer"):
                        hot_pid = p["pid"]
                        hot_name = p["command"]
                        break
                if hot_pid:
                    try:
                        _, sout, serr = self.ssh(
                            f"tmp=/tmp/opd_dw_smp_{hot_pid}.txt; "
                            f"sample {hot_pid} 1 -mayDie -file \"$tmp\" >/dev/null 2>&1; "
                            f"if [ -f \"$tmp\" ]; then head -n 35 \"$tmp\"; echo '=== TOP OF STACK ==='; "
                            f"awk '/Sort by top of stack/{{f=1}} f' \"$tmp\" | head -n 80; rm -f \"$tmp\"; fi",
                            timeout=12.0,
                        )
                        (sdir / f"sample_pid{hot_pid}.txt").write_text(
                            f"# sample {hot_name} (pid={hot_pid})\n{sout}\n{serr}",
                            encoding="utf-8",
                            errors="replace",
                        )
                    except Exception:
                        pass

            if self.log_on_spike:
                try:
                    _, lout, _ = self.ssh(
                        "perl -e 'alarm 8; exec @ARGV' /usr/bin/log show --last 10s --style compact "
                        "--predicate 'process IN {\"WindowServer\",\"Safari\",\"Electron\",\"thermalmonitord\",\"airportd\",\"kernel\"}' "
                        "2>/dev/null | tail -n 120",
                        timeout=12.0,
                    )
                    (sdir / "oslog_10s.txt").write_text(lout, encoding="utf-8", errors="replace")
                except Exception:
                    pass

            if self.with_serial and self.pad is not None:
                ckpt = self.capture_kernel_checkpoint(f"spike-{idx:03d}")
                (sdir / "kernel_ckpt.json").write_text(json.dumps(ckpt, ensure_ascii=False, indent=2) + "\n")
                with self.serial_lock:
                    try:
                        self.pad.shot(sdir / "screen.png", scale=3)
                    except Exception:
                        pass

        th = threading.Thread(target=_worker, name=f"dw-spike-{idx}", daemon=True)
        with self._spike_lock:
            self._spike_threads.append(th)
        th.start()


# ---------------------------------------------------------------------------
# Phase executors
# ---------------------------------------------------------------------------


def _sleep_interruptible(sec: float, stop_ev: threading.Event) -> None:
    end = time.monotonic() + max(0.0, sec)
    while not stop_ev.is_set() and time.monotonic() < end:
        stop_ev.wait(min(0.25, max(0.01, end - time.monotonic())))


def _get_app_proc_stats(ctx: HarnessContext, app: str) -> tuple[int, float]:
    rc, out, _ = ctx.ssh("ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null", timeout=10.0)
    if rc != 0:
        return 0, 0.0
    groups = aggregate_app_trees(parse_ps_lines(out))
    g = groups.get(app)
    if not g:
        # Case-insensitive substring fallback
        for k, v in groups.items():
            if app.lower() in k.lower():
                g = v
                break
    return (g["proc_count"], g["rss_mb"]) if g else (0, 0.0)


def _build_quit_app_cmd(app: str) -> str:
    """Build a shell- and AppleScript-safe command to quit a macOS application by name."""
    as_app = str(app).replace("\\", "\\\\").replace('"', '\\"')
    expr = f'tell application "{as_app}" to quit'
    return f"osascript -e {shlex.quote(expr)} 2>/dev/null || true"


# Canonical macOS Bundle IDs so localized systems (e.g. zh-CN "备忘录"/"终端"/"系统设置")
# match reliably without false UI Hang timeouts.
APP_BUNDLE_IDS: dict[str, str] = {
    "safari": "com.apple.Safari",
    "notes": "com.apple.Notes",
    "terminal": "com.apple.Terminal",
    "textedit": "com.apple.TextEdit",
    "system settings": "com.apple.systempreferences",
    "system preferences": "com.apple.systempreferences",
    "finder": "com.apple.finder",
    "preview": "com.apple.Preview",
    "calculator": "com.apple.calculator",
    "activity monitor": "com.apple.ActivityMonitor",
    "quicktime player": "com.apple.QuickTimePlayerX",
    "google chrome": "com.google.Chrome",
}


def _resolve_app_spec(entry: Any) -> tuple[str, str | None]:
    """Return `(open_target, expected_bundle_id)` from either string or dict spec."""
    if isinstance(entry, dict):
        app = str(entry.get("app") or entry.get("name") or entry.get("bundle_id") or "").strip()
        bid = str(entry.get("bundle_id") or "").strip() or APP_BUNDLE_IDS.get(app.lower())
        return app, bid
    raw = str(entry).strip()
    if "." in raw and raw.count(".") >= 2 and " " not in raw:
        return raw, raw
    return raw, APP_BUNDLE_IDS.get(raw.lower())


def _frontmost_matches(fm: dict[str, Any], target_app: str, expected_bundle_id: str | None = None) -> bool:
    """Match frontmost app primarily by Bundle ID (locale-independent), falling back to app name."""
    bid = str(fm.get("bundle_id") or "").strip().lower()
    exp_bid = (expected_bundle_id or APP_BUNDLE_IDS.get(target_app.lower()) or "").strip().lower()
    if bid and exp_bid:
        if bid == exp_bid:
            return True
    if bid and target_app.lower() == bid:
        return True
    fname = str(fm.get("app") or fm.get("name") or "").strip().lower()
    if fname and target_app.lower() in fname:
        return True
    if bid and target_app.lower().replace(" ", "") in bid:
        return True
    return False


def _clean_safari_state(ctx: HarnessContext, *, reset_session: bool = False) -> None:
    """Close lingering Safari windows before opening a fixture.

    Only deletes Saved Application State / LastSession.plist and modifies Safari defaults
    when `reset_session=True` (explicit opt-in via `--reset-safari-state`).
    """
    parts = [
        "osascript -e 'if application \"Safari\" is running then tell application \"Safari\" to close every window' 2>/dev/null || true",
    ]
    if reset_session:
        parts.insert(
            0,
            "defaults write com.apple.Safari NSQuitAlwaysKeepsWindows -bool false 2>/dev/null || true; "
            "defaults write com.apple.Safari AlwaysRestoreSessionAtLaunch -bool false 2>/dev/null || true",
        )
        parts.append(
            "rm -rf "
            "\"$HOME/Library/Saved Application State/com.apple.Safari.savedState\" "
            "\"$HOME/Library/Containers/com.apple.Safari/Data/Library/Saved Application State/com.apple.Safari.savedState\" "
            "\"$HOME/Library/Safari/LastSession.plist\" 2>/dev/null || true"
        )
    ctx.ssh("; ".join(parts), timeout=10.0)


def _exec_launch_app(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    app = str(phase["app"])
    match_name = str(phase.get("match_name") or app)
    expected_bid = str(phase.get("bundle_id") or "").strip() or APP_BUNDLE_IDS.get(match_name.lower()) or APP_BUNDLE_IDS.get(app.lower())
    cold = bool(phase.get("cold", False))
    timeout_s = float(phase.get("timeout_s", 20.0))
    settle_stable = int(phase.get("settle_stable_count", 3))
    post_wait_s = float(phase.get("post_wait_s", 8.0))

    procs_before, rss_before = _get_app_proc_stats(ctx, app)
    mode = "warm"
    if cold and procs_before > 0:
        mode = "cold"
        ctx.ssh(_build_quit_app_cmd(app), timeout=8.0)
        for _ in range(20):
            if stop_ev.is_set():
                break
            time.sleep(0.3)
            pb, rb = _get_app_proc_stats(ctx, app)
            if pb == 0:
                procs_before, rss_before = 0, 0.0
                break
        if procs_before > 0:
            mode = "warm(quit-timeout)"
    elif procs_before == 0:
        mode = "cold"

    base_hash = None
    if ctx.with_serial:
        with ctx.serial_lock:
            try:
                base_hash = pad.fb_hash().get("hash")
            except Exception:
                base_hash = None

    t0 = time.monotonic()
    pad.open_target(app, as_app=True)

    spawn_ms: float | None = 0.0 if procs_before > 0 else None
    frontmost_ms: float | None = None
    first_frame_ms: float | None = None
    settle_ms: float | None = None

    last_hash = base_hash
    stable_cnt = 0
    deadline = t0 + timeout_s
    while not stop_ev.is_set() and time.monotonic() < deadline:
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        if frontmost_ms is None:
            try:
                fm = pad.frontmost()
                if _frontmost_matches(fm, match_name, expected_bid):
                    frontmost_ms = round(elapsed_ms, 1)
                    if spawn_ms is None:
                        spawn_ms = frontmost_ms
            except Exception:
                pass
        if ctx.with_serial:
            with ctx.serial_lock:
                try:
                    cur_hash = pad.fb_hash().get("hash")
                except Exception:
                    cur_hash = None
            if cur_hash and base_hash and first_frame_ms is None and cur_hash != base_hash:
                first_frame_ms = round(elapsed_ms, 1)
                last_hash = cur_hash
                stable_cnt = 1
            elif first_frame_ms is not None and settle_ms is None and cur_hash:
                if cur_hash == last_hash:
                    stable_cnt += 1
                    if stable_cnt >= settle_stable:
                        settle_ms = round(elapsed_ms, 1)
                else:
                    last_hash = cur_hash
                    stable_cnt = 1
        if frontmost_ms is not None and (not ctx.with_serial or settle_ms is not None):
            break
        time.sleep(0.2)

    if post_wait_s > 0:
        _sleep_interruptible(post_wait_s, stop_ev)

    procs_after, rss_after = _get_app_proc_stats(ctx, app)
    return {
        "app": app,
        "match_name": match_name,
        "mode": mode,
        "spawn_ms": spawn_ms,
        "frontmost_ms": frontmost_ms,
        "first_frame_ms": first_frame_ms,
        "settle_ms": settle_ms,
        "procs_before": procs_before,
        "procs_after": procs_after,
        "rss_before_mb": rss_before,
        "rss_after_mb": rss_after,
    }


def _exec_ui_actions(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any]) -> dict[str, Any]:
    raw_actions = phase.get("actions") or []
    shots_dir = ctx.out_dir / "shots"
    shots_dir.mkdir(parents=True, exist_ok=True)
    resolved = []
    for act in raw_actions:
        a = dict(act)
        for coord_k in ("x", "y", "x1", "y1", "x2", "y2", "cx", "cy", "r1", "r2", "distance"):
            if coord_k in a and isinstance(a[coord_k], str):
                try:
                    a[coord_k] = float(a[coord_k])
                except ValueError:
                    pass
        for int_k in ("ms", "dy", "steps", "fingers"):
            if int_k in a and isinstance(a[int_k], str):
                try:
                    a[int_k] = int(float(a[int_k]))
                except ValueError:
                    pass
        if a.get("op") == "shot" and a.get("out") and not Path(str(a["out"])).is_absolute():
            a["out"] = str(shots_dir / str(a["out"]))
        resolved.append(a)
    with ctx.serial_lock:
        res = pad.run_actions(resolved, stop_on_error=bool(phase.get("stop_on_error", False)))
    return {"action_count": len(resolved), "result": res}


def _exec_shell_task(ctx: HarnessContext, phase: dict[str, Any]) -> dict[str, Any]:
    cmd = str(phase["cmd"])
    timeout_s = float(phase.get("timeout_s", 120.0))
    t0 = time.monotonic()
    rc, out, err = ctx.ssh(cmd, timeout=timeout_s)
    dur_ms = round((time.monotonic() - t0) * 1000.0, 1)
    log_file = ctx.out_dir / f"shell_{phase['name']}.log"
    log_file.write_text(f"$ {cmd}\n--- rc={rc} dur={dur_ms}ms ---\n{out}\n--- stderr ---\n{err}\n", encoding="utf-8", errors="replace")
    return {"cmd": cmd, "rc": rc, "dur_ms": dur_ms, "log": log_file.name}


# ---------------------------------------------------------------------------
# Pre-run thermal / background-noise gates, local fixtures & concurrent stressors
# ---------------------------------------------------------------------------


def parse_cool_spec(spec: str | None) -> tuple[float | None, float | None]:
    """Parse `--wait-cool` string such as `shell<=33,die<=52` -> `(shell_max, die_max)`."""
    if not spec:
        return None, None
    shell_max: float | None = None
    die_max: float | None = None
    for part in str(spec).split(","):
        tok = part.strip()
        if not tok:
            continue
        m = re.match(r"^(shell|die)\s*(?:<=|=)\s*([0-9]+(?:\.[0-9]+)?)$", tok, re.I)
        if not m:
            raise ValueError(f"Invalid --wait-cool token '{tok}', expected e.g. shell<=33,die<=52")
        key, val = m.group(1).lower(), float(m.group(2))
        if key == "shell":
            shell_max = val
        else:
            die_max = val
    return shell_max, die_max


def _read_current_temps(ctx: HarnessContext) -> tuple[float | None, float | None]:
    """Return `(shell_c, die_c)` using serial `thermal gov status` or SSH `opd-hw-check`."""
    shell_c: float | None = None
    die_c: float | None = None
    if ctx.with_serial:
        tg = parse_thermal_gov(ctx.serial("s6 thermal gov status", r"\[thermal\] gov=", timeout=5.0))
        if tg:
            shell_c = tg.get("shell_c")
        ss = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=5.0))
        if ss and ss.get("tsens_max_c") is not None:
            die_c = float(ss["tsens_max_c"])
        elif tg and tg.get("peak_die_c") is not None:
            die_c = float(tg["peak_die_c"])
        if shell_c is not None or die_c is not None:
            return shell_c, die_c
    rc, out, _ = ctx.ssh("/Users/macos/bin/opd-hw-check --json 2>/dev/null || /usr/local/bin/opd-hw-check --json 2>/dev/null || echo '{}'", timeout=10.0)
    if rc == 0 and out.strip().startswith("{"):
        try:
            hw = json.loads(out)
            die_raw = (hw.get("thermal") or {}).get("maxC")
            bat_raw = (hw.get("battery") or {}).get("tempC")
            die_c = float(die_raw) if die_raw is not None else None
            shell_c = float(bat_raw) if bat_raw is not None else None
        except json.JSONDecodeError:
            pass
    return shell_c, die_c


def wait_for_thermal_cooldown(
    ctx: HarnessContext,
    shell_max_c: float | None,
    die_max_c: float | None,
    timeout_s: float,
    stop_ev: threading.Event,
) -> dict[str, Any]:
    """Wait until tablet shell and/or die temperature drops below the gate thresholds."""
    if shell_max_c is None and die_max_c is None:
        return {"enabled": False, "passed": True}
    t0 = time.monotonic()
    deadline = t0 + max(5.0, float(timeout_s))
    last_shell: float | None = None
    last_die: float | None = None
    polls = 0
    while not stop_ev.is_set():
        polls += 1
        last_shell, last_die = _read_current_temps(ctx)
        s_ok = (shell_max_c is None) or (last_shell is not None and last_shell <= shell_max_c)
        d_ok = (die_max_c is None) or (last_die is not None and last_die <= die_max_c)
        if s_ok and d_ok:
            return {
                "enabled": True,
                "passed": True,
                "waited_s": round(time.monotonic() - t0, 1),
                "polls": polls,
                "shell_max_c": shell_max_c,
                "die_max_c": die_max_c,
                "final_shell_c": last_shell,
                "final_die_c": last_die,
            }
        if time.monotonic() >= deadline:
            break
        print(
            f"[dw] thermal cooldown gate: shell={last_shell}°C (<= {shell_max_c}), "
            f"die={last_die}°C (<= {die_max_c}), waiting...",
            flush=True,
        )
        _sleep_interruptible(5.0, stop_ev)
    unreadable = (shell_max_c is not None and last_shell is None) or (die_max_c is not None and last_die is None)
    return {
        "enabled": True,
        "passed": False,
        "reason": "sensors_unreadable" if unreadable else "timeout",
        "waited_s": round(time.monotonic() - t0, 1),
        "polls": polls,
        "shell_max_c": shell_max_c,
        "die_max_c": die_max_c,
        "final_shell_c": last_shell,
        "final_die_c": last_die,
    }


def wait_for_quiet_background(
    ctx: HarnessContext,
    wait_s: float,
    stop_ev: threading.Event,
    *,
    threshold_cpu: float = 10.0,
) -> dict[str, Any]:
    """Check (and optionally wait for) noisy macOS background indexers/analyzers to settle."""
    deadline = time.monotonic() + max(0.0, float(wait_s))
    last_audit: dict[str, Any] = {
        "clean": False,
        "error": "ps_unreadable",
        "threshold_cpu": threshold_cpu,
        "total_noise_cpu_pct": 0.0,
        "offenders": [],
    }
    while not stop_ev.is_set():
        rc, out, _ = ctx.ssh("ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null", timeout=10.0)
        if rc == 0 and out.strip():
            last_audit = audit_background_noise_from_ps(parse_ps_lines(out), threshold_cpu=threshold_cpu)
        else:
            last_audit = {
                "clean": False,
                "error": f"ps_failed(rc={rc})",
                "threshold_cpu": threshold_cpu,
                "total_noise_cpu_pct": 0.0,
                "offenders": [],
            }
        if last_audit["clean"] or time.monotonic() >= deadline:
            break
        offs = ", ".join(f"{o['name']}({o['cpu_pct']}%)" for o in last_audit["offenders"][:4]) or last_audit.get("error", "unreadable")
        print(f"[dw] waiting for noisy background daemons to settle: {offs}", flush=True)
        _sleep_interruptible(5.0, stop_ev)
    return last_audit


def deploy_local_fixtures(ctx: HarnessContext, names: list[str] | None = None) -> str:
    """Deploy deterministic zero-network HTML stress fixtures to `/tmp/opd_dw_fx_<sid>/`."""
    all_fx = get_fixture_files()
    wanted = list(names) if names else list(all_fx.keys())
    rdir = f"/tmp/opd_dw_fx_{ctx.session_id}"
    cmds = [f"mkdir -p {shlex.quote(rdir)}"]
    for fn in wanted:
        if fn not in all_fx:
            raise ValueError(f"Unknown local fixture '{fn}' (available: {sorted(all_fx.keys())})")
        b64 = base64.b64encode(all_fx[fn].encode("utf-8")).decode("ascii")
        target_p = shlex.quote(f"{rdir}/{fn}")
        cmds.append(f"printf '%s' {shlex.quote(b64)} | base64 -D > {target_p}")
    rc, _, err = ctx.ssh(" && ".join(cmds), timeout=20.0)
    if rc != 0:
        raise RuntimeError(f"Failed to deploy local fixtures (rc={rc}): {err.strip()[:200]}")
    ctx.fixture_dir = rdir
    return rdir


def cleanup_local_fixtures(ctx: HarnessContext) -> None:
    if not ctx.fixture_dir:
        return
    rdir = ctx.fixture_dir
    ctx.fixture_dir = None
    try:
        ctx.ssh(f"rm -rf {shlex.quote(rdir)}", timeout=8.0)
    except Exception:
        pass


class BackgroundWorkloadManager:
    """Manage concurrent remote background stressors on the tablet with guaranteed cleanup.

    Uses only macOS built-in `/bin/sh`, `/usr/bin/perl`, and `/bin/dd` (zero tablet Python
    dependency, zero EBADF risk). Every spawned worker writes its PID to a session PID file
    so `stop_all()` always reaps every worker and temp file even after Ctrl-C or errors.
    """

    def __init__(self, ctx: HarnessContext, scope: str = "global", default_ttl_s: int = 1200) -> None:
        self.ctx = ctx
        self.scope = re.sub(r"[^a-zA-Z0-9_]", "_", scope)
        self.tag = f"{ctx.session_id}_{self.scope}"
        self.pid_file = f"/tmp/opd_dw_bg_{self.tag}.pids"
        self.io_prefix = f"/tmp/opd_dw_io_{self.tag}"
        self._io_seq = 0
        self.default_ttl_s = max(60, min(14400, int(default_ttl_s)))
        self.started: list[dict[str, Any]] = []

    def _resolve_mem_hog_mb(self, spec: dict[str, Any]) -> int:
        """Compute safe MiB allocation for `mem_hog` (supports fixed `mb`, `ram_pct`, or `target_used_pct`)."""
        if spec.get("target_used_pct") is not None or spec.get("ram_pct") is not None:
            rc, out, _ = self.ctx.ssh(
                "sysctl -n hw.memsize 2>/dev/null || echo 10737418240; echo '---'; vm_stat 2>/dev/null || true",
                timeout=8.0,
            )
            total_mb = 10240.0
            used_mb = 2800.0
            if rc == 0 and "---" in out:
                m_raw, vm_raw = out.split("---", 1)
                try:
                    total_mb = max(2048.0, int(m_raw.strip().splitlines()[0]) / (1024.0 * 1024.0))
                except (ValueError, IndexError):
                    pass
                vm = parse_vm_stat(vm_raw) if "parse_vm_stat" in globals() else {}
                if vm:
                    psize = int(vm.get("page_size") or 16384)
                    used_pg = vm.get("active", 0) + vm.get("wired", 0) + vm.get("occupied_by_compressor", 0)
                    if used_pg > 0:
                        used_mb = (used_pg * psize) / (1024.0 * 1024.0)
            max_safe_mb = int(total_mb * 0.78)
            if spec.get("target_used_pct") is not None:
                tgt_pct = max(50.0, min(90.0, float(spec["target_used_pct"])))
                want_mb = int(total_mb * (tgt_pct / 100.0) - used_mb)
            else:
                ram_pct = max(10.0, min(78.0, float(spec["ram_pct"])))
                want_mb = int(total_mb * (ram_pct / 100.0))
            return max(512, min(max_safe_mb, want_mb))
        return max(64, min(8192, int(spec.get("mb", 2048))))

    def _build_stressor_cmd(self, spec: dict[str, Any]) -> str:
        stype = str(spec.get("type") or "").strip().lower()
        pf = shlex.quote(self.pid_file)
        ttl_s = max(60, min(14400, int(spec.get("max_lifetime_s") or self.default_ttl_s)))
        if stype in ("cpu_pulse", "cpu_sustain"):
            workers = max(1, min(8, int(spec.get("workers", 2))))
            duty = 100 if stype == "cpu_sustain" else max(5, min(100, int(spec.get("duty_pct", 65))))
            period_ms = max(20, min(2000, int(spec.get("period_ms", 200))))
            busy_s = (period_ms * duty) / 100000.0
            sleep_s = (period_ms * (100 - duty)) / 100000.0
            perl_code = (
                f"use Time::HiRes qw(time); "
                f"my $b={busy_s:.4f}; my $s={sleep_s:.4f}; my $x=1.0001; my $dl=time()+{ttl_s}; "
                f"while(time()<$dl){{ my $e=time()+$b; while(time()<$e && time()<$dl){{ $x=sqrt($x+1.234567); }} "
                f"select(undef,undef,undef,$s) if $s>0.001 && time()<$dl; }}"
            )
            return (
                f"for _i in $(seq 1 {workers}); do "
                f"nohup /usr/bin/perl -e {shlex.quote(perl_code)} >/dev/null 2>&1 </dev/null & "
                f"echo $! >> {pf}; done"
            )
        if stype == "mem_hog":
            mb = self._resolve_mem_hog_mb(spec)
            spec["_resolved_mb"] = mb
            touch_s = max(1, min(60, int(spec.get("touch_interval_s", 5))))
            # Allocate in 16 MiB chunks with high-entropy non-zero pattern per 16 KiB arm64 page
            # so macOS compressor cannot trivially collapse zero/constant pages!
            chunks = max(1, mb // 16)
            perl_code = (
                f"my @a; my $c={chunks}; my $pat=''; my $dl=time()+{ttl_s}; "
                f"for my $k (0..1023) {{ $pat .= pack('N4', ($k*2654435761)&0xffffffff, ($k*2246822519)&0xffffffff, ($k*3266489917)&0xffffffff, ($k*668265263)&0xffffffff); }} "
                f"my $blk = $pat x 1024; "  # 16 MiB incompressible-ish block
                f"for my $i (1..$c) {{ my $s = $blk; substr($s, 0, 4, pack('N', $i)); push @a, $s; }} "
                f"my $round = 0; "
                f"while(time()<$dl) {{ $round++; for my $r (@a) {{ for (my $off=0; $off < 16*1024*1024; $off += 65536) {{ substr($r, $off, 4, pack('N', $round ^ $off)); }} }} sleep({touch_s}); }}"
            )
            return (
                f"nohup /usr/bin/perl -e {shlex.quote(perl_code)} >/dev/null 2>&1 </dev/null & "
                f"echo $! >> {pf}"
            )
        if stype == "io_burst":
            mb = max(4, min(128, int(spec.get("mb", 32))))
            iv = max(2, min(120, int(spec.get("interval_s", 8))))
            self._io_seq += 1
            iof = shlex.quote(f"{self.io_prefix}_{self._io_seq}.bin")
            loop_sh = (
                f"dl=$(($(date +%s)+{ttl_s})); "
                f"while [ $(date +%s) -lt $dl ]; do "
                f"dd if=/dev/zero of={iof} bs=1048576 count={mb} >/dev/null 2>&1; "
                f"sync; rm -f {iof}; sleep {iv}; done; rm -f {iof}"
            )
            return f"nohup /bin/sh -c {shlex.quote(loop_sh)} >/dev/null 2>&1 </dev/null & echo $! >> {pf}"
        if stype == "shell":
            raw_cmd = str(spec.get("cmd") or "")
            if not raw_cmd:
                raise ValueError("background shell workload missing 'cmd'")
            # Run inside its own process group so both TTL alarm and premature child termination
            # (e.g. `pkill -P`) unconditionally reap the entire process group (including `ping`).
            guard_pl = (
                f"my $pid = fork(); die $! unless defined $pid; "
                f"if ($pid == 0) {{ setpgrp(0, 0); exec('/bin/sh', '-c', $ARGV[0]); exit 127; }} "
                f"my $reap = sub {{ kill('TERM', -$pid); select(undef,undef,undef,0.2); kill('KILL', -$pid); }}; "
                f"$SIG{{ALRM}} = sub {{ $reap->(); exit 0; }}; "
                f"$SIG{{TERM}} = sub {{ $reap->(); exit 0; }}; "
                f"alarm({ttl_s}); waitpid($pid, 0); $reap->();"
            )
            return (
                f"nohup /usr/bin/perl -e {shlex.quote(guard_pl)} {shlex.quote(raw_cmd)} "
                f">/dev/null 2>&1 </dev/null & echo $! >> {pf}"
            )
        raise ValueError(f"Unknown background workload type: '{stype}'")

    def start(self, specs: list[dict[str, Any]]) -> list[dict[str, Any]]:
        if not specs:
            return []
        pf = shlex.quote(self.pid_file)
        parts = [f"rm -f {pf}"]
        for sp in specs:
            parts.append(self._build_stressor_cmd(sp))
            self.started.append(dict(sp))
        try:
            rc, _, err = self.ctx.ssh("; ".join(parts), timeout=20.0)
        except Exception:
            self.stop_all()
            raise
        if rc != 0:
            self.stop_all()
            raise RuntimeError(f"Failed to start background workloads (rc={rc}): {err.strip()[:200]}")
        # Brief settle so mem_hog finishes faulting in its pages before measurement begins
        if any(str(s.get("type", "")).lower() == "mem_hog" for s in specs):
            time.sleep(2.0)
        return list(self.started)

    def stop_all(self, retries: int = 2) -> bool:
        if not self.started:
            return True
        pf = shlex.quote(self.pid_file)
        io_pref = shlex.quote(self.io_prefix)
        cleanup_cmd = (
            f"if [ -f {pf} ]; then "
            f"while IFS= read -r _p; do [ -n \"$_p\" ] && {{ kill -TERM \"$_p\" 2>/dev/null || true; pkill -TERM -P \"$_p\" 2>/dev/null || true; }}; done < {pf}; "
            f"sleep 0.4; "
            f"while IFS= read -r _p; do [ -n \"$_p\" ] && {{ pkill -KILL -P \"$_p\" 2>/dev/null || true; kill -KILL \"$_p\" 2>/dev/null || true; }}; done < {pf}; "
            f"fi; rm -f {pf}; /bin/sh -c 'rm -f \"$1\"_*.bin' _ {io_pref}"
        )
        last_err = ""
        for attempt in range(max(1, int(retries))):
            try:
                rc, _, err = self.ctx.ssh(cleanup_cmd, timeout=10.0)
                if rc == 0:
                    self.started.clear()
                    return True
                last_err = f"rc={rc} {err.strip()[:120]}".strip()
            except Exception as exc:
                last_err = str(exc)
            if attempt + 1 < retries:
                time.sleep(0.5)
        print(
            f"[dw] ERROR: failed to clean up {len(self.started)} remote background workload(s) "
            f"(pid_file={self.pid_file}): {last_err}; workers will self-expire at TTL",
            file=sys.stderr,
            flush=True,
        )
        return False


def _exec_open_fixture(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    fx = str(phase["fixture"])
    app = str(phase.get("app") or "Safari")
    query = str(phase.get("query") or "").lstrip("?")
    post_wait_s = float(phase.get("post_wait_s", 4.0))
    clean_state = bool(phase.get("clean_safari_state", app.lower() == "safari"))
    reset_session = bool(getattr(ctx, "reset_safari_state", False))
    if app.lower() == "safari" and clean_state:
        _clean_safari_state(ctx, reset_session=reset_session)
    if not ctx.fixture_dir:
        deploy_local_fixtures(ctx, [fx])
    assert ctx.fixture_dir is not None
    url = f"file://{ctx.fixture_dir}/{fx}" + (f"?{query}" if query else "")
    rc, _, err = ctx.ssh(f"open -a {shlex.quote(app)} {shlex.quote(url)}", timeout=15.0)
    if post_wait_s > 0:
        _sleep_interruptible(post_wait_s, stop_ev)
    return {
        "fixture": fx,
        "app": app,
        "url": url,
        "rc": rc,
        "cleaned_safari": clean_state and app.lower() == "safari",
        "reset_safari_session": reset_session and clean_state and app.lower() == "safari",
        "err": err.strip()[:200] if err else "",
    }


def _exec_jank_bench(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    """Execute native 120Hz AppKit/Metal `/Users/macos/bin/opd-jank-bench` with optional concurrent HID touch."""
    jb_scenario = str(phase.get("jb_scenario") or phase.get("scenario") or "scroll_list")
    seconds = max(3, int(phase.get("duration_s") or phase.get("seconds") or 20))
    shader_taps = phase.get("shader_taps")
    taps_arg = f" --shader-taps {int(shader_taps)}" if shader_taps is not None else ""
    touch_actions = phase.get("touch_actions") or []
    touch_stop = threading.Event()
    touch_th: threading.Thread | None = None

    if touch_actions and ctx.with_serial:
        def _touch_loop() -> None:
            _sleep_interruptible(1.2, touch_stop)
            while not touch_stop.is_set() and not stop_ev.is_set():
                try:
                    _exec_ui_actions(ctx, pad, {"actions": touch_actions, "stop_on_error": False})
                except Exception:
                    break
        touch_th = threading.Thread(target=_touch_loop, name="dw-jb-touch", daemon=True)
        touch_th.start()

    cmd = f"/Users/macos/bin/opd-jank-bench --scenario {shlex.quote(jb_scenario)} --seconds {seconds}{taps_arg} 2>&1"
    try:
        rc, out, err = ctx.ssh(cmd, timeout=seconds + 35.0)
    finally:
        touch_stop.set()
        if touch_th is not None:
            touch_th.join(timeout=6.0)

    parsed: dict[str, Any] = {}
    for ln in out.splitlines():
        if "[opd-jank-bench] JSON " in ln:
            try:
                parsed = json.loads(ln.split("[opd-jank-bench] JSON ", 1)[1].strip())
            except json.JSONDecodeError:
                pass
    parsed.setdefault("scenario", jb_scenario)
    parsed["rc"] = rc
    if rc != 0 and err:
        parsed["err"] = err.strip()[:200]
    return parsed


def _ensure_host_4k60_clip() -> Path | None:
    """Ensure deterministic zero-network 4K60 H.264 clip exists in `out/fixtures/v2_4k60_h264.mp4`."""
    clip = ROOT / "out" / "fixtures" / "v2_4k60_h264.mp4"
    if clip.is_file() and clip.stat().st_size > 100_000:
        return clip
    ffmpeg = "/opt/homebrew/bin/ffmpeg" if Path("/opt/homebrew/bin/ffmpeg").is_file() else "ffmpeg"
    clip.parent.mkdir(parents=True, exist_ok=True)
    tmp = clip.with_suffix(".tmp.mp4")
    p = subprocess.run(
        [
            ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=3840x2160:rate=60:duration=8",
            "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo:d=8",
            "-c:v", "libx264", "-preset", "veryfast", "-profile:v", "high", "-level:v", "5.1",
            "-pix_fmt", "yuv420p", "-b:v", "14M", "-maxrate", "18M", "-bufsize", "18M", "-g", "60",
            "-c:a", "aac", "-b:a", "128k", "-movflags", "+faststart", "-shortest",
            str(tmp),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=90,
    )
    if p.returncode != 0 or not tmp.is_file():
        return None
    tmp.replace(clip)
    return clip


def _exec_media_play(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    """Run local 4K60 H.264 hardware decode in Safari + optional Wi-Fi traffic + concurrent scroll."""
    duration_s = max(10.0, float(phase.get("duration_s", 25.0)))
    clip = _ensure_host_4k60_clip()
    if clip is None:
        return {"ok": False, "error": "ffmpeg failed to synthesize 4K60 clip"}
    if not ctx.fixture_dir:
        deploy_local_fixtures(ctx, ["video_4k60.html"])
    else:
        # Ensure video_4k60.html is deployed in fixture_dir
        fx_body = get_fixture_files()["video_4k60.html"]
        b64 = base64.b64encode(fx_body.encode("utf-8")).decode("ascii")
        ctx.ssh(f"printf '%s' {shlex.quote(b64)} | base64 -D > {shlex.quote(ctx.fixture_dir + '/video_4k60.html')}", timeout=10.0)
    assert ctx.fixture_dir is not None
    remote_mp4 = f"{ctx.fixture_dir}/v2_4k60.mp4"
    # Upload clip via existing SSH target
    up = subprocess.run(
        ssh_cmd_prefix(ctx.target, ctx.is_ipv6, ctx.ctl_sock) + [f"cat > {shlex.quote(remote_mp4)}"],
        input=clip.read_bytes(),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=30,
    )
    if up.returncode != 0:
        return {"ok": False, "error": f"upload 4K60 clip failed rc={up.returncode}"}

    v_before = ctx.serial("video status", r"\[video\]", timeout=5.0) if ctx.with_serial else ""
    _clean_safari_state(ctx, reset_session=bool(getattr(ctx, "reset_safari_state", False)))
    url = f"file://{ctx.fixture_dir}/video_4k60.html"
    ctx.ssh(f"open -a Safari {shlex.quote(url)}", timeout=15.0)
    _sleep_interruptible(3.0, stop_ev)

    # Optional lightweight Wi-Fi ping concurrency during media playback (bounded packet count)
    wifi_bg: BackgroundWorkloadManager | None = None
    if phase.get("wifi_ping", True):
        ping_cnt = max(20, int(duration_s * 2 + 15))
        wifi_bg = BackgroundWorkloadManager(ctx, scope=f"media_{phase.get('name', 'vpu')}", default_ttl_s=int(duration_s + 120))
        wifi_bg.start([{"type": "shell", "cmd": f"gw=$(route -n get default 2>/dev/null | awk '/gateway:/{{print $2; exit}}'); [ -n \"$gw\" ] && ping -i 0.5 -c {ping_cnt} \"$gw\" >/dev/null 2>&1 || sleep {int(duration_s)}"}])

    try:
        actions = phase.get("actions") or [
            {"op": "swipe", "direction": "up", "distance": 0.35, "ms": 220},
            {"op": "sleep", "ms": 1400},
            {"op": "swipe", "direction": "down", "distance": 0.35, "ms": 220},
            {"op": "sleep", "ms": 1400},
        ]
        il = _exec_interactive_loop(
            ctx,
            pad,
            {"duration_s": duration_s, "actions": actions, "hang_check": False},
            stop_ev,
        )
    finally:
        if wifi_bg is not None:
            wifi_bg.stop_all()

    v_after = ctx.serial("video status", r"\[video\]", timeout=5.0) if ctx.with_serial else ""
    return {
        "ok": True,
        "clip_bytes": clip.stat().st_size,
        "video_status_before": v_before.strip()[-300:],
        "video_status_after": v_after.strip()[-300:],
        "iterations": il.get("iterations", 0),
    }


def _exec_pm_sleep_resume(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    """Verify `s6 pm sleep <N>` suspend/resume recovery and post-wake display/SSH liveness."""
    sleep_s = max(3, min(30, int(phase.get("sleep_s", 6))))
    if not ctx.with_serial:
        return {"ok": False, "error": "pm_sleep_resume requires serial access"}
    pre_ss = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
    raw_wake = ctx.serial(f"s6 pm sleep {sleep_s}", rf"\[pm\] sleep WAKE OK dur={sleep_s}s", timeout=sleep_s + 25.0)
    wake_ok = bool(re.search(rf"\[pm\] sleep WAKE OK dur={sleep_s}s", raw_wake))
    _sleep_interruptible(2.0, stop_ev)
    post_ss = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
    rc_ssh, _, _ = ctx.ssh("echo awake", timeout=10.0)
    h_post = None
    with ctx.serial_lock:
        try:
            h_post = pad.fb_hash().get("hash")
        except Exception:
            h_post = None
    smmu_pre = int(pre_ss.get("smmu_err") or 0)
    smmu_post = int(post_ss.get("smmu_err") or 0)
    return {
        "ok": wake_ok and rc_ssh == 0 and smmu_post == smmu_pre,
        "sleep_s": sleep_s,
        "wake_ok": wake_ok,
        "ssh_ok": rc_ssh == 0,
        "fb_hash_post": h_post,
        "smmu_err_delta": max(0, smmu_post - smmu_pre),
    }


def _exec_interactive_loop(
    ctx: HarnessContext,
    pad: PadUI,
    phase: dict[str, Any],
    stop_ev: threading.Event,
) -> dict[str, Any]:
    """Execute repeating real HID interactions with optional app switching & UI Hang Watchdog."""
    duration_s = float(phase.get("duration_s", 0.0))
    max_iters = int(phase.get("iterations", 0))
    if duration_s <= 0 and max_iters <= 0:
        duration_s = 30.0
    switch_apps = [_resolve_app_spec(a) for a in (phase.get("switch_apps") or []) if str(a).strip()]
    hang_check = bool(phase.get("hang_check", True))
    hang_check_apps = [str(a).lower() for a in (phase.get("hang_check_apps") or []) if str(a).strip()]
    actions = phase.get("actions") or []

    t0 = time.monotonic()
    deadline = (t0 + duration_s) if duration_s > 0 else float("inf")
    iters = 0
    ui_hangs = 0
    hang_events: list[dict[str, Any]] = []
    switch_latencies: list[float] = []
    consec_frozen = 0

    while not stop_ev.is_set():
        if max_iters > 0 and iters >= max_iters:
            break
        if time.monotonic() >= deadline:
            break
        iters += 1
        cur_app: str | None = None

        # Optional multi-app switch latency measurement (matched by Bundle ID first!)
        if switch_apps:
            target_app, target_bid = switch_apps[(iters - 1) % len(switch_apps)]
            cur_app = target_app
            h_before = None
            if ctx.with_serial:
                with ctx.serial_lock:
                    try:
                        h_before = pad.fb_hash().get("hash")
                    except Exception:
                        h_before = None
            sw_ms: float | None = None
            sw_timed_out = False
            sw_measure_err: str | None = None
            measure_fn = getattr(pad, "measure_app_switch", None)
            if callable(measure_fn):
                try:
                    sw_res = measure_fn(target_app, bundle_id=target_bid, timeout_s=6.0)
                    if isinstance(sw_res, dict) and sw_res.get("ok") and sw_res.get("switch_ms") is not None:
                        sw_ms = float(sw_res["switch_ms"])
                    elif isinstance(sw_res, dict) and sw_res.get("timed_out"):
                        sw_timed_out = True
                    else:
                        sw_measure_err = str((sw_res or {}).get("error") or "measure_app_switch_unconfirmed")
                except Exception as exc:
                    sw_measure_err = str(exc)
            if sw_ms is None and not sw_timed_out:
                # Fallback to host polling when on-device helper is absent or failed to execute.
                sw_t0 = time.monotonic()
                poll_ok = False
                try:
                    pad.open_target(target_app, as_app=True)
                    sw_dl = sw_t0 + 6.0
                    while not stop_ev.is_set() and time.monotonic() < sw_dl:
                        try:
                            try:
                                fm = pad.frontmost(include_window=False)
                            except TypeError:
                                fm = pad.frontmost()
                            if fm.get("app") or fm.get("bundle_id"):
                                poll_ok = True
                            if _frontmost_matches(fm, target_app, target_bid):
                                sw_ms = round((time.monotonic() - sw_t0) * 1000.0, 1)
                                break
                        except Exception:
                            pass
                        time.sleep(0.08)
                    if sw_ms is None and poll_ok:
                        sw_timed_out = True
                except Exception as exc:
                    sw_measure_err = f"{sw_measure_err or ''}; fallback:{exc}".strip("; ")
            if sw_ms is not None:
                switch_latencies.append(sw_ms)
            elif sw_timed_out:
                ui_hangs += 1
                hang_events.append({"iter": iters, "ts": round(time.time(), 2), "reason": f"app_switch_timeout:{target_app}"})
            else:
                print(
                    f"[dw] WARN: app switch measurement error (not counted as UI hang) for {target_app}: {sw_measure_err}",
                    file=sys.stderr,
                    flush=True,
                )
            # Brief settle on switched app before scrolling/interacting
            if h_before is not None:
                _sleep_interruptible(0.25, stop_ev)

        if actions:
            # Check fb_hash across the FIRST unidirectional motion action (not across a symmetric
            # up+down cycle, and only on scrollable/animated apps when switch_apps is used).
            motion_idx = next(
                (i for i, a in enumerate(actions) if str(a.get("op") or "") in ("swipe", "scroll", "drag", "drag2")),
                None,
            )
            do_hash_check = (
                hang_check
                and motion_idx is not None
                and ctx.with_serial
                and (
                    (not switch_apps and not hang_check_apps)
                    or (cur_app is not None and bool(hang_check_apps) and any(hc in cur_app.lower() for hc in hang_check_apps))
                )
            )
            if do_hash_check and motion_idx is not None:
                if motion_idx > 0:
                    _exec_ui_actions(ctx, pad, {"actions": actions[:motion_idx], "stop_on_error": False})
                h_pre = None
                with ctx.serial_lock:
                    try:
                        h_pre = pad.fb_hash().get("hash")
                    except Exception:
                        h_pre = None
                _exec_ui_actions(ctx, pad, {"actions": [actions[motion_idx]], "stop_on_error": False})
                h_post = None
                if h_pre is not None:
                    with ctx.serial_lock:
                        try:
                            h_post = pad.fb_hash().get("hash")
                        except Exception:
                            h_post = None
                    if h_post is not None and h_post == h_pre:
                        consec_frozen += 1
                        if consec_frozen >= 2:
                            ui_hangs += 1
                            hang_events.append({"iter": iters, "ts": round(time.time(), 2), "reason": "frozen_fb_hash_during_motion"})
                            consec_frozen = 0
                    else:
                        consec_frozen = 0
                if motion_idx + 1 < len(actions):
                    _exec_ui_actions(ctx, pad, {"actions": actions[motion_idx + 1:], "stop_on_error": False})
            else:
                _exec_ui_actions(ctx, pad, {"actions": actions, "stop_on_error": False})

    sw_stats: dict[str, Any] = {}
    if switch_latencies:
        s_sorted = sorted(switch_latencies)
        n_sw = len(s_sorted)
        # Nearest-rank percentile (ceil(q * n) - 1), matching kernel fbDtHistPercentileUs
        p50_idx = max(0, min(n_sw - 1, math.ceil(0.50 * n_sw) - 1))
        p95_idx = max(0, min(n_sw - 1, math.ceil(0.95 * n_sw) - 1))
        p99_idx = max(0, min(n_sw - 1, math.ceil(0.99 * n_sw) - 1))
        sw_stats = {
            "count": n_sw,
            "min": round(s_sorted[0], 1),
            "mean": round(statistics.mean(s_sorted), 1),
            "p50": round(s_sorted[p50_idx], 1),
            "p95": round(s_sorted[p95_idx], 1),
            "p99": round(s_sorted[p99_idx], 1),
            "max": round(s_sorted[-1], 1),
        }
    return {
        "iterations": iters,
        "elapsed_s": round(time.monotonic() - t0, 1),
        "ui_hangs": ui_hangs,
        "hang_events": hang_events,
        "switch_latency_ms": sw_stats,
    }


def _exec_soak_loop(
    ctx: HarnessContext,
    pad: PadUI,
    phase: dict[str, Any],
    stop_ev: threading.Event,
) -> dict[str, Any]:
    """Long-running soak loop with periodic `fb perf` & `thermal gov` slicing."""
    duration_s = max(30.0, float(phase.get("duration_s", 900.0)))
    slice_s = max(20.0, float(phase.get("slice_s", 180.0)))
    t0 = time.monotonic()
    deadline = t0 + duration_s
    slices_detail: list[dict[str, Any]] = []
    slice_fbs: list[dict[str, Any]] = []
    total_hangs = 0
    total_iters = 0
    all_sw_p95: list[float] = []
    total_sw_count = 0

    slice_idx = 0
    while not stop_ev.is_set() and time.monotonic() < deadline:
        slice_idx += 1
        rem = deadline - time.monotonic()
        cur_dur = min(slice_s, rem)
        if cur_dur < 5.0:
            break
        if ctx.with_serial:
            ctx.serial("fb perf reset", r"\[fb\] perf: reset ok", timeout=5.0)
        sub_phase = dict(phase)
        sub_phase["duration_s"] = cur_dur
        sub_phase["iterations"] = 0
        res = _exec_interactive_loop(ctx, pad, sub_phase, stop_ev)
        total_iters += int(res.get("iterations", 0))
        total_hangs += int(res.get("ui_hangs", 0))
        sw_m = res.get("switch_latency_ms") or {}
        if sw_m.get("p95") is not None:
            all_sw_p95.append(float(sw_m["p95"]))
            total_sw_count += int(sw_m.get("count") or 0)
        s_fb = parse_fb_perf(ctx.serial("fb perf dump", r"\[fb\] perf: active=", timeout=6.0)) if ctx.with_serial else {}
        s_tg = parse_thermal_gov(ctx.serial("s6 thermal gov status", r"\[thermal\] gov=", timeout=6.0)) if ctx.with_serial else {}
        if s_fb:
            slice_fbs.append(s_fb)
        slices_detail.append(
            {
                "slice": slice_idx,
                "elapsed_s": round(time.monotonic() - t0, 1),
                "iterations": res.get("iterations", 0),
                "ui_hangs": res.get("ui_hangs", 0),
                "fluency": summarize_fb_perf(s_fb) if s_fb else {},
                "thermal_gov": s_tg,
            }
        )
        print(
            f"[dw] soak slice #{slice_idx} t=+{time.monotonic()-t0:.0f}s "
            f"fps={s_fb.get('fps', '-')} p99={s_fb.get('fps_p99_ms', '-')}ms "
            f"shell={s_tg.get('shell_c', '-')}C ceil=d0:{s_tg.get('ceil_d0', '-')}",
            flush=True,
        )

    out: dict[str, Any] = {
        "slices": len(slices_detail),
        "slices_detail": slices_detail,
        "iterations": total_iters,
        "ui_hangs": total_hangs,
        "elapsed_s": round(time.monotonic() - t0, 1),
    }
    merged_fb = aggregate_fb_perf_slices(slice_fbs)
    if merged_fb:
        out["fb_perf"] = merged_fb
    if all_sw_p95:
        out["switch_latency_ms"] = {
            "p95": round(max(all_sw_p95), 1),
            "count": total_sw_count,
            "slice_count": len(all_sw_p95),
        }
    return out


# ---------------------------------------------------------------------------
# Report assembly & offline commands
# ---------------------------------------------------------------------------


def finalize_run(
    out_dir: Path,
    meta: dict[str, Any],
    ticks: list[dict[str, Any]],
    phase_order: list[str],
    phase_extras: dict[str, dict[str, Any]],
    spikes: list[dict[str, Any]],
) -> dict[str, Any]:
    # Group ticks by phase preserving execution order
    grouped: dict[str, list[dict[str, Any]]] = {}
    for tk in ticks:
        grouped.setdefault(tk.get("phase", "watch"), []).append(tk)
    names = list(dict.fromkeys([n for n in phase_order if n in grouped or n in phase_extras] + list(grouped.keys())))
    # Drop empty init phase if nothing happened in it
    names = [n for n in names if not (n == "init" and not grouped.get(n))]

    phases = [summarize_phase(n, grouped.get(n, []), phase_extras.get(n)) for n in names]
    if ticks:
        meta["duration_s"] = round(max(0.0, ticks[-1]["host_ts"] - ticks[0]["host_ts"]), 1)
    meta["sample_count"] = len(ticks)
    if ticks or "battery_isolation" not in meta:
        meta["battery_isolation"] = evaluate_battery_isolation(ticks)
    if ticks and meta.get("duration_s", 0.0) >= 60.0:
        soak_slice = float(meta.get("soak_slice_s") or 180.0)
        soak_tr = compute_soak_trend(ticks, slice_s=soak_slice)
        if soak_tr:
            meta["soak_trend"] = soak_tr
    findings = diagnose_run(ticks, phases, meta)

    report = {
        "meta": meta,
        "phases": phases,
        "findings": findings,
        "spikes": spikes,
    }
    slo_result = evaluate_slo_gates(report)
    report["slo_result"] = slo_result
    meta["slo_result"] = slo_result
    (out_dir / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    summary_md = render_summary_md(report)
    (out_dir / "summary.md").write_text(summary_md, encoding="utf-8")
    html_text = render_report_html(report, ticks)
    (out_dir / "report.html").write_text(html_text, encoding="utf-8")
    return report


def _compute_invariants(
    k_before: dict[str, Any],
    k_after: dict[str, Any],
    u_before: dict[str, Any],
    u_after: dict[str, Any],
    touch_before: str | None,
    touch_after: str | None,
    ticks: list[dict[str, Any]],
) -> dict[str, Any]:
    ag_b = u_before.get("agent") or {}
    ag_a = u_after.get("agent") or {}
    pid_drift = {
        k: [v, (ag_a.get("pids") or {}).get(k)]
        for k, v in (ag_b.get("pids") or {}).items()
        if v and (ag_a.get("pids") or {}).get(k) != v
    }
    new_ips = max(0, int(ag_a.get("ips_count", 0)) - int(ag_b.get("ips_count", 0)))

    smmu_vals = [int(tk.get("smmu_err") or 0) for tk in ticks]
    smmu_delta = (max(smmu_vals) - min(smmu_vals)) if len(smmu_vals) >= 2 else 0
    if k_before.get("sys_snap") and k_after.get("sys_snap"):
        smmu_delta = max(
            smmu_delta,
            max(0, int(k_after["sys_snap"].get("smmu_err", 0)) - int(k_before["sys_snap"].get("smmu_err", 0))),
        )

    pm_delta = diff_pm_idle(k_before.get("pm_idle") or {}, k_after.get("pm_idle") or {})

    wb = k_before.get("wifi") or {}
    wa = k_after.get("wifi") or {}
    wifi_delta: dict[str, Any] = {}
    if wb and wa:
        for key in ("scan", "tx", "rx", "unk_wmi", "ce2"):
            if key in wb and key in wa:
                wifi_delta[key] = max(0, int(wa[key]) - int(wb[key]))
        ub = (wb.get("unk_by_id") or {}).get("0x0001d011", 0)
        ua = (wa.get("unk_by_id") or {}).get("0x0001d011", 0)
        wifi_delta["dbglog_0x1d011"] = max(0, int(ua) - int(ub))

    ok = (
        smmu_delta == 0
        and new_ips == 0
        and not pid_drift
        and (touch_before is None or touch_after is None or touch_before == touch_after)
    )
    return {
        "ok": ok,
        "smmu_err_delta": smmu_delta,
        "new_ips": new_ips,
        "pid_drift": pid_drift,
        "touch_mode": [touch_before, touch_after],
        "pm_idle_delta": pm_delta,
        "thermal_gov_start": k_before.get("thermal_gov") or {},
        "thermal_gov_end": k_after.get("thermal_gov") or {},
        "gpu_start": k_before.get("gpu") or {},
        "gpu_end": k_after.get("gpu") or {},
        "gpu_ifpc_start": k_before.get("gpu_ifpc") or {},
        "gpu_ifpc_end": k_after.get("gpu_ifpc") or {},
        "gpu_idle_util_start": k_before.get("gpu_idle_util"),
        "agx_rtnc_start": k_before.get("agx_rtnc"),
        "fb_idle_fps_start": k_before.get("fb_idle_fps"),
        "wifi_delta": wifi_delta,
    }


def _resolve_scenario_path(spec: str) -> Path:
    p = Path(spec)
    if p.is_file():
        return p
    cand = SCENARIOS_DIR / (spec if spec.endswith(".json") else f"{spec}.json")
    if cand.is_file():
        return cand
    raise FileNotFoundError(f"Scenario not found: {spec} (checked {cand})")


def _parse_vars(raw_list: list[str] | None) -> dict[str, str]:
    out: dict[str, str] = {}
    for item in raw_list or []:
        if "=" not in item:
            raise ValueError(f"Invalid --var '{item}', expected key=value")
        k, v = item.split("=", 1)
        out[k.strip()] = v
    return out


def _print_tick_line(tick: dict[str, Any], t0: float) -> None:
    rel = tick["host_ts"] - t0
    tc = (tick.get("thermal") or {}).get("max_c")
    pwr = (tick.get("power") or {}).get("est_total_mw")
    pf = (tick.get("cpu") or {}).get("perf_mhz")
    pr = (tick.get("cpu") or {}).get("prime_mhz")
    gb = (tick.get("gpu") or {}).get("busy_pct")
    c4 = (tick.get("cpu") or {}).get("c4_pct")
    kt = (tick.get("kernel_task") or {}).get("cpu_pct")
    mf = tick.get("mem_free_pct")
    top_app = next(
        (g for g in (tick.get("app_trees") or []) if g["app"] not in ("top", "ps", "sh", "awk", "sshd-session", "sshd", "opd-hw-check")),
        None,
    )
    app_s = f"{top_app['app']}:{top_app['cpu_pct']:.0f}%" if top_app else "-"
    print(
        f"  t={rel:6.1f}s [{tick.get('phase',''):16s}] "
        f"T={tc if tc is not None else '-':>4}C "
        f"P={int(pwr) if pwr is not None else '-':>5}mW "
        f"CPU={pf or 0}/{pr or 0} "
        f"GPU={gb if gb is not None else 0:>2}% "
        f"C4={c4 if c4 is not None else 0:>2}% "
        f"kt={kt if kt is not None else '-':>4}% "
        f"mem={mf if mf is not None else '-'}% "
        f"top={app_s}",
        flush=True,
    )


def _claim_report_dir(path: Path) -> bool:
    # Claim the whole run (or ABBA batch) before any setup can touch previous results.
    try:
        path.mkdir(parents=True)
    except FileExistsError:
        print(f"ERROR: {path} already exists. Choose a new --tag or --out-dir.", file=sys.stderr)
        return False
    return True


def cmd_run_or_watch(args: argparse.Namespace, mode: str) -> int:
    stop_ev = threading.Event()
    def _sig(_signum: int, _frame: Any) -> None:
        stop_ev.set()
        print("\n[dw] Caught interrupt — finalizing report cleanly...", flush=True)
    prev_sigint = signal.signal(signal.SIGINT, _sig)
    prev_sigterm = signal.signal(signal.SIGTERM, _sig)
    prev_sighup = None
    if hasattr(signal, "SIGHUP") and signal.getsignal(signal.SIGHUP) != signal.SIG_IGN:
        prev_sighup = signal.signal(signal.SIGHUP, _sig)
    try:
        return _run_or_watch(args, mode, stop_ev)
    finally:
        signal.signal(signal.SIGINT, prev_sigint)
        signal.signal(signal.SIGTERM, prev_sigterm)
        if prev_sighup is not None and hasattr(signal, "SIGHUP"):
            signal.signal(signal.SIGHUP, prev_sighup)


def _run_or_watch(args: argparse.Namespace, mode: str, stop_ev: threading.Event) -> int:
    scenario: dict[str, Any] = {}
    scenario_name = "watch"
    profile = "idle_power"
    power_source = "battery"
    lightweight = bool(getattr(args, "lightweight", False))
    if mode == "run":
        sc_path = _resolve_scenario_path(args.scenario)
        scenario = load_scenario(sc_path, _parse_vars(args.var))
        scenario_name = str(scenario.get("name") or sc_path.stem)
        profile = str(scenario.get("profile") or "idle_power")
        power_source = str(scenario.get("power_source") or "battery").lower()
        if scenario.get("lightweight") or profile in ("micro_bench", "interactive_perf"):
            lightweight = True
    force_fr = bool(getattr(args, "force_flight_recorder", False))
    lightweight_spikes = lightweight and not force_fr

    tag = args.tag or f"{scenario_name}-{dt.datetime.now().strftime('%Y%m%d-%H%M%S')}"
    out_dir = Path(args.out_dir) / tag
    if not _claim_report_dir(out_dir):
        return 2
    if mode == "run":
        (out_dir / "scenario_resolved.json").write_text(json.dumps(scenario, ensure_ascii=False, indent=2) + "\n")

    with_serial = (mode == "run" and not args.no_serial) or (mode == "watch" and args.with_serial)
    lease_mode = "exclusive-ui" if (mode == "run" or with_serial) else "shared-ro"

    print(
        f"[dw] mode={mode} tag={tag} profile={profile} power={power_source} "
        f"lightweight={lightweight} serial={with_serial} lease={lease_mode}",
        flush=True,
    )

    spike_cfg = SpikeConfig(
        temp_warn_c=args.temp_warn,
        temp_ramp_c=args.temp_ramp,
        cooldown_s=args.spike_cooldown,
    )
    detector = SpikeDetector(cfg=spike_cfg)
    t_start = time.time()
    phase_order: list[str] = []
    phase_extras: dict[str, dict[str, Any]] = {}

    try:
        if mode == "run":
            pad_cm = PadUI(
                host=args.host,
                lease_mode=lease_mode,
                lease_owner=f"daily_workload:{tag}",
                lease_wait=args.lease_wait,
                use_lease=not args.no_lease,
                verbose=args.verbose,
            )
            lease_cm = None
        else:
            pad_cm = (
                PadUI(
                    host=args.host,
                    lease_mode=lease_mode,
                    lease_owner=f"daily_workload:{tag}",
                    lease_wait=args.lease_wait,
                    use_lease=not args.no_lease,
                    verbose=args.verbose,
                )
                if with_serial
                else None
            )
            lease_cm = (
                DeviceLease(mode=lease_mode, owner=f"daily_workload:{tag}", wait_sec=args.lease_wait)
                if (not with_serial and not args.no_lease)
                else None
            )

        if lease_cm is not None:
            lease_cm.__enter__()
        pad = pad_cm.__enter__() if pad_cm is not None else None
        ctx: HarnessContext | None = None
        bg_mgr: BackgroundWorkloadManager | None = None
        collector: StreamCollector | None = None
        renew_stop_ev = threading.Event()
        renew_thread: threading.Thread | None = None
        try:
            # Resolve SSH target *after* acquiring device lease so we queue politely behind
            # concurrent `exclusive-boot` threads instead of failing mid-reboot.
            target, is_ipv6 = resolve_ssh_target(args.host, wait_sec=20.0)
            if pad is not None and not pad.host:
                pad.host = target
            print(f"[dw] ssh={target}", flush=True)
            ctx = HarnessContext(
                out_dir=out_dir,
                target=target,
                is_ipv6=is_ipv6,
                pad=pad,
                with_serial=with_serial,
                sample_on_spike=not args.no_sample,
                log_on_spike=not args.no_oslog,
                lightweight_spikes=lightweight_spikes,
                verbose=args.verbose,
            )
            ctx.reset_safari_state = bool(getattr(args, "reset_safari_state", False))  # type: ignore[attr-defined]
            touch_before = None
            if pad is not None and with_serial:
                try:
                    touch_before = pad.get_touch_mode()
                except Exception:
                    touch_before = None

            # Optional pre-run thermal cooldown gate (CLI overrides scenario thermal_gate)
            cool_shell, cool_die = parse_cool_spec(getattr(args, "wait_cool", None))
            cool_timeout = float(getattr(args, "cool_timeout", 180.0))
            if cool_shell is None and cool_die is None and scenario.get("thermal_gate"):
                tg_cfg = scenario["thermal_gate"]
                cool_shell = float(tg_cfg["shell_max_c"]) if tg_cfg.get("shell_max_c") is not None else None
                cool_die = float(tg_cfg["die_max_c"]) if tg_cfg.get("die_max_c") is not None else None
                cool_timeout = float(tg_cfg.get("timeout_s", cool_timeout))
            thermal_gate_res = wait_for_thermal_cooldown(ctx, cool_shell, cool_die, cool_timeout, stop_ev)
            if thermal_gate_res.get("enabled"):
                print(
                    f"[dw] thermal gate: passed={thermal_gate_res['passed']} waited={thermal_gate_res['waited_s']}s "
                    f"shell={thermal_gate_res['final_shell_c']}°C die={thermal_gate_res['final_die_c']}°C",
                    flush=True,
                )

            # Optional wait for noisy macOS background daemons (mediaanalysisd/mds_stores/etc.)
            bg_wait_s = float(getattr(args, "wait_quiet_bg", 0.0) or 0.0)
            bg_noise_audit = wait_for_quiet_background(ctx, bg_wait_s, stop_ev) if bg_wait_s > 0 else None

            u_before = ctx.capture_user_checkpoint()
            if bg_noise_audit is None:
                bg_noise_audit = u_before.get("bg_noise_audit") or {"clean": True, "offenders": [], "total_noise_cpu_pct": 0.0}
            print(f"[dw] build: {u_before.get('build_info')}", flush=True)
            if u_before.get("colorspace"):
                print(f"[dw] colorspace: {u_before.get('colorspace')}", flush=True)
            if not bg_noise_audit.get("clean", True):
                offs = ", ".join(f"{o['name']}({o['cpu_pct']}%)" for o in bg_noise_audit.get("offenders", [])[:4])
                print(f"[dw] WARN: noisy background daemons active: {offs}", flush=True)

            batt_suspend_enabled = (
                (mode == "run" and not args.no_batt_suspend and with_serial and power_source == "battery")
                or (mode == "watch" and args.batt_suspend and with_serial)
            )
            if mode == "run" and power_source == "ac" and with_serial:
                pre_ac = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
                if pre_ac.get("chg_susp") == 1:
                    ctx.serial("batt resume", r"\[bat\] INPUT_SUSPEND OFF", timeout=6.0)
                    print("[dw] cleared lingering batt suspend for AC power_source (waiting 3s settle)...", flush=True)
                    _sleep_interruptible(3.0, stop_ev)
            if batt_suspend_enabled:
                pre_ss = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
                was_susp = pre_ss.get("chg_susp") == 1
                bs_res = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason="pre_run")
                print(
                    f"[dw] batt suspend {args.batt_suspend_sec} -> ok={bs_res['ok']} "
                    f"armed={bs_res['armed_sec']}s refused={bs_res['refused']}",
                    flush=True,
                )
                if bs_res["ok"]:
                    settle_s = 1.0 if was_susp else float(args.batt_settle_s)
                    if settle_s > 0:
                        print(
                            f"[dw] waiting {settle_s:.0f}s for PMIC pure-battery settle (was_susp={int(was_susp)})...",
                            flush=True,
                        )
                        _sleep_interruptible(settle_s, stop_ev)

                    def _batt_renew_loop() -> None:
                        renew_every = max(20.0, min(float(args.batt_suspend_renew_s), max(20.0, float(args.batt_suspend_sec) - 20.0)))
                        while not renew_stop_ev.wait(2.0) and not stop_ev.is_set():
                            if ctx.batt_suspend_last_mono > 0 and (time.monotonic() - ctx.batt_suspend_last_mono) >= renew_every:
                                rr = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason="auto_renew")
                                print(
                                    f"[dw] auto-renew batt suspend {args.batt_suspend_sec} -> "
                                    f"ok={rr['ok']} armed={rr['armed_sec']}s (n={len(ctx.batt_suspend_renewals)})",
                                    flush=True,
                                )

                    renew_thread = threading.Thread(target=_batt_renew_loop, name="dw-batt-renew", daemon=True)
                    renew_thread.start()

            # Capture kernel baseline checkpoint *after* batt suspend settle so preconditions
            # and pm_idle/wifi deltas align strictly with the measured sampling window.
            k_before = ctx.capture_kernel_checkpoint("start")

            def _on_tick(tk: dict[str, Any]) -> None:
                if not args.quiet:
                    _print_tick_line(tk, t_start)
                if not args.no_flight_recorder:
                    reason = detector.check(tk)
                    if reason:
                        ctx.trigger_flight_recorder(tk, reason)

            collector = StreamCollector(
                target,
                is_ipv6,
                interval_s=max(3, args.interval) if lightweight else args.interval,
                top_n=args.top_n,
                ticks_path=out_dir / "ticks.jsonl",
                on_tick=_on_tick,
                lightweight=lightweight,
                verbose=args.verbose,
            )
            if mode == "watch":
                collector.set_phase("watch")
            collector.start()
            # Give collector ~2s to deliver first tick
            _sleep_interruptible(2.0, stop_ev)

            if mode == "watch":
                collector.set_phase("watch")
                phase_order.append("watch")
                dur = float(args.duration)
                if dur > 0:
                    print(f"[dw] Watching for {dur:.0f}s (Ctrl-C to stop early)...", flush=True)
                    _sleep_interruptible(dur, stop_ev)
                else:
                    print("[dw] Watching until Ctrl-C...", flush=True)
                    while not stop_ev.is_set():
                        stop_ev.wait(0.5)
            else:
                assert pad is not None
                if scenario.get("fixtures"):
                    fx_dir = deploy_local_fixtures(ctx, [str(x) for x in scenario["fixtures"]])
                    print(f"[dw] deployed local fixtures -> {fx_dir}", flush=True)
                if scenario.get("background_workloads"):
                    est_dur_s = sum(
                        float(p.get("duration_s") or p.get("seconds") or 30.0)
                        + float(p.get("post_wait_s") or 0.0)
                        + float(p.get("sleep_s") or 0.0)
                        for p in (scenario.get("phases") or [])
                    )
                    bg_ttl_s = max(1200, min(14400, int(est_dur_s + 600)))
                    bg_mgr = BackgroundWorkloadManager(ctx, scope="global", default_ttl_s=bg_ttl_s)
                    bg_started = bg_mgr.start(list(scenario["background_workloads"]))
                    print(f"[dw] started {len(bg_started)} concurrent background workload(s) (ttl={bg_ttl_s}s)", flush=True)

                for idx, ph in enumerate(scenario["phases"], start=1):
                    if stop_ev.is_set():
                        break
                    pname = str(ph.get("name") or f"phase_{idx}")
                    ptype = str(ph.get("type") or "idle")
                    phase_order.append(pname)
                    extra: dict[str, Any] = {"type": ptype}
                    if ph.get("target_hz") is not None:
                        extra["target_hz"] = int(ph["target_hz"])
                    elif ptype == "jank_bench":
                        extra["target_hz"] = 120
                    if ph.get("slo"):
                        extra["slo"] = dict(ph["slo"])
                    print(f"\n[dw] === Phase {idx}/{len(scenario['phases'])}: {pname} ({ptype}) ===", flush=True)

                    if batt_suspend_enabled and ctx.batt_suspend_last_mono > 0:
                        phase_renew_s = min(float(args.batt_suspend_renew_s), 60.0)
                        if (time.monotonic() - ctx.batt_suspend_last_mono) >= phase_renew_s:
                            rr = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason=f"phase:{pname}")
                            print(
                                f"[dw] phase-start renew batt suspend {args.batt_suspend_sec} -> "
                                f"ok={rr['ok']} armed={rr['armed_sec']}s",
                                flush=True,
                            )

                    if ph.get("fb_perf"):
                        extra["fb_perf_expected"] = True
                    phase_bg: BackgroundWorkloadManager | None = None
                    st_ms = 0
                    st_started = False
                    fb_started = False
                    abort_after_phase = False
                    try:
                        if ph.get("background"):
                            ph_ttl = max(300, int(float(ph.get("duration_s") or ph.get("seconds") or 60.0) + 300))
                            phase_bg = BackgroundWorkloadManager(ctx, scope=f"ph{idx}_{pname}", default_ttl_s=ph_ttl)
                            phase_bg.start(list(ph["background"]))

                        collector.set_phase(pname)
                        if ph.get("fb_perf") and ptype != "soak_loop" and ctx.with_serial:
                            ctx.serial("fb perf reset", r"\[fb\] perf: reset ok", timeout=5.0)
                            fb_started = True
                        st_ms = int(ph.get("sys_trace_ms") or 0)
                        if st_ms > 0 and ctx.with_serial:
                            ctx.serial(f"sys trace start {st_ms}", r"\[sys\] trace: STARTED", timeout=5.0)
                            st_started = True

                        if ptype in ("idle", "cooldown", "sustain", "monitor"):
                            _sleep_interruptible(float(ph.get("duration_s", 15.0)), stop_ev)
                        elif ptype == "launch_app":
                            la_res = _exec_launch_app(ctx, pad, ph, stop_ev)
                            extra["launch"] = la_res
                            if la_res.get("frontmost_ms") is None:
                                extra["error"] = f"launch_app timeout: {la_res.get('app')} did not reach frontmost"
                        elif ptype == "open_fixture":
                            of_res = _exec_open_fixture(ctx, pad, ph, stop_ev)
                            extra["fixture"] = of_res
                            if int(of_res.get("rc", 0)) != 0:
                                extra["error"] = f"open_fixture failed (rc={of_res.get('rc')}): {of_res.get('err') or ''}".strip()
                        elif ptype == "ui_actions":
                            ui_res = _exec_ui_actions(ctx, pad, ph)
                            extra["ui"] = ui_res
                            if isinstance(ui_res.get("result"), dict) and ui_res["result"].get("ok") is False:
                                extra["error"] = f"ui_actions failed: {ui_res['result'].get('error') or 'ok=False'}"
                            if ph.get("post_wait_s"):
                                _sleep_interruptible(float(ph["post_wait_s"]), stop_ev)
                        elif ptype == "interactive_loop":
                            il_res = _exec_interactive_loop(ctx, pad, ph, stop_ev)
                            extra["interactive"] = il_res
                            extra["ui_hangs"] = int(il_res.get("ui_hangs", 0))
                            if il_res.get("switch_latency_ms"):
                                extra["switch_latency_ms"] = il_res["switch_latency_ms"]
                        elif ptype == "soak_loop":
                            sk_res = _exec_soak_loop(ctx, pad, ph, stop_ev)
                            extra["soak"] = sk_res
                            extra["ui_hangs"] = int(sk_res.get("ui_hangs", 0))
                            if sk_res.get("fb_perf"):
                                extra["fb_perf"] = sk_res["fb_perf"]
                            if sk_res.get("switch_latency_ms"):
                                extra["switch_latency_ms"] = sk_res["switch_latency_ms"]
                        elif ptype == "shell_task":
                            sh_res = _exec_shell_task(ctx, ph)
                            extra["shell"] = sh_res
                            if int(sh_res.get("rc", 0)) != 0:
                                extra["error"] = f"shell_task failed (rc={sh_res.get('rc')})"
                        elif ptype == "jank_bench":
                            jb_res = _exec_jank_bench(ctx, pad, ph, stop_ev)
                            extra["jank_bench"] = jb_res
                            if int(jb_res.get("rc", 0)) != 0:
                                extra["error"] = f"jank_bench failed (rc={jb_res.get('rc')}): {jb_res.get('err') or ''}".strip()
                        elif ptype == "media_play":
                            mp_res = _exec_media_play(ctx, pad, ph, stop_ev)
                            extra["media"] = mp_res
                            if not mp_res.get("ok"):
                                extra["error"] = str(mp_res.get("error") or "media_play failed")
                        elif ptype == "pm_sleep_resume":
                            pm_res = _exec_pm_sleep_resume(ctx, pad, ph, stop_ev)
                            extra["pm_sleep"] = pm_res
                            if not pm_res.get("ok"):
                                extra["error"] = str(
                                    pm_res.get("error")
                                    or f"pm_sleep_resume failed (wake_ok={pm_res.get('wake_ok')}, ssh_ok={pm_res.get('ssh_ok')}, smmu_err_delta={pm_res.get('smmu_err_delta')})"
                                )
                        elif ptype == "quit_app":
                            app = str(ph["app"])
                            ctx.ssh(_build_quit_app_cmd(app), timeout=8.0)
                            _sleep_interruptible(float(ph.get("post_wait_s", 2.0)), stop_ev)
                        else:
                            print(f"[dw] WARN: unknown phase type '{ptype}', sleeping duration_s", file=sys.stderr)
                            _sleep_interruptible(float(ph.get("duration_s", 5.0)), stop_ev)
                    except Exception as exc:
                        extra["error"] = str(exc)
                        print(f"[dw] ERROR in phase {pname}: {exc}", file=sys.stderr, flush=True)
                        if not ph.get("continue_on_error", True):
                            abort_after_phase = True
                    finally:
                        if phase_bg is not None:
                            phase_bg.stop_all()

                    if ph.get("shot") and ctx.with_serial and not abort_after_phase:
                        sdir = out_dir / "shots"
                        sdir.mkdir(parents=True, exist_ok=True)
                        with ctx.serial_lock:
                            try:
                                pad.shot(sdir / f"{pname}.png", scale=int(ph.get("shot_scale", 2)))
                                extra["shot"] = f"shots/{pname}.png"
                            except Exception:
                                pass

                    if fb_started and ctx.with_serial:
                        extra["fb_perf"] = parse_fb_perf(ctx.serial("fb perf dump", r"\[fb\] perf: active=", timeout=6.0))
                    if st_started and st_ms > 0 and ctx.with_serial:
                        raw_tr = ctx.serial("sys trace dump", r"\[sys\] trace: END", timeout=15.0)
                        rows = parse_sys_trace(raw_tr)
                        if rows:
                            tf = out_dir / f"sys_trace_{pname}.json"
                            tf.write_text(json.dumps(rows, indent=2) + "\n")
                            extra["sys_trace"] = {"file": tf.name, "samples": len(rows), "interval_ms": st_ms}
                            extra["sys_trace_summary"] = summarize_sys_trace(rows, interval_ms=st_ms)

                    phase_extras[pname] = extra
                    if abort_after_phase:
                        break

            # Stop collector BEFORE teardown so teardown commands never pollute the last measured phase
            collector.stop()
            collector_stopped = True
            if mode == "run":
                for tph in scenario.get("teardown") or []:
                    try:
                        ttype = str(tph.get("type") or "")
                        if ttype == "quit_app" and tph.get("app"):
                            ctx.ssh(_build_quit_app_cmd(str(tph["app"])), timeout=8.0)
                        elif ttype == "shell_task" and tph.get("cmd"):
                            ctx.ssh(str(tph["cmd"]), timeout=15.0)
                    except Exception:
                        pass
            renew_stop_ev.set()
            if renew_thread is not None:
                renew_thread.join(timeout=5.0)
            ctx.wait_spikes(timeout=15.0)
            if collector.error:
                print(f"[dw] WARN: collector ended with error: {collector.error}", file=sys.stderr)

            k_after = ctx.capture_kernel_checkpoint("end")
            u_after = ctx.capture_user_checkpoint()
            touch_after = None
            if pad is not None and with_serial:
                try:
                    touch_after = pad.get_touch_mode()
                except Exception:
                    touch_after = None

            # Capture klog delta tail if klog_head advanced
            hb, ha = u_before.get("klog_head", 0), u_after.get("klog_head", 0)
            if ha > hb:
                _, kout, _ = ctx.ssh("sysctl -n kern.opd2515.klog 2>/dev/null | tail -c 65536", timeout=10.0)
                (out_dir / "klog_tail.txt").write_text(kout, encoding="utf-8", errors="replace")

            invariants = _compute_invariants(k_before, k_after, u_before, u_after, touch_before, touch_after, collector.ticks)
            batt_iso = evaluate_battery_isolation(collector.ticks)
            invariants["battery_isolation_ok"] = (
                batt_iso["all_pure_battery"] if batt_suspend_enabled else (not batt_iso["mixed_chg_susp"])
            )
            t0_tick = collector.ticks[0] if collector.ticks else {}
            k_gpu = k_before.get("gpu") or {}
            k_gpu_ifpc = k_before.get("gpu_ifpc") or {}
            k_tg = k_before.get("thermal_gov") or {}
            k_ddr = k_before.get("ddr") or {}
            k_pm = k_before.get("pm_idle") or {}
            k_ss = k_before.get("sys_snap") or {}
            if batt_iso["total_ticks"] > 0:
                if batt_iso["all_chg_susp"]:
                    chg_susp_pre: Any = 1
                elif batt_iso["chg_susp_ticks"] == 0:
                    chg_susp_pre = 0
                else:
                    chg_susp_pre = f"partial({batt_iso['chg_susp_ticks']}/{batt_iso['total_ticks']})"
            else:
                chg_susp_pre = (t0_tick.get("battery") or {}).get("chg_susp")
                if chg_susp_pre is None:
                    chg_susp_pre = k_ss.get("chg_susp")
            ba_flags = u_before.get("bootargs_flags") or {}
            preconditions = {
                "freq_gov": (t0_tick.get("cpu") or {}).get("gov_on") if (t0_tick.get("cpu") or {}).get("gov_on") is not None else k_ss.get("gov"),
                "thermal_gov": k_tg.get("gov"),
                "power_mode": u_before.get("power_mode"),
                "thermal_profile": u_before.get("thermal_profile"),
                "amp_busy": u_before.get("amp_busy"),
                "opd_dispidle": ba_flags.get("opd_dispidle"),
                "opd_quiet": ba_flags.get("opd_quiet"),
                "opd_tuned_active": u_before.get("opd_tuned_active"),
                "start_shell_c": k_tg.get("shell_c"),
                "start_tsens_max_c": k_ss.get("tsens_max_c"),
                "bg_noise_detected": not bool(bg_noise_audit.get("clean", True)),
                "gpu_dcvs": k_gpu.get("dcvs") if "dcvs" in k_gpu else (t0_tick.get("gpu") or {}).get("dcvs_on"),
                "gpu_ifpc": k_gpu.get("ifpc") if "ifpc" in k_gpu else (t0_tick.get("gpu") or {}).get("ifpc_on"),
                "gpu_ifpc_mode": k_gpu_ifpc.get("mode"),
                "gpu_idle_util": k_before.get("gpu_idle_util"),
                "agx_rtnc": k_before.get("agx_rtnc"),
                "opd2515_fb_idle_fps": k_before.get("fb_idle_fps"),
                "colorspace": u_before.get("colorspace"),
                "ddr_auto": k_ddr.get("auto") if "auto" in k_ddr else u_before.get("ddr_auto_sysctl"),
                "ddr_kbps": k_ddr.get("cur_kbps") if "cur_kbps" in k_ddr else k_ss.get("ddr_kbps"),
                "idle_mode": k_pm.get("mode") if "mode" in k_pm else (t0_tick.get("cpu") or {}).get("idle_mode"),
                "bl_pct": (t0_tick.get("display") or {}).get("bl_pct") if (t0_tick.get("display") or {}).get("bl_pct") is not None else k_ss.get("bl_pct"),
                "usb_online": (t0_tick.get("battery") or {}).get("usb_online"),
                "chg_susp": chg_susp_pre,
                "power_source": power_source,
                "lightweight": lightweight,
                "sample_on_spike": (not args.no_sample) and (not lightweight_spikes),
                "interval_s": max(3, args.interval) if lightweight else args.interval,
                "with_serial": with_serial,
            }
            meta = {
                "tag": tag,
                "mode": mode,
                "scenario": scenario_name,
                "profile": profile,
                "power_source": power_source,
                "lightweight": lightweight,
                "slo": scenario.get("slo") or {},
                "soak_slice_s": scenario.get("soak_slice_s") or 180,
                "started_utc": dt.datetime.fromtimestamp(t_start, tz=dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
                "interval_s": max(3, args.interval) if lightweight else args.interval,
                "sample_on_spike": (not args.no_sample) and (not lightweight_spikes),
                "ssh_target": target,
                "with_serial": with_serial,
                "build_info": u_before.get("build_info"),
                "colorspace": u_before.get("colorspace"),
                "klog_head": [hb, ha],
                "thermal_gate": thermal_gate_res,
                "bg_noise_audit": bg_noise_audit,
                "collector_error": collector.error,
                "preconditions": {k: v for k, v in preconditions.items() if v is not None},
                "batt_suspend": {
                    "requested": batt_suspend_enabled,
                    "sec": int(args.batt_suspend_sec),
                    "renew_s": float(args.batt_suspend_renew_s),
                    "refused": ctx.batt_suspend_refused,
                    "renewals": len(ctx.batt_suspend_renewals),
                    "history": ctx.batt_suspend_renewals,
                },
                "battery_isolation": batt_iso,
                "assertions_summary": u_after.get("assertions_summary") or u_before.get("assertions_summary") or {},
                "invariants": invariants,
            }
            report = finalize_run(out_dir, meta, collector.ticks, phase_order, phase_extras, ctx.spikes)
            print("\n" + (out_dir / "summary.md").read_text(encoding="utf-8"))
            print(f"[dw] Artifacts written to: {out_dir}")
            print(f"     - {out_dir / 'summary.md'}")
            print(f"     - {out_dir / 'report.html'}")
            print(f"     - {out_dir / 'report.json'}")
            print(f"     - {out_dir / 'ticks.jsonl'}")
            inv_ok = bool(report["meta"]["invariants"].get("ok", True))
            slo_ok = bool((report.get("slo_result") or {}).get("passed", True))
            if stop_ev.is_set() and mode != "watch":
                return 130
            return 0 if (inv_ok and slo_ok) else 1
        finally:
            renew_stop_ev.set()
            if renew_thread is not None:
                renew_thread.join(timeout=3.0)
            if collector is not None and not locals().get("collector_stopped", False):
                try:
                    collector.stop()
                except Exception:
                    pass
            if bg_mgr is not None:
                bg_mgr.stop_all()
            if ctx is not None:
                cleanup_local_fixtures(ctx)
                ctx.close()
            if pad_cm is not None:
                pad_cm.__exit__(None, None, None)
            if lease_cm is not None:
                lease_cm.__exit__(None, None, None)
    except LeaseBusyError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_BUSY
    except PadUIError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return exc.exit_code


def cmd_analyze(args: argparse.Namespace) -> int:
    run_dir = Path(args.run_dir)
    ticks_path = run_dir / "ticks.jsonl"
    report_path = run_dir / "report.json"
    if not ticks_path.is_file():
        print(f"ERROR: {ticks_path} not found", file=sys.stderr)
        return 2
    ticks = [json.loads(line) for line in ticks_path.read_text(encoding="utf-8").splitlines() if line.strip()]
    prev = json.loads(report_path.read_text(encoding="utf-8")) if report_path.is_file() else {}
    meta = prev.get("meta") or {"tag": run_dir.name, "mode": "analyze", "invariants": {"ok": True}}
    phase_order = [p["name"] for p in (prev.get("phases") or [])]
    phase_extras = {p["name"]: (p.get("extra") or {}) for p in (prev.get("phases") or [])}
    spikes = prev.get("spikes") or []
    finalize_run(run_dir, meta, ticks, phase_order, phase_extras, spikes)
    print((run_dir / "summary.md").read_text(encoding="utf-8"))
    print(f"[dw] Regenerated {run_dir / 'summary.md'} and {run_dir / 'report.html'}")
    return 0


def cmd_diff(args: argparse.Namespace) -> int:
    bp = Path(args.baseline)
    cp = Path(args.current)
    if bp.is_dir():
        bp = bp / "report.json"
    if cp.is_dir():
        cp = cp / "report.json"
    base = json.loads(bp.read_text(encoding="utf-8"))
    curr = json.loads(cp.read_text(encoding="utf-8"))
    allow_keys = {k.strip() for k in (getattr(args, "allow_diff_key", None) or []) if k.strip()}
    d = diff_runs(base, curr, allow_diff_keys=allow_keys)
    md = render_diff_md(d)
    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(md, encoding="utf-8")
        print(f"[dw] Saved diff report to {out_p}")
    print(md)
    if args.strict and not d.get("comparable", True):
        print("[dw] STRICT DIFF FAIL: critical preconditions mismatch (exit 3)", file=sys.stderr)
        return 3
    return 0


def _apply_variant_cmd(
    cmd_spec: str,
    *,
    with_serial: bool,
    host_override: str | None,
    use_lease: bool = True,
    lease_wait: float = 60.0,
) -> None:
    """Apply an ABBA variant setup command (`ssh:<cmd>` default or `serial:<cmd>`)."""
    if not cmd_spec:
        return
    if cmd_spec.startswith("serial:"):
        if not with_serial:
            raise RuntimeError("serial: variant command requires serial access (cannot use --no-serial)")
        scmd = cmd_spec[len("serial:"):].strip()
        with PadUI(
            host=host_override,
            lease_mode="exclusive-ui",
            lease_owner="dw-abba-setup",
            lease_wait=lease_wait,
            use_lease=use_lease,
        ) as pad:
            resp = str(pad.serial_exec(scmd, None, timeout=6.0) or "")
            if not resp.strip() or re.search(
                r"(?:REFUSED|ERR:|unknown\s+(?:subcommand|command)|usage:|invalid|\bset\s+failed\b|\bfailed:|\]\s*busy\b|\bworker\s+busy\b|\bbusy\s*$|\bok=0\b)",
                resp,
                re.I,
            ):
                raise RuntimeError(f"ABBA serial variant command failed/unacknowledged ({scmd}): {resp.strip()[:200]}")
    else:
        rcmd = cmd_spec[len("ssh:"):].strip() if cmd_spec.startswith("ssh:") else cmd_spec.strip()
        lease_cm = DeviceLease(mode="exclusive-ui", owner="dw-abba-setup", wait_sec=lease_wait) if use_lease else None
        try:
            if lease_cm is not None:
                lease_cm.__enter__()
            target, is_ipv6 = resolve_ssh_target(host_override, wait_sec=20.0)
            rc, _, err = ssh_quick(target, is_ipv6, rcmd, timeout=20.0)
            if rc != 0:
                raise RuntimeError(f"ABBA variant setup failed (rc={rc}): {err.strip()[:200]}")
        finally:
            if lease_cm is not None:
                lease_cm.__exit__(None, None, None)


def cmd_abba(args: argparse.Namespace) -> int:
    """Run interleaved ABBA (A1 -> B1 -> B2 -> A2 ...) experiments to cancel thermal drift."""
    a_cmd = (getattr(args, "a_cmd", None) or "").strip()
    b_cmd = (getattr(args, "b_cmd", None) or "").strip()
    if bool(a_cmd) != bool(b_cmd):
        print(
            "ERROR: ABBA requires either BOTH --a-cmd and --b-cmd or neither "
            "(one-sided command would leave A2 running under B's configuration).",
            file=sys.stderr,
        )
        return 2

    pairs = max(1, int(args.pairs))
    # Build balanced ABBA pattern per 2-run pair: pair 1 = [A, B], pair 2 = [B, A], ...
    seq: list[tuple[str, str, str]] = []
    for p in range(pairs):
        if p % 2 == 0:
            seq.append(("A", args.a_name, a_cmd))
            seq.append(("B", args.b_name, b_cmd))
        else:
            seq.append(("B", args.b_name, b_cmd))
            seq.append(("A", args.a_name, a_cmd))

    base_tag = args.tag or f"abba-{dt.datetime.now().strftime('%Y%m%d-%H%M%S')}"
    abba_dir = Path(args.out_dir) / base_tag
    if not _claim_report_dir(abba_dir):
        return 2
    allow_keys = {k.strip() for k in (args.allow_diff_key or []) if k.strip()}

    runs_meta: list[dict[str, Any]] = []
    print(f"[dw] ABBA plan ({len(seq)} runs): {' -> '.join(f'{v}:{nm}' for v, nm, _ in seq)}", flush=True)

    # Hold one outer exclusive-ui lease for the entire ABBA sequence so no concurrent process
    # can perturb device state between variant setup and benchmark execution.
    outer_lease = (
        DeviceLease(mode="exclusive-ui", owner=f"dw-abba:{base_tag}", wait_sec=args.lease_wait)
        if not args.no_lease
        else None
    )
    applied_b = False
    try:
        if outer_lease is not None:
            outer_lease.__enter__()
        for idx, (variant, vname, vcmd) in enumerate(seq, start=1):
            run_tag = f"{idx:02d}_{variant}_{re.sub(r'[^a-zA-Z0-9_-]', '_', vname)}"
            print(f"\n[dw] ===== ABBA Run {idx}/{len(seq)}: {variant} ({vname}) =====", flush=True)
            if vcmd:
                if variant == "B":
                    applied_b = True
                _apply_variant_cmd(
                    vcmd,
                    with_serial=not args.no_serial,
                    host_override=args.host,
                    use_lease=False,
                    lease_wait=args.lease_wait,
                )
                time.sleep(1.0)
            rep_path = abba_dir / run_tag / "report.json"
            run_ns = argparse.Namespace(**vars(args))
            run_ns.tag = run_tag
            run_ns.out_dir = str(abba_dir)
            run_ns.no_lease = True
            rc = cmd_run_or_watch(run_ns, "run")
            if rc == 130:
                print("[dw] ABBA aborted by user interrupt (Ctrl-C).", file=sys.stderr, flush=True)
                return 130
            if rc not in (0, 1) or not rep_path.is_file():
                print(
                    f"ERROR: ABBA run {run_tag} failed (rc={rc}, report_exists={rep_path.is_file()})",
                    file=sys.stderr,
                )
                return rc if rc != 0 else 1
            runs_meta.append(
                {
                    "variant": variant,
                    "name": vname,
                    "tag": run_tag,
                    "rc": rc,
                    "report": json.loads(rep_path.read_text(encoding="utf-8")),
                }
            )
    except LeaseBusyError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_BUSY
    finally:
        if applied_b and a_cmd:
            try:
                _apply_variant_cmd(
                    a_cmd,
                    with_serial=not args.no_serial,
                    host_override=args.host,
                    use_lease=False,
                    lease_wait=args.lease_wait,
                )
            except Exception as exc:
                print(f"[dw] WARN: failed to restore variant A ({args.a_name}) after ABBA: {exc}", file=sys.stderr)
        if outer_lease is not None:
            outer_lease.__exit__(None, None, None)

    abba = aggregate_abba_runs(runs_meta, a_name=args.a_name, b_name=args.b_name, allow_diff_keys=allow_keys)
    (abba_dir / "abba_report.json").write_text(json.dumps(abba, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    md = render_abba_md(abba)
    (abba_dir / "abba_summary.md").write_text(md, encoding="utf-8")
    print("\n" + md)
    print(f"[dw] Saved ABBA report -> {abba_dir / 'abba_summary.md'}")
    if args.strict and not abba.get("comparable", True):
        return 3
    return 0


def cmd_distill(args: argparse.Namespace) -> int:
    """Distill a recorded `watch` run directory into a reproducible L2 concurrent scenario JSON."""
    run_dir = Path(args.run_dir)
    ticks_path = run_dir / "ticks.jsonl"
    report_path = run_dir / "report.json"
    if not ticks_path.is_file():
        print(f"ERROR: {ticks_path} not found", file=sys.stderr)
        return 2
    ticks = [json.loads(line) for line in ticks_path.read_text(encoding="utf-8").splitlines() if line.strip()]
    report = json.loads(report_path.read_text(encoding="utf-8")) if report_path.is_file() else {"meta": {"tag": run_dir.name}}
    sc_name = args.name or f"distilled_{re.sub(r'[^a-zA-Z0-9_]', '_', run_dir.name)}"
    sc = distill_scenario_from_run(report, ticks, name=sc_name, duration_s=int(args.duration))
    out_p = Path(args.out) if args.out else (SCENARIOS_DIR / f"{sc_name}.json")
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(sc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"[dw] Distilled scenario written to: {out_p}")
    print(f"     {sc['description']}")
    return 0


def cmd_check_env(args: argparse.Namespace) -> int:
    """Read-only benchmark readiness check (thermals, governor knobs, background noise)."""
    with_serial = not args.no_serial
    lease_mode = "exclusive-ui" if with_serial else "shared-ro"
    pad_cm = PadUI(host=args.host, lease_mode=lease_mode, lease_owner="dw-check-env", lease_wait=args.lease_wait, use_lease=not args.no_lease) if with_serial else None
    lease_cm = DeviceLease(mode=lease_mode, owner="dw-check-env", wait_sec=args.lease_wait) if (not with_serial and not args.no_lease) else None
    try:
        if lease_cm is not None:
            lease_cm.__enter__()
        pad = pad_cm.__enter__() if pad_cm is not None else None
        target, is_ipv6 = resolve_ssh_target(args.host, wait_sec=15.0)
        ctx = HarnessContext(
            out_dir=Path(tempfile.gettempdir()),
            target=target,
            is_ipv6=is_ipv6,
            pad=pad,
            with_serial=with_serial,
            sample_on_spike=False,
            log_on_spike=False,
        )
        try:
            u = ctx.capture_user_checkpoint()
            k = ctx.capture_kernel_checkpoint("env") if with_serial else {}
            shell_c, die_c = _read_current_temps(ctx)
            bg = u.get("bg_noise_audit") or {}
            tg = k.get("thermal_gov") or {}
            summary = {
                "ssh_target": target,
                "build_info": u.get("build_info"),
                "shell_c": shell_c,
                "die_c": die_c,
                "shell_gear": tg.get("shell_gear"),
                "ceil_d0": tg.get("ceil_d0"),
                "ceil_d1": tg.get("ceil_d1"),
                "power_mode": u.get("power_mode"),
                "thermal_profile": u.get("thermal_profile"),
                "amp_busy": u.get("amp_busy"),
                "ddr_auto": u.get("ddr_auto_sysctl"),
                "opd_tuned_active": u.get("opd_tuned_active"),
                "bootargs_flags": u.get("bootargs_flags"),
                "bg_noise_audit": bg,
                "ready_for_perf_bench": (
                    bool(bg.get("clean", False))
                    and (shell_c is not None or die_c is not None)
                    and (shell_c is None or shell_c <= 35.0)
                    and (die_c is None or die_c <= 55.0)
                ),
            }
            if args.json:
                print(json.dumps(summary, ensure_ascii=False, indent=2))
            else:
                print("=== OPD2515 Benchmark Readiness Check ===")
                print(f"  Build:       {summary['build_info']}")
                print(f"  Thermals:    shell={shell_c}°C (gear={tg.get('shell_gear')}) | die={die_c}°C | ceil=d0:{tg.get('ceil_d0')} d1:{tg.get('ceil_d1')}")
                print(f"  Gov Knobs:   power_mode={u.get('power_mode')} thermal_profile={u.get('thermal_profile')} amp_busy={u.get('amp_busy')} ddr_auto={u.get('ddr_auto_sysctl')} opd-tuned={u.get('opd_tuned_active')}")
                print(f"  Boot Flags:  {u.get('bootargs_flags')}")
                print(f"  BG Noise:    {'CLEAN' if bg.get('clean', True) else 'DIRTY ' + str(bg.get('offenders'))}")
                print(f"  Ready:       {'YES' if summary['ready_for_perf_bench'] else 'NO (cool down or wait for background daemons)'}")
            return 0 if summary["ready_for_perf_bench"] else 1
        finally:
            ctx.close()
    except LeaseBusyError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_BUSY
    finally:
        if pad_cm is not None:
            pad_cm.__exit__(None, None, None)
        if lease_cm is not None:
            lease_cm.__exit__(None, None, None)


def _find_default_unstripped_kernel() -> Path | None:
    cands = sorted(
        (ROOT / "work" / "UniXNU" / "out" / "opd2515").glob(
            "**/tree/build/xnu/ios-obj/*/mach.*.unstripped"
        ),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return cands[0] if cands else None


def _inspect_macho(macho: Path) -> dict[str, Any]:
    out = subprocess.check_output(["otool", "-l", str(macho)], text=True, errors="replace")
    uuid = ""
    text_va: int | None = None
    text_exec_va: int | None = None
    cur_seg = ""
    in_uuid = False
    for ln in out.splitlines():
        s = ln.strip()
        if s.startswith("cmd LC_UUID"):
            in_uuid = True
            cur_seg = ""
        elif s.startswith("cmd "):
            in_uuid = False
            cur_seg = ""
        elif in_uuid and s.startswith("uuid "):
            uuid = s.split()[1].upper()
        elif s.startswith("segname "):
            cur_seg = s.split()[1]
        elif cur_seg == "__TEXT" and s.startswith("vmaddr ") and text_va is None:
            text_va = int(s.split()[1], 16)
        elif cur_seg == "__TEXT_EXEC" and s.startswith("vmaddr ") and text_exec_va is None:
            text_exec_va = int(s.split()[1], 16)
    return {"uuid": uuid, "text_vmaddr": text_va, "text_exec_vmaddr": text_exec_va}


def _symbolicate_kernel_offsets(
    macho: Path,
    info: dict[str, Any],
    runtime_uuid: str,
    offsets: list[int],
    allow_mismatch: bool = False,
) -> dict[str, Any]:
    local_uuid = info.get("uuid") or ""
    text_va = info.get("text_vmaddr")
    text_exec_va = info.get("text_exec_vmaddr")
    res: dict[str, Any] = {
        "macho_path": str(macho),
        "runtime_uuid": runtime_uuid,
        "local_uuid": local_uuid,
        "status": "skipped",
        "resolved": {},
    }
    if text_va is None or text_exec_va is None:
        res["status"] = "error(missing __TEXT/__TEXT_EXEC)"
        return res
    if runtime_uuid and local_uuid and runtime_uuid.upper() != local_uuid.upper() and not allow_mismatch:
        res["status"] = "UUID_MISMATCH (refused to falsely symbolicate)"
        return res
    uniq = sorted(set(int(o) for o in offsets))
    if not uniq:
        res["status"] = "uuid_matched(no frames)"
        return res
    addrs = [hex(text_exec_va + o) for o in uniq]
    try:
        out = subprocess.check_output(
            ["atos", "-o", str(macho), "-l", hex(text_va)] + addrs,
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=30,
        ).splitlines()
        res["resolved"] = {str(o): sym.strip() for o, sym in zip(uniq, out)}
        res["status"] = "UUID_MATCHED" if (runtime_uuid and runtime_uuid.upper() == local_uuid.upper()) else "SYMBOLICATED(no_uuid_check)"
    except Exception as exc:
        res["status"] = f"atos_error({exc})"
    return res


def cmd_profile_kernel(args: argparse.Namespace) -> int:
    """Capture & symbolicate per-thread `kernel_task` CPU delta (`taskinfo` + `spindump` + `atos`)."""
    tag = args.tag or f"kprof-{dt.datetime.now().strftime('%Y%m%d-%H%M%S')}"
    out_dir = Path(args.offline) if args.offline else (Path(args.out_dir) / tag)
    out_dir.mkdir(parents=True, exist_ok=True)
    ti_path = out_dir / "k0_taskinfo.txt"
    sd_path = out_dir / "k0_spindump.txt"
    pm_head = ""

    if not args.offline:
        if not args.sudo_file:
            print("ERROR: live profile-kernel requires --sudo-file <path> (or use --offline <dir>)", file=sys.stderr)
            return 2
        sudo_p = Path(args.sudo_file)
        if not sudo_p.is_file():
            print(f"ERROR: sudo file not found: {sudo_p}", file=sys.stderr)
            return 2
        secs = max(1, int(args.seconds))
        lease_cm = None if args.no_lease else DeviceLease(mode="shared-ro", owner=f"dw-kprof:{tag}", wait_sec=args.lease_wait)
        try:
            if lease_cm is not None:
                lease_cm.__enter__()
            target, is_ipv6 = resolve_ssh_target(args.host, wait_sec=15.0)
            print(f"[dw] profile-kernel tag={tag} ssh={target} seconds={secs}", flush=True)
            inner = (
                f"taskinfo --threads 0; echo @@SPLIT@@; sleep {secs}; taskinfo --threads 0; "
                "echo @@SPINDUMP@@; "
                "perl -e 'alarm 15; exec @ARGV' spindump 0 1 10 -onlyTarget -file /tmp/opd_dw_sd.txt >/dev/null 2>&1 || true; "
                "cat /tmp/opd_dw_sd.txt 2>/dev/null || true; rm -f /tmp/opd_dw_sd.txt"
            )
            if not args.no_powermetrics:
                inner += (
                    "; echo @@POWERMETRICS@@; "
                    "perl -e 'alarm 8; exec @ARGV' powermetrics -n 1 -i 2000 --samplers tasks,interrupts --show-process-energy 2>/dev/null | head -n 40 || true"
                )
            remote_cmd = f"sudo -S -p '' /bin/sh -c {shlex.quote(inner)}"
            with sudo_p.open("rb") as sf:
                p = subprocess.run(
                    ssh_cmd_prefix(target, is_ipv6) + [remote_cmd],
                    stdin=sf,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    timeout=secs + 40,
                )
            raw = p.stdout.decode("utf-8", errors="replace")
            if "@@SPLIT@@" not in raw:
                err_txt = p.stderr.decode("utf-8", errors="replace").strip()
                print(f"ERROR: failed to collect taskinfo (rc={p.returncode}): {err_txt[:300]}", file=sys.stderr)
                return 1
            ti_part, rest = raw.split("@@SPINDUMP@@", 1) if "@@SPINDUMP@@" in raw else (raw, "")
            sd_part, pm_part = rest.split("@@POWERMETRICS@@", 1) if "@@POWERMETRICS@@" in rest else (rest, "")
            ti_path.write_text(ti_part, encoding="utf-8")
            sd_path.write_text(sd_part, encoding="utf-8")
            pm_head = "\n".join(pm_part.strip().splitlines()[:25])
        except LeaseBusyError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return EXIT_BUSY
        finally:
            if lease_cm is not None:
                lease_cm.__exit__(None, None, None)

    if not ti_path.is_file():
        print(f"ERROR: {ti_path} not found", file=sys.stderr)
        return 2
    ti_raw = ti_path.read_text(encoding="utf-8", errors="replace")
    parts = ti_raw.split("@@SPLIT@@")
    before = parse_taskinfo_threads(parts[0])
    after = parse_taskinfo_threads(parts[1]) if len(parts) > 1 else before
    ti_summary = compute_kernel_thread_deltas(before, after, elapsed_s=float(args.seconds), top_n=args.top_n)

    top_tids = {r["tid"] for r in ti_summary["threads"]}
    sd_raw = sd_path.read_text(encoding="utf-8", errors="replace") if sd_path.is_file() else ""
    sd_summary = parse_spindump_kernel(sd_raw, target_tids=top_tids, max_frames=6) if sd_raw else {"uuid": "", "threads": {}}

    all_offs = [fr["offset"] for th in sd_summary.get("threads", {}).values() for fr in th.get("frames", [])]
    macho = Path(args.kernel) if args.kernel else _find_default_unstripped_kernel()
    if macho and macho.is_file():
        info = _inspect_macho(macho)
        sym = _symbolicate_kernel_offsets(macho, info, sd_summary.get("uuid", ""), all_offs)
    else:
        sym = {"macho_path": str(macho) if macho else None, "runtime_uuid": sd_summary.get("uuid", ""), "local_uuid": "", "status": "no_local_unstripped_kernel", "resolved": {}}

    profile = {
        "tag": tag,
        "offline": bool(args.offline),
        "taskinfo": ti_summary,
        "spindump": sd_summary,
        "symbolication": sym,
        "powermetrics_head": pm_head,
    }
    (out_dir / "kernel_profile.json").write_text(json.dumps(profile, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    md = render_kernel_profile_md(profile)
    (out_dir / "kernel_profile.md").write_text(md, encoding="utf-8")
    print(md)
    print(f"[dw] Saved kernel profile -> {out_dir / 'kernel_profile.md'}")
    return 0


def cmd_list_scenarios(_args: argparse.Namespace) -> int:
    if not SCENARIOS_DIR.is_dir():
        print("No scenarios directory found.")
        return 0
    for p in sorted(SCENARIOS_DIR.glob("*.json")):
        try:
            d = json.loads(p.read_text(encoding="utf-8"))
            print(f"- {p.stem:22s} ({len(d.get('phases', []))} phases) — {d.get('description', '')}")
        except Exception as exc:
            print(f"- {p.stem:22s} [INVALID: {exc}]")
    return 0


def _add_common_monitor_args(ap: argparse.ArgumentParser) -> None:
    ap.add_argument("--tag", help="New directory under --out-dir, must not exist (default: <scenario>-YYYYMMDD-HHMMSS)")
    ap.add_argument("--out-dir", default=str(ROOT / "out" / "daily-workload"), help="Parent output directory")
    ap.add_argument("--host", help="Override SSH target (e.g. macos@<pad-ip>)")
    ap.add_argument("--interval", type=int, default=2, help="Sampling interval in seconds (default 2)")
    ap.add_argument("--top-n", type=int, default=15, help="Top processes tracked by `top -R -F -d` (default 15)")
    ap.add_argument("--lease-wait", type=float, default=60.0, help="Max device lease wait seconds")
    ap.add_argument("--no-lease", action="store_true", help="Skip device_lease (debugging only)")
    ap.add_argument("--temp-warn", type=float, default=72.0, help="Flight recorder temp trigger °C (default 72)")
    ap.add_argument("--temp-ramp", type=float, default=8.0, help="Flight recorder ramp trigger °C/20s (default 8)")
    ap.add_argument("--spike-cooldown", type=float, default=30.0, help="Min seconds between spike dumps (default 30)")
    ap.add_argument("--no-flight-recorder", action="store_true", help="Disable automatic spike flight recorder")
    ap.add_argument("--no-sample", action="store_true", help="Disable `/usr/bin/sample` during spike dumps")
    ap.add_argument("--no-oslog", action="store_true", help="Disable `log show` during spike dumps")
    ap.add_argument("--batt-suspend-sec", type=int, default=120, help="Duration for `batt suspend <sec>` guard (default 120)")
    ap.add_argument("--batt-suspend-renew-s", type=float, default=85.0, help="Auto-renew interval for `batt suspend` during long runs (default 85s)")
    ap.add_argument("--batt-settle-s", type=float, default=12.0, help="PMIC settle wait after initial `batt suspend` transition (default 12s)")
    ap.add_argument("--lightweight", action="store_true", help="Zero-stutter lightweight collector + marker-only spike recorder (recommended for 120Hz perf runs)")
    ap.add_argument("--force-flight-recorder", action="store_true", help="Force full spike dumps (sample/log/shot) even in lightweight/perf profiles")
    ap.add_argument("--wait-cool", help="Pre-run thermal cooldown gate, e.g. 'shell<=33,die<=52'")
    ap.add_argument("--cool-timeout", type=float, default=180.0, help="Max seconds to wait for thermal cooldown gate (default 180)")
    ap.add_argument("--wait-quiet-bg", type=float, default=0.0, help="Wait up to N seconds for noisy background daemons (mediaanalysisd/mds_stores) to settle")
    ap.add_argument("--reset-safari-state", action="store_true", help="Also clear Safari Saved Application State / LastSession.plist before Safari fixtures (opt-in)")
    ap.add_argument("--quiet", action="store_true", help="Suppress per-tick live stdout summary")
    ap.add_argument("--verbose", action="store_true", help="Verbose debug logging")


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 Daily-Usage Automated Testing & Workload Monitor")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_run = sub.add_parser("run", help="Run a declarative daily-usage scenario JSON")
    p_run.add_argument("scenario", help="Scenario name in scripts/scenarios/ or path to .json")
    p_run.add_argument("--var", action="append", help="Template variable override key=value (repeatable)")
    p_run.add_argument("--no-serial", action="store_true", help="SSH-only run (skip fb hash/perf/sys trace/serial ckpt)")
    p_run.add_argument("--no-batt-suspend", action="store_true", help="Disable default pre-run & auto-renew `batt suspend 120` pure-battery guard")
    _add_common_monitor_args(p_run)

    p_watch = sub.add_parser("watch", help="Passive live workload monitor (zero UI interference)")
    p_watch.add_argument("--duration", type=float, default=0.0, help="Seconds to watch (0 = until Ctrl-C)")
    p_watch.add_argument("--with-serial", action="store_true", help="Also grab serial start/end checkpoints (takes exclusive-ui lease)")
    p_watch.add_argument("--batt-suspend", action="store_true", help="Enable `batt suspend 120` + auto-renew during watch (requires --with-serial)")
    _add_common_monitor_args(p_watch)

    p_an = sub.add_parser("analyze", help="Offline re-analysis and report regeneration")
    p_an.add_argument("run_dir", help="Run directory containing ticks.jsonl")

    p_diff = sub.add_parser("diff", help="Compare two run directories or report.json files")
    p_diff.add_argument("baseline", help="Baseline run dir or report.json")
    p_diff.add_argument("current", help="Current run dir or report.json")
    p_diff.add_argument("--out", help="Optional output markdown path")
    p_diff.add_argument("--strict", action="store_true", help="Exit 3 if critical preconditions mismatch")
    p_diff.add_argument("--allow-diff-key", action="append", help="Precondition key intentionally varied between runs (repeatable)")

    p_abba = sub.add_parser("abba", help="Interleaved ABBA (A1->B1->B2->A2) A/B performance experiment cancelling thermal drift")
    p_abba.add_argument("scenario", help="Scenario name in scripts/scenarios/ or path to .json")
    p_abba.add_argument("--a-name", default="A", help="Label for variant A")
    p_abba.add_argument("--b-name", default="B", help="Label for variant B")
    p_abba.add_argument("--a-cmd", help="Setup command before each A run ('ssh:<cmd>' or 'serial:<cmd>')")
    p_abba.add_argument("--b-cmd", help="Setup command before each B run ('ssh:<cmd>' or 'serial:<cmd>')")
    p_abba.add_argument("--pairs", type=int, default=2, help="Number of A/B pairs (default 2 => 4 runs: A, B, B, A)")
    p_abba.add_argument("--allow-diff-key", action="append", help="Precondition key intentionally varied by --a-cmd/--b-cmd (repeatable)")
    p_abba.add_argument("--strict", action="store_true", help="Exit 3 if ABBA comparability gate fails")
    p_abba.add_argument("--var", action="append", help="Template variable override key=value (repeatable)")
    p_abba.add_argument("--no-serial", action="store_true", help="SSH-only run")
    p_abba.add_argument("--no-batt-suspend", action="store_true", help="Disable batt suspend")
    _add_common_monitor_args(p_abba)

    p_dist = sub.add_parser("distill", help="Distill a recorded `watch` run into a reproducible L2 concurrent stress scenario JSON")
    p_dist.add_argument("run_dir", help="Recorded run directory containing ticks.jsonl")
    p_dist.add_argument("--name", help="Scenario name (default: distilled_<dir>)")
    p_dist.add_argument("--duration", type=int, default=120, help="Interactive loop duration in seconds (default 120)")
    p_dist.add_argument("--out", help="Output JSON path (default: scripts/scenarios/<name>.json)")

    p_env = sub.add_parser("check-env", help="Read-only tablet benchmark readiness check (thermals, governor knobs, background noise)")
    p_env.add_argument("--host", help="Override SSH target")
    p_env.add_argument("--no-serial", action="store_true", help="SSH-only readiness check")
    p_env.add_argument("--lease-wait", type=float, default=30.0, help="Max lease wait seconds")
    p_env.add_argument("--no-lease", action="store_true", help="Skip device lease")
    p_env.add_argument("--json", action="store_true", help="Output JSON")

    p_kp = sub.add_parser("profile-kernel", help="E2 kernel_task per-thread CPU delta + UUID-matched spindump/atos")
    p_kp.add_argument("--sudo-file", help="Path to file containing tablet macos sudo password (never passed in argv)")
    p_kp.add_argument("--seconds", type=int, default=5, help="Delta window between taskinfo snapshots (default 5)")
    p_kp.add_argument("--top-n", type=int, default=12, help="Top non-idle threads to report (default 12)")
    p_kp.add_argument("--kernel", help="Override path to unstripped mach.*.unstripped binary")
    p_kp.add_argument("--offline", help="Offline directory containing k0_taskinfo.txt & k0_spindump.txt")
    p_kp.add_argument("--no-powermetrics", action="store_true", help="Skip powermetrics summary")
    p_kp.add_argument("--tag", help="Output tag")
    p_kp.add_argument("--out-dir", default=str(ROOT / "out" / "daily-workload"), help="Parent output directory")
    p_kp.add_argument("--host", help="Override SSH target")
    p_kp.add_argument("--lease-wait", type=float, default=60.0, help="Max device lease wait seconds")
    p_kp.add_argument("--no-lease", action="store_true", help="Skip device_lease")

    sub.add_parser("list-scenarios", help="List available scenarios")

    args = ap.parse_args()
    if args.cmd in ("run", "watch"):
        return cmd_run_or_watch(args, args.cmd)
    if args.cmd == "analyze":
        return cmd_analyze(args)
    if args.cmd == "diff":
        return cmd_diff(args)
    if args.cmd == "abba":
        return cmd_abba(args)
    if args.cmd == "distill":
        return cmd_distill(args)
    if args.cmd == "check-env":
        return cmd_check_env(args)
    if args.cmd == "profile-kernel":
        return cmd_profile_kernel(args)
    if args.cmd == "list-scenarios":
        return cmd_list_scenarios(args)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
