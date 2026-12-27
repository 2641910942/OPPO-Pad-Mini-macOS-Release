#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Core data model, parsers, aggregation, and root-cause attribution for OPD2515
daily-usage automated testing & workload monitoring (zero third-party deps).

All code here runs on the Mac host (Python 3.10+ stdlib only) and works both
online (during `daily_workload.py run|watch`) and offline (`analyze|diff`).
"""
from __future__ import annotations

import json
import math
import re
import statistics
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# Serial & CLI telemetry parsers
# ---------------------------------------------------------------------------

_SYS_SNAP_RE = re.compile(r"\[sys\]\s+snap:(.*)")
_PM_IDLE_RE = re.compile(
    r"\[pm\]\s+idle\s+mode=(\d+).*?wfi=(\d+)\((\d+)%\)\s+c4=(\d+)\((\d+)%\)"
    r"\s+cl5=(\d+)\((\d+)%\)\s+ss3=(\d+)\((\d+)%\)\s+ui_skip=(\d+)\s+fail=(\d+)\s+err=(\d+)"
)
_THERMAL_GOV_RE = re.compile(
    r"\[thermal\]\s+gov=(\d+)\s+running=(\d+)\s+pressure=(\d+)\(die=(\d+),shell=(\d+)\)"
    r"\s+shell_gear=(\d+)\s+shell=([0-9.\-]+)C\s+peak_die=([0-9.\-]+)C"
    r"\s+ceil=d0:(\d+)/(\d+)\s+d1:(\d+)/(\d+)\s+sd_latch=(\d+)"
)
_GPU_STATUS_RE = re.compile(
    r"\[gpu\]\s+up=(\d+).*?gpu_mhz=(\d+)\s+opp=(\d+)\s+gx=(\d+)\s+busy=(\d+)"
    r"\s+busy_pct=(\d+)%\s+dcvs=(\d+)\s+ifpc=(\d+)\((\d+)%\).*?"
    r"issued=(\d+)\s+retired=(\d+)\s+irqs=(\d+)\s+lost=(\d+)"
)
_GPU_DWAKE_RE = re.compile(r"dwake=(\d+)")
_FB_PERF_RE = re.compile(r"\[fb\]\s+perf:(.*)")
_WIFI_STATUS_RE = re.compile(
    r"\[wifi\]\s+state=(\d+).*?ssid='([^']*)'\s+freq=(\d+)\s+bw=(\d+).*?"
    r"rssi=(-?\d+).*?tx=(\d+)/(\d+)\s+rx=(\d+)"
)
_WIFI_RX_RE = re.compile(
    r"\[wifi\]\s+RX stats:\s+ce2=(\d+)\s+ep0=(\d+)\s+otherEp=(\d+)\s+short=(\d+)"
    r"\s+bundle=(\d+)\s+scan=(\d+)\s+mgmt=(\d+)\s+unkWmi=(\d+)"
)
_WIFI_UNK_RE = re.compile(r"unk\[\d+\]\s+id=(0x[0-9a-fA-F]+)\s+cnt=(\d+)")
_SYS_TRACE_LINE_RE = re.compile(
    r"\[sys\]\s+T\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+([0-9.\-]+)\s+(-?\d+)\s+(\d+)\s+(\d+)"
)
_MEM_SIZE_RE = re.compile(r"^\s*([+-]?\d+(?:\.\d+)?)\s*([BKMGT]?)\s*$")
_PS_LINE_RE = re.compile(
    r"^\s*(\d+)\s+(\d+)\s+([0-9.]+)\s+(\d+)\s+([0-9:.+\-]+)\s+(.*)$"
)
_MEMP_RE = re.compile(r"(\d+)%")


def parse_kv_numbers(text: str) -> dict[str, float | int | str]:
    out: dict[str, float | int | str] = {}
    for m in re.finditer(r"\b([a-zA-Z0-9_]+)=(-?0x[0-9a-fA-F]+|-?\d+(?:\.\d+)?)", text):
        k, v = m.group(1), m.group(2)
        if v.startswith(("0x", "-0x")):
            out[k] = int(v, 16)
        elif "." in v:
            out[k] = float(v)
        else:
            out[k] = int(v)
    return out


def parse_size_bytes(raw: str) -> int:
    m = _MEM_SIZE_RE.match(raw.strip().rstrip("+-"))
    if not m:
        return 0
    val = float(m.group(1))
    unit = m.group(2).upper()
    mult = {"": 1, "B": 1, "K": 1024, "M": 1024**2, "G": 1024**3, "T": 1024**4}.get(unit, 1)
    return int(val * mult)


def parse_cputime_sec(raw: str) -> float:
    """Parse BSD `ps` / `top` TIME column like `09:57.38`, `1:23:45`, `1-02:03:04`."""
    s = raw.strip()
    if not s:
        return 0.0
    days = 0
    if "-" in s:
        d_part, s = s.split("-", 1)
        try:
            days = int(d_part)
        except ValueError:
            days = 0
    parts = s.split(":")
    try:
        if len(parts) == 3:
            return days * 86400 + int(parts[0]) * 3600 + int(parts[1]) * 60 + float(parts[2])
        if len(parts) == 2:
            return days * 86400 + int(parts[0]) * 60 + float(parts[1])
        return days * 86400 + float(parts[0])
    except ValueError:
        return 0.0


def parse_sys_snap(text: str) -> dict[str, Any]:
    m = _SYS_SNAP_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


def parse_pm_idle(text: str) -> dict[str, int]:
    m = _PM_IDLE_RE.search(text)
    if not m:
        return {}
    g = [int(x) for x in m.groups()]
    return {
        "mode": g[0],
        "wfi": g[1],
        "wfi_pct": g[2],
        "c4": g[3],
        "c4_pct": g[4],
        "cl5": g[5],
        "cl5_pct": g[6],
        "ss3": g[7],
        "ss3_pct": g[8],
        "ui_skip": g[9],
        "fail": g[10],
        "err": g[11],
    }


def diff_pm_idle(before: dict[str, int], after: dict[str, int]) -> dict[str, Any]:
    if not before or not after:
        return {}
    dwfi = max(0, after.get("wfi", 0) - before.get("wfi", 0))
    dc4 = max(0, after.get("c4", 0) - before.get("c4", 0))
    dcl5 = max(0, after.get("cl5", 0) - before.get("cl5", 0))
    dss3 = max(0, after.get("ss3", 0) - before.get("ss3", 0))
    dui = max(0, after.get("ui_skip", 0) - before.get("ui_skip", 0))
    total = dwfi + dc4 + dcl5 + dss3
    denom_ui = dwfi if dwfi > 0 else total
    return {
        "wfi": dwfi,
        "c4": dc4,
        "cl5": dcl5,
        "ss3": dss3,
        "ui_skip": dui,
        "ui_skip_of_wfi_pct": round((dui / denom_ui) * 100.0, 2) if denom_ui else 0.0,
        "c4_count_share_pct": round((dc4 / total) * 100.0, 2) if total else 0.0,
        "fail": max(0, after.get("fail", 0) - before.get("fail", 0)),
        "err": max(0, after.get("err", 0) - before.get("err", 0)),
    }


def parse_thermal_gov(text: str) -> dict[str, Any]:
    m = _THERMAL_GOV_RE.search(text)
    if not m:
        return {}
    return {
        "gov": int(m.group(1)),
        "running": int(m.group(2)),
        "pressure": int(m.group(3)),
        "die_pressure": int(m.group(4)),
        "shell_pressure": int(m.group(5)),
        "shell_gear": int(m.group(6)),
        "shell_c": float(m.group(7)),
        "peak_die_c": float(m.group(8)),
        "ceil_d0": int(m.group(9)),
        "ceil_d0_max": int(m.group(10)),
        "ceil_d1": int(m.group(11)),
        "ceil_d1_max": int(m.group(12)),
        "sd_latch": int(m.group(13)),
    }


def parse_gpu_status(text: str) -> dict[str, Any]:
    m = _GPU_STATUS_RE.search(text)
    if not m:
        return {}
    out: dict[str, Any] = {
        "up": int(m.group(1)),
        "gpu_mhz": int(m.group(2)),
        "opp": int(m.group(3)),
        "gx": int(m.group(4)),
        "busy": int(m.group(5)),
        "busy_pct": int(m.group(6)),
        "dcvs": int(m.group(7)),
        "ifpc": int(m.group(8)),
        "ifpc_pct": int(m.group(9)),
        "issued": int(m.group(10)),
        "retired": int(m.group(11)),
        "irqs": int(m.group(12)),
        "lost": int(m.group(13)),
    }
    md = _GPU_DWAKE_RE.search(text)
    if md:
        out["dwake"] = int(md.group(1))
    return out


def parse_fb_perf(text: str) -> dict[str, Any]:
    m = _FB_PERF_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


_DDR_STATUS_RE = re.compile(r"\[ddr\]\s+(.*)")
_FB_IDLE_FPS_RE = re.compile(r"\[fb\]\s+idle_fps=(\d+)")
_GPU_IFPC_STATUS_RE = re.compile(r"\[gpu\]\s+ifpc\s+(.*)")
_GPU_IDLE_UTIL_RE = re.compile(r"\[gpu\]\s+idle_util=(\d+)%")
_AGX_RTNC_RE = re.compile(r"\[agx\][^\r\n]*?\brtnc=(\d+)")
_COLORSPACE_NAME_RE = re.compile(r"\bcs_name=(\S+)")


def parse_ddr_status(text: str) -> dict[str, Any]:
    m = _DDR_STATUS_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


def parse_fb_idle_fps(text: str) -> int | None:
    m = _FB_IDLE_FPS_RE.search(text)
    return int(m.group(1)) if m else None


def parse_gpu_ifpc_status(text: str) -> dict[str, Any]:
    m = _GPU_IFPC_STATUS_RE.search(text)
    if not m:
        return {}
    body = m.group(1)
    out: dict[str, Any] = dict(parse_kv_numbers(body))
    mm = re.search(r"\bmode=([a-zA-Z0-9_\-]+)", body)
    if mm:
        out["mode"] = mm.group(1)
    mw = re.search(r"\bwin=(\d+)%", body)
    if mw:
        out["win_pct"] = int(mw.group(1))
    mc = re.search(r"\bcum=(\d+)%", body)
    if mc:
        out["cum_pct"] = int(mc.group(1))
    return out


def parse_gpu_idle_util(text: str) -> int | None:
    m = _GPU_IDLE_UTIL_RE.search(text)
    return int(m.group(1)) if m else None


def parse_agx_rtnc(text: str) -> int | None:
    m = _AGX_RTNC_RE.search(text)
    return int(m.group(1)) if m else None


def parse_colorspace_status(text: str) -> str | None:
    m = _COLORSPACE_NAME_RE.search(text)
    return m.group(1) if m else None


def evaluate_battery_isolation(ticks: list[dict[str, Any]]) -> dict[str, Any]:
    """Verify pure-battery isolation across all ticks (`chg_susp == 1` and `usb_in_mw == 0.0`)."""
    total = len(ticks)
    chg_susp_ticks = 0
    usb_zero_ticks = 0
    pure_ticks = 0
    usb_vals: list[float] = []
    contaminated: list[int] = []
    for idx, tk in enumerate(ticks):
        batt = tk.get("battery") or {}
        pwr = tk.get("power") or {}
        cs = batt.get("chg_susp")
        u_raw = pwr.get("usb_in_mw")
        u_mw = float(u_raw) if u_raw is not None else 0.0
        if u_raw is not None:
            usb_vals.append(u_mw)
        cs_ok = cs == 1
        u_ok = u_mw == 0.0
        if cs_ok:
            chg_susp_ticks += 1
        if u_ok:
            usb_zero_ticks += 1
        if cs_ok and u_ok:
            pure_ticks += 1
        elif len(contaminated) < 10:
            contaminated.append(idx)
    return {
        "total_ticks": total,
        "chg_susp_ticks": chg_susp_ticks,
        "usb_zero_ticks": usb_zero_ticks,
        "pure_battery_ticks": pure_ticks,
        "all_chg_susp": total > 0 and chg_susp_ticks == total,
        "all_usb_zero": total > 0 and usb_zero_ticks == total,
        "all_pure_battery": total > 0 and pure_ticks == total,
        "mixed_chg_susp": 0 < chg_susp_ticks < total,
        "chg_susp_pct": round((chg_susp_ticks / total) * 100.0, 1) if total > 0 else 0.0,
        "max_usb_in_mw": round(max(usb_vals), 1) if usb_vals else (0.0 if total > 0 else None),
        "contaminated_tick_indices": contaminated,
    }


def parse_wifi_status(text: str) -> dict[str, Any]:
    out: dict[str, Any] = {}
    m = _WIFI_STATUS_RE.search(text)
    if m:
        out.update(
            {
                "state": int(m.group(1)),
                "ssid": m.group(2),
                "freq": int(m.group(3)),
                "bw": int(m.group(4)),
                "rssi": int(m.group(5)),
                "tx": int(m.group(6)),
                "tx_comp": int(m.group(7)),
                "rx": int(m.group(8)),
            }
        )
    mr = _WIFI_RX_RE.search(text)
    if mr:
        out.update(
            {
                "ce2": int(mr.group(1)),
                "scan": int(mr.group(6)),
                "mgmt": int(mr.group(7)),
                "unk_wmi": int(mr.group(8)),
            }
        )
    unks: dict[str, int] = {}
    for mu in _WIFI_UNK_RE.finditer(text):
        unks[mu.group(1).lower()] = int(mu.group(2))
    if unks:
        out["unk_by_id"] = unks
    return out


def parse_sys_trace(text: str) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for m in _SYS_TRACE_LINE_RE.finditer(text):
        rows.append(
            {
                "uptime_ms": int(m.group(1)),
                "cpu_perf_mhz": int(m.group(2)),
                "cpu_prime_mhz": int(m.group(3)),
                "gpu_mhz": int(m.group(4)),
                "gpu_busy_pct": int(m.group(5)),
                "tsens_max_c": float(m.group(6)),
                "bat_ma": int(m.group(7)),
                "ddr_mb_s": int(m.group(8)),
                "flips_delta": int(m.group(9)),
            }
        )
    return rows


# ---------------------------------------------------------------------------
# Streaming tick parsers (`top -R -F -d`, `ps`, `vm_stat`, `netstat`, `lsappinfo`)
# ---------------------------------------------------------------------------


def parse_top_frame(text: str) -> dict[str, Any]:
    """Parse one frame of `top -R -F -d -stats pid,command,cpu,time,csw,idlew,power,mem,cmprs`."""
    res: dict[str, Any] = {"header": {}, "procs": []}
    in_table = False
    for raw in text.splitlines():
        line = raw.rstrip()
        if not line:
            continue
        if line.startswith("Load Avg:"):
            nums = [float(x) for x in re.findall(r"[0-9.]+", line)]
            if len(nums) >= 3:
                res["header"]["load_avg"] = nums[:3]
        elif line.startswith("CPU usage:"):
            m = re.search(r"([0-9.]+)%\s+user,\s+([0-9.]+)%\s+sys,\s+([0-9.]+)%\s+idle", line)
            if m:
                res["header"]["cpu_user_pct"] = float(m.group(1))
                res["header"]["cpu_sys_pct"] = float(m.group(2))
                res["header"]["cpu_idle_pct"] = float(m.group(3))
        elif line.startswith("PhysMem:"):
            mu = re.search(r"([0-9.]+[BKMGT])\s+used", line)
            mw = re.search(r"([0-9.]+[BKMGT])\s+wired", line)
            mc = re.search(r"([0-9.]+[BKMGT])\s+compressor", line)
            mf = re.search(r"([0-9.]+[BKMGT])\s+unused", line)
            if mu:
                res["header"]["mem_used_mb"] = round(parse_size_bytes(mu.group(1)) / (1024**2), 1)
            if mw:
                res["header"]["mem_wired_mb"] = round(parse_size_bytes(mw.group(1)) / (1024**2), 1)
            if mc:
                res["header"]["mem_compressor_mb"] = round(parse_size_bytes(mc.group(1)) / (1024**2), 1)
            if mf:
                res["header"]["mem_unused_mb"] = round(parse_size_bytes(mf.group(1)) / (1024**2), 1)
        elif line.startswith("VM:"):
            ms = re.search(r"(\d+)\((\d+)\)\s+swapins,\s+(\d+)\((\d+)\)\s+swapouts", line)
            if ms:
                res["header"]["swapins"] = int(ms.group(1))
                res["header"]["swapouts"] = int(ms.group(3))
        elif line.startswith("Networks:"):
            mn = re.search(r"(\d+)/([0-9.]+[BKMGT])\s+in,\s+(\d+)/([0-9.]+[BKMGT])\s+out", line)
            if mn:
                res["header"]["net_in_pkts"] = int(mn.group(1))
                res["header"]["net_in_bytes"] = parse_size_bytes(mn.group(2))
                res["header"]["net_out_pkts"] = int(mn.group(3))
                res["header"]["net_out_bytes"] = parse_size_bytes(mn.group(4))
        elif line.startswith("Disks:"):
            md = re.search(r"(\d+)/([0-9.]+[BKMGT])\s+read,\s+(\d+)/([0-9.]+[BKMGT])\s+written", line)
            if md:
                res["header"]["disk_read_ops"] = int(md.group(1))
                res["header"]["disk_read_bytes"] = parse_size_bytes(md.group(2))
                res["header"]["disk_write_ops"] = int(md.group(3))
                res["header"]["disk_write_bytes"] = parse_size_bytes(md.group(4))
        elif line.startswith("PID") and "%CPU" in line:
            in_table = True
        elif in_table:
            # Because COMMAND may contain spaces (e.g. `SampleApp Helper`), parse from right!
            parts = line.split()
            if len(parts) < 9:
                continue
            try:
                pid = int(parts[0])
                cmprs = parts[-1]
                mem = parts[-2]
                power = float(parts[-3])
                idlew = int(parts[-4].rstrip("+-"))
                csw = int(parts[-5].rstrip("+-"))
                cputime = parse_cputime_sec(parts[-6])
                cpu_pct = float(parts[-7])
                command = " ".join(parts[1:-7])
            except ValueError:
                continue
            res["procs"].append(
                {
                    "pid": pid,
                    "command": command,
                    "cpu_pct": cpu_pct,
                    "time_s": round(cputime, 2),
                    "csw": csw,
                    "idlew": idlew,
                    "power": power,
                    "mem_mb": round(parse_size_bytes(mem) / (1024**2), 2),
                    "cmprs_mb": round(parse_size_bytes(cmprs) / (1024**2), 2),
                }
            )
    return res


def parse_ps_lines(text: str) -> list[dict[str, Any]]:
    procs: list[dict[str, Any]] = []
    for raw in text.splitlines():
        m = _PS_LINE_RE.match(raw)
        if not m:
            continue
        pid, ppid = int(m.group(1)), int(m.group(2))
        cpu_pct = float(m.group(3))
        rss_kb = int(m.group(4))
        time_s = parse_cputime_sec(m.group(5))
        args = m.group(6).strip()
        procs.append(
            {
                "pid": pid,
                "ppid": ppid,
                "cpu_pct": cpu_pct,
                "rss_mb": round(rss_kb / 1024.0, 2),
                "time_s": round(time_s, 2),
                "args": args,
            }
        )
    return procs


def _classify_process_app(args: str) -> tuple[str | None, str]:
    """Return (app_group, role) if recognizable from executable/args, else (None, short_name)."""
    if not args:
        return None, "unknown"
    # Match `/Applications/Foo.app/...` or `/System/Applications/Foo.app/...`
    m = re.search(r"/([^/]+)\.app/", args)
    if m:
        app = m.group(1)
        role = "main"
        if "--type=renderer" in args or "Helper (Renderer)" in args:
            role = "renderer"
        elif "--type=gpu-process" in args or "Helper (GPU)" in args:
            role = "gpu-helper"
        elif "--type=utility" in args or "NetworkService" in args:
            role = "network/utility"
        elif "daemon-app-server" in args:
            role = "daemon-server"
        elif "crashpad_handler" in args:
            role = "crashpad"
        elif "sandbox-center" in args:
            role = "sandbox-center"
        elif "betterleaks" in args:
            role = "betterleaks"
        elif "edge-sync" in args:
            role = "node:edge-sync"
        elif "/extensions/ima/" in args or "/ima/server/" in args:
            role = "node:ima"
        elif "/bin/node " in args:
            role = "node:worker"
        elif "Helper" in args:
            role = "helper"
        return app, role
    tok0 = args.split()[0]
    short = Path(tok0).name.rstrip(":")
    return None, short


def aggregate_app_trees(
    ps_procs: list[dict[str, Any]],
    top_procs: list[dict[str, Any]] | None = None,
) -> dict[str, dict[str, Any]]:
    """Roll up parent->child process trees into logical app groups.

    Uses `top` delta %CPU/csw/idlew/power when available for a PID (more responsive
    than `ps` decaying average), falling back to `ps` %CPU.
    """
    by_pid = {p["pid"]: p for p in ps_procs}
    top_by_pid = {p["pid"]: p for p in (top_procs or [])}
    memo: dict[int, tuple[str, str]] = {}

    def resolve(pid: int, depth: int = 0) -> tuple[str, str]:
        if pid in memo:
            return memo[pid]
        p = by_pid.get(pid)
        if not p:
            return "unknown", "unknown"
        app, role = _classify_process_app(p["args"])
        if app is None and depth < 8 and p["ppid"] in by_pid and p["ppid"] not in (0, 1, pid):
            parent_app, _ = resolve(p["ppid"], depth + 1)
            if parent_app not in ("launchd", "sshd-session", "zsh", "sh", "bash", "unknown", "system"):
                app = parent_app
        if app is None:
            app = role
        memo[pid] = (app, role)
        return app, role

    groups: dict[str, dict[str, Any]] = {}
    for p in ps_procs:
        pid = p["pid"]
        app, role = resolve(pid)
        tp = top_by_pid.get(pid)
        cpu = tp["cpu_pct"] if tp is not None else p["cpu_pct"]
        g = groups.setdefault(
            app,
            {
                "app": app,
                "proc_count": 0,
                "cpu_pct": 0.0,
                "rss_mb": 0.0,
                "time_s": 0.0,
                "idlew": 0,
                "csw": 0,
                "power": 0.0,
                "roles": {},
                "pids": [],
            },
        )
        g["proc_count"] += 1
        g["cpu_pct"] += cpu
        g["rss_mb"] += p["rss_mb"]
        g["time_s"] += p["time_s"]
        g["pids"].append(pid)
        if tp is not None:
            g["idlew"] += tp.get("idlew", 0)
            g["csw"] += tp.get("csw", 0)
            g["power"] += tp.get("power", 0.0)
        r = g["roles"].setdefault(role, {"count": 0, "cpu_pct": 0.0, "rss_mb": 0.0, "time_s": 0.0})
        r["count"] += 1
        r["cpu_pct"] += cpu
        r["rss_mb"] += p["rss_mb"]
        r["time_s"] += p["time_s"]

    # Round cleanly
    for g in groups.values():
        g["cpu_pct"] = round(g["cpu_pct"], 2)
        g["rss_mb"] = round(g["rss_mb"], 1)
        g["time_s"] = round(g["time_s"], 2)
        g["power"] = round(g["power"], 2)
        for r in g["roles"].values():
            r["cpu_pct"] = round(r["cpu_pct"], 2)
            r["rss_mb"] = round(r["rss_mb"], 1)
            r["time_s"] = round(r["time_s"], 2)
    return groups


def parse_vm_stat(text: str) -> dict[str, int]:
    out: dict[str, int] = {}
    mapping = {
        "Pages free": "free",
        "Pages active": "active",
        "Pages inactive": "inactive",
        "Pages wired down": "wired",
        "Pages stored in compressor": "stored_in_compressor",
        "Pages occupied by compressor": "occupied_by_compressor",
        "Compressions": "compressions",
        "Decompressions": "decompressions",
        "Pageins": "pageins",
        "Pageouts": "pageouts",
        "Swapins": "swapins",
        "Swapouts": "swapouts",
    }
    for line in text.splitlines():
        mp = re.search(r"page size of\s+(\d+)\s+bytes", line)
        if mp:
            out["page_size"] = int(mp.group(1))
            continue
        for label, key in mapping.items():
            if line.strip().startswith(label):
                m = re.search(r":\s*(\d+)", line)
                if m:
                    out[key] = int(m.group(1))
                break
    return out


def parse_netstat_en0(text: str) -> dict[str, int]:
    for line in text.splitlines():
        if "Link#" in line:
            parts = line.split()
            if len(parts) >= 10:
                try:
                    return {
                        "ipkts": int(parts[4]),
                        "ierrs": int(parts[5]),
                        "ibytes": int(parts[6]),
                        "opkts": int(parts[7]),
                        "oerrs": int(parts[8]),
                        "obytes": int(parts[9]),
                    }
                except ValueError:
                    pass
    return {}


def parse_lsappinfo_block(text: str) -> tuple[str, list[str]]:
    parts = text.split("---", 1)
    front_raw = parts[0] if parts else ""
    vis_raw = parts[1] if len(parts) > 1 else ""
    front = ""
    m = re.search(r'-"([^"]+)"', front_raw)
    if m:
        front = m.group(1)
    visible = re.findall(r'-"([^"]+)"', vis_raw)
    return front, visible


def estimate_power_mw(batt: dict[str, Any]) -> dict[str, Any]:
    """Estimate total system power (USB VBUS + signed battery contribution).

    Conventions observed on OPD2515 (`opd-hw-check --json`):
      - `ibatMa < 0` when discharging (`dischg == 1`), `> 0` when charging.
      - `vbusMv * ibusMa / 1000` is USB input power when `usbOnline == 1` and `chgSusp == 0`.
    """
    vbat = float(batt.get("vbatMv", 0) or 0)
    ibat = float(batt.get("ibatMa", 0) or 0)
    vbus = float(batt.get("vbusMv", 0) or 0)
    ibus = float(batt.get("ibusMa", 0) or 0)
    usb_on = bool(batt.get("usbOnline", 0))
    chg_susp = bool(batt.get("chgSusp", 0))

    # Signed battery power delivered TO system (positive = discharging, negative = charging)
    bat_sys_mw = -(vbat * ibat) / 1000.0
    usb_in_mw = (vbus * ibus) / 1000.0 if (usb_on and not chg_susp) else 0.0
    est_total_mw = max(0.0, bat_sys_mw + usb_in_mw)
    source = "battery-only" if (chg_susp or not usb_on) else ("usb+bat" if bat_sys_mw > 50 else "usb-charging/float")
    return {
        "bat_sys_mw": round(bat_sys_mw, 1),
        "usb_in_mw": round(usb_in_mw, 1),
        "est_total_mw": round(est_total_mw, 1),
        "source": source,
    }


def parse_tick_block(
    sections: dict[str, str],
    *,
    host_ts: float,
    phase: str,
    prev_tick: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Convert raw framed sections from the remote POSIX collector into one structured sample."""
    hw_raw = sections.get("HW", "").strip()
    hw: dict[str, Any] = {}
    if hw_raw.startswith("{"):
        try:
            hw = json.loads(hw_raw)
        except json.JSONDecodeError:
            hw = {}

    top = parse_top_frame(sections.get("TOP", ""))
    ps_procs = parse_ps_lines(sections.get("PS", ""))
    vm = parse_vm_stat(sections.get("VM", ""))
    net = parse_netstat_en0(sections.get("NET", ""))
    front, visible = parse_lsappinfo_block(sections.get("APPS", ""))

    memp_free: int | None = None
    mm = _MEMP_RE.search(sections.get("MEMP", ""))
    if mm:
        memp_free = int(mm.group(1))

    # Backfill wired/compressor/used/free memory metrics from `vm_stat` when lightweight
    # mode skips `top` and `memory_pressure` (keeps soak leak & SLO gates 100% functional).
    if vm:
        psize = int(vm.get("page_size") or 16384)
        mb_scale = psize / (1024.0 * 1024.0)
        th = top["header"]
        if "mem_wired_mb" not in th and "wired" in vm:
            th["mem_wired_mb"] = round(vm["wired"] * mb_scale, 1)
        if "mem_compressor_mb" not in th and "occupied_by_compressor" in vm:
            th["mem_compressor_mb"] = round(vm["occupied_by_compressor"] * mb_scale, 1)
        if "mem_used_mb" not in th and all(k in vm for k in ("active", "wired")):
            used_pg = (
                vm.get("active", 0)
                + vm.get("inactive", 0)
                + vm.get("wired", 0)
                + vm.get("occupied_by_compressor", 0)
            )
            th["mem_used_mb"] = round(used_pg * mb_scale, 1)
        if memp_free is None and "free" in vm and "wired" in vm:
            tot_pg = (
                vm.get("free", 0)
                + vm.get("active", 0)
                + vm.get("inactive", 0)
                + vm.get("wired", 0)
                + vm.get("occupied_by_compressor", 0)
            )
            if tot_pg > 0:
                avail_pg = vm.get("free", 0) + vm.get("inactive", 0)
                memp_free = max(0, min(100, int(round((avail_pg / tot_pg) * 100.0))))

    cpu = hw.get("cpu") or {}
    therm = hw.get("thermal") or {}
    gpu = hw.get("gpu") or {}
    disp = hw.get("display") or {}
    batt = hw.get("battery") or {}
    health = hw.get("health") or {}
    subs = {s.get("id"): s for s in (hw.get("subsystems") or []) if isinstance(s, dict)}
    disp_sub = subs.get("display") or {}
    flips: int | None = None
    for kv in disp_sub.get("kv") or []:
        if kv.get("k") == "flips":
            try:
                flips = int(kv.get("v"))
            except (TypeError, ValueError):
                pass
    wifi_sub = subs.get("wifi") or {}
    wifi_kv = {kv.get("k"): kv.get("v") for kv in (wifi_sub.get("kv") or [])}

    pwr = estimate_power_mw(batt)

    # Extract kernel_task from top frame
    kt_proc = next((p for p in top["procs"] if p["pid"] == 0), None)
    # Build app-tree rollups (keep top 12 by CPU + always include core desktop/browser apps)
    all_groups = aggregate_app_trees(ps_procs, top["procs"])
    pinned = {"WindowServer", "Google Chrome", "Safari", "Notes", "Terminal", "OPDTouchControl"}
    sorted_groups = sorted(all_groups.values(), key=lambda g: (g["cpu_pct"], g["rss_mb"]), reverse=True)
    kept_groups: list[dict[str, Any]] = []
    seen_apps: set[str] = set()
    for g in sorted_groups:
        if len(kept_groups) < 12 or g["app"] in pinned:
            if g["app"] not in seen_apps:
                kept_groups.append(g)
                seen_apps.add(g["app"])

    # Compute rate deltas relative to previous tick
    deltas: dict[str, Any] = {}
    if prev_tick is not None:
        dt = max(0.2, host_ts - float(prev_tick.get("host_ts", host_ts - 1.0)))
        if flips is not None and prev_tick.get("flips") is not None:
            df = flips - int(prev_tick["flips"])
            if df >= 0:
                deltas["swaps_per_s"] = round(df / dt, 1)
                deltas["flips_delta"] = df
        prev_vm = prev_tick.get("vm") or {}
        if "compressions" in vm and "compressions" in prev_vm:
            deltas["compressions_per_s"] = round(max(0, vm["compressions"] - prev_vm["compressions"]) / dt, 1)
        if "decompressions" in vm and "decompressions" in prev_vm:
            deltas["decompressions_per_s"] = round(max(0, vm["decompressions"] - prev_vm["decompressions"]) / dt, 1)
        if "swapins" in vm and "swapins" in prev_vm:
            deltas["swapins_per_s"] = round(max(0, vm["swapins"] - prev_vm["swapins"]) / dt, 1)
        if "swapouts" in vm and "swapouts" in prev_vm:
            deltas["swapouts_per_s"] = round(max(0, vm["swapouts"] - prev_vm["swapouts"]) / dt, 1)
        if "pageins" in vm and "pageins" in prev_vm:
            deltas["pageins_per_s"] = round(max(0, vm["pageins"] - prev_vm["pageins"]) / dt, 1)
        prev_net = prev_tick.get("net_en0") or {}
        if "ibytes" in net and "ibytes" in prev_net:
            deltas["en0_rx_kbps"] = round(max(0, net["ibytes"] - prev_net["ibytes"]) / dt / 1024.0, 1)
            deltas["en0_tx_kbps"] = round(max(0, net["obytes"] - prev_net["obytes"]) / dt / 1024.0, 1)
            deltas["en0_pkts_per_s"] = round(
                max(0, (net["ipkts"] - prev_net["ipkts"]) + (net["opkts"] - prev_net["opkts"])) / dt, 1
            )

    return {
        "host_ts": round(host_ts, 3),
        "phase": phase,
        "uptime_ms": hw.get("uptimeMs"),
        "frontmost": front,
        "visible_apps": visible,
        "cpu": {
            "perf_mhz": cpu.get("perfMhz"),
            "prime_mhz": cpu.get("primeMhz"),
            "gov_on": cpu.get("freqGovOn"),
            "pressure": cpu.get("thermalPressure"),
            "idle_mode": cpu.get("idleMode"),
            "wfi_pct": cpu.get("wfiPct"),
            "c4_pct": cpu.get("c4Pct"),
            "cl5_pct": cpu.get("cl5Pct"),
            "ss3_pct": cpu.get("ss3Pct"),
        },
        "thermal": {
            "max_c": therm.get("maxC"),
            "hot_idx": therm.get("hotIdx"),
            "zones_c": therm.get("zonesC") or {},
            "bat_c": batt.get("tempC"),
        },
        "gpu": {
            "gx_on": gpu.get("gxOn"),
            "mhz": gpu.get("mhz"),
            "opp": gpu.get("oppIdx"),
            "busy_pct": gpu.get("busyPct"),
            "dcvs_on": gpu.get("dcvsOn"),
            "ifpc_on": gpu.get("ifpcOn"),
            "ifpc_pct": gpu.get("ifpcPct"),
        },
        "display": {
            "bl_pct": disp.get("blPct"),
            "rot_deg": disp.get("rotDeg"),
            "fps": disp.get("fps"),
            "distinct_fps": disp.get("distinctFps"),
            "p99_ms": disp.get("frameP99Ms"),
            "scan_ovl": disp.get("scanOvl"),
        },
        "flips": flips,
        "battery": {
            "soc_pct": batt.get("socPct"),
            "usb_online": batt.get("usbOnline"),
            "chg_susp": batt.get("chgSusp"),
            "dischg": batt.get("dischg"),
            "vbat_mv": batt.get("vbatMv"),
            "ibat_ma": batt.get("ibatMa"),
            "vbus_mv": batt.get("vbusMv"),
            "ibus_ma": batt.get("ibusMa"),
        },
        "power": pwr,
        "wifi": {
            "rssi": wifi_kv.get("rssi"),
            "tx_drop": wifi_kv.get("tx_drop"),
            "rx_err": wifi_kv.get("rx_err"),
        },
        "smmu_err": health.get("smmuErrCount", 0),
        "kernel_task": kt_proc,
        "top_header": top["header"],
        "top_procs": top["procs"][:10],
        "app_trees": kept_groups,
        "total_procs": len(ps_procs),
        "vm": vm,
        "mem_free_pct": memp_free,
        "net_en0": net,
        "deltas": deltas,
    }


