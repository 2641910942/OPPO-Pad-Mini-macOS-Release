#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""L2 Zero-Reboot Runtime Power/Thermal Parameter Matrix Sweeper for OPD2515.

Sweeps multiple runtime serial hot-toggle configurations in ONE tablet boot
(no kernel rebuild or reboot between points), enforcing a strict Thermal
Precondition Gate (`tsens_max_c <= cool_tsens_c` and optional `shell_c <= cool_shell_c`)
before each point so residual heat never contaminates comparisons.

Also provides deterministic offline log parsing (`--parse-log`) and `--dry-run`.
Zero third-party Python dependencies.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import json
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

DEFAULT_MATRIX: list[dict] = [
    {
        "name": "balanced_ifpc_c4",
        "commands": [
            "thermal profile balanced",
            "freq gov on",
            "gpu dcvs on",
            "gpu ifpc on",
            "pm idle c4",
        ],
    },
    {
        "name": "perf_ifpc_c4",
        "commands": [
            "thermal profile perf",
            "freq gov on",
            "gpu dcvs on",
            "gpu ifpc on",
            "pm idle c4",
        ],
    },
    {
        "name": "balanced_no_ifpc",
        "commands": [
            "thermal profile balanced",
            "freq gov on",
            "gpu dcvs on",
            "gpu ifpc off",
            "pm idle c4",
        ],
    },
]

RESTORE_COMMANDS: list[str] = [
    "pm idle wfi",
    "gpu ifpc off",
    "gpu dcvs off",
    "freq gov off",
    "thermal gov off",
]

_SNAP_KV_RE = re.compile(r"([A-Za-z0-9_]+)=([^\s]+)")


@dataclass
class SnapSample:
    tsens_max_c: float | None = None
    shell_c: float | None = None
    power_mw: float | None = None
    cpu_perf_mhz: float | None = None
    cpu_prime_mhz: float | None = None
    gpu_mhz: float | None = None
    smmu_err: int = 0
    raw: str = ""


def parse_sys_snap_line(line: str) -> SnapSample | None:
    """Parse a `[sys] snap:` telemetry line into structured numeric fields."""
    if "[sys] snap:" not in line:
        return None
    kv = dict(_SNAP_KV_RE.findall(line))

    def _f(keys: tuple[str, ...]) -> float | None:
        for k in keys:
            val = kv.get(k)
            if not val:
                continue
            m = re.match(r"^(-?\d+(?:\.\d+)?)", val)
            if m:
                return float(m.group(1))
        return None

    smmu_val = 0
    if "smmu_err" in kv:
        m = re.match(r"^(\d+)", kv["smmu_err"])
        if m:
            smmu_val = int(m.group(1))

    return SnapSample(
        tsens_max_c=_f(("tsens_max_c", "tsens", "die_c")),
        shell_c=_f(("shell_c", "board_c", "bat_c")),
        power_mw=_f(("power_mw", "bat_mw", "pwr_mw")),
        cpu_perf_mhz=_f(("cpu_perf_mhz", "perf_mhz")),
        cpu_prime_mhz=_f(("cpu_prime_mhz", "prime_mhz")),
        gpu_mhz=_f(("gpu_mhz",)),
        smmu_err=smmu_val,
        raw=line.strip(),
    )


def summarize_samples(name: str, samples: list[SnapSample]) -> dict:
    def _stat(vals: list[float]) -> dict | None:
        if not vals:
            return None
        return {
            "count": len(vals),
            "avg": round(statistics.mean(vals), 2),
            "min": round(min(vals), 2),
            "max": round(max(vals), 2),
            "p95": round(sorted(vals)[int(0.95 * (len(vals) - 1))], 2),
        }

    tsens = [s.tsens_max_c for s in samples if s.tsens_max_c is not None]
    shell = [s.shell_c for s in samples if s.shell_c is not None]
    pwr = [s.power_mw for s in samples if s.power_mw is not None and s.power_mw > 0]
    gpu = [s.gpu_mhz for s in samples if s.gpu_mhz is not None]
    smmu_errs = sum(s.smmu_err for s in samples)

    return {
        "name": name,
        "sample_count": len(samples),
        "smmu_err_total": smmu_errs,
        "tsens_max_c": _stat(tsens),
        "shell_c": _stat(shell),
        "power_mw": _stat(pwr),
        "gpu_mhz": _stat(gpu),
        "ok": len(samples) > 0 and smmu_errs == 0,
    }


def is_thermally_cooled(sample: SnapSample, *, max_tsens_c: float, max_shell_c: float) -> bool:
    if sample.tsens_max_c is not None and sample.tsens_max_c > max_tsens_c:
        return False
    if sample.shell_c is not None and sample.shell_c > max_shell_c:
        return False
    return sample.tsens_max_c is not None or sample.shell_c is not None


