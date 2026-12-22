#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""L2 Zero-Reboot Companion App Hot-Deploy & Visual Verification Runner for OPD2515.

Enforces `docs/LESSONS_LEARNED.md` L-21 atomically:
  1. Stages a companion app tarball into `/tmp/opd-hot-<app>.stage/` on the tablet.
  2. Atomically swaps `/Applications/<App>.app` BEFORE sending `pkill -x <Process>`
     so `KeepAlive` LaunchAgents respawn a single clean instance without ghost
     `.app.old` inodes or duplicate processes.
  3. Verifies live mapped binary path via `lsof -p <pid>` (must NOT reference
     `.app.old` or deleted inodes), checks process count == 1, and checks for
     0 new `.ips` crash reports since deploy start.
  4. Optionally captures an upright `scripts/pad_ui.py shot` screenshot and runs
     a post-deploy UI assertion command.

Also supports `--verify-only` (100% read-only audit of live companion processes)
and `--dry-run`. Zero third-party Python dependencies.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import datetime
import json
import re
import shlex
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


@dataclass(frozen=True)
class CompanionSpec:
    name: str
    bundle_name: str
    process_name: str
    source_dir: str
    build_script: str
    install_dir: str = "/Applications"
    needs_sudo: bool = False
    is_keepalive: bool = True

    @property
    def remote_bundle_path(self) -> str:
        return f"{self.install_dir}/{self.bundle_name}"

    @property
    def remote_binary_path(self) -> str:
        return f"{self.remote_bundle_path}/Contents/MacOS/{self.process_name}"


COMPANIONS: dict[str, CompanionSpec] = {
    "OPDTouchControl": CompanionSpec(
        name="OPDTouchControl",
        bundle_name="OPDTouchControl.app",
        process_name="OPDTouchControl",
        source_dir="tools/tablet/OPDTouchControl",
        build_script="tools/tablet/OPDTouchControl/build_and_install.sh",
    ),
    "OPDInputMethod": CompanionSpec(
        name="OPDInputMethod",
        bundle_name="OPDInputMethod.app",
        process_name="OPDInputMethod",
        source_dir="tools/tablet/OPDInputMethod",
        build_script="tools/tablet/OPDInputMethod/build_and_install.sh",
        install_dir="/Library/Input Methods",
        needs_sudo=True,
    ),
    "OPDPenBridge": CompanionSpec(
        name="OPDPenBridge",
        bundle_name="OPDPenBridge.app",
        process_name="OPDPenBridge",
        source_dir="tools/tablet/OPDPenBridge",
        build_script="tools/tablet/OPDPenBridge/build_and_install.sh",
    ),
    "OPDUnlock": CompanionSpec(
        name="OPDUnlock",
        bundle_name="OPDUnlockPlugin.bundle",
        process_name="opd-unlockd",
        source_dir="tools/tablet/OPDUnlock",
        build_script="tools/tablet/OPDUnlock/build_and_install.sh",
        install_dir="/Library/Security/SecurityAgentPlugins",
        needs_sudo=True,
    ),
    "OPDUpdater": CompanionSpec(
        name="OPDUpdater",
        bundle_name="OPDUpdater.app",
        process_name="opd-updaterd",
        source_dir="tools/tablet/OPDUpdater",
        build_script="tools/tablet/OPDUpdater/build_and_install.sh",
        needs_sudo=True,
    ),
    "OPDMark": CompanionSpec(
        name="OPDMark",
        bundle_name="OPDMark.app",
        process_name="OPDMark",
        source_dir="tools/tablet/OPDMark",
        build_script="tools/tablet/OPDMark/build_and_install.sh",
        is_keepalive=False,
    ),
}


def resolve_companion(name: str) -> CompanionSpec:
    for key, spec in COMPANIONS.items():
        if key.lower() == name.lower() or spec.bundle_name.lower() == name.lower():
            return spec
    raise KeyError(f"Unknown companion app '{name}'. Valid: {', '.join(sorted(COMPANIONS))}")


def build_atomic_swap_shell(spec: CompanionSpec, remote_tar: str) -> str:
    """Return L-21 compliant remote shell script: extract -> atomic swap -> pkill."""
    stage_dir = f"/tmp/opd-hot-{spec.name}.stage"
    dst = spec.remote_bundle_path
    old = f"{dst}.old"
    sudo = "sudo " if spec.needs_sudo else ""

    lines = [
        "set -euo pipefail",
        f"rm -rf {shlex.quote(stage_dir)} && mkdir -p {shlex.quote(stage_dir)}",
        f"tar -xzf {shlex.quote(remote_tar)} -C {shlex.quote(stage_dir)}",
        f"test -d {shlex.quote(stage_dir + '/' + spec.bundle_name)}",
        f"{sudo}rm -rf {shlex.quote(old)}",
        f"if [ -e {shlex.quote(dst)} ]; then {sudo}mv {shlex.quote(dst)} {shlex.quote(old)}; fi",
        f"{sudo}mv {shlex.quote(stage_dir + '/' + spec.bundle_name)} {shlex.quote(dst)}",
        f"{sudo}rm -rf {shlex.quote(old)} {shlex.quote(stage_dir)} {shlex.quote(remote_tar)}",
    ]
    if spec.is_keepalive:
        lines.append(f"{sudo}pkill -x {shlex.quote(spec.process_name)} || true")
        lines.append("sleep 2")
    return "\n".join(lines)