# ---------------------------------------------------------------------------
# Phase summarization & automated root-cause attribution
# ---------------------------------------------------------------------------


def _num_stats(vals: list[float | int | None]) -> dict[str, float | None]:
    clean = [float(v) for v in vals if v is not None]
    if not clean:
        return {"min": None, "mean": None, "p95": None, "max": None}
    clean_sorted = sorted(clean)
    p95_idx = min(len(clean_sorted) - 1, int(math.floor(0.95 * (len(clean_sorted) - 1))))
    return {
        "min": round(clean_sorted[0], 2),
        "mean": round(statistics.mean(clean_sorted), 2),
        "p95": round(clean_sorted[p95_idx], 2),
        "max": round(clean_sorted[-1], 2),
    }


def _linear_slope_per_min(ts: list[float], vals: list[float]) -> float | None:
    if len(ts) < 2 or len(ts) != len(vals):
        return None
    t0 = ts[0]
    xs = [t - t0 for t in ts]
    span = xs[-1] - xs[0]
    if span < 2.0:
        return None
    xm = statistics.mean(xs)
    ym = statistics.mean(vals)
    denom = sum((x - xm) ** 2 for x in xs)
    if denom <= 1e-9:
        return None
    slope_per_s = sum((x - xm) * (y - ym) for x, y in zip(xs, vals)) / denom
    return round(slope_per_s * 60.0, 2)


