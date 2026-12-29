#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Read-only GBL SuperFb Fastboot verifier & A/B dual-slot ABL poison-pill auditor.

Why this exists (Issue #118 & #96):
  1. `abl-original-signed.img` (Android ABL Fastboot entered via ADB bootloader
     reboot or Vol- + Power) ALSO returns `product: canoe`, causing a `product == canoe`
     check to false-positive and send `fastboot boot` to Android ABL instead of GBL
     SuperFb (`BDS.efi`).
     Unlike Android ABL / `fastbootd`, GBL SuperFb (`gbl_root_canoe`, commit 4d28a9e
     "remove Slot Features" onwards) NEVER publishes `current-slot`, `unlocked`, or
     `is-userspace`. Detecting any of those variables immediately proves the tablet
     is NOT in GBL SuperFb Fastboot and blocks `fastboot boot`.
  2. After downgrading from ColorOS 17 to 16.0.8.310(CN01), only the active slot
     gets `.310` and `abl-original-signed.img`, leaving the inactive slot with stock
     ColorOS 17 `abl` + `boot` + `vbmeta` ("single-slot poison pill"). Any slot
     failover then loses GBL (`Vol+` Boot Menu) and loops into 05C6:900E crashdump.
     `audit_slots()` detects this read-only so users can mirror the verified
     `abl-original-signed.img` to both `abl_a` and `abl_b` as a permanent escape hatch.

Pure Python 3 standard library; 100% read-only (never flashes, erases, or writes).
"""
from __future__ import annotations

import argparse
import functools
import hashlib
import json
import re
import subprocess
import sys
from typing import Any, Callable

EXPECTED_PRODUCT = "canoe"
EXPECTED_GBL_ABL_SHA256 = "0210487cbc59bdcdb03bb2ee61d9d80fffad8f2ccf35bc7d28d7d9569ad59802"
EXPECTED_GBL_ABL_SIZE = 1048576

# Variables published by Android ABL Fastboot / fastbootd that GBL SuperFb (BDS.efi)
# explicitly stripped (gbl_root_canoe commit 4d28a9e).
ABL_FINGERPRINT_VARS = ("current-slot", "unlocked", "is-userspace")

# Additional Android ABL markers recognized when scanning `fastboot getvar all` text.
GETVAR_ALL_ABL_MARKERS = ("current-slot", "unlocked", "is-userspace", "slot-count")

_USB_TRANSPORT_ERROR_RE = re.compile(
    r"(?:<\s*waiting\s+for\b|no\s+permissions|write\s+to\s+device\s+failed|"
    r"status\s+read\s+failed|protocol\s+fault|cannot\s+open|no\s+such\s+device|"
    r"usb\s+error|usb_read\s+failed|usb_write\s+failed|command\s+write\s+failed|"
    r"broken\s+pipe|error\s+reading\s+response|more\s+than\s+one\s+device|"
    r"io\s+error|device\s+not\s+found)",
    re.IGNORECASE,
)

# Standalone host-side fastboot CLI errors (e.g. `fastboot: error: Failed to identify ...`).
# Note: newer AOSP fastboot also appends `fastboot: error: Command failed` AFTER a clean
# bootloader reply like `FAILED (remote: 'GetVar Variable Not found')`, so
# _is_clean_absent_reply() checks _REMOTE_VAR_ABSENT_RE before rejecting _CLIENT_ERROR_RE.
_CLIENT_ERROR_RE = re.compile(r"fastboot:\s*error:", re.IGNORECASE)

# Positive proof that the bootloader cleanly replied "variable not published".
_REMOTE_VAR_ABSENT_RE = re.compile(
    r"FAILED\s*\(\s*remote:\s*['\"]?[^)'\"]*(?:not\s+found|unknown|not\s+supported|unsupported|invalid)[^)'\"]*['\"]?\s*\)",
    re.IGNORECASE,
)

_FINISHED_RE = re.compile(r"^\s*Finished\.", re.MULTILINE | re.IGNORECASE)
_GENERIC_ERROR_RE = re.compile(r"\b(?:FAILED|ERROR:)", re.IGNORECASE)

_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def parse_fastboot_var(output: str, var_name: str) -> str | None:
    """Extract a single `fastboot getvar <var>` value, or None if absent/empty."""
    pattern = re.compile(
        rf"^\s*(?:\(bootloader\)\s+)?{re.escape(var_name)}:\s*(.*?)\s*$",
        re.IGNORECASE,
    )
    for line in output.splitlines():
        m = pattern.match(line)
        if m:
            val = m.group(1).strip()
            if val:
                return val
    return None


def _has_transport_error(output: str) -> bool:
    return bool(_USB_TRANSPORT_ERROR_RE.search(output) or _CLIENT_ERROR_RE.search(output))


def _is_clean_absent_reply(rc: int, output: str, var_name: str) -> bool:
    """Return True ONLY when output proves the bootloader cleanly reported `var_name` absent.

    Fail-closed: unrecognized transport errors, empty non-zero exits, or silent crashes
    return False so probe_gbl_fastboot() refuses to certify the device as GBL.
    AOSP fastboot often prints `fastboot: error: Command failed` right after a clean
    `FAILED (remote: 'GetVar Variable Not found')`; that is accepted ONLY when the
    bootloader's remote-absent reply is present and no real USB transport error occurred.
    """
    if _USB_TRANSPORT_ERROR_RE.search(output):
        return False
    if _REMOTE_VAR_ABSENT_RE.search(output):
        return True
    if _CLIENT_ERROR_RE.search(output):
        return False
    if rc == 0 and not _GENERIC_ERROR_RE.search(output):
        empty_var_re = re.compile(
            rf"^\s*(?:\(bootloader\)\s+)?{re.escape(var_name)}:\s*$",
            re.IGNORECASE | re.MULTILINE,
        )
        if empty_var_re.search(output) or _FINISHED_RE.search(output):
            return True
    return False


def detect_abl_markers_in_getvar_text(getvar_text: str) -> dict[str, str]:
    """Return any Android ABL / fastbootd variables present in `fastboot getvar all` output."""
    found: dict[str, str] = {}
    for var in GETVAR_ALL_ABL_MARKERS:
        val = parse_fastboot_var(getvar_text, var)
        if val is not None:
            found[var] = val
    return found


def classify_getvar_all_text(getvar_text: str, explicit_product: str = "") -> dict[str, Any]:
    """Classify Fastboot mode from saved `fastboot getvar all` text (e.g. diag bundle).

    Never certifies `mode="gbl"` unless `getvar_text` itself contains a non-error
    `getvar all` payload with `product: canoe` (so an empty or failed `getvar all`
    capture can never be falsely marked as GBL).
    """
    text_product = parse_fastboot_var(getvar_text, "product") or ""
    product = explicit_product.strip() or text_product
    markers = detect_abl_markers_in_getvar_text(getvar_text)
    if product and product != EXPECTED_PRODUCT:
        return {
            "mode": "wrong_product",
            "is_gbl": False,
            "product": product,
            "abl_markers": markers,
        }
    if markers:
        is_userspace = markers.get("is-userspace", "").lower() == "yes"
        return {
            "mode": "fastbootd" if is_userspace else "abl_fastboot",
            "is_gbl": False,
            "product": product,
            "abl_markers": markers,
        }
    if (
        getvar_text.strip()
        and not _has_transport_error(getvar_text)
        and not _GENERIC_ERROR_RE.search(getvar_text)
        and text_product == EXPECTED_PRODUCT
    ):
        return {
            "mode": "gbl",
            "is_gbl": True,
            "product": product,
            "abl_markers": {},
        }
    return {
        "mode": "unknown",
        "is_gbl": False,
        "product": product,
        "abl_markers": {},
    }


def _default_runner(cmd: list[str], timeout: float) -> tuple[int, str, str]:
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return 124, out, err
    except FileNotFoundError:
        return 127, "", f"{cmd[0]}: command not found"
    except OSError as exc:
        return 126, "", str(exc)


def probe_gbl_fastboot(
    *,
    timeout: float = 4.0,
    check_devices: bool = True,
    runner: Callable[[list[str], float], tuple[int, str, str]] = _default_runner,
) -> dict[str, Any]:
    """Strictly verify that the attached Fastboot device is GBL SuperFb (`BDS.efi`).

    Returns a dict with:
      - ok (bool): True ONLY when device is confirmed GBL SuperFb (`product == canoe`
                   AND none of `current-slot`, `unlocked`, `is-userspace` are published).
      - status (str): one of:
            "gbl_ok", "no_device", "wrong_product", "abl_fastboot",
            "fastbootd", "timeout", "probe_error"
      - devices (list[str]): non-empty lines from `fastboot devices` (when check_devices=True)
      - product (str): parsed product value (if any)
      - abl_markers (dict[str, str]): Android ABL / fastbootd markers detected
      - message (str): human-readable diagnosis
    """
    devices: list[str] = []
    if check_devices:
        rc, out, err = runner(["fastboot", "devices"], timeout)
        if rc == 124:
            return {
                "ok": False,
                "status": "timeout",
                "devices": [],
                "product": "",
                "abl_markers": {},
                "message": f"fastboot devices timed out ({timeout:g}s). Check USB cable and permissions.",
            }
        if rc != 0:
            return {
                "ok": False,
                "status": "probe_error",
                "devices": [],
                "product": "",
                "abl_markers": {},
                "message": f"fastboot devices failed (rc={rc}). Check USB connection and permissions.",
            }
        devices = [ln.strip() for ln in out.splitlines() if len(ln.split()) >= 2]
        if not devices:
            return {
                "ok": False,
                "status": "no_device",
                "devices": [],
                "product": "",
                "abl_markers": {},
                "message": "No Fastboot device detected.",
            }

    # 1. Verify `product == canoe` with strict rc == 0.
    rc, out, err = runner(["fastboot", "getvar", "product"], timeout)
    combined = f"{out}\n{err}"
    if rc == 124:
        return {
            "ok": False,
            "status": "timeout",
            "devices": devices,
            "product": "",
            "abl_markers": {},
            "message": f"fastboot getvar product timed out ({timeout:g}s). Check USB connection.",
        }
    if rc != 0:
        return {
            "ok": False,
            "status": "probe_error",
            "devices": devices,
            "product": "",
            "abl_markers": {},
            "message": f"fastboot getvar product failed (rc={rc}). Check USB connection and permissions.",
        }
    product = parse_fastboot_var(combined, "product") or ""
    if product != EXPECTED_PRODUCT:
        return {
            "ok": False,
            "status": "wrong_product",
            "devices": devices,
            "product": product,
            "abl_markers": {},
            "message": (
                f"Unexpected Fastboot product='{product or 'unknown'}' (expected '{EXPECTED_PRODUCT}'). "
                "Enter GBL Fastboot via Vol+ + Power -> Boot Menu -> Enter Fastboot."
            ),
        }

    # 2. Negative fingerprint check: reject Android ABL Fastboot & fastbootd even when product == canoe.
    # GBL SuperFb (BDS.efi) does NOT publish current-slot, unlocked, or is-userspace.
    abl_markers: dict[str, str] = {}
    for var in ABL_FINGERPRINT_VARS:
        rc, out, err = runner(["fastboot", "getvar", var], timeout)
        combined = f"{out}\n{err}"
        if rc == 124:
            if abl_markers:
                break
            return {
                "ok": False,
                "status": "timeout",
                "devices": devices,
                "product": product,
                "abl_markers": abl_markers,
                "message": f"fastboot getvar {var} timed out ({timeout:g}s). Check USB connection and retry.",
            }
        val = parse_fastboot_var(combined, var)
        if val is not None:
            if rc != 0:
                if abl_markers:
                    break
                return {
                    "ok": False,
                    "status": "probe_error",
                    "devices": devices,
                    "product": product,
                    "abl_markers": {**abl_markers, var: val},
                    "message": f"fastboot getvar {var} returned partial value '{val}' with rc={rc}.",
                }
            abl_markers[var] = val
            continue
        if not _is_clean_absent_reply(rc, combined, var):
            if abl_markers:
                break
            detail = " ".join(combined.strip().splitlines())[:160]
            return {
                "ok": False,
                "status": "probe_error",
                "devices": devices,
                "product": product,
                "abl_markers": abl_markers,
                "message": (
                    f"fastboot getvar {var} did not return a clean bootloader reply "
                    f"(rc={rc}{': ' + detail if detail else ''}). Check USB connection and retry."
                ),
            }

    if abl_markers:
        marker_desc = ", ".join(f"{k}={v}" for k, v in abl_markers.items())
        if abl_markers.get("is-userspace", "").lower() == "yes":
            return {
                "ok": False,
                "status": "fastbootd",
                "devices": devices,
                "product": product,
                "abl_markers": abl_markers,
                "message": (
                    f"Detected Android userspace fastbootd ({marker_desc}), NOT GBL Fastboot! "
                    "Reboot and hold Vol+ + Power -> Boot Menu -> Enter Fastboot."
                ),
            }
        locked_note = ""
        if "unlocked" in abl_markers and abl_markers["unlocked"].lower() != "yes":
            locked_note = f" (Bootloader also reports unlocked={abl_markers['unlocked']})"
        return {
            "ok": False,
            "status": "abl_fastboot",
            "devices": devices,
            "product": product,
            "abl_markers": abl_markers,
            "message": (
                f"Detected Android ABL Fastboot ({marker_desc}) despite product=canoe{locked_note}! "
                "GBL SuperFb (BDS.efi) NEVER publishes current-slot/unlocked/is-userspace. "
                "Refusing to boot to prevent A/B slot failover brick (Issue #118). "
                "Power off and hold Vol+ + Power -> Entering Boot Menu -> Enter Fastboot."
            ),
        }

    return {
        "ok": True,
        "status": "gbl_ok",
        "devices": devices,
        "product": product,
        "abl_markers": {},
        "message": "Confirmed GBL SuperFb Fastboot (product=canoe, no Android ABL/fastbootd markers).",
    }


_MAX_SLOT_PART_BYTES = 4 * 1024 * 1024  # 4 MiB ceiling matching check_prereqs.sh


@functools.lru_cache(maxsize=32)
def _zero_sha256(size_bytes: int) -> str:
    """Return SHA-256 hex digest of `size_bytes` NUL bytes (for all-zero inactive slot detection, Issue #341)."""
    h = hashlib.sha256()
    chunk = b"\x00" * 65536
    rem = size_bytes
    while rem > 0:
        take = 65536 if rem >= 65536 else rem
        h.update(chunk[:take])
        rem -= take
    return h.hexdigest()


def audit_slots(slot_suffix: str, table_text: str) -> dict[str, Any]:
    """Audit A/B `abl_*` and `vbmeta_*` hashes to detect the post-downgrade single-slot poison pill
    or an all-zero/blank inactive slot (Issue #341).

    Input `table_text` lines have the format: `<name> <size_bytes> <sha256_hex>`
    for `abl_a`, `abl_b`, `vbmeta_a`, `vbmeta_b`.
    """
    norm_slot = slot_suffix.strip().lower()
    if norm_slot not in ("_a", "_b"):
        return {
            "status": "unknown_slot",
            "severity": "info",
            "active_slot": "",
            "other_slot": "",
            "message": f"未识别到 A/B 活动槽位（ro.boot.slot_suffix='{slot_suffix.strip()}'），已跳过双槽 GBL 保底检查。",
        }

    active = norm_slot[1]
    other = "b" if active == "a" else "a"

    parts: dict[str, tuple[int, str]] = {}
    for line in table_text.splitlines():
        toks = line.strip().split()
        if len(toks) < 3:
            continue
        name, sz_s, digest = toks[0], toks[1], toks[2].lower()
        if name not in ("abl_a", "abl_b", "vbmeta_a", "vbmeta_b"):
            continue
        if not (sz_s.isascii() and sz_s.isdigit()) or not _HEX64_RE.match(digest):
            continue
        sz_val = int(sz_s)
        if sz_val <= 0 or sz_val > _MAX_SLOT_PART_BYTES:
            continue
        parts[name] = (sz_val, digest)

    abl_active = parts.get(f"abl_{active}")
    abl_other = parts.get(f"abl_{other}")
    if abl_active is None or abl_other is None:
        return {
            "status": "unreadable",
            "severity": "warn",
            "active_slot": active,
            "other_slot": other,
            "message": f"未能完整读取 abl_a / abl_b 校验和（当前活动槽 _{active}），已跳过双槽 GBL 保底核验。",
        }

    act_sz, act_sha = abl_active
    oth_sz, oth_sha = abl_other
    act_is_gbl = act_sz == EXPECTED_GBL_ABL_SIZE and act_sha == EXPECTED_GBL_ABL_SHA256
    oth_is_gbl = oth_sz == EXPECTED_GBL_ABL_SIZE and oth_sha == EXPECTED_GBL_ABL_SHA256
    oth_abl_zero = oth_sha == _zero_sha256(oth_sz)

    vb_active = parts.get(f"vbmeta_{active}")
    vb_other = parts.get(f"vbmeta_{other}")
    oth_vb_zero = vb_other is not None and vb_other[1] == _zero_sha256(vb_other[0])
    vbmeta_mismatch = (
        vb_active is not None
        and vb_other is not None
        and vb_active[1] != vb_other[1]
    )

    if not act_is_gbl:
        return {
            "status": "active_abl_not_gbl",
            "severity": "fail",
            "active_slot": active,
            "other_slot": other,
            "active_abl_sha256": act_sha,
            "other_abl_sha256": oth_sha,
            "other_abl_zero": oth_abl_zero,
            "other_vbmeta_zero": oth_vb_zero,
            "vbmeta_mismatch": vbmeta_mismatch,
            "message": (
                f"当前活动槽 abl_{active}（{act_sz} B, sha256={act_sha[:12]}...）不是 GBL 旧签名 ABL "
                f"（期望 {EXPECTED_GBL_ABL_SIZE} B, {EXPECTED_GBL_ABL_SHA256[:12]}...），"
                "无法通过 Vol+ 进入 GBL/SuperFb 引导菜单！"
            ),
        }

    if oth_is_gbl:
        extra = ""
        if oth_vb_zero:
            extra = f"（注：非活动槽 vbmeta_{other} 为全零空白，切槽无法启动另一套 Android；但双槽 ABL 均保留了 GBL 救砖入口）"
        elif vbmeta_mismatch:
            extra = f"（注：非活动槽 _{other} 的 vbmeta 与当前槽不同，勿手动切槽进旧 Android；但双槽 ABL 均保留了 GBL 救砖入口）"
        return {
            "status": "dual_slot_armed",
            "severity": "pass",
            "active_slot": active,
            "other_slot": other,
            "active_abl_sha256": act_sha,
            "other_abl_sha256": oth_sha,
            "other_abl_zero": oth_abl_zero,
            "other_vbmeta_zero": oth_vb_zero,
            "vbmeta_mismatch": vbmeta_mismatch,
            "message": (
                f"双槽 GBL 保底已就绪：当前活动槽 _{active}，abl_a 与 abl_b 均为旧签名 ABL "
                f"({EXPECTED_GBL_ABL_SHA256[:12]}...)，即使意外切槽仍可通过 Vol+ 进 GBL 菜单自救{extra}"
            ),
        }

    if oth_abl_zero and (vb_other is None or oth_vb_zero):
        return {
            "status": "inactive_slot_blank",
            "severity": "warn",
            "active_slot": active,
            "other_slot": other,
            "active_abl_sha256": act_sha,
            "other_abl_sha256": oth_sha,
            "other_abl_zero": True,
            "other_vbmeta_zero": oth_vb_zero,
            "vbmeta_mismatch": vbmeta_mismatch,
            "message": (
                f"检测到非活动槽 _{other} 关键启动分区为空白（全零：abl_{other}"
                f"{' 与 vbmeta_' + other if oth_vb_zero else ''}），当前仅活动槽 _{active} 可用！"
                "请保持当前活动槽、切勿手动切槽；且不可把单独同步一个 abl 分区当作整条非活动槽启动链可用的依据。"
            ),
        }

    if oth_abl_zero or oth_vb_zero:
        return {
            "status": "inactive_slot_incomplete",
            "severity": "warn",
            "active_slot": active,
            "other_slot": other,
            "active_abl_sha256": act_sha,
            "other_abl_sha256": oth_sha,
            "other_abl_zero": oth_abl_zero,
            "other_vbmeta_zero": oth_vb_zero,
            "vbmeta_mismatch": vbmeta_mismatch,
            "message": (
                f"检测到非活动槽 _{other} 状态不完整（{'abl_' + other + ' 为全零' if oth_abl_zero else 'vbmeta_' + other + ' 为全零'}），"
                f"当前仅活动槽 _{active} 可用！请保持当前活动槽、切勿切槽，也不要仅凭单个分区状态假定非活动槽可完整启动。"
            ),
        }

    if vbmeta_mismatch:
        return {
            "status": "single_slot_poison_pill",
            "severity": "warn",
            "active_slot": active,
            "other_slot": other,
            "active_abl_sha256": act_sha,
            "other_abl_sha256": oth_sha,
            "other_abl_zero": oth_abl_zero,
            "other_vbmeta_zero": oth_vb_zero,
            "vbmeta_mismatch": True,
            "message": (
                f"检测到「降级后单槽毒丸」高危状态：当前活动槽 _{active} 已部署 GBL，"
                f"但非活动槽 _{other} 仍残留旧版本系统（abl_{other} 非旧签名 ABL 且 vbmeta_{other} 与当前槽不一致）！"
                "一旦意外切槽将丢失 GBL 入口并触发 dm-verity 900E 无限循环（参见 #118 / #96）。"
                f"强烈建议先按 docs/UNLOCK_AND_ROOT_GUIDE.md「阶段 5.4：双槽 GBL 保底」将已验稳的 abl_{active} 同步至 abl_{other}。"
            ),
        }

    return {
        "status": "single_slot_abl_only",
        "severity": "warn",
        "active_slot": active,
        "other_slot": other,
        "active_abl_sha256": act_sha,
        "other_abl_sha256": oth_sha,
        "other_abl_zero": oth_abl_zero,
        "other_vbmeta_zero": oth_vb_zero,
        "vbmeta_mismatch": False,
        "message": (
            f"当前仅活动槽 abl_{active} 部署了 GBL 旧签名 ABL，非活动槽 abl_{other} 尚未同步；"
            "若意外切槽将无法按 Vol+ 进入 GBL 菜单。"
            f"建议按 docs/UNLOCK_AND_ROOT_GUIDE.md「阶段 5.4：双槽 GBL 保底」将已验稳的 abl_{active} 同步至 abl_{other}。"
        ),
    }


def _cmd_probe(args: argparse.Namespace) -> int:
    if not (args.timeout > 0):
        print(f"ERROR: --timeout must be > 0 (got: {args.timeout})", file=sys.stderr)
        return 2
    res = probe_gbl_fastboot(timeout=args.timeout, check_devices=not args.skip_devices)
    if args.json:
        print(json.dumps(res, ensure_ascii=False))
    else:
        stream = sys.stdout if res["ok"] else sys.stderr
        print(res["message"], file=stream)
    return 0 if res["ok"] else 1


def _cmd_audit_slots(args: argparse.Namespace) -> int:
    if args.table_file == "-":
        text = sys.stdin.read()
    else:
        try:
            with open(args.table_file, encoding="utf-8") as fh:
                text = fh.read()
        except OSError as exc:
            print(f"ERROR: cannot read {args.table_file}: {exc}", file=sys.stderr)
            return 1
    res = audit_slots(args.slot, text)
    if args.json:
        print(json.dumps(res, ensure_ascii=False))
    else:
        print(f"{res['severity'].upper()}: {res['message']}")
    return 1 if res["severity"] == "fail" else 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="OPD2515 GBL Fastboot verifier & A/B slot poison-pill auditor")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_probe = sub.add_parser("probe", help="Verify attached Fastboot device is GBL SuperFb (not Android ABL/fastbootd)")
    p_probe.add_argument("--timeout", type=float, default=4.0, help="Per-command fastboot timeout in seconds (default: 4.0)")
    p_probe.add_argument("--skip-devices", action="store_true", help="Skip `fastboot devices` check (caller already checked)")
    p_probe.add_argument("--json", action="store_true", help="Emit JSON output")
    p_probe.set_defaults(func=_cmd_probe)

    p_slots = sub.add_parser("audit-slots", help="Audit A/B abl_* & vbmeta_* hashes from stdin or file")
    p_slots.add_argument("--slot", required=True, help="Active slot suffix from ro.boot.slot_suffix (_a or _b)")
    p_slots.add_argument("--table-file", default="-", help="File with `<part> <size> <sha256>` lines (default: stdin)")
    p_slots.add_argument("--json", action="store_true", help="Emit JSON output")
    p_slots.set_defaults(func=_cmd_audit_slots)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