def parse_lsof_audit(lsof_output: str, expected_binary_path: str) -> dict:
    """Verify live process mapped binary matches expected path and has no .old ghost inode."""
    matched_expected = False
    ghost_old_paths: list[str] = []
    mapped_binaries: list[str] = []

    for raw in lsof_output.splitlines():
        line = raw.strip()
        if not line or "/Contents/MacOS/" not in line:
            continue
        idx = line.find("/")
        if idx < 0:
            continue
        path = line[idx:].strip()
        mapped_binaries.append(path)
        if ".old/" in path or ".app.old" in path or ".bundle.old" in path:
            ghost_old_paths.append(path)
        if path == expected_binary_path:
            matched_expected = True

    return {
        "ok": matched_expected and len(ghost_old_paths) == 0,
        "expected": expected_binary_path,
        "matched_expected": matched_expected,
        "ghost_old_paths": sorted(set(ghost_old_paths)),
        "mapped_binaries": sorted(set(mapped_binaries)),
    }


def _pad_ssh(cmd: str, *, timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(ROOT / "scripts/pad_connect.py"), "ssh", cmd],
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


def _pad_scp(local_path: Path, remote_path: str, *, timeout: float = 60.0) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(ROOT / "scripts/pad_connect.py"), "scp", str(local_path), f"pad:{remote_path}"],
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