def format_matrix_markdown(results: list[dict], *, cool_tsens_c: float, cool_shell_c: float) -> str:
    lines = [
        "# OPD2515 Zero-Reboot Power/Thermal Matrix Report",
        "",
        f"- Thermal Precondition Gate: `tsens_max_c <= {cool_tsens_c:.1f}°C`, `shell_c <= {cool_shell_c:.1f}°C`",
        "",
        "| Config | Samples | Power Avg (mW) | TSENS Max (°C) | Shell Max (°C) | GPU Avg (MHz) | SMMU Err | Status |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for r in results:
        p = r["power_mw"]["avg"] if r.get("power_mw") else None
        t = r["tsens_max_c"]["max"] if r.get("tsens_max_c") else None
        sh = r["shell_c"]["max"] if r.get("shell_c") else None
        g = r["gpu_mhz"]["avg"] if r.get("gpu_mhz") else None
        lines.append(
            f"| `{r['name']}` | {r['sample_count']} | "
            f"{f'{p:.1f}' if p is not None else '-'} | "
            f"{f'{t:.1f}' if t is not None else '-'} | "
            f"{f'{sh:.1f}' if sh is not None else '-'} | "
            f"{f'{g:.1f}' if g is not None else '-'} | "
            f"{r['smmu_err_total']} | **{'PASS' if r['ok'] else 'FAIL'}** |"
        )
    return "\n".join(lines) + "\n"


def _serial_send_and_capture(commands: list[str], *, seconds: float, port: str | None) -> str:
    argv = [sys.executable, str(ROOT / "scripts/usb_console.py"), "--wait", "5", "--seconds", f"{seconds:.1f}"]
    if port:
        argv.extend(["--port", port])
    for cmd in commands:
        argv.extend(["--send", cmd])
    res = subprocess.run(argv, cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=seconds + 20.0)
    return res.stdout + "\n" + res.stderr


def wait_for_thermal_cooldown(
    *,
    cool_tsens_c: float,
    cool_shell_c: float,
    timeout_sec: float,
    poll_sec: float = 5.0,
    port: str | None = None,
) -> tuple[bool, SnapSample | None]:
    deadline = time.monotonic() + timeout_sec
    last: SnapSample | None = None
    while time.monotonic() < deadline:
        out = _serial_send_and_capture(["sys snap"], seconds=1.5, port=port)
        for ln in reversed(out.splitlines()):
            s = parse_sys_snap_line(ln)
            if s is not None:
                last = s
                if is_thermally_cooled(s, max_tsens_c=cool_tsens_c, max_shell_c=cool_shell_c):
                    return True, s
                break
        time.sleep(poll_sec)
    return False, last


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--matrix", type=Path, default=None, help="JSON file defining list of {name, commands} points")
    ap.add_argument("--duration", type=float, default=20.0, help="Measurement window seconds per point (default 20)")
    ap.add_argument("--interval", type=float, default=2.0, help="Sampling interval seconds (default 2)")
    ap.add_argument("--cool-tsens-c", type=float, default=38.0, help="Thermal gate max TSENS C before starting point")
    ap.add_argument("--cool-shell-c", type=float, default=34.0, help="Thermal gate max shell C before starting point")
    ap.add_argument("--cool-timeout", type=float, default=180.0, help="Max cooldown wait seconds")
    ap.add_argument("--port", default=None, help="Explicit /dev/cu.usbmodem* path")
    ap.add_argument("--parse-log", type=Path, default=None, help="Offline parse existing serial log containing [sys] snap: lines")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "out/power-matrix")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    matrix = json.loads(args.matrix.read_text(encoding="utf-8")) if args.matrix else DEFAULT_MATRIX

    if args.parse_log:
        text = args.parse_log.read_text(encoding="utf-8", errors="replace")
        samples = [s for ln in text.splitlines() if (s := parse_sys_snap_line(ln)) is not None]
        res = [summarize_samples(args.parse_log.stem, samples)]
        md = format_matrix_markdown(res, cool_tsens_c=args.cool_tsens_c, cool_shell_c=args.cool_shell_c)
        if args.json:
            print(json.dumps(res, indent=2))
        else:
            print(md)
        return 0 if res[0]["ok"] else 4

    if args.dry_run:
        payload = {
            "dry_run": True,
            "cool_tsens_c": args.cool_tsens_c,
            "cool_shell_c": args.cool_shell_c,
            "duration_s": args.duration,
            "points": matrix,
            "restore": RESTORE_COMMANDS,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"=== sweep_power_matrix.py DRY-RUN ({len(matrix)} points) ===")
            print(f"  Thermal gate: tsens <= {args.cool_tsens_c:.1f} C, shell <= {args.cool_shell_c:.1f} C")
            for idx, pt in enumerate(matrix, 1):
                print(f"  [{idx}] {pt['name']}: {' ; '.join(pt['commands'])}")
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    results: list[dict] = []
    try:
        for pt in matrix:
            cooled, snap = wait_for_thermal_cooldown(
                cool_tsens_c=args.cool_tsens_c,
                cool_shell_c=args.cool_shell_c,
                timeout_sec=args.cool_timeout,
                port=args.port,
            )
            _serial_send_and_capture(pt["commands"], seconds=2.0, port=args.port)
            samples: list[SnapSample] = []
            end = time.monotonic() + args.duration
            while time.monotonic() < end:
                out = _serial_send_and_capture(["sys snap"], seconds=1.2, port=args.port)
                for ln in out.splitlines():
                    s = parse_sys_snap_line(ln)
                    if s is not None:
                        samples.append(s)
                rem = end - time.monotonic()
                if rem > 0:
                    time.sleep(min(args.interval, rem))
            summary = summarize_samples(pt["name"], samples)
            summary["thermal_gate_met"] = cooled
            summary["pre_tsens_c"] = snap.tsens_max_c if snap else None
            results.append(summary)
    finally:
        try:
            _serial_send_and_capture(RESTORE_COMMANDS, seconds=2.0, port=args.port)
        except Exception:
            pass

    md = format_matrix_markdown(results, cool_tsens_c=args.cool_tsens_c, cool_shell_c=args.cool_shell_c)
    (args.out_dir / "matrix-report.md").write_text(md, encoding="utf-8")
    (args.out_dir / "matrix-report.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps(results, indent=2))
    else:
        print(md)
    return 0 if all(r["ok"] for r in results) else 4


if __name__ == "__main__":
    raise SystemExit(main())