def summarize_fb_perf(fb: dict[str, Any] | None) -> dict[str, Any]:
    """Derive 120 Hz / 60 Hz fluency, active scroll FPS, and tail-latency statistics from `[fb] perf:`."""
    if not fb:
        return {}
    flips = int(fb.get("flips") or 0)
    distinct = int(fb.get("distinct") or 0)
    j12 = int(fb.get("jank12ms") or 0)
    j16 = int(fb.get("jank16ms") or 0)
    j33 = int(fb.get("jank33ms") or 0)
    drop = int(fb.get("drop") or 0)
    p99 = fb.get("fps_p99_ms")
    p99_f = float(p99) if p99 is not None else None
    p99_equiv_fps = round(1000.0 / p99_f, 1) if (p99_f is not None and p99_f > 0.0) else None
    act_fps = float(fb["active_fps"]) if fb.get("active_fps") is not None else None
    in2p50 = float(fb["in2photon_p50_ms"]) if fb.get("in2photon_p50_ms") is not None else None
    in2p95 = float(fb["in2photon_p95_ms"]) if fb.get("in2photon_p95_ms") is not None else None
    dt_max = float(fb["dt_max_ms"]) if fb.get("dt_max_ms") is not None else None
    return {
        "fps": float(fb["fps"]) if fb.get("fps") is not None else None,
        "active_fps": act_fps,
        "active_scroll_fps": act_fps,
        "active_ms": int(fb["active_ms"]) if fb.get("active_ms") is not None else None,
        "distinct_fps": float(fb["distinct_fps"]) if fb.get("distinct_fps") is not None else None,
        "flips": flips,
        "distinct": distinct,
        "frame_p50_ms": float(fb["frame_p50_ms"]) if fb.get("frame_p50_ms") is not None else None,
        "frame_p95_ms": float(fb["frame_p95_ms"]) if fb.get("frame_p95_ms") is not None else None,
        "fps_p99_ms": p99_f,
        "dt_max_ms": dt_max,
        "p99_equiv_fps": p99_equiv_fps,
        "in2photon_p50_ms": in2p50,
        "in2photon_p95_ms": in2p95,
        "touch_to_first_flip_p50_ms": in2p50,
        "touch_to_first_flip_p95_ms": in2p95,
        "touch_to_first_flip_ms": in2p95 if in2p95 is not None else in2p50,
        "jank12ms": j12,
        "jank16ms": j16,
        "jank33ms": j33,
        "jank12_pct": round((j12 / flips) * 100.0, 2) if flips > 0 else 0.0,
        "jank16_pct": round((j16 / flips) * 100.0, 2) if flips > 0 else 0.0,
        "jank33_pct": round((j33 / flips) * 100.0, 2) if flips > 0 else 0.0,
        "lag_late": int(fb.get("lag_late") or 0),
        "fence_max_us": int(fb.get("fence_max_us") or 0),
        "latch_max_us": int(fb.get("latch_max_us") or 0),
        "scan_ovl": int(fb.get("scan_ovl") or 0),
        "drop": drop,
        "hitch_count": j16 + drop,
    }


def aggregate_fb_perf_slices(fb_list: list[dict[str, Any]]) -> dict[str, Any]:
    """Aggregate multiple sequential `[fb] perf:` slice dumps so no early slice jank/drop/scan_ovl is lost."""
    valid = [fb for fb in fb_list if fb]
    if not valid:
        return {}
    if len(valid) == 1:
        return dict(valid[0])
    total_win = sum(int(fb.get("win") or 0) for fb in valid)
    total_act_ms = sum(int(fb.get("active_ms") or 0) for fb in valid)
    total_flips = sum(int(fb.get("flips") or 0) for fb in valid)
    total_distinct = sum(int(fb.get("distinct") or 0) for fb in valid)
    total_intf = sum(int(fb.get("intf") or 0) for fb in valid)
    total_j12 = sum(int(fb.get("jank12ms") or 0) for fb in valid)
    total_j16 = sum(int(fb.get("jank16ms") or 0) for fb in valid)
    total_j33 = sum(int(fb.get("jank33ms") or 0) for fb in valid)
    total_lag = sum(int(fb.get("lag_late") or 0) for fb in valid)
    total_ovl = sum(int(fb.get("scan_ovl") or 0) for fb in valid)
    total_drop = sum(int(fb.get("drop") or 0) for fb in valid)

    def _max_f(key: str) -> float | None:
        vals = [float(fb[key]) for fb in valid if fb.get(key) is not None]
        return max(vals) if vals else None

    def _max_i(key: str) -> int:
        vals = [int(fb[key]) for fb in valid if fb.get(key) is not None]
        return max(vals) if vals else 0

    if total_win > 0:
        fps = round((total_flips * 1000.0) / total_win, 1)
        dfps = round((total_distinct * 1000.0) / total_win, 1)
    else:
        fps_vals = [float(fb["fps"]) for fb in valid if fb.get("fps") is not None]
        dfps_vals = [float(fb["distinct_fps"]) for fb in valid if fb.get("distinct_fps") is not None]
        fps = round(statistics.mean(fps_vals), 1) if fps_vals else None
        dfps = round(statistics.mean(dfps_vals), 1) if dfps_vals else None

    afps_vals = [float(fb["active_fps"]) for fb in valid if fb.get("active_fps") is not None]
    if total_act_ms > 0 and all(fb.get("active_fps") is not None and fb.get("active_ms") is not None for fb in valid):
        w_sum = sum(float(fb["active_fps"]) * int(fb["active_ms"]) for fb in valid)
        afps: float | None = round(w_sum / total_act_ms, 1)
    elif afps_vals:
        afps = round(statistics.mean(afps_vals), 1)
    else:
        afps = None

    out: dict[str, Any] = {
        "active": 1,
        "win": total_win,
        "flips": total_flips,
        "distinct": total_distinct,
        "intf": total_intf,
        "fps": fps,
        "distinct_fps": dfps,
        "jank12ms": total_j12,
        "jank16ms": total_j16,
        "jank33ms": total_j33,
        "lag_late": total_lag,
        "fence_max_us": _max_i("fence_max_us"),
        "latch_max_us": _max_i("latch_max_us"),
        "scan_ovl": total_ovl,
        "drop": total_drop,
        "slices_merged": len(valid),
    }
    if total_act_ms > 0:
        out["active_ms"] = total_act_ms
    if afps is not None:
        out["active_fps"] = afps
    for k in ("frame_p50_ms", "frame_p95_ms", "fps_p99_ms", "dt_max_ms", "in2photon_p50_ms", "in2photon_p95_ms"):
        v = _max_f(k)
        if v is not None:
            out[k] = round(v, 2)
    return out


def summarize_sys_trace(rows: list[dict[str, Any]], interval_ms: int = 200) -> dict[str, Any]:
    """Summarize high-frequency (100–200 ms) kernel `sys trace` rows without observer overhead."""
    if not rows:
        return {}
    iv_s = max(0.05, float(interval_ms) / 1000.0)
    perfs = [int(r["cpu_perf_mhz"]) for r in rows if r.get("cpu_perf_mhz") is not None]
    primes = [int(r["cpu_prime_mhz"]) for r in rows if r.get("cpu_prime_mhz") is not None]
    gpus = [int(r["gpu_mhz"]) for r in rows if r.get("gpu_mhz") is not None]
    gbusys = [int(r["gpu_busy_pct"]) for r in rows if r.get("gpu_busy_pct") is not None]
    ddrs = [int(r["ddr_mb_s"]) for r in rows if r.get("ddr_mb_s") is not None]
    temps = [float(r["tsens_max_c"]) for r in rows if r.get("tsens_max_c") is not None]
    active_fps = sorted(
        round(int(r["flips_delta"]) / iv_s, 1)
        for r in rows
        if r.get("flips_delta") is not None and int(r["flips_delta"]) > 0
    )
    p05_fps = None
    if active_fps:
        idx = min(len(active_fps) - 1, max(0, int(math.floor(0.05 * (len(active_fps) - 1)))))
        p05_fps = active_fps[idx]
    low_perf_cnt = sum(1 for v in perfs if v < 1600)
    return {
        "samples": len(rows),
        "interval_ms": int(interval_ms),
        "cpu_perf_mhz": _num_stats(perfs),
        "cpu_prime_mhz": _num_stats(primes),
        "gpu_mhz": _num_stats(gpus),
        "gpu_busy_pct": _num_stats(gbusys),
        "ddr_mb_s": _num_stats(ddrs),
        "tsens_max_c": _num_stats(temps),
        "active_flips_fps": _num_stats(active_fps),
        "active_flips_fps_p05": p05_fps,
        "low_perf_clock_pct": round((low_perf_cnt / len(perfs)) * 100.0, 1) if perfs else 0.0,
    }


def _tick_windowserver_rss_mb(tick: dict[str, Any]) -> float | None:
    for g in tick.get("app_trees") or []:
        if g.get("app") == "WindowServer":
            rss = g.get("rss_mb")
            return float(rss) if rss is not None else None
    return None