def verify_live_process(spec: CompanionSpec, *, since_epoch: int | None = None) -> dict:
    """Read-only verification of live process count, lsof binary path, and new .ips crashes."""
    proc_cmd = (
        f"pids=$(pgrep -x {shlex.quote(spec.process_name)} || true); "
        "echo PIDS:$pids; "
        "first=$(printf '%s\\n' $pids | head -n 1); "
        "if [ -n \"$first\" ]; then lsof -p \"$first\" 2>/dev/null | grep 'Contents/MacOS/' || true; fi"
    )
    res = _pad_ssh(proc_cmd, timeout=20.0)
    if res.returncode != 0:
        return {
            "ok": False,
            "error": f"ssh verify failed (rc={res.returncode}): {res.stderr.strip()}",
            "pids": [],
        }

    pids: list[int] = []
    for ln in res.stdout.splitlines():
        if ln.startswith("PIDS:"):
            for tok in ln[5:].split():
                if tok.isdigit():
                    pids.append(int(tok))

    lsof_audit = parse_lsof_audit(res.stdout, spec.remote_binary_path)

    new_ips: list[str] = []
    if since_epoch is not None:
        ips_cmd = (
            "python3 -c 'import glob,os,sys; t=int(sys.argv[1]); "
            "dirs=[\"/Library/Logs/DiagnosticReports\", os.path.expanduser(\"~/Library/Logs/DiagnosticReports\")]; "
            "out=[p for d in dirs for p in glob.glob(d+\"/*.ips*\") if os.path.getmtime(p)>=t]; "
            "print(\"\\n\".join(sorted(out)))' "
            f"{since_epoch}"
        )
        ips_res = _pad_ssh(ips_cmd, timeout=15.0)
        if ips_res.returncode == 0:
            new_ips = [ln.strip() for ln in ips_res.stdout.splitlines() if ln.strip()]

    ok = (
        (len(pids) == 1 if spec.is_keepalive else len(pids) <= 1)
        and (lsof_audit["ok"] if pids else (not spec.is_keepalive))
        and len(new_ips) == 0
    )
    return {
        "ok": ok,
        "process": spec.process_name,
        "pids": pids,
        "lsof": lsof_audit,
        "new_ips": new_ips,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("app", nargs="?", default=None, help="Companion app name (or omit with --list)")
    ap.add_argument("--list", action="store_true", help="List supported companion apps")
    ap.add_argument("--bundle", type=Path, default=None, help="Path to prebuilt local .app/.bundle directory")
    ap.add_argument("--verify-only", action="store_true", help="Read-only live verification without deploying")
    ap.add_argument("--shot", action="store_true", help="Capture upright pad_ui.py screenshot after verify")
    ap.add_argument("--ui-cmd", default="", help="Optional post-deploy UI assertion command")
    ap.add_argument("--report-dir", type=Path, default=ROOT / "out/hot-deploy", help="Evidence output directory")
    ap.add_argument("--dry-run", action="store_true", help="Print plan without modifying tablet")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    if args.list:
        if args.json:
            print(json.dumps({
                k: {
                    "bundle": v.bundle_name,
                    "process": v.process_name,
                    "remote_bundle_path": v.remote_bundle_path,
                    "needs_sudo": v.needs_sudo,
                    "keepalive": v.is_keepalive,
                }
                for k, v in sorted(COMPANIONS.items())
            }, indent=2))
        else:
            for k, v in sorted(COMPANIONS.items()):
                print(f"{k:16s} proc={v.process_name:16s} dst={v.remote_bundle_path}")
        return 0

    if not args.app:
        ap.error("Specify a companion app name or pass --list")

    spec = resolve_companion(args.app)
    remote_tar = f"/tmp/opd-hot-{spec.name}.tar.gz"
    swap_shell = build_atomic_swap_shell(spec, remote_tar)

    if args.dry_run:
        plan = {
            "dry_run": True,
            "app": spec.name,
            "verify_only": args.verify_only,
            "bundle": str(args.bundle) if args.bundle else f"(build via {spec.build_script})",
            "remote_bundle_path": spec.remote_bundle_path,
            "expected_binary_path": spec.remote_binary_path,
            "swap_script": swap_shell,
            "shot": args.shot,
            "ui_cmd": args.ui_cmd,
        }
        if args.json:
            print(json.dumps(plan, indent=2))
        else:
            print(f"=== hot_deploy.py DRY-RUN ({spec.name}) ===")
            print(f"  Mode   : {'verify-only (RO)' if args.verify_only else 'L-21 atomic swap-before-pkill'}")
            print(f"  Target : {spec.remote_bundle_path}")
            print(f"  Binary : {spec.remote_binary_path}")
            if not args.verify_only:
                print("  Remote swap script:")
                for ln in swap_shell.splitlines():
                    print(f"    {ln}")
        return 0

    args.report_dir.mkdir(parents=True, exist_ok=True)
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    since_epoch = int(time.time())

    if not args.verify_only:
        bundle_path = args.bundle
        if bundle_path is None:
            raise SystemExit(
                f"ERROR: pass --bundle /path/to/{spec.bundle_name} for non-interactive hot deploy "
                f"(build locally with {spec.build_script} first)"
            )
        if not bundle_path.is_dir():
            raise SystemExit(f"ERROR: bundle directory not found: {bundle_path}")

        with tempfile.TemporaryDirectory(prefix="opd-hot-") as td:
            tar_local = Path(td) / f"{spec.name}.tar.gz"
            subprocess.run(
                ["tar", "-czf", str(tar_local), "-C", str(bundle_path.parent), bundle_path.name],
                check=True,
            )
            scp_res = _pad_scp(tar_local, remote_tar)
            if scp_res.returncode != 0:
                raise SystemExit(f"ERROR: scp failed: {scp_res.stderr.strip()}")

        swap_res = _pad_ssh(swap_shell, timeout=45.0)
        if swap_res.returncode != 0:
            raise SystemExit(f"ERROR: atomic swap failed: {swap_res.stderr.strip()}")

    verify = verify_live_process(spec, since_epoch=since_epoch)

    shot_path: str | None = None
    if args.shot:
        sp = args.report_dir / f"{spec.name}-{ts}.png"
        sres = subprocess.run(
            [sys.executable, str(ROOT / "scripts/pad_ui.py"), "shot", str(sp)],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=30.0,
        )
        if sres.returncode == 0 and sp.is_file():
            shot_path = str(sp)
        else:
            verify["ok"] = False
            verify["shot_error"] = sres.stderr.strip() or f"rc={sres.returncode}"

    ui_rc: int | None = None
    if args.ui_cmd:
        ures = subprocess.run(
            shlex.split(args.ui_cmd),
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=120.0,
        )
        ui_rc = ures.returncode
        if ui_rc != 0:
            verify["ok"] = False
            verify["ui_error"] = ures.stderr.strip()[-400:]

    report = {
        "app": spec.name,
        "verify_only": args.verify_only,
        "ok": verify["ok"],
        "verify": verify,
        "screenshot": shot_path,
        "ui_rc": ui_rc,
        "timestamp": ts,
    }
    (args.report_dir / f"{spec.name}-{ts}.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        status = "PASS" if report["ok"] else "FAIL"
        print(f"[hot_deploy] {spec.name}: {status} (pids={verify.get('pids')}, new_ips={len(verify.get('new_ips', []))})")
        if shot_path:
            print(f"  screenshot: {shot_path}")
    return 0 if report["ok"] else 4


if __name__ == "__main__":
    raise SystemExit(main())
