#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""L1.2 Upstream UniXNU HVF+GDB & Static Kernel ABI Verification Wrapper.

Bridges OPD2515 kernel/DarwinBoot/XnuPrelink/Root changes (Scenario B) directly
to the offline verification machinery already shipped in `work/UniXNU`:
  - `status` : checks `qemu-system-aarch64`, Apple Silicon HVF capability,
               `work/UniXNU/scripts/probe-darwinboot-xnu.py`, available `audit-*.py`
               scripts, and local kernel build outputs.
  - `audit`  : runs OPD2515 XNU patch invariant suite (`tests/test_unixnu_kernel_patches.py`)
               and reports applicable upstream ABI audits.
  - `run-hvf`: invokes upstream `probe-darwinboot-xnu.py --qemu-accel hvf` (or prints
               exact missing prerequisites without faking a pass!).

Zero third-party Python dependencies.
"""
from __future__ import annotations

import argparse
import json
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UNIXNU_DIR = ROOT / "work/UniXNU"
PROBE_HVF_SCRIPT = UNIXNU_DIR / "scripts/probe-darwinboot-xnu.py"


def check_hvf_supported() -> bool:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        return False
    try:
        r = subprocess.run(
            ["sysctl", "-n", "kern.hv_support"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=5.0,
        )
        return r.returncode == 0 and r.stdout.strip() == "1"
    except Exception:
        return False


def collect_status(unixnu_dir: Path = UNIXNU_DIR) -> dict:
    qemu_bin = shutil.which("qemu-system-aarch64")
    hvf_ok = check_hvf_supported()
    probe_script = unixnu_dir / "scripts/probe-darwinboot-xnu.py"
    audit_scripts = sorted(p.name for p in (unixnu_dir / "scripts").glob("audit-*.py")) if (unixnu_dir / "scripts").is_dir() else []
    check_scripts = sorted(p.name for p in (unixnu_dir / "scripts").glob("check-*-checkpoints.py")) if (unixnu_dir / "scripts").is_dir() else []

    opd_kernel_candidates = sorted(
        str(p) for p in (unixnu_dir / "out/opd2515").glob("**/kernel/kernel.macho")
    ) if (unixnu_dir / "out/opd2515").is_dir() else []

    default_xnu = unixnu_dir / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped"
    return {
        "qemu_system_aarch64": qemu_bin,
        "hvf_supported": hvf_ok,
        "unixnu_present": unixnu_dir.is_dir(),
        "probe_darwinboot_xnu": str(probe_script) if probe_script.is_file() else None,
        "upstream_audit_script_count": len(audit_scripts),
        "upstream_checkpoint_script_count": len(check_scripts),
        "opd2515_kernels_built": opd_kernel_candidates,
        "default_hvf_kernel_present": default_xnu.is_file(),
        "ready_for_offline_audit": (ROOT / "tests/test_unixnu_kernel_patches.py").is_file(),
        "ready_for_hvf_boot": bool(qemu_bin and hvf_ok and probe_script.is_file()),
    }


def run_offline_kernel_audit() -> tuple[int, str]:
    test_file = ROOT / "tests/test_unixnu_kernel_patches.py"
    if not test_file.is_file():
        return 2, f"Missing {test_file}"
    r = subprocess.run(
        [sys.executable, "-m", "unittest", str(test_file)],
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=120.0,
    )
    return r.returncode, (r.stdout + "\n" + r.stderr).strip()


def build_hvf_command(
    *,
    kernel: Path,
    output_dir: Path,
    timeout_sec: int = 25,
    mode: str = "armvirt",
    extra_args: list[str] | None = None,
) -> list[str]:
    argv = [
        sys.executable,
        str(PROBE_HVF_SCRIPT),
        "--qemu-accel", "hvf",
        "--qemu-vmm-present",
        "--kernel", str(kernel),
        "--output", str(output_dir),
        "--timeout", str(timeout_sec),
    ]
    if mode == "armvirt":
        argv.extend(["--armvirt", "--require-crypto14"])
    elif mode == "armdt":
        argv.extend(["--armdt-platform", "--require-crypto14"])
    elif mode == "commpage":
        argv.extend(["--armvirt", "--check-commpage"])
    argv.extend(extra_args or [])
    return argv


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp_st = sub.add_parser("status", help="Check QEMU/HVF and upstream UniXNU probe availability")
    sp_st.add_argument("--json", action="store_true")

    sp_au = sub.add_parser("audit", help="Run offline XNU patch invariants and ABI readiness checks")
    sp_au.add_argument("--json", action="store_true")

    sp_run = sub.add_parser("run-hvf", help="Run upstream probe-darwinboot-xnu.py under Apple Silicon HVF")
    sp_run.add_argument("--kernel", type=Path, required=True, help="Path to unstripped XNU / kernel.macho")
    sp_run.add_argument("--out-dir", type=Path, default=ROOT / "out/hvf-probe")
    sp_run.add_argument("--mode", choices=("armvirt", "armdt", "commpage", "custom"), default="armvirt")
    sp_run.add_argument("--timeout", type=int, default=25)
    sp_run.add_argument("--dry-run", action="store_true")
    sp_run.add_argument("--json", action="store_true")
    sp_run.add_argument("extra", nargs=argparse.REMAINDER)

    args = ap.parse_args()

    if args.cmd == "status":
        st = collect_status()
        if args.json:
            print(json.dumps(st, indent=2))
        else:
            print(f"L1.2 XNU HVF Status: ready_for_hvf={st['ready_for_hvf_boot']} hvf={st['hvf_supported']}")
            print(f"  qemu-system-aarch64 : {st['qemu_system_aarch64']}")
            print(f"  probe-darwinboot-xnu: {st['probe_darwinboot_xnu']}")
            print(f"  upstream audits     : {st['upstream_audit_script_count']} audit-*.py, {st['upstream_checkpoint_script_count']} checkpoint scripts")
            print(f"  OPD2515 kernels     : {len(st['opd2515_kernels_built'])}")
        return 0

    if args.cmd == "audit":
        st = collect_status()
        rc, out = run_offline_kernel_audit()
        payload = {"ok": rc == 0, "rc": rc, "status": st, "output": out}
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"[test_xnu_hvf audit] {'PASS' if rc == 0 else 'FAIL'} (rc={rc})")
            print(out)
        return rc

    if args.cmd == "run-hvf":
        st = collect_status()
        extra = list(args.extra)
        if extra and extra[0] == "--":
            extra = extra[1:]
        argv = build_hvf_command(
            kernel=args.kernel,
            output_dir=args.out_dir,
            timeout_sec=args.timeout,
            mode=args.mode,
            extra_args=extra,
        )
        if args.dry_run:
            payload = {"dry_run": True, "ready_for_hvf_boot": st["ready_for_hvf_boot"], "argv": argv}
            if args.json:
                print(json.dumps(payload, indent=2))
            else:
                print("DRY-RUN:", " ".join(argv))
            return 0
        if not st["ready_for_hvf_boot"]:
            raise SystemExit("ERROR: HVF boot prerequisites missing (run `test_xnu_hvf.py status` to inspect)")
        if not args.kernel.is_file():
            raise SystemExit(f"ERROR: kernel file not found: {args.kernel}")
        r = subprocess.run(argv, cwd=str(UNIXNU_DIR))
        return r.returncode

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