def compute_soak_trend(
    ticks: list[dict[str, Any]],
    *,
    slice_s: float = 180.0,
    min_slices: int = 2,
) -> dict[str, Any]:
    """Slice a long run into consecutive windows and compute thermal/clock/memory leak slopes."""
    if len(ticks) < 4:
        return {}
    t0 = float(ticks[0]["host_ts"])
    t1 = float(ticks[-1]["host_ts"])
    span = max(0.0, t1 - t0)
    if span < 30.0:
        return {}
    eff_slice = max(15.0, float(slice_s))
    if span / eff_slice < min_slices:
        eff_slice = max(15.0, span / float(min_slices))

    buckets: dict[int, list[dict[str, Any]]] = {}
    for tk in ticks:
        idx = int(max(0.0, float(tk["host_ts"]) - t0) // eff_slice)
        buckets.setdefault(idx, []).append(tk)

    # Merge tiny trailing bucket (e.g. final boundary tick on exact multiples like 900s/180s)
    # into the preceding bucket so degradation_pct never compares a 3-min mean to 1 noisy tick.
    ordered_keys = sorted(buckets.keys())
    if len(ordered_keys) > min_slices:
        last_k = ordered_keys[-1]
        prev_k = ordered_keys[-2]
        last_bt = buckets[last_k]
        last_span = float(last_bt[-1]["host_ts"]) - float(last_bt[0]["host_ts"])
        if len(last_bt) < 3 or last_span < (eff_slice * 0.2):
            buckets[prev_k].extend(last_bt)
            del buckets[last_k]

    slices: list[dict[str, Any]] = []
    for idx in sorted(buckets.keys()):
        bt = buckets[idx]
        if not bt:
            continue
        slices.append(
            {
                "slice": idx + 1,
                "start_rel_s": round(float(bt[0]["host_ts"]) - t0, 1),
                "end_rel_s": round(float(bt[-1]["host_ts"]) - t0, 1),
                "samples": len(bt),
                "tsens_mean_c": _num_stats([(x.get("thermal") or {}).get("max_c") for x in bt])["mean"],
                "tsens_max_c": _num_stats([(x.get("thermal") or {}).get("max_c") for x in bt])["max"],
                "cpu_perf_mhz_mean": _num_stats([(x.get("cpu") or {}).get("perf_mhz") for x in bt])["mean"],
                "cpu_prime_mhz_mean": _num_stats([(x.get("cpu") or {}).get("prime_mhz") for x in bt])["mean"],
                "gpu_mhz_mean": _num_stats([(x.get("gpu") or {}).get("mhz") for x in bt])["mean"],
                "est_total_mw_mean": _num_stats([(x.get("power") or {}).get("est_total_mw") for x in bt])["mean"],
                "mem_wired_mb_mean": _num_stats([(x.get("top_header") or {}).get("mem_wired_mb") for x in bt])["mean"],
                "windowserver_rss_mb_mean": _num_stats([_tick_windowserver_rss_mb(x) for x in bt])["mean"],
                "mem_free_pct_min": _num_stats([x.get("mem_free_pct") for x in bt])["min"],
                "swapins_per_s_max": _num_stats([(x.get("deltas") or {}).get("swapins_per_s") for x in bt])["max"],
            }
        )

    def _slope(extractor) -> float | None:
        xs: list[float] = []
        ys: list[float] = []
        for tk in ticks:
            v = extractor(tk)
            if v is not None:
                xs.append(float(tk["host_ts"]))
                ys.append(float(v))
        return _linear_slope_per_min(xs, ys)

    perf_deg_pct = None
    if len(slices) >= 2:
        p_first = slices[0].get("cpu_perf_mhz_mean")
        p_last = slices[-1].get("cpu_perf_mhz_mean")
        if p_first and p_last is not None and p_first > 0:
            perf_deg_pct = round(((p_first - p_last) / p_first) * 100.0, 2)

    return {
        "duration_s": round(span, 1),
        "slice_s": round(eff_slice, 1),
        "slice_count": len(slices),
        "slices": slices,
        "tsens_slope_c_per_min": _slope(lambda x: (x.get("thermal") or {}).get("max_c")),
        "perf_mhz_slope_per_min": _slope(lambda x: (x.get("cpu") or {}).get("perf_mhz")),
        "prime_mhz_slope_per_min": _slope(lambda x: (x.get("cpu") or {}).get("prime_mhz")),
        "wired_mb_slope_per_min": _slope(lambda x: (x.get("top_header") or {}).get("mem_wired_mb")),
        "windowserver_rss_slope_per_min": _slope(_tick_windowserver_rss_mb),
        "mem_free_slope_pct_per_min": _slope(lambda x: x.get("mem_free_pct")),
        "perf_mhz_degradation_pct": perf_deg_pct,
    }


NOISY_BG_DAEMONS = (
    "mediaanalysisd",
    "photoanalysisd",
    "mds_stores",
    "mds",
    "backupd",
    "cloudd",
    "bird",
    "Spotlight",
    "softwareupdated",
    "ImageConversionService",
    "triald",
    "duetexpertd",
)


def audit_background_noise_from_ps(
    ps_procs: list[dict[str, Any]],
    *,
    threshold_cpu: float = 10.0,
) -> dict[str, Any]:
    """Identify noisy macOS background daemons (indexers/analyzers) polluting perf A/B tests."""
    offenders: list[dict[str, Any]] = []
    total_cpu = 0.0
    for p in ps_procs:
        args = str(p.get("args") or "")
        cpu = float(p.get("cpu_pct") or 0.0)
        if cpu < threshold_cpu:
            continue
        matched = None
        for nm in NOISY_BG_DAEMONS:
            if nm.lower() in args.lower():
                matched = nm
                break
        if matched is not None:
            total_cpu += cpu
            offenders.append(
                {
                    "pid": int(p.get("pid") or 0),
                    "name": matched,
                    "cpu_pct": round(cpu, 1),
                    "rss_mb": round(float(p.get("rss_mb") or 0.0), 1),
                }
            )
    offenders.sort(key=lambda x: x["cpu_pct"], reverse=True)
    return {
        "clean": len(offenders) == 0,
        "threshold_cpu": float(threshold_cpu),
        "total_noise_cpu_pct": round(total_cpu, 1),
        "offenders": offenders,
    }


def parse_bootargs_flags(bootargs: str) -> dict[str, int]:
    """Parse OPD2515 integer boot-args flags (opd-dispidle, opd-quiet, etc.)."""
    out: dict[str, int] = {}
    for key, out_key in (
        ("opd-dispidle", "opd_dispidle"),
        ("opd-quiet", "opd_quiet"),
        ("platform-sleep", "platform_sleep"),
        ("opd-gpu-restart", "opd_gpu_restart"),
    ):
        m = re.search(rf"(?:^|\s){re.escape(key)}=(\d+)(?:\s|$)", bootargs or "")
        if m:
            out[out_key] = int(m.group(1))
    return out


def summarize_phase(
    name: str,
    ticks: list[dict[str, Any]],
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    ex = extra or {}
    fluency = summarize_fb_perf(ex.get("fb_perf")) if ex.get("fb_perf") else {}
    trace_sum = ex.get("sys_trace_summary") or {}
    # Fallback active_scroll_fps from high-frequency sys_trace active flip windows if kernel lacks active_fps
    if fluency and fluency.get("active_fps") is None:
        tr_afps = (trace_sum.get("active_flips_fps") or {}).get("mean")
        if tr_afps is not None:
            fluency["active_fps"] = float(tr_afps)
            fluency["active_scroll_fps"] = float(tr_afps)
    target_hz = int(ex.get("target_hz") or 120)
    if not ticks:
        out_empty: dict[str, Any] = {"name": name, "samples": 0, "duration_s": 0.0, "target_hz": target_hz, "extra": ex}
        if fluency:
            out_empty["fluency"] = fluency
        if trace_sum:
            out_empty["sys_trace_summary"] = trace_sum
        if ex.get("jank_bench"):
            out_empty["jank_bench"] = ex["jank_bench"]
        if ex.get("switch_latency_ms"):
            out_empty["switch_latency_ms"] = ex["switch_latency_ms"]
        if "ui_hangs" in ex and ex["ui_hangs"] is not None:
            out_empty["ui_hangs"] = int(ex["ui_hangs"])
        return out_empty
    t0 = ticks[0]["host_ts"]
    t1 = ticks[-1]["host_ts"]
    ts_list: list[float] = []
    temp_list: list[float] = []
    bat_c_list: list[float | None] = []
    for tk in ticks:
        mc = (tk.get("thermal") or {}).get("max_c")
        if mc is not None:
            ts_list.append(tk["host_ts"])
            temp_list.append(float(mc))
        bat_c_list.append((tk.get("thermal") or {}).get("bat_c"))

    # Aggregate app-tree mean/peak CPU and RSS across ticks
    app_acc: dict[str, dict[str, Any]] = {}
    for tk in ticks:
        for g in tk.get("app_trees") or []:
            app = g["app"]
            a = app_acc.setdefault(app, {"cpus": [], "rss": [], "procs": [], "roles": {}})
            a["cpus"].append(g["cpu_pct"])
            a["rss"].append(g["rss_mb"])
            a["procs"].append(g["proc_count"])
            for rname, rv in (g.get("roles") or {}).items():
                ra = a["roles"].setdefault(rname, [])
                ra.append(rv["cpu_pct"])
    n_ticks = max(1, len(ticks))
    top_apps = []
    for app, a in app_acc.items():
        if app in ("top", "ps", "sh", "awk", "sshd-session", "sshd", "opd-hw-check", "sample", "(sample)"):
            continue
        mean_cpu = sum(a["cpus"]) / n_ticks if a["cpus"] else 0.0
        max_cpu = max(a["cpus"]) if a["cpus"] else 0.0
        roles_summary = {
            rk: round(sum(rv) / n_ticks, 1)
            for rk, rv in sorted(a["roles"].items(), key=lambda kv: sum(kv[1]), reverse=True)[:5]
            if (sum(rv) / n_ticks) >= 0.5 or max(rv) >= 2.0
        }
        top_apps.append(
            {
                "app": app,
                "mean_cpu_pct": round(mean_cpu, 2),
                "max_cpu_pct": round(max_cpu, 2),
                "mean_rss_mb": round(statistics.mean(a["rss"]), 1),
                "max_procs": max(a["procs"]),
                "hot_roles": roles_summary,
            }
        )
    top_apps.sort(key=lambda x: (x["mean_cpu_pct"], x["max_cpu_pct"]), reverse=True)

    kt_cpus = [(tk.get("kernel_task") or {}).get("cpu_pct") for tk in ticks]
    kt_idlew = [(tk.get("kernel_task") or {}).get("idlew") for tk in ticks]
    kt_times = [(tk.get("kernel_task") or {}).get("time_s") for tk in ticks if (tk.get("kernel_task") or {}).get("time_s") is not None]
    kt_time_delta = round(max(0.0, kt_times[-1] - kt_times[0]), 2) if len(kt_times) >= 2 else None

    zones_keys = ("perf", "prime", "gpu", "ddr", "nsp", "mdm")
    zones_max = {}
    for zk in zones_keys:
        zv = [((tk.get("thermal") or {}).get("zones_c") or {}).get(zk) for tk in ticks]
        clean = [float(v) for v in zv if v is not None]
        if clean:
            zones_max[zk] = round(max(clean), 1)

    res: dict[str, Any] = {
        "name": name,
        "samples": len(ticks),
        "target_hz": target_hz,
        "start_ts": t0,
        "end_ts": t1,
        "duration_s": round(max(0.0, t1 - t0), 1),
        "tsens_max_c": _num_stats(temp_list),
        "tsens_slope_c_per_min": _linear_slope_per_min(ts_list, temp_list),
        "zones_max_c": zones_max,
        "bat_c": _num_stats(bat_c_list),
        "est_total_mw": _num_stats([(tk.get("power") or {}).get("est_total_mw") for tk in ticks]),
        "usb_in_mw": _num_stats([(tk.get("power") or {}).get("usb_in_mw") for tk in ticks]),
        "bat_sys_mw": _num_stats([(tk.get("power") or {}).get("bat_sys_mw") for tk in ticks]),
        "cpu_perf_mhz": _num_stats([(tk.get("cpu") or {}).get("perf_mhz") for tk in ticks]),
        "cpu_prime_mhz": _num_stats([(tk.get("cpu") or {}).get("prime_mhz") for tk in ticks]),
        "thermal_pressure_max": max([int((tk.get("cpu") or {}).get("pressure") or 0) for tk in ticks]),
        "c4_pct": _num_stats([(tk.get("cpu") or {}).get("c4_pct") for tk in ticks]),
        "gpu_mhz": _num_stats([(tk.get("gpu") or {}).get("mhz") for tk in ticks]),
        "gpu_busy_pct": _num_stats([(tk.get("gpu") or {}).get("busy_pct") for tk in ticks]),
        "gpu_ifpc_pct": _num_stats([(tk.get("gpu") or {}).get("ifpc_pct") for tk in ticks]),
        "swaps_per_s": _num_stats([(tk.get("deltas") or {}).get("swaps_per_s") for tk in ticks]),
        "kernel_task_cpu_pct": _num_stats(kt_cpus),
        "kernel_task_idlew": _num_stats(kt_idlew),
        "kernel_task_time_delta_s": kt_time_delta,
        "mem_free_pct": _num_stats([tk.get("mem_free_pct") for tk in ticks]),
        "mem_wired_mb": _num_stats([(tk.get("top_header") or {}).get("mem_wired_mb") for tk in ticks]),
        "mem_compressor_mb": _num_stats([(tk.get("top_header") or {}).get("mem_compressor_mb") for tk in ticks]),
        "windowserver_rss_mb": _num_stats([_tick_windowserver_rss_mb(tk) for tk in ticks]),
        "decompressions_per_s": _num_stats([(tk.get("deltas") or {}).get("decompressions_per_s") for tk in ticks]),
        "swapins_per_s": _num_stats([(tk.get("deltas") or {}).get("swapins_per_s") for tk in ticks]),
        "swapouts_per_s": _num_stats([(tk.get("deltas") or {}).get("swapouts_per_s") for tk in ticks]),
        "pageins_per_s": _num_stats([(tk.get("deltas") or {}).get("pageins_per_s") for tk in ticks]),
        "en0_pkts_per_s": _num_stats([(tk.get("deltas") or {}).get("en0_pkts_per_s") for tk in ticks]),
        "smmu_err_max": max([int(tk.get("smmu_err") or 0) for tk in ticks]),
        "top_apps": top_apps[:8],
        "extra": ex,
    }
    if fluency:
        res["fluency"] = fluency
    if trace_sum:
        res["sys_trace_summary"] = trace_sum
        if trace_sum.get("ddr_mb_s"):
            res["ddr_mb_s"] = trace_sum["ddr_mb_s"]
    if ex.get("jank_bench"):
        res["jank_bench"] = ex["jank_bench"]
    if "ui_hangs" in ex and ex["ui_hangs"] is not None:
        res["ui_hangs"] = int(ex["ui_hangs"])
    if ex.get("switch_latency_ms"):
        res["switch_latency_ms"] = ex["switch_latency_ms"]
    return res


ACTIVE_BENCH_PHASE_TYPES = frozenset(
    {"interactive_loop", "soak_loop", "sustain", "ui_actions", "shell_task", "jank_bench", "media_play", "pm_sleep_resume"}
)
SETUP_OR_IDLE_PHASE_TYPES = frozenset({"idle", "cooldown", "open_fixture", "launch_app", "quit_app"})


def _is_active_bench_phase(phase: dict[str, Any]) -> bool:
    ex = phase.get("extra") or {}
    ptype = str(ex.get("type") or "").strip().lower()
    if ptype in ACTIVE_BENCH_PHASE_TYPES:
        return True
    if ptype in SETUP_OR_IDLE_PHASE_TYPES:
        return False
    # Fallback for phases without explicit type (e.g. legacy reports): exclude obvious idle/setup names
    nm = str(phase.get("name") or "").lower()
    return not any(tok in nm for tok in ("idle", "cool", "setup", "open_", "warm_"))


def diagnose_run(
    ticks: list[dict[str, Any]],
    phases: list[dict[str, Any]],
    meta: dict[str, Any],
) -> list[dict[str, Any]]:
    """Run profile-aware automated root-cause attribution rules and return findings sorted by severity."""
    findings: list[dict[str, Any]] = []
    if not ticks:
        return findings

    profile = str(meta.get("profile") or "idle_power")
    is_stress_profile = profile in ("interactive_perf", "soak_stability", "micro_bench")

    def add(severity: str, code: str, title: str, evidence: str, suggestion: str, phase: str = "overall") -> None:
        findings.append(
            {
                "severity": severity,  # P0, P1, P2, INFO
                "code": code,
                "phase": phase,
                "title": title,
                "evidence": evidence,
                "suggestion": suggestion,
            }
        )

    # 1. Stability invariants
    inv = meta.get("invariants") or {}
    if inv.get("smmu_err_delta", 0) > 0:
        add(
            "P0",
            "STABILITY_SMMU_FAULT",
            "检测到新增 SMMU 错误",
            f"smmu_err_delta={inv['smmu_err_delta']}",
            "检查 `spikes/` 中的 `klog` 与 `opd-hw-check` `smmuCbFsr`，定位具体 CB0/3/7/78/79 FSR。",
        )
    if inv.get("new_ips", 0) > 0 or inv.get("pid_drift"):
        add(
            "P0",
            "STABILITY_CRASH_OR_DRIFT",
            "关键守护进程重启或产生新崩溃日志",
            f"new_ips={inv.get('new_ips', 0)}, pid_drift={inv.get('pid_drift')}",
            "检查 `/Library/Logs/DiagnosticReports/*.ips` 与 `spikes/` 现场，排查崩溃重试风暴是否叠加发热。",
        )

    # 1a. Environment noise / hot start checks
    bg_noise = meta.get("bg_noise_audit") or {}
    if bg_noise and not bg_noise.get("clean", True):
        offs = ", ".join(f"{o['name']}({o['cpu_pct']}%)" for o in (bg_noise.get("offenders") or [])[:4])
        add(
            "P1" if is_stress_profile else "INFO",
            "ENV_BACKGROUND_NOISE",
            "测试开始前存在高噪系统后台进程干扰",
            f"total_noise_cpu={bg_noise.get('total_noise_cpu_pct')}% offenders=[{offs}]",
            "压测/A-B 对比前建议加 `--wait-quiet-bg 60` 等待 Spotlight/Photos 后台索引静默，避免污染热底噪与大核调度。",
        )

    # 1b. Pure-battery isolation / batt suspend expiry check
    batt_iso = meta.get("battery_isolation") or evaluate_battery_isolation(ticks)
    batt_susp_meta = meta.get("batt_suspend") or {}
    if batt_iso.get("total_ticks", 0) > 0:
        if (batt_susp_meta.get("requested") and not batt_iso.get("all_pure_battery")) or batt_iso.get("mixed_chg_susp"):
            add(
                "P0",
                "BATTERY_SUSPEND_CONTAMINATED",
                "纯电池隔离失效或 `batt suspend` 尾部过期混入 USB 供电",
                (
                    f"pure={batt_iso.get('pure_battery_ticks')}/{batt_iso.get('total_ticks')} ticks "
                    f"(chg_susp={batt_iso.get('chg_susp_ticks')}/{batt_iso.get('total_ticks')}, "
                    f"max_usb_in_mw={batt_iso.get('max_usb_in_mw')} mW, "
                    f"bad_idx={batt_iso.get('contaminated_tick_indices')})"
                ),
                "确认电池电量 >=20% 且已开启每轮前 `batt suspend 120` 续期与 >=12s PMIC settle；此轮功耗不可用于 E3 归因。",
            )

    # 2. Overall / PM idle C4 suppression (`ui_skip`) — skip false positive in active stress profiles
    if not is_stress_profile:
        pm_delta = inv.get("pm_idle_delta") or {}
        ui_skip_pct = pm_delta.get("ui_skip_of_wfi_pct")
        if ui_skip_pct is not None and ui_skip_pct >= 35.0:
            sev = "P0" if ui_skip_pct >= 65.0 else "P1"
            add(
                sev,
                "C4_SUPPRESSION_UI_SKIP",
                "PSCI C4 深度休眠被 `ui_skip` 显著屏蔽",
                f"ui_skip/wfi={ui_skip_pct:.1f}% (ui_skip={pm_delta.get('ui_skip')}, wfi={pm_delta.get('wfi')}, c4={pm_delta.get('c4')})",
                "核对 `Opd2515ThermalPower.cpp` / `LegacyDisplayProbe.cpp` 的 `uiActive` 与 `opd2515_psci_idle_set_ui_until` 续期条件。",
            )

    # 3. High CPU clock while GPU & swap are nearly idle (idle_power profile only)
    if not is_stress_profile:
        pinned_ticks = [
            tk
            for tk in ticks
            if ((tk.get("cpu") or {}).get("perf_mhz") or 0) >= 2000
            and ((tk.get("gpu") or {}).get("busy_pct") or 0) <= 10
            and ((tk.get("deltas") or {}).get("swaps_per_s") or 0) <= 10
            and ((tk.get("top_header") or {}).get("cpu_user_pct") or 0) <= 20
        ]
        if len(ticks) >= 5 and (len(pinned_ticks) / len(ticks)) >= 0.35:
            ratio = round(len(pinned_ticks) / len(ticks) * 100.0, 1)
            add(
                "P1",
                "CPU_CLOCK_FLOOR_PINNED",
                "轻载/低刷帧下 CPU 频率持续维持高位（≥2000 MHz）",
                f"{len(pinned_ticks)}/{len(ticks)} 采样点 ({ratio}%) 满足 perf>=2000MHz 且 gpu_busy<=10%、user_cpu<=20%",
                "检查 `Opd2515ThermalPower.cpp` 的 `uiFloorIdx` 触发/衰减窗口，以及是否有低频动画持续触发 `swap`。",
            )

    # 4. Per-phase checks
    for ph in phases:
        pname = ph["name"]
        tmax = (ph.get("tsens_max_c") or {}).get("max")
        slope = ph.get("tsens_slope_c_per_min")
        press_max = ph.get("thermal_pressure_max", 0)
        kt_mean = (ph.get("kernel_task_cpu_pct") or {}).get("mean")
        kt_max = (ph.get("kernel_task_cpu_pct") or {}).get("max")
        gbusy_mean = (ph.get("gpu_busy_pct") or {}).get("mean")
        gbusy_max = (ph.get("gpu_busy_pct") or {}).get("max")
        ifpc_min = (ph.get("gpu_ifpc_pct") or {}).get("min")
        c4_mean = (ph.get("c4_pct") or {}).get("mean")
        swaps_mean = (ph.get("swaps_per_s") or {}).get("mean")
        pwr_mean = (ph.get("est_total_mw") or {}).get("mean")
        pwr_max = (ph.get("est_total_mw") or {}).get("max")
        mem_free_min = (ph.get("mem_free_pct") or {}).get("min")
        decomp_max = (ph.get("decompressions_per_s") or {}).get("max")
        swapin_mean = (ph.get("swapins_per_s") or {}).get("mean")
        swapin_max = (ph.get("swapins_per_s") or {}).get("max")
        bat_max = (ph.get("bat_c") or {}).get("max")
        perf_mean = (ph.get("cpu_perf_mhz") or {}).get("mean")
        ui_hangs = int(ph.get("ui_hangs") or (ph.get("extra") or {}).get("ui_hangs") or 0)

        if ui_hangs > 0:
            add(
                "P0",
                "UI_HANG_DETECTED",
                f"阶段 `{pname}` 检测到前端界面冻结 / 无响应（{ui_hangs} 次）",
                f"ui_hangs={ui_hangs}, perf_mhz={ph.get('cpu_perf_mhz')}, mem_free_min={mem_free_min}%, swapins_max={swapin_max}/s",
                "检查该阶段前台 App 主线程阻塞、`WindowServer` 合成阻塞或内存 Swapin 尖刺。",
                phase=pname,
            )

        if (swapin_max is not None and swapin_max >= 50.0) or (swapin_mean is not None and swapin_mean >= 15.0):
            sev = "P0" if (swapin_max or 0) >= 150.0 or (swapin_mean or 0) >= 40.0 else "P1"
            add(
                sev,
                "MEMORY_SWAPIN_STORM",
                f"阶段 `{pname}` 发生明显内存换入抖动（Swapin 风暴）",
                f"swapins/s mean={swapin_mean}, max={swapin_max}, mem_free_min={mem_free_min}%, compressor_mb={ph.get('mem_compressor_mb')}",
                "高并发多应用在 12 GiB 上触发磁盘 Swapin 会直接造成 50–300ms 卡顿，需核查内存大户 RSS 与压缩器压力。",
                phase=pname,
            )

        die_warn = 92.0 if is_stress_profile else 78.0
        die_p0 = 98.0 if is_stress_profile else 88.0
        if tmax is not None and tmax >= die_warn:
            sev = "P0" if tmax >= die_p0 else "P1"
            add(
                sev,
                "THERMAL_HIGH_DIE",
                f"阶段 `{pname}` 芯片峰值温度偏高（{tmax:.1f}°C）",
                f"max={tmax:.1f}°C, slope={slope} °C/min, pressure_max={press_max}, est_power mean/max={pwr_mean}/{pwr_max} mW, zones={ph.get('zones_max_c')}",
                "结合该阶段 `top_apps`、`kernel_task`、`gpu_busy` 及 `spikes/` 中 `sample` 栈定位主热源。",
                phase=pname,
            )
            if not is_stress_profile and press_max <= 1 and tmax >= 85.0:
                add(
                    "P1",
                    "THERMAL_PRESSURE_LAG",
                    f"阶段 `{pname}` 高温下温控档位响应滞后",
                    f"tsens_max={tmax:.1f}°C 但 thermalPressure={press_max}, bat_c_max={bat_max}°C",
                    "检查 `Opd2515PowerProto.h` `diePressureStep` 门槛与 `shellGear`（`bat_c + 2°C`）滞后是否过慢。",
                    phase=pname,
                )
        elif not is_stress_profile and slope is not None and slope >= 18.0 and ph.get("duration_s", 0) >= 12.0:
            add(
                "P1",
                "THERMAL_FAST_RAMP",
                f"阶段 `{pname}` 温升斜率过快（+{slope:.1f}°C/min）",
                f"duration={ph['duration_s']}s, tsens={ph['tsens_max_c']}, est_power_mean={pwr_mean} mW",
                "持续运行极易冲过 85°C，优先查看该阶段 CPU/GPU 突发负载与 `sys trace` 200ms 曲线。",
                phase=pname,
            )

        if kt_mean is not None and kt_mean >= (60.0 if is_stress_profile else 35.0):
            sev = "P0" if kt_mean >= (100.0 if is_stress_profile else 70.0) else "P1"
            add(
                sev,
                "KERNEL_TASK_HIGH_CPU",
                f"阶段 `{pname}` `kernel_task` CPU 占比持续偏高",
                f"mean={kt_mean:.1f}%, max={kt_max:.1f}%, delta_time={ph.get('kernel_task_time_delta_s')}s / {ph.get('duration_s')}s, idlew_mean={(ph.get('kernel_task_idlew') or {}).get('mean')}",
                "排查内核态高频轮询（Wi-Fi worker、DWC3 usbcon、Buttons、触控、GPU IRQ/dwake）及 `0x0001d011` 固件日志。",
                phase=pname,
            )

        if not is_stress_profile and gbusy_mean is not None and (gbusy_mean >= 35.0 or (gbusy_max is not None and gbusy_max >= 75.0)):
            sev = "P0" if gbusy_mean >= 60.0 else "P1"
            add(
                sev,
                "GPU_HIGH_UTILIZATION",
                f"阶段 `{pname}` Adreno 829 GPU 渲染负载偏高",
                f"gpu_busy mean/max={gbusy_mean:.1f}/{gbusy_max:.1f}%, ifpc_min={ifpc_min}%, gpu_mhz={ph.get('gpu_mhz')}, swaps/s={swaps_mean}",
                "检查 Electron/Chromium 渲染进程（`Helper (GPU)` / `Renderer`）、`--disable-features=MacWebContentsOcclusion` 与 `WindowServer` 合成帧率。",
                phase=pname,
            )

        if c4_mean is not None and c4_mean < 50.0 and (gbusy_mean or 0) < 20.0 and "idle" in pname.lower():
            add(
                "P1",
                "IDLE_LOW_C4",
                f"轻载阶段 `{pname}` C4 驻留偏低",
                f"c4_mean={c4_mean:.1f}%, swaps/s={swaps_mean}, kernel_task_mean={kt_mean}%",
                "检查是否有后台动画、定时器唤醒或 `ui_skip` 阻止核心进入 C4。",
                phase=pname,
            )

        if mem_free_min is not None and mem_free_min <= (12.0 if is_stress_profile else 18.0):
            add(
                "P1",
                "MEMORY_PRESSURE_LOW_FREE",
                f"阶段 `{pname}` 可用内存偏低（{mem_free_min:.0f}%）",
                f"mem_free_min={mem_free_min:.0f}%, compressor_mb={ph.get('mem_compressor_mb')}, decomp_max={decomp_max}/s",
                "多进程 Electron 应用在 12 GiB 上易触发压缩器抖动，核对各应用进程树 RSS。",
                phase=pname,
            )

        # Severe CPU frequency collapse during active stress/interactive phases (exclude setup/idle phases)
        if is_stress_profile and perf_mean is not None and perf_mean < 1600.0 and _is_active_bench_phase(ph):
            add(
                "P1",
                "CPU_SEVERE_THROTTLE",
                f"阶段 `{pname}` 高负载下 Perf 簇均值频率严重塌陷（{perf_mean:.0f} MHz）",
                f"cpu_perf_mhz={ph.get('cpu_perf_mhz')}, cpu_prime_mhz={ph.get('cpu_prime_mhz')}, tsens_max={tmax}°C, pressure_max={press_max}",
                "检查 `thermal_gov_end` 的 `ceil_d0/d1`、`shell_gear` 与 `ThermalDomainCap` 棘轮限频或 `cpufreq_bouncing`。",
                phase=pname,
            )

        # App CPU runaway (idle_power profile only; stress profiles intentionally drive apps)
        if not is_stress_profile:
            for app in ph.get("top_apps") or []:
                if app["mean_cpu_pct"] >= 60.0 or app["max_cpu_pct"] >= 150.0:
                    sev = "P0" if app["mean_cpu_pct"] >= 140.0 else "P1"
                    add(
                        sev,
                        "APP_TREE_HIGH_CPU",
                        f"阶段 `{pname}` 应用进程树 `{app['app']}` 消耗大量 CPU",
                        f"mean={app['mean_cpu_pct']:.1f}%, max={app['max_cpu_pct']:.1f}%, rss={app['mean_rss_mb']} MB, procs={app['max_procs']}, hot_roles={app['hot_roles']}",
                        f"重点查看 `{app['app']}` 热点子进程在 `spikes/` 中的 `sample` 调用栈与 I/O/渲染行为。",
                        phase=pname,
                    )

        # Display perf anomalies (dual-track: 60Hz Safari rAF vs 120Hz native AppKit/Metal)
        fb = (ph.get("extra") or {}).get("fb_perf") or {}
        fl = ph.get("fluency") or (summarize_fb_perf(fb) if fb else {})
        target_hz = int(ph.get("target_hz") or (ph.get("extra") or {}).get("target_hz") or 120)
        if fb:
            if fb.get("scan_ovl", 0) > 0:
                add("P0", "DISPLAY_SCAN_OVERLAP", f"阶段 `{pname}` 出现 DPU scan_ovl", str(fb), "检查 DPU13 latch/flip 同步。", phase=pname)
            elif is_stress_profile and target_hz <= 60 and (fl.get("active_fps") or fl.get("fps") or 0) >= 15.0:
                p99 = fl.get("fps_p99_ms") or 0.0
                j33_pct = fl.get("jank33_pct") or 0.0
                in2p = fl.get("in2photon_p95_ms") or 0.0
                act_fps = fl.get("active_fps") or fl.get("fps") or 0.0
                if p99 > 22.0 or j33_pct > 2.0 or act_fps < 50.0:
                    sev = "P0" if (p99 > 40.0 or j33_pct > 6.0 or act_fps < 35.0) else "P1"
                    add(
                        sev,
                        "DISPLAY_JANK_60HZ",
                        f"阶段 `{pname}` 60 Hz 轨流畅度不达标（active_fps={act_fps}, P99={p99}ms）",
                        (
                            f"fps={fl.get('fps')}, active_fps={act_fps}, distinct_fps={fl.get('distinct_fps')}, "
                            f"p50={fl.get('frame_p50_ms')}ms, p95={fl.get('frame_p95_ms')}ms, p99={p99}ms, "
                            f"dt_max={fl.get('dt_max_ms')}ms, jank33={fl.get('jank33ms')}({j33_pct}%), "
                            f"in2p50/95={fl.get('in2photon_p50_ms')}/{in2p}ms, "
                            f"fence_max={fl.get('fence_max_us')}us, latch_max={fl.get('latch_max_us')}us, drop={fl.get('drop')}"
                        ),
                        "60 Hz Web/Safari 轨优先排查 GPU 毛玻璃耗时 (`fence_max_us`)、主线程 JS/排版与内存换入。",
                        phase=pname,
                    )
            elif is_stress_profile and (fl.get("active_fps") or fl.get("fps") or 0) >= 15.0:
                p99 = fl.get("fps_p99_ms") or 0.0
                j16_pct = fl.get("jank16_pct") or 0.0
                in2p = fl.get("in2photon_p95_ms") or 0.0
                act_fps = fl.get("active_fps") or fl.get("fps") or 0.0
                if p99 > 12.5 or j16_pct > 2.0 or in2p > 25.0:
                    sev = "P0" if (p99 > 25.0 or j16_pct > 8.0 or act_fps < 60.0) else "P1"
                    add(
                        sev,
                        "DISPLAY_JANK_120HZ",
                        f"阶段 `{pname}` 120 Hz 流畅度不达标（fps={fl.get('fps')}, active={act_fps}, P99={p99}ms）",
                        (
                            f"fps={fl.get('fps')}, active_fps={act_fps}, distinct_fps={fl.get('distinct_fps')}, "
                            f"p50={fl.get('frame_p50_ms')}ms, p95={fl.get('frame_p95_ms')}ms, p99={p99}ms "
                            f"(equiv={fl.get('p99_equiv_fps')}fps), dt_max={fl.get('dt_max_ms')}ms, "
                            f"jank12={fl.get('jank12ms')}({fl.get('jank12_pct')}%), "
                            f"jank16={fl.get('jank16ms')}({j16_pct}%), jank33={fl.get('jank33ms')}({fl.get('jank33_pct')}%), "
                            f"in2p50/95={fl.get('in2photon_p50_ms')}/{in2p}ms, "
                            f"fence_max={fl.get('fence_max_us')}us, latch_max={fl.get('latch_max_us')}us, drop={fl.get('drop')}"
                        ),
                        "fence_max_us>8000 归因 GPU/DDR；latch_max_us>2000 归因 DPU；否则优先检查 CPU 调频限频 (`ceil_d0/d1`) 与 `0060` 大核争抢。",
                        phase=pname,
                    )
            elif (fb.get("fps") or 0) >= 10.0 and ((fb.get("jank16ms") or 0) > 3 or (fb.get("fps_p99_ms") or 0) > 16.0):
                add(
                    "P2",
                    "DISPLAY_JANK",
                    f"阶段 `{pname}` 存在明显掉帧/卡顿",
                    f"fps={fb.get('fps')}, distinct_fps={fb.get('distinct_fps')}, p99={fb.get('fps_p99_ms')}ms, jank16ms={fb.get('jank16ms')}, fence_max_us={fb.get('fence_max_us')}, latch_max_us={fb.get('latch_max_us')}",
                    "fence_max_us>8000 归因 GPU；latch_max_us>2000 归因 DPU；否则归因 CPU 调度/WindowServer。",
                    phase=pname,
                )

    # 4b. Soak trend leak & degradation rules (for runs >= 5 min)
    soak = meta.get("soak_trend") or {}
    if soak and float(soak.get("duration_s") or 0.0) >= 300.0:
        w_slope = soak.get("wired_mb_slope_per_min")
        if w_slope is not None and w_slope >= 8.0:
            add(
                "P1",
                "WIRED_MEMORY_LEAK_TREND",
                f"长稳窗口内核 Wired 内存呈持续增长趋势（+{w_slope:.1f} MB/min）",
                f"duration={soak.get('duration_s')}s, wired_slope={w_slope} MB/min",
                "排查驱动 IOBufferMemoryDescriptor / AGX 纹理或 DMA 映射释放泄漏。",
            )
        ws_slope = soak.get("windowserver_rss_slope_per_min")
        if ws_slope is not None and ws_slope >= 5.0:
            add(
                "P1",
                "WINDOWSERVER_RSS_LEAK_TREND",
                f"长稳窗口 WindowServer RSS 持续爬升（+{ws_slope:.1f} MB/min）",
                f"duration={soak.get('duration_s')}s, windowserver_rss_slope={ws_slope} MB/min",
                "排查 IOSurface / CAMetalLayer 合成缓存或虚拟显示图层句柄泄漏。",
            )
        p_deg = soak.get("perf_mhz_degradation_pct")
        if p_deg is not None and p_deg >= 25.0:
            add(
                "P1",
                "SOAK_PERF_DEGRADATION",
                f"长稳末段相对首段 Perf 主频退化 {p_deg:.1f}%",
                f"slice1={soak['slices'][0].get('cpu_perf_mhz_mean')} MHz -> sliceN={soak['slices'][-1].get('cpu_perf_mhz_mean')} MHz",
                "核对 `ThermalDomainCap` 棘轮限频、`shell_gear` 退避滞回与散热平衡点。",
            )

    # 5. Wi-Fi dbglog / scan storm
    wifi_delta = inv.get("wifi_delta") or {}
    if wifi_delta.get("dbglog_0x1d011", 0) > 100:
        add(
            "P1",
            "WIFI_DBGLOG_STORM",
            "WCN7750 `0x0001d011` 固件调试日志持续增长",
            f"delta={wifi_delta['dbglog_0x1d011']} packets",
            "确认 T3 补丁已生效（默认下发 `WMI_DBGLOG_CFG` 静音），或是否有外部命令打开了 `s6 wifi diag`。",
        )
    if wifi_delta.get("scan", 0) >= 6:
        add(
            "P2",
            "WIFI_FREQUENT_SCAN",
            "测试窗口内 Wi-Fi 后台扫描次数较多",
            f"scan_delta={wifi_delta['scan']}",
            "频繁全信道扫描会推高射频唤醒与 `airportd` CPU，注意结合位置/网络环境复核。",
        )

    # 6. Sleep assertions
    assertions = meta.get("assertions_summary") or {}
    if assertions.get("caffeinate"):
        add(
            "INFO",
            "ASSERTION_CAFFEINATE",
            "检测到 `caffeinate` 常驻阻止系统/显示休眠",
            f"caffeinate_pid={assertions.get('caffeinate_pid')}",
            "日常使用时若无需防息屏，可关闭 `caffeinate` 以允许正常息屏降温。",
        )
    if assertions.get("coreaudiod_prevent"):
        add(
            "INFO",
            "ASSERTION_COREAUDIOD",
            "`coreaudiod` 持续持有 PreventUserIdleSystemSleep",
            str(assertions.get("coreaudiod_prevent")),
            "若无实际音频播放，排查持有音频输出上下文的进程（如 PID 所属 App）。",
        )

    # 7. Deduplicate & sort
    order = {"P0": 0, "P1": 1, "P2": 2, "INFO": 3}
    findings.sort(key=lambda f: (order.get(f["severity"], 9), f["code"], f["phase"]))
    return findings


def evaluate_slo_gates(report: dict[str, Any]) -> dict[str, Any]:
    """Evaluate hard Pass/Fail SLO gates for perf/soak/micro-bench scenarios.

    Backward compatible: legacy scenarios with no `slo` config remain `enabled=False, passed=True`
    unless a hard P0 UI hang or DPU scan_ovl occurs.
    """
    meta = report.get("meta") or {}
    inv = meta.get("invariants") or {}
    phases = report.get("phases") or []
    slo = meta.get("slo") or {}
    soak = meta.get("soak_trend") or {}

    checks: list[dict[str, Any]] = []

    def check(name: str, phase: str, actual: Any, threshold: str, passed: bool, severity: str = "P0") -> None:
        checks.append(
            {
                "name": name,
                "phase": phase,
                "actual": actual,
                "threshold": threshold,
                "passed": bool(passed),
                "severity": severity,
            }
        )

    has_slo = bool(slo) or any(bool((p.get("extra") or {}).get("slo")) for p in phases)

    # Hard UI hang & scan_ovl checks always apply when observed
    total_hangs = sum(int(p.get("ui_hangs") or (p.get("extra") or {}).get("ui_hangs") or 0) for p in phases)
    if total_hangs > 0 or "max_ui_hangs" in slo:
        max_h = int(slo.get("max_ui_hangs", 0))
        check("ui_hangs", "overall", total_hangs, f"<= {max_h}", total_hangs <= max_h, "P0")

    for p in phases:
        fl = p.get("fluency") or summarize_fb_perf((p.get("extra") or {}).get("fb_perf"))
        if fl and fl.get("scan_ovl", 0) > 0:
            check("scan_ovl", p["name"], fl["scan_ovl"], "== 0", False, "P0")

    if has_slo:
        # Stability invariants as part of SLO
        check("smmu_err_delta", "overall", inv.get("smmu_err_delta", 0), "== 0", int(inv.get("smmu_err_delta", 0)) == 0, "P0")
        check("new_ips", "overall", inv.get("new_ips", 0), "== 0", int(inv.get("new_ips", 0)) == 0, "P0")
        check("pid_drift", "overall", inv.get("pid_drift") or {}, "== {}", not bool(inv.get("pid_drift")), "P0")

        if slo.get("fail_on_phase_error", True):
            err_phases: list[str] = []
            for p in phases:
                ex = p.get("extra") or {}
                if ex.get("error"):
                    err_phases.append(p["name"])
                    continue
                failed_sub = False
                for sub_k in ("media", "pm_sleep"):
                    sub = ex.get(sub_k)
                    if isinstance(sub, dict) and sub.get("ok") is False:
                        failed_sub = True
                        break
                if not failed_sub:
                    for sub_k in ("jank_bench", "fixture", "shell"):
                        sub = ex.get(sub_k)
                        if isinstance(sub, dict) and sub.get("rc") is not None and int(sub["rc"]) != 0:
                            failed_sub = True
                            break
                if not failed_sub:
                    la = ex.get("launch")
                    if isinstance(la, dict) and la.get("frontmost_ms") is None:
                        failed_sub = True
                if not failed_sub:
                    ui = ex.get("ui")
                    if isinstance(ui, dict) and isinstance(ui.get("result"), dict) and ui["result"].get("ok") is False:
                        failed_sub = True
                if failed_sub:
                    err_phases.append(p["name"])
            check("phase_errors", "overall", err_phases, "== []", len(err_phases) == 0, "P0")

        if meta.get("collector_error"):
            check("collector_ok", "overall", str(meta["collector_error"]), "== None", False, "P0")

        tg_meta = meta.get("thermal_gate") or {}
        if tg_meta.get("enabled") and not tg_meta.get("passed", False):
            check("thermal_cooldown_gate", "overall", tg_meta.get("reason") or "failed", "== passed", False, "P0")

        if slo.get("require_clean_env"):
            bg = meta.get("bg_noise_audit") or {}
            clean = bool(bg.get("clean", False))
            check("bg_noise_clean", "overall", clean, "== True", clean, "P1")

        # Per-phase / scenario-level metric gates (apply scenario active SLOs only to benchmark phases;
        # per-phase `slo` overrides scenario `slo` and setting a key to `null` disables it on that phase).
        seen_metrics: set[str] = set()
        phase_metric_keys = (
            "min_fps",
            "min_active_fps",
            "min_native_fps",
            "max_native_p99_ms",
            "min_distinct_fps",
            "max_p95_ms",
            "max_p99_ms",
            "max_dt_max_ms",
            "max_jank12_pct",
            "max_jank16_pct",
            "max_jank33_pct",
            "max_in2photon_p95_ms",
            "max_touch_to_first_flip_ms",
            "max_drop",
            "min_perf_mhz_mean",
            "min_prime_mhz_mean",
            "max_switch_p50_ms",
            "max_switch_p95_ms",
            "max_switch_p99_ms",
        )
        fb_metric_keys = {
            "min_fps", "min_active_fps", "min_distinct_fps",
            "max_p95_ms", "max_p99_ms", "max_dt_max_ms",
            "max_jank12_pct", "max_jank16_pct", "max_jank33_pct",
            "max_in2photon_p95_ms", "max_touch_to_first_flip_ms", "max_drop",
        }
        jb_metric_keys = {"min_native_fps", "max_native_p99_ms"}
        for p in phases:
            pname = p["name"]
            ex = p.get("extra") or {}
            ptype = str(ex.get("type") or p.get("type") or "")
            ph_slo = ex.get("slo") or {}
            p_slo: dict[str, Any] = dict(slo)
            for k, v in ph_slo.items():
                if v is None:
                    p_slo.pop(k, None)
                else:
                    p_slo[k] = v
            is_active = _is_active_bench_phase(p) or bool(ph_slo)
            fl = p.get("fluency") or summarize_fb_perf(ex.get("fb_perf"))
            jb = p.get("jank_bench") or ex.get("jank_bench") or {}
            phase_seen: set[str] = set()

            if is_active and fl:
                if "min_fps" in p_slo and fl.get("fps") is not None:
                    seen_metrics.add("min_fps"); phase_seen.add("min_fps")
                    thr = float(p_slo["min_fps"])
                    check("min_fps", pname, fl["fps"], f">= {thr}", fl["fps"] >= thr, "P0")
                if "min_active_fps" in p_slo and fl.get("active_fps") is not None:
                    seen_metrics.add("min_active_fps"); phase_seen.add("min_active_fps")
                    thr = float(p_slo["min_active_fps"])
                    check("min_active_fps", pname, fl["active_fps"], f">= {thr}", fl["active_fps"] >= thr, "P0")
                if "min_distinct_fps" in p_slo and fl.get("distinct_fps") is not None:
                    seen_metrics.add("min_distinct_fps"); phase_seen.add("min_distinct_fps")
                    thr = float(p_slo["min_distinct_fps"])
                    check("min_distinct_fps", pname, fl["distinct_fps"], f">= {thr}", fl["distinct_fps"] >= thr, "P1")
                if "max_p95_ms" in p_slo and fl.get("frame_p95_ms") is not None:
                    seen_metrics.add("max_p95_ms"); phase_seen.add("max_p95_ms")
                    thr = float(p_slo["max_p95_ms"])
                    check("max_p95_ms", pname, fl["frame_p95_ms"], f"<= {thr}", fl["frame_p95_ms"] <= thr, "P1")
                if "max_p99_ms" in p_slo and fl.get("fps_p99_ms") is not None:
                    seen_metrics.add("max_p99_ms"); phase_seen.add("max_p99_ms")
                    thr = float(p_slo["max_p99_ms"])
                    check("max_p99_ms", pname, fl["fps_p99_ms"], f"<= {thr}", fl["fps_p99_ms"] <= thr, "P0")
                if "max_dt_max_ms" in p_slo and fl.get("dt_max_ms") is not None:
                    seen_metrics.add("max_dt_max_ms"); phase_seen.add("max_dt_max_ms")
                    thr = float(p_slo["max_dt_max_ms"])
                    check("max_dt_max_ms", pname, fl["dt_max_ms"], f"<= {thr}", fl["dt_max_ms"] <= thr, "P1")
                if "max_jank12_pct" in p_slo and fl.get("jank12_pct") is not None:
                    seen_metrics.add("max_jank12_pct"); phase_seen.add("max_jank12_pct")
                    thr = float(p_slo["max_jank12_pct"])
                    check("max_jank12_pct", pname, fl["jank12_pct"], f"<= {thr}%", fl["jank12_pct"] <= thr, "P1")
                if "max_jank16_pct" in p_slo and fl.get("jank16_pct") is not None:
                    seen_metrics.add("max_jank16_pct"); phase_seen.add("max_jank16_pct")
                    thr = float(p_slo["max_jank16_pct"])
                    check("max_jank16_pct", pname, fl["jank16_pct"], f"<= {thr}%", fl["jank16_pct"] <= thr, "P0")
                if "max_jank33_pct" in p_slo and fl.get("jank33_pct") is not None:
                    seen_metrics.add("max_jank33_pct"); phase_seen.add("max_jank33_pct")
                    thr = float(p_slo["max_jank33_pct"])
                    check("max_jank33_pct", pname, fl["jank33_pct"], f"<= {thr}%", fl["jank33_pct"] <= thr, "P0")
                if "max_in2photon_p95_ms" in p_slo and fl.get("in2photon_p95_ms") is not None:
                    seen_metrics.add("max_in2photon_p95_ms"); phase_seen.add("max_in2photon_p95_ms")
                    thr = float(p_slo["max_in2photon_p95_ms"])
                    check("max_in2photon_p95_ms", pname, fl["in2photon_p95_ms"], f"<= {thr}", fl["in2photon_p95_ms"] <= thr, "P1")
                if "max_touch_to_first_flip_ms" in p_slo and fl.get("touch_to_first_flip_ms") is not None:
                    seen_metrics.add("max_touch_to_first_flip_ms"); phase_seen.add("max_touch_to_first_flip_ms")
                    thr = float(p_slo["max_touch_to_first_flip_ms"])
                    check("max_touch_to_first_flip_ms", pname, fl["touch_to_first_flip_ms"], f"<= {thr}", fl["touch_to_first_flip_ms"] <= thr, "P1")
                if "max_drop" in p_slo and fl.get("drop") is not None:
                    seen_metrics.add("max_drop"); phase_seen.add("max_drop")
                    thr = int(p_slo["max_drop"])
                    check("max_drop", pname, fl["drop"], f"<= {thr}", int(fl["drop"]) <= thr, "P0")

            if is_active and jb:
                if "min_native_fps" in p_slo and jb.get("avg_fps") is not None:
                    seen_metrics.add("min_native_fps"); phase_seen.add("min_native_fps")
                    thr = float(p_slo["min_native_fps"])
                    check("min_native_fps", pname, float(jb["avg_fps"]), f">= {thr}", float(jb["avg_fps"]) >= thr, "P0")
                if "max_native_p99_ms" in p_slo and jb.get("p99_ms") is not None:
                    seen_metrics.add("max_native_p99_ms"); phase_seen.add("max_native_p99_ms")
                    thr = float(p_slo["max_native_p99_ms"])
                    check("max_native_p99_ms", pname, float(jb["p99_ms"]), f"<= {thr}", float(jb["p99_ms"]) <= thr, "P0")

            if is_active:
                perf_m = (p.get("cpu_perf_mhz") or {}).get("mean")
                if "min_perf_mhz_mean" in p_slo and perf_m is not None:
                    seen_metrics.add("min_perf_mhz_mean"); phase_seen.add("min_perf_mhz_mean")
                    thr = float(p_slo["min_perf_mhz_mean"])
                    check("min_perf_mhz_mean", pname, perf_m, f">= {thr}", perf_m >= thr, "P1")
                prime_m = (p.get("cpu_prime_mhz") or {}).get("mean")
                if "min_prime_mhz_mean" in p_slo and prime_m is not None:
                    seen_metrics.add("min_prime_mhz_mean"); phase_seen.add("min_prime_mhz_mean")
                    thr = float(p_slo["min_prime_mhz_mean"])
                    check("min_prime_mhz_mean", pname, prime_m, f">= {thr}", prime_m >= thr, "P1")
                sw_lat = p.get("switch_latency_ms") or {}
                if "max_switch_p50_ms" in p_slo and sw_lat.get("p50") is not None:
                    seen_metrics.add("max_switch_p50_ms"); phase_seen.add("max_switch_p50_ms")
                    thr = float(p_slo["max_switch_p50_ms"])
                    check("max_switch_p50_ms", pname, sw_lat["p50"], f"<= {thr}", float(sw_lat["p50"]) <= thr, "P1")
                if "max_switch_p95_ms" in p_slo and sw_lat.get("p95") is not None:
                    seen_metrics.add("max_switch_p95_ms"); phase_seen.add("max_switch_p95_ms")
                    thr = float(p_slo["max_switch_p95_ms"])
                    check("max_switch_p95_ms", pname, sw_lat["p95"], f"<= {thr}", float(sw_lat["p95"]) <= thr, "P1")
                if "max_switch_p99_ms" in p_slo and sw_lat.get("p99") is not None:
                    seen_metrics.add("max_switch_p99_ms"); phase_seen.add("max_switch_p99_ms")
                    thr = float(p_slo["max_switch_p99_ms"])
                    check("max_switch_p99_ms", pname, sw_lat["p99"], f"<= {thr}", float(sw_lat["p99"]) <= thr, "P1")

                # Per-phase fail-closed: any phase-level required metric (or expected fb_perf/jank_bench/
                # telemetry metric on this active phase) that was missing fails on this phase!
                expects_fb = bool(ex.get("fb_perf_expected")) or (ptype in ("interactive_loop", "soak_loop", "jank_bench", "media_play"))
                expects_jb = (ptype == "jank_bench")
                tick_metric_keys = {"min_perf_mhz_mean", "min_prime_mhz_mean"}
                for req_k in phase_metric_keys:
                    if req_k in phase_seen:
                        continue
                    if ph_slo.get(req_k) is not None:
                        check(req_k, pname, "MISSING", f"required ({ph_slo[req_k]})", False, "P0")
                    elif p_slo.get(req_k) is not None:
                        if (
                            (req_k in fb_metric_keys and expects_fb)
                            or (req_k in jb_metric_keys and expects_jb)
                            or (req_k in tick_metric_keys and (expects_fb or expects_jb))
                        ):
                            check(req_k, pname, "MISSING", f"required ({p_slo[req_k]})", False, "P0")

            tmax = (p.get("tsens_max_c") or {}).get("max")
            if "max_tsens_c" in p_slo and tmax is not None:
                seen_metrics.add("max_tsens_c")
                thr = float(p_slo["max_tsens_c"])
                check("max_tsens_c", pname, tmax, f"<= {thr}", tmax <= thr, "P1")
            sw_max = (p.get("swapins_per_s") or {}).get("max")
            if "max_swapins_per_s" in p_slo and sw_max is not None:
                seen_metrics.add("max_swapins_per_s")
                thr = float(p_slo["max_swapins_per_s"])
                check("max_swapins_per_s", pname, sw_max, f"<= {thr}", sw_max <= thr, "P1")
            mf_min = (p.get("mem_free_pct") or {}).get("min")
            if "min_mem_free_pct" in p_slo and mf_min is not None:
                seen_metrics.add("min_mem_free_pct")
                thr = float(p_slo["min_mem_free_pct"])
                check("min_mem_free_pct", pname, mf_min, f">= {thr}%", mf_min >= thr, "P1")
            elif mf_min is None and ph_slo.get("min_mem_free_pct") is not None:
                check("min_mem_free_pct", pname, "MISSING", f"required ({ph_slo['min_mem_free_pct']})", False, "P0")

        # Soak trend gates
        if soak:
            if "max_wired_slope_mb_per_min" in slo and soak.get("wired_mb_slope_per_min") is not None:
                seen_metrics.add("max_wired_slope_mb_per_min")
                thr = float(slo["max_wired_slope_mb_per_min"])
                val = float(soak["wired_mb_slope_per_min"])
                check("wired_mb_slope_per_min", "soak", val, f"<= {thr}", val <= thr, "P1")
            if "max_windowserver_slope_mb_per_min" in slo and soak.get("windowserver_rss_slope_per_min") is not None:
                seen_metrics.add("max_windowserver_slope_mb_per_min")
                thr = float(slo["max_windowserver_slope_mb_per_min"])
                val = float(soak["windowserver_rss_slope_per_min"])
                check("windowserver_rss_slope_per_min", "soak", val, f"<= {thr}", val <= thr, "P1")
            if "max_perf_degradation_pct" in slo and soak.get("perf_mhz_degradation_pct") is not None:
                seen_metrics.add("max_perf_degradation_pct")
                thr = float(slo["max_perf_degradation_pct"])
                val = float(soak["perf_mhz_degradation_pct"])
                check("perf_mhz_degradation_pct", "soak", val, f"<= {thr}%", val <= thr, "P1")

        # Fail closed: any declared scenario-level metric gate that had zero observations fails!
        required_metric_keys = (
            "min_fps",
            "min_active_fps",
            "min_native_fps",
            "max_native_p99_ms",
            "min_distinct_fps",
            "max_p95_ms",
            "max_p99_ms",
            "max_dt_max_ms",
            "max_jank12_pct",
            "max_jank16_pct",
            "max_jank33_pct",
            "max_in2photon_p95_ms",
            "max_touch_to_first_flip_ms",
            "max_drop",
            "min_perf_mhz_mean",
            "min_prime_mhz_mean",
            "max_switch_p50_ms",
            "max_switch_p95_ms",
            "max_switch_p99_ms",
            "max_tsens_c",
            "max_swapins_per_s",
            "min_mem_free_pct",
            "max_wired_slope_mb_per_min",
            "max_windowserver_slope_mb_per_min",
            "max_perf_degradation_pct",
        )
        for req_k in required_metric_keys:
            if slo.get(req_k) is not None and req_k not in seen_metrics:
                check(req_k, "overall", "MISSING", f"required ({slo[req_k]})", False, "P0")

    failed = [c for c in checks if not c["passed"]]
    return {
        "enabled": has_slo or bool(checks),
        "passed": len(failed) == 0,
        "failed_count": len(failed),
        "total_checks": len(checks),
        "checks": checks,
    }


def extract_preconditions(report: dict[str, Any]) -> dict[str, Any]:
    """Return normalized precondition snapshot (with backward-compatible fallback)."""
    meta = report.get("meta") or {}
    inv = meta.get("invariants") or {}
    pre = dict(meta.get("preconditions") or {})
    gpu_s = inv.get("gpu_start") or {}
    gpu_ifpc_s = inv.get("gpu_ifpc_start") or {}
    tg_s = inv.get("thermal_gov_start") or {}
    if "gpu_dcvs" not in pre and "dcvs" in gpu_s:
        pre["gpu_dcvs"] = int(gpu_s["dcvs"])
    if "gpu_ifpc" not in pre and "ifpc" in gpu_s:
        pre["gpu_ifpc"] = int(gpu_s["ifpc"])
    if "gpu_ifpc_mode" not in pre and gpu_ifpc_s.get("mode"):
        pre["gpu_ifpc_mode"] = str(gpu_ifpc_s["mode"])
    if "gpu_idle_util" not in pre and inv.get("gpu_idle_util_start") is not None:
        pre["gpu_idle_util"] = int(inv["gpu_idle_util_start"])
    if "agx_rtnc" not in pre and inv.get("agx_rtnc_start") is not None:
        pre["agx_rtnc"] = int(inv["agx_rtnc_start"])
    if "opd2515_fb_idle_fps" not in pre and inv.get("fb_idle_fps_start") is not None:
        pre["opd2515_fb_idle_fps"] = int(inv["fb_idle_fps_start"])
    if "colorspace" not in pre and meta.get("colorspace"):
        pre["colorspace"] = str(meta["colorspace"])
    if "thermal_gov" not in pre and "gov" in tg_s:
        pre["thermal_gov"] = int(tg_s["gov"])
    if "start_shell_c" not in pre and tg_s.get("shell_c") is not None:
        pre["start_shell_c"] = float(tg_s["shell_c"])
    if "sample_on_spike" not in pre and "sample_on_spike" in meta:
        pre["sample_on_spike"] = bool(meta["sample_on_spike"])
    if "interval_s" not in pre and "interval_s" in meta:
        pre["interval_s"] = meta["interval_s"]
    if "with_serial" not in pre and "with_serial" in meta:
        pre["with_serial"] = bool(meta["with_serial"])
    return pre


def diff_runs(
    base: dict[str, Any],
    curr: dict[str, Any],
    *,
    allow_diff_keys: set[str] | None = None,
) -> dict[str, Any]:
    """Compare two `report.json` dicts phase-by-phase with precondition contamination checks."""
    base_meta = base.get("meta") or {}
    curr_meta = curr.get("meta") or {}
    base_pre = extract_preconditions(base)
    curr_pre = extract_preconditions(curr)
    allowed = allow_diff_keys or set()

    warnings: list[dict[str, str]] = []
    critical_keys = (
        "gpu_dcvs",
        "gpu_ifpc",
        "gpu_ifpc_mode",
        "gpu_idle_util",
        "agx_rtnc",
        "opd2515_fb_idle_fps",
        "colorspace",
        "freq_gov",
        "thermal_gov",
        "power_mode",
        "thermal_profile",
        "amp_busy",
        "opd_dispidle",
        "opd_quiet",
        "opd_tuned_active",
        "ddr_auto",
        "ddr_kbps",
        "idle_mode",
        "power_source",
        "lightweight",
        "sample_on_spike",
        "chg_susp",
    )
    for k in critical_keys:
        if k in allowed:
            continue
        if k in base_pre and k in curr_pre and base_pre[k] is not None and curr_pre[k] is not None:
            if base_pre[k] != curr_pre[k]:
                warnings.append(
                    {
                        "code": "PRECONDITION_MISMATCH",
                        "severity": "ERROR",
                        "key": k,
                        "message": f"关键前置状态 `{k}` 不一致: Baseline={base_pre[k]} vs Current={curr_pre[k]}（不可直接归因对比）",
                    }
                )
    # Thermal start & background noise parity checks
    if "start_shell_c" not in allowed and base_pre.get("start_shell_c") is not None and curr_pre.get("start_shell_c") is not None:
        shell_diff = abs(float(base_pre["start_shell_c"]) - float(curr_pre["start_shell_c"]))
        if shell_diff >= 4.0:
            warnings.append(
                {
                    "code": "THERMAL_START_SKEW",
                    "severity": "ERROR",
                    "key": "start_shell_c",
                    "message": (
                        f"起始壳温差异过大 ({shell_diff:.1f}°C ≥ 4.0°C): "
                        f"Baseline={base_pre['start_shell_c']}°C vs Current={curr_pre['start_shell_c']}°C（热余温污染，请加 `--wait-cool`）"
                    ),
                }
            )
        elif shell_diff >= 2.0:
            warnings.append(
                {
                    "code": "THERMAL_START_SKEW",
                    "severity": "WARN",
                    "key": "start_shell_c",
                    "message": (
                        f"起始壳温存在偏移 ({shell_diff:.1f}°C): "
                        f"Baseline={base_pre['start_shell_c']}°C vs Current={curr_pre['start_shell_c']}°C"
                    ),
                }
            )
    if "bg_noise_detected" not in allowed and base_pre.get("bg_noise_detected") is not None and curr_pre.get("bg_noise_detected") is not None:
        if bool(base_pre["bg_noise_detected"]) != bool(curr_pre["bg_noise_detected"]):
            warnings.append(
                {
                    "code": "BG_NOISE_MISMATCH",
                    "severity": "ERROR",
                    "key": "bg_noise_detected",
                    "message": (
                        f"系统后台噪声状态不一致: Baseline={base_pre['bg_noise_detected']} vs Current={curr_pre['bg_noise_detected']}（单侧存在索引/分析后台干扰）"
                    ),
                }
            )
    for label, s_meta, s_pre in (("Baseline", base_meta, base_pre), ("Current", curr_meta, curr_pre)):
        b_iso = s_meta.get("battery_isolation") or {}
        b_susp = s_meta.get("batt_suspend") or {}
        if b_iso.get("total_ticks", 0) > 0:
            expect_pure = bool(b_susp.get("requested")) or s_pre.get("chg_susp") == 1 or bool(b_iso.get("mixed_chg_susp"))
            if expect_pure and not b_iso.get("all_pure_battery"):
                warnings.append(
                    {
                        "code": "BATTERY_ISOLATION_BROKEN",
                        "severity": "ERROR",
                        "key": "chg_susp",
                        "message": (
                            f"{label} 纯电池隔离校验失败: pure={b_iso.get('pure_battery_ticks')}/{b_iso.get('total_ticks')} "
                            f"(chg_susp={b_iso.get('chg_susp_ticks')}/{b_iso.get('total_ticks')}, "
                            f"max_usb_in_mw={b_iso.get('max_usb_in_mw')} mW，存在 USB 供电混入)"
                        ),
                    }
                )
    minor_keys = ("interval_s", "usb_online", "with_serial")
    for k in minor_keys:
        if k in base_pre and k in curr_pre and base_pre[k] is not None and curr_pre[k] is not None:
            if base_pre[k] != curr_pre[k]:
                warnings.append(
                    {
                        "code": "PRECONDITION_DRIFT",
                        "severity": "WARN",
                        "key": k,
                        "message": f"采样条件 `{k}` 不一致: Baseline={base_pre[k]} vs Current={curr_pre[k]}",
                    }
                )
    if base_pre.get("bl_pct") is not None and curr_pre.get("bl_pct") is not None:
        if abs(float(base_pre["bl_pct"]) - float(curr_pre["bl_pct"])) >= 10.0:
            warnings.append(
                {
                    "code": "PRECONDITION_DRIFT",
                    "severity": "WARN",
                    "key": "bl_pct",
                    "message": f"背光亮度差异 ≥10%: Baseline={base_pre['bl_pct']}% vs Current={curr_pre['bl_pct']}%",
                }
            )
    if base_meta.get("build_info") and curr_meta.get("build_info") and base_meta["build_info"] != curr_meta["build_info"]:
        warnings.append(
            {
                "code": "BUILD_MISMATCH",
                "severity": "WARN",
                "key": "build_info",
                "message": "内核构建版本不同（若为修复前后 A/B 对比属正常，请确认仅改动目标变量）",
            }
        )

    base_phases = {p["name"]: p for p in base.get("phases") or []}
    curr_phases = {p["name"]: p for p in curr.get("phases") or []}
    all_names = list(dict.fromkeys(list(base_phases.keys()) + list(curr_phases.keys())))

    def _d(a: float | None, b: float | None) -> float | None:
        if a is None or b is None:
            return None
        return round(b - a, 2)

    def _g(d: dict[str, Any], path: tuple[str, ...]) -> float | None:
        cur: Any = d
        for k in path:
            if not isinstance(cur, dict):
                return None
            cur = cur.get(k)
        return float(cur) if cur is not None else None

    phase_diffs = []
    for name in all_names:
        bp = base_phases.get(name, {})
        cp = curr_phases.get(name, {})
        bdur = float(bp.get("duration_s") or 0.0)
        cdur = float(cp.get("duration_s") or 0.0)
        if name in base_phases and name in curr_phases and bdur >= 4.0 and cdur >= 4.0:
            ratio = max(bdur, cdur) / min(bdur, cdur)
            if ratio >= 1.8:
                warnings.append(
                    {
                        "code": "DURATION_SKEW",
                        "severity": "WARN",
                        "key": name,
                        "message": f"阶段 `{name}` 时长差异过大: {bdur:.1f}s vs {cdur:.1f}s ({ratio:.1f}×)，均值可能受空载尾期稀释",
                    }
                )
        b_fl = bp.get("fluency") or summarize_fb_perf((bp.get("extra") or {}).get("fb_perf"))
        c_fl = cp.get("fluency") or summarize_fb_perf((cp.get("extra") or {}).get("fb_perf"))
        metrics = {
            "fb_fps": (_g(b_fl, ("fps",)), _g(c_fl, ("fps",))),
            "fb_active_fps": (_g(b_fl, ("active_fps",)), _g(c_fl, ("active_fps",))),
            "fb_distinct_fps": (_g(b_fl, ("distinct_fps",)), _g(c_fl, ("distinct_fps",))),
            "fb_p50_ms": (_g(b_fl, ("frame_p50_ms",)), _g(c_fl, ("frame_p50_ms",))),
            "fb_p95_ms": (_g(b_fl, ("frame_p95_ms",)), _g(c_fl, ("frame_p95_ms",))),
            "fb_p99_ms": (_g(b_fl, ("fps_p99_ms",)), _g(c_fl, ("fps_p99_ms",))),
            "fb_dt_max_ms": (_g(b_fl, ("dt_max_ms",)), _g(c_fl, ("dt_max_ms",))),
            "fb_p99_equiv_fps": (_g(b_fl, ("p99_equiv_fps",)), _g(c_fl, ("p99_equiv_fps",))),
            "fb_jank12_pct": (_g(b_fl, ("jank12_pct",)), _g(c_fl, ("jank12_pct",))),
            "fb_jank16_pct": (_g(b_fl, ("jank16_pct",)), _g(c_fl, ("jank16_pct",))),
            "fb_jank33_pct": (_g(b_fl, ("jank33_pct",)), _g(c_fl, ("jank33_pct",))),
            "fb_in2p50_ms": (_g(b_fl, ("in2photon_p50_ms",)), _g(c_fl, ("in2photon_p50_ms",))),
            "fb_in2p95_ms": (_g(b_fl, ("in2photon_p95_ms",)), _g(c_fl, ("in2photon_p95_ms",))),
            "fb_fence_max_us": (_g(b_fl, ("fence_max_us",)), _g(c_fl, ("fence_max_us",))),
            "fb_latch_max_us": (_g(b_fl, ("latch_max_us",)), _g(c_fl, ("latch_max_us",))),
            "fb_drop": (_g(b_fl, ("drop",)), _g(c_fl, ("drop",))),
            "native_avg_fps": (_g(bp, ("jank_bench", "avg_fps")), _g(cp, ("jank_bench", "avg_fps"))),
            "native_p99_ms": (_g(bp, ("jank_bench", "p99_ms")), _g(cp, ("jank_bench", "p99_ms"))),
            "switch_p50_ms": (_g(bp, ("switch_latency_ms", "p50")), _g(cp, ("switch_latency_ms", "p50"))),
            "switch_p95_ms": (_g(bp, ("switch_latency_ms", "p95")), _g(cp, ("switch_latency_ms", "p95"))),
            "switch_p99_ms": (_g(bp, ("switch_latency_ms", "p99")), _g(cp, ("switch_latency_ms", "p99"))),
            "ui_hangs": (_g(bp, ("ui_hangs",)), _g(cp, ("ui_hangs",))),
            "cpu_perf_mhz_mean": (_g(bp, ("cpu_perf_mhz", "mean")), _g(cp, ("cpu_perf_mhz", "mean"))),
            "cpu_prime_mhz_mean": (_g(bp, ("cpu_prime_mhz", "mean")), _g(cp, ("cpu_prime_mhz", "mean"))),
            "gpu_mhz_mean": (_g(bp, ("gpu_mhz", "mean")), _g(cp, ("gpu_mhz", "mean"))),
            "ddr_mb_s_mean": (_g(bp, ("ddr_mb_s", "mean")), _g(cp, ("ddr_mb_s", "mean"))),
            "tsens_max_c": (_g(bp, ("tsens_max_c", "max")), _g(cp, ("tsens_max_c", "max"))),
            "tsens_mean_c": (_g(bp, ("tsens_max_c", "mean")), _g(cp, ("tsens_max_c", "mean"))),
            "slope_c_per_min": (_g(bp, ("tsens_slope_c_per_min",)), _g(cp, ("tsens_slope_c_per_min",))),
            "est_total_mw_mean": (_g(bp, ("est_total_mw", "mean")), _g(cp, ("est_total_mw", "mean"))),
            "kernel_task_cpu_mean": (_g(bp, ("kernel_task_cpu_pct", "mean")), _g(cp, ("kernel_task_cpu_pct", "mean"))),
            "gpu_busy_mean": (_g(bp, ("gpu_busy_pct", "mean")), _g(cp, ("gpu_busy_pct", "mean"))),
            "c4_pct_mean": (_g(bp, ("c4_pct", "mean")), _g(cp, ("c4_pct", "mean"))),
            "mem_free_pct_min": (_g(bp, ("mem_free_pct", "min")), _g(cp, ("mem_free_pct", "min"))),
            "mem_wired_mb_max": (_g(bp, ("mem_wired_mb", "max")), _g(cp, ("mem_wired_mb", "max"))),
            "swapins_per_s_max": (_g(bp, ("swapins_per_s", "max")), _g(cp, ("swapins_per_s", "max"))),
            "pageins_per_s_max": (_g(bp, ("pageins_per_s", "max")), _g(cp, ("pageins_per_s", "max"))),
            "launch_first_frame_ms": (_g(bp, ("extra", "launch", "first_frame_ms")), _g(cp, ("extra", "launch", "first_frame_ms"))),
            "launch_settle_ms": (_g(bp, ("extra", "launch", "settle_ms")), _g(cp, ("extra", "launch", "settle_ms"))),
        }
        phase_diffs.append(
            {
                "phase": name,
                "in_base": name in base_phases,
                "in_curr": name in curr_phases,
                "duration_s": {"base": bdur if name in base_phases else None, "curr": cdur if name in curr_phases else None},
                "metrics": {
                    k: {"base": bv, "curr": cv, "delta": _d(bv, cv)}
                    for k, (bv, cv) in metrics.items()
                    if bv is not None or cv is not None
                },
            }
        )
    comparable = not any(w["severity"] == "ERROR" for w in warnings)
    return {
        "base_tag": base_meta.get("tag"),
        "curr_tag": curr_meta.get("tag"),
        "base_build": base_meta.get("build_info"),
        "curr_build": curr_meta.get("build_info"),
        "comparable": comparable,
        "preconditions": {"base": base_pre, "curr": curr_pre},
        "warnings": warnings,
        "phases": phase_diffs,
    }


# ---------------------------------------------------------------------------
# Kernel thread profiling (`taskinfo --threads 0` + `spindump` + `atos`)
# ---------------------------------------------------------------------------

_TI_TID_RE = re.compile(r"thread ID:\s+(0x[0-9a-fA-F]+)\s*/\s*(\d+)")
_TI_NAME_RE = re.compile(r'thread name:\s+"(.*)"')
_TI_TIME_RE = re.compile(r"user/system time:\s+([0-9.]+)\s+s\s*/\s*([0-9.]+)\s+s")
_SD_KERNEL_IMG_RE = re.compile(
    r"\*(0x[0-9a-fA-F]+)\s*-\s*0x[0-9a-fA-F]+\s+__kernel__.*?<([0-9A-Fa-f\-]+)>\s*__TEXT_EXEC"
)
_SD_THREAD_RE = re.compile(
    r"^\s*Thread\s+(0x[0-9a-fA-F]+)\b.*?(?:(\d+)\s+samples)?(?:.*?cpu time\s+<?([0-9.]+)s)?"
)
_SD_FRAME_RE = re.compile(r"^\s*\*?(\d+)\s+.*?\(__kernel__\s*\+\s*(\d+)\)(?:.*?\((running|runnable)\))?")


def parse_taskinfo_threads(text: str) -> dict[str, dict[str, Any]]:
    """Parse `taskinfo --threads 0` output into `{tid_hex: {tid, name, time_s, is_idle}}`."""
    out: dict[str, dict[str, Any]] = {}
    tid: str | None = None
    name = "<unnamed>"
    for ln in text.splitlines():
        mt = _TI_TID_RE.search(ln)
        if mt:
            tid = mt.group(1).lower()
            name = "<unnamed>"
            continue
        if tid is None:
            continue
        mn = _TI_NAME_RE.search(ln)
        if mn:
            name = mn.group(1) or "<unnamed>"
            continue
        mu = _TI_TIME_RE.search(ln)
        if mu and "current threads" not in ln and "terminated threads" not in ln:
            t_s = float(mu.group(1)) + float(mu.group(2))
            out[tid] = {
                "tid": tid,
                "name": name,
                "time_s": round(t_s, 4),
                "is_idle": name.startswith("idle #"),
            }
            tid = None
    return out


def compute_kernel_thread_deltas(
    before: dict[str, dict[str, Any]],
    after: dict[str, dict[str, Any]],
    elapsed_s: float,
    top_n: int = 12,
) -> dict[str, Any]:
    """Compute per-thread delta CPU & cumulative shares (excluding `idle #N` threads)."""
    span = max(0.1, float(elapsed_s))
    rows: list[dict[str, Any]] = []
    tot_delta = 0.0
    tot_cum = 0.0
    idle_count = 0
    for tid, cur in after.items():
        if cur.get("is_idle"):
            idle_count += 1
            continue
        prev_t = before.get(tid, cur)["time_s"]
        d = max(0.0, cur["time_s"] - prev_t)
        tot_delta += d
        tot_cum += cur["time_s"]
        rows.append(
            {
                "tid": tid,
                "name": cur["name"],
                "delta_s": round(d, 4),
                "cpu_pct": round((d / span) * 100.0, 2),
                "cum_s": round(cur["time_s"], 2),
            }
        )
    for r in rows:
        r["share_of_delta_pct"] = round((r["delta_s"] / tot_delta) * 100.0, 1) if tot_delta > 0 else 0.0
        r["share_of_cum_pct"] = round((r["cum_s"] / tot_cum) * 100.0, 1) if tot_cum > 0 else 0.0

    rows.sort(key=lambda r: (r["delta_s"], r["cum_s"]), reverse=True)
    top_rows = rows[: max(1, top_n)]
    top5_delta = round(sum(r["share_of_delta_pct"] for r in top_rows[:5]), 1)
    topn_delta = round(sum(r["share_of_delta_pct"] for r in top_rows), 1)
    topn_cum = round(sum(r["share_of_cum_pct"] for r in top_rows), 1)
    return {
        "elapsed_s": span,
        "total_threads": len(after),
        "idle_threads": idle_count,
        "non_idle_threads": len(rows),
        "total_non_idle_delta_s": round(tot_delta, 3),
        "total_non_idle_cpu_pct": round((tot_delta / span) * 100.0, 2),
        "total_non_idle_cum_s": round(tot_cum, 2),
        "top5_closure_delta_pct": min(100.0, top5_delta),
        "topn_closure_delta_pct": min(100.0, topn_delta),
        "topn_closure_cum_pct": min(100.0, topn_cum),
        "closed_80pct": topn_delta >= 80.0 or (tot_delta == 0 and topn_cum >= 80.0),
        "threads": top_rows,
    }


def parse_spindump_kernel(
    text: str,
    target_tids: set[str] | None = None,
    max_frames: int = 8,
) -> dict[str, Any]:
    """Extract `__kernel__` `__TEXT_EXEC` base/UUID and hottest kernel offsets per thread."""
    uuid = ""
    text_exec_slid: int | None = None
    mi = _SD_KERNEL_IMG_RE.search(text)
    if mi:
        text_exec_slid = int(mi.group(1), 16)
        uuid = mi.group(2).upper()

    want = {t.lower() for t in target_tids} if target_tids else None
    threads: dict[str, dict[str, Any]] = {}
    cur_tid: str | None = None
    for ln in text.splitlines():
        if not ln.strip():
            cur_tid = None
            continue
        if ln.startswith("Binary Images:"):
            break
        mt = _SD_THREAD_RE.match(ln)
        if mt and "Thread " in ln:
            tid = mt.group(1).lower()
            if want is not None and tid not in want:
                cur_tid = None
                continue
            cur_tid = tid
            threads[tid] = {
                "tid": tid,
                "samples": int(mt.group(2)) if mt.group(2) else 0,
                "cpu_time_s": float(mt.group(3)) if mt.group(3) else None,
                "frames": [],
                "_running": {},
                "_all": {},
            }
            continue
        if cur_tid is not None:
            mf = _SD_FRAME_RE.match(ln)
            if mf:
                cnt = int(mf.group(1))
                off = int(mf.group(2))
                state = (mf.group(3) or "").strip("()")
                entry = threads[cur_tid]
                if state == "running":
                    entry["_running"][off] = entry["_running"].get(off, 0) + cnt
                entry["_all"][off] = max(entry["_all"].get(off, 0), cnt)

    for entry in threads.values():
        chosen: list[dict[str, Any]] = []
        seen_offs: set[int] = set()
        for off, cnt in sorted(entry["_running"].items(), key=lambda kv: kv[1], reverse=True):
            chosen.append({"offset": off, "samples": cnt, "state": "running"})
            seen_offs.add(off)
            if len(chosen) >= max_frames:
                break
        if len(chosen) < max_frames:
            for off, cnt in sorted(entry["_all"].items(), key=lambda kv: kv[1], reverse=True):
                if off in seen_offs:
                    continue
                chosen.append({"offset": off, "samples": cnt, "state": "stack"})
                seen_offs.add(off)
                if len(chosen) >= max_frames:
                    break
        entry["frames"] = chosen
        del entry["_running"]
        del entry["_all"]

    return {"uuid": uuid, "text_exec_slid": text_exec_slid, "threads": threads}


def load_scenario(path: Path, variables: dict[str, str] | None = None) -> dict[str, Any]:
    raw_text = path.read_text(encoding="utf-8")
    data = json.loads(raw_text)
    defaults = data.get("vars") or {}
    merged = {str(k): str(v) for k, v in defaults.items()}
    if variables:
        merged.update(variables)

    def _coerce_scalar(raw: str) -> Any:
        s = raw.strip()
        if s.lower() == "true":
            return True
        if s.lower() == "false":
            return False
        if re.fullmatch(r"-?\d+", s):
            return int(s)
        if re.fullmatch(r"-?\d+\.\d+", s):
            return float(s)
        return raw

    def _subst(obj: Any) -> Any:
        if isinstance(obj, str):
            exact = re.fullmatch(r"\{\{([a-zA-Z0-9_]+)\}\}", obj)
            if exact:
                key = exact.group(1)
                if key not in merged:
                    raise ValueError(f"Unresolved template variable '{{{{{key}}}}}' in {path}")
                return _coerce_scalar(merged[key])
            for k, v in merged.items():
                obj = obj.replace(f"{{{{{k}}}}}", v)
            rem = re.findall(r"\{\{[^}]+\}\}", obj)
            if rem:
                raise ValueError(f"Unresolved template variable(s) {rem} in {path}")
            return obj
        if isinstance(obj, list):
            return [_subst(x) for x in obj]
        if isinstance(obj, dict):
            return {k: _subst(v) for k, v in obj.items()}
        return obj

    resolved = _subst(data)
    if "phases" not in resolved or not isinstance(resolved["phases"], list):
        raise ValueError(f"Scenario {path} missing 'phases' list")
    return resolved


def parse_assertions_summary(text: str) -> dict[str, Any]:
    out: dict[str, Any] = {"caffeinate": False, "caffeinate_pid": None, "coreaudiod_prevent": None, "owners": []}
    for line in text.splitlines():
        mc = re.search(r"pid\s+(\d+)\(caffeinate\)", line)
        if mc:
            out["caffeinate"] = True
            out["caffeinate_pid"] = int(mc.group(1))
        ma = re.search(r"pid\s+(\d+)\(coreaudiod\).*PreventUserIdleSystemSleep", line)
        if ma:
            out["coreaudiod_prevent"] = line.strip()
        mo = re.search(r"pid\s+(\d+)\(([^)]+)\).*?(Prevent\w+|NoIdleSleepAssertion)", line)
        if mo:
            entry = f"{mo.group(2)}({mo.group(1)}):{mo.group(3)}"
            if entry not in out["owners"]:
                out["owners"].append(entry)
    return out


# ---------------------------------------------------------------------------
# Spike detector (used live during run/watch)
# ---------------------------------------------------------------------------


@dataclass
class SpikeConfig:
    temp_warn_c: float = 72.0
    temp_ramp_c: float = 8.0
    temp_ramp_window_s: float = 20.0
    pressure_warn: int = 2
    gpu_busy_warn_pct: float = 65.0
    kernel_cpu_warn_pct: float = 80.0
    app_cpu_warn_pct: float = 150.0
    mem_free_warn_pct: float = 15.0
    sustained_ticks: int = 3
    cooldown_s: float = 30.0


@dataclass
class SpikeDetector:
    cfg: SpikeConfig = field(default_factory=SpikeConfig)
    last_trigger_ts: float = 0.0
    _gpu_streak: int = 0
    _kt_streak: int = 0
    _app_streak: int = 0
    _temp_hist: list[tuple[float, float]] = field(default_factory=list)
    _base_smmu_err: int | None = None

    def check(self, tick: dict[str, Any]) -> str | None:
        ts = float(tick["host_ts"])
        if self._base_smmu_err is None:
            self._base_smmu_err = int(tick.get("smmu_err") or 0)
        reasons: list[str] = []

        smmu = int(tick.get("smmu_err") or 0)
        if smmu > self._base_smmu_err:
            reasons.append(f"smmu_err {self._base_smmu_err}->{smmu}")

        tmax = (tick.get("thermal") or {}).get("max_c")
        if tmax is not None:
            tf = float(tmax)
            if tf >= self.cfg.temp_warn_c:
                reasons.append(f"tsens_max_c={tf:.1f}>={self.cfg.temp_warn_c}")
            self._temp_hist.append((ts, tf))
            cutoff = ts - self.cfg.temp_ramp_window_s
            self._temp_hist = [(t, v) for (t, v) in self._temp_hist if t >= cutoff]
            if len(self._temp_hist) >= 2:
                delta = tf - self._temp_hist[0][1]
                if delta >= self.cfg.temp_ramp_c:
                    reasons.append(f"temp_ramp=+{delta:.1f}C/{ts - self._temp_hist[0][0]:.0f}s")

        press = int((tick.get("cpu") or {}).get("pressure") or 0)
        if press >= self.cfg.pressure_warn:
            reasons.append(f"thermal_pressure={press}")

        gbusy = float((tick.get("gpu") or {}).get("busy_pct") or 0)
        self._gpu_streak = self._gpu_streak + 1 if gbusy >= self.cfg.gpu_busy_warn_pct else 0
        if self._gpu_streak >= self.cfg.sustained_ticks:
            reasons.append(f"gpu_busy={gbusy:.0f}%x{self._gpu_streak}")

        kt = float(((tick.get("kernel_task") or {}).get("cpu_pct")) or 0)
        self._kt_streak = self._kt_streak + 1 if kt >= self.cfg.kernel_cpu_warn_pct else 0
        if self._kt_streak >= self.cfg.sustained_ticks:
            reasons.append(f"kernel_task={kt:.0f}%x{self._kt_streak}")

        hot_app = None
        for g in tick.get("app_trees") or []:
            if g["app"] not in ("top", "ps", "sh") and g["cpu_pct"] >= self.cfg.app_cpu_warn_pct:
                hot_app = g
                break
        self._app_streak = self._app_streak + 1 if hot_app is not None else 0
        if self._app_streak >= self.cfg.sustained_ticks and hot_app is not None:
            reasons.append(f"app_{hot_app['app']}={hot_app['cpu_pct']:.0f}%x{self._app_streak}")

        mf = tick.get("mem_free_pct")
        if mf is not None and float(mf) <= self.cfg.mem_free_warn_pct:
            reasons.append(f"mem_free={mf}%<={self.cfg.mem_free_warn_pct}%")

        if reasons and (ts - self.last_trigger_ts) >= self.cfg.cooldown_s:
            self.last_trigger_ts = ts
            return "; ".join(reasons)
        return None


# ---------------------------------------------------------------------------
# ABBA interleaved statistical aggregation & watch-to-scenario distillation
# ---------------------------------------------------------------------------

_ABBA_METRIC_PATHS: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("fb_fps", ("fluency", "fps")),
    ("fb_active_fps", ("fluency", "active_fps")),
    ("fb_distinct_fps", ("fluency", "distinct_fps")),
    ("fb_p95_ms", ("fluency", "frame_p95_ms")),
    ("fb_p99_ms", ("fluency", "fps_p99_ms")),
    ("fb_dt_max_ms", ("fluency", "dt_max_ms")),
    ("fb_p99_equiv_fps", ("fluency", "p99_equiv_fps")),
    ("fb_jank12_pct", ("fluency", "jank12_pct")),
    ("fb_jank16_pct", ("fluency", "jank16_pct")),
    ("fb_jank33_pct", ("fluency", "jank33_pct")),
    ("fb_in2p50_ms", ("fluency", "in2photon_p50_ms")),
    ("fb_in2p95_ms", ("fluency", "in2photon_p95_ms")),
    ("fb_drop", ("fluency", "drop")),
    ("native_avg_fps", ("jank_bench", "avg_fps")),
    ("native_p99_ms", ("jank_bench", "p99_ms")),
    ("switch_p50_ms", ("switch_latency_ms", "p50")),
    ("switch_p95_ms", ("switch_latency_ms", "p95")),
    ("switch_p99_ms", ("switch_latency_ms", "p99")),
    ("ui_hangs", ("ui_hangs",)),
    ("cpu_perf_mhz_mean", ("cpu_perf_mhz", "mean")),
    ("cpu_prime_mhz_mean", ("cpu_prime_mhz", "mean")),
    ("gpu_mhz_mean", ("gpu_mhz", "mean")),
    ("ddr_mb_s_mean", ("ddr_mb_s", "mean")),
    ("tsens_max_c", ("tsens_max_c", "max")),
    ("est_total_mw_mean", ("est_total_mw", "mean")),
    ("swapins_per_s_max", ("swapins_per_s", "max")),
    ("mem_free_pct_min", ("mem_free_pct", "min")),
)


def _extract_phase_metric(phase: dict[str, Any], path: tuple[str, ...]) -> float | None:
    if path[0] == "fluency" and "fluency" not in phase:
        fb = (phase.get("extra") or {}).get("fb_perf")
        if fb:
            phase = dict(phase)
            phase["fluency"] = summarize_fb_perf(fb)
    cur: Any = phase
    for k in path:
        if not isinstance(cur, dict):
            return None
        cur = cur.get(k)
    return float(cur) if cur is not None else None


def aggregate_abba_runs(
    runs: list[dict[str, Any]],
    *,
    a_name: str = "A",
    b_name: str = "B",
    allow_diff_keys: set[str] | None = None,
) -> dict[str, Any]:
    """Aggregate interleaved ABBA runs (`A1, B1, B2, A2, ...`) into median/spread deltas.

    Each item in `runs` must have `{"variant": "A"|"B", "tag": str, "report": dict}`.
    Uses `diff_runs(..., allow_diff_keys=...)` against the first run to detect accidental
    precondition contamination or thermal drift between the first and second halves.
    """
    a_runs = [r for r in runs if r.get("variant") == "A"]
    b_runs = [r for r in runs if r.get("variant") == "B"]
    allowed = set(allow_diff_keys or ())

    warnings: list[dict[str, Any]] = []
    if len(a_runs) < 1 or len(b_runs) < 1:
        warnings.append(
            {
                "severity": "ERROR",
                "code": "ABBA_INCOMPLETE",
                "message": f"需要至少各 1 轮 A/B 样本（当前 A={len(a_runs)}, B={len(b_runs)}）",
            }
        )

    # Check cross-run precondition parity across all pairs (allowing intentional diff keys)
    if len(runs) >= 2:
        seen_err: set[tuple[str, str, str]] = set()
        for i in range(len(runs)):
            for j in range(i + 1, len(runs)):
                d = diff_runs(runs[i]["report"], runs[j]["report"], allow_diff_keys=allowed)
                for w in d.get("warnings") or []:
                    if w["severity"] == "ERROR":
                        sig = (str(w.get("code")), str(w.get("key")), str(runs[j].get("tag")))
                        if sig in seen_err:
                            continue
                        seen_err.add(sig)
                        warnings.append(
                            {
                                "severity": "ERROR",
                                "code": w["code"],
                                "run": f"#{j + 1}:{runs[j].get('tag')}",
                                "key": w.get("key"),
                                "message": f"Run #{i + 1} vs #{j + 1} ({runs[j].get('tag')}): {w['message']}",
                            }
                        )
    # Also verify within-variant parity WITH allow_diff_keys=empty (e.g. B1 vs B2 must keep same varied knob!)
    for v_lbl, v_group in (("A", a_runs), ("B", b_runs)):
        for j in range(1, len(v_group)):
            d_in = diff_runs(v_group[0]["report"], v_group[j]["report"], allow_diff_keys=set())
            for w in d_in.get("warnings") or []:
                if w["severity"] == "ERROR":
                    warnings.append(
                        {
                            "severity": "ERROR",
                            "code": "ABBA_WITHIN_VARIANT_MISMATCH",
                            "run": f"{v_lbl}:{v_group[j].get('tag')}",
                            "key": w.get("key"),
                            "message": f"组内一致性失败 ({v_lbl}: {v_group[0].get('tag')} vs {v_group[j].get('tag')}): {w['message']}",
                        }
                    )

    # Thermal drift check: compare average start_shell_c of first half vs second half
    shells = [extract_preconditions(r["report"]).get("start_shell_c") for r in runs]
    valid_shells = [float(s) for s in shells if s is not None]
    thermal_drift_c: float | None = None
    if len(valid_shells) >= 2:
        mid = len(valid_shells) // 2
        early_mean = statistics.mean(valid_shells[:mid])
        late_mean = statistics.mean(valid_shells[mid:])
        thermal_drift_c = round(late_mean - early_mean, 2)
        if abs(thermal_drift_c) >= 2.5:
            warnings.append(
                {
                    "severity": "WARN",
                    "code": "ABBA_THERMAL_DRIFT",
                    "message": (
                        f"ABBA 前后半程起始壳温漂移 {thermal_drift_c:+.2f}°C "
                        f"(前半均 {early_mean:.1f}°C vs 后半均 {late_mean:.1f}°C)"
                    ),
                }
            )

    # Collect union of phase names preserving order
    phase_names: list[str] = []
    for r in runs:
        for ph in r["report"].get("phases") or []:
            nm = ph.get("name")
            if nm and nm not in phase_names:
                phase_names.append(nm)

    def _agg(vals: list[float]) -> dict[str, float | int | None]:
        if not vals:
            return {"n": 0, "median": None, "mean": None, "min": None, "max": None}
        return {
            "n": len(vals),
            "median": round(statistics.median(vals), 2),
            "mean": round(statistics.mean(vals), 2),
            "min": round(min(vals), 2),
            "max": round(max(vals), 2),
        }

    phase_results: list[dict[str, Any]] = []
    for pname in phase_names:
        metrics_out: dict[str, Any] = {}
        for mname, path in _ABBA_METRIC_PATHS:
            av: list[float] = []
            bv: list[float] = []
            for r in a_runs:
                ph = next((p for p in (r["report"].get("phases") or []) if p.get("name") == pname), None)
                if ph:
                    v = _extract_phase_metric(ph, path)
                    if v is not None:
                        av.append(v)
            for r in b_runs:
                ph = next((p for p in (r["report"].get("phases") or []) if p.get("name") == pname), None)
                if ph:
                    v = _extract_phase_metric(ph, path)
                    if v is not None:
                        bv.append(v)
            if not av and not bv:
                continue
            sa = _agg(av)
            sb = _agg(bv)
            delta = None
            delta_pct = None
            if sa["median"] is not None and sb["median"] is not None:
                delta = round(float(sb["median"]) - float(sa["median"]), 2)
                if abs(float(sa["median"])) > 1e-6:
                    delta_pct = round((delta / float(sa["median"])) * 100.0, 1)
            metrics_out[mname] = {
                "a": sa,
                "b": sb,
                "delta_median": delta,
                "delta_pct": delta_pct,
            }
        phase_results.append({"phase": pname, "metrics": metrics_out})

    comparable = not any(w["severity"] == "ERROR" for w in warnings)
    return {
        "a_name": a_name,
        "b_name": b_name,
        "order": [f"{r.get('variant')}:{r.get('tag')}" for r in runs],
        "run_count": len(runs),
        "a_count": len(a_runs),
        "b_count": len(b_runs),
        "comparable": comparable,
        "thermal_drift_c": thermal_drift_c,
        "warnings": warnings,
        "phases": phase_results,
    }


def distill_scenario_from_run(
    report: dict[str, Any],
    ticks: list[dict[str, Any]],
    *,
    name: str = "distilled_multiapp",
    duration_s: int = 120,
) -> dict[str, Any]:
    """Distill a recorded `watch` / manual run into a reproducible L2 concurrent stress scenario."""
    meta = report.get("meta") or {}
    phases = report.get("phases") or []

    # Estimate observed CPU concurrency, memory footprint, and top user apps
    cpu_users = [float((tk.get("top_header") or {}).get("cpu_user_pct") or 0.0) for tk in ticks]
    mean_user_pct = statistics.mean(cpu_users) if cpu_users else 35.0
    # Convert total %user (out of 100% system across 8 cores) into approximate worker count
    est_cores = max(1, min(6, int(round((mean_user_pct / 100.0) * 8.0 * 0.75)) or 2))

    used_mbs = [float((tk.get("top_header") or {}).get("mem_used_mb") or 0.0) for tk in ticks if (tk.get("top_header") or {}).get("mem_used_mb")]
    cmprs_mbs = [float((tk.get("top_header") or {}).get("mem_compressor_mb") or 0.0) for tk in ticks if (tk.get("top_header") or {}).get("mem_compressor_mb")]
    # Target resident hog MB (bounded safely to 1024..5120 MB on 12 GiB OPD2515)
    obs_pressure_mb = (statistics.mean(used_mbs) * 0.45) if used_mbs else 2560.0
    if cmprs_mbs and max(cmprs_mbs) >= 500.0:
        obs_pressure_mb = max(obs_pressure_mb, 3584.0)
    mem_hog_mb = int(max(1024, min(5120, round(obs_pressure_mb / 256.0) * 256)))

    # Extract non-system frontmost apps seen during watch
    ignore_apps = {"WindowServer", "Finder", "loginwindow", "Dock", "ControlCenter", "SystemUIServer", "OPDTouchControl", ""}
    seen_front: list[str] = []
    for tk in ticks:
        fm = str(tk.get("frontmost") or "").strip()
        if fm and fm not in ignore_apps and fm not in seen_front:
            seen_front.append(fm)
    switch_apps = seen_front[:3] if len(seen_front) >= 2 else ["Safari", "Notes", "Terminal"]

    bg: list[dict[str, Any]] = [
        {"type": "mem_hog", "name": "bg_ram_pressure", "mb": mem_hog_mb, "touch_interval_s": 5},
        {"type": "cpu_pulse", "name": "bg_cpu_concurrency", "workers": est_cores, "duty_pct": 65, "period_ms": 200},
    ]
    # Add light IO bursts if disk writes were observed
    disk_ops = [int((tk.get("top_header") or {}).get("disk_write_ops") or 0) for tk in ticks]
    if disk_ops and max(disk_ops) >= 20:
        bg.append({"type": "io_burst", "name": "bg_ufs_burst", "mb": 32, "interval_s": 8})

    return {
        "name": name,
        "description": (
            f"Distilled from run '{meta.get('tag', 'watch')}' "
            f"(user_cpu~{mean_user_pct:.0f}%, bg_workers={est_cores}, mem_hog={mem_hog_mb}MB, apps={switch_apps})"
        ),
        "profile": "interactive_perf",
        "power_source": "battery",
        "lightweight": True,
        "fixtures": ["scroll_feed.html", "glass_dashboard.html"],
        "background_workloads": bg,
        "slo": {
            "min_active_fps": 50.0,
            "max_p99_ms": 22.0,
            "max_jank33_pct": 3.0,
            "max_ui_hangs": 0,
            "max_swapins_per_s": 60.0,
        },
        "phases": [
            {
                "name": "open_local_feed",
                "type": "open_fixture",
                "fixture": "scroll_feed.html",
                "query": "cards=900&js_ms=1.2",
                "app": "Safari",
                "post_wait_s": 4,
            },
            {
                "name": "interactive_multiapp_loop",
                "type": "interactive_loop",
                "target_hz": 60,
                "duration_s": max(30, int(duration_s)),
                "fb_perf": True,
                "sys_trace_ms": 200,
                "hang_check": True,
                "hang_check_apps": ["Safari"],
                "switch_apps": switch_apps,
                "actions": [
                    {"op": "swipe", "direction": "up", "distance": 0.45, "ms": 220},
                    {"op": "sleep", "ms": 1200},
                    {"op": "swipe", "direction": "up", "distance": 0.45, "ms": 220},
                    {"op": "sleep", "ms": 1200},
                    {"op": "swipe", "direction": "down", "distance": 0.45, "ms": 220},
                    {"op": "sleep", "ms": 1200},
                ],
            },
        ],
    }

