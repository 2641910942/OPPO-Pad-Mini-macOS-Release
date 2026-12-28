#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# 0-button automated transition from rooted stock Android into untethered dual-boot macOS
# (symmetric with scripts/reboot_to_android.sh).
#
# Works on ALL BDS.efi versions (both stock d485e2de... and patched 0x3d/0x3e):
#   1. Pushes tools/android/opd-switch/opd_switch_core.sh to /data/local/tmp/
#   2. Runs strict read-only preflight (OPD2515 model, no LUN0 EF00 conflict,
#      p17 unixnu_esp 0700+FAT32, valid UniXNU.efi & BOOTENTRIES, efisp sanity).
#   3. Atomically updates ONLY efisp tail slot 0 (SFB_STORE_DEFAULT) with readback verify.
#   4. Unbinds qcom-reboot-reason (RAM-only) and clears sdam@7148 bits[7:1] to 0x00
#      so Android shutdown's fallback "other"=0x3e cannot bounce patched BDS.efi back to Android.
#   5. Reboots gracefully into macOS and waits for USB-C serial (/dev/cu.usbmodemOPD25151).
#
# Usage:
#   bash scripts/reboot_to_macos.sh [--wait SEC] [--no-wait-boot] [--dry-run] [--status-only] [-- <cmd...>]
set -euo pipefail

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  sed -n '2,20p' "$0"
  exit 0
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORIG_ARGS=("$@")
WAIT_SEC=90
WAIT_BOOT=1
DRY_RUN=0
STATUS_ONLY=0
POST_CMD=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --wait)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --wait requires seconds" >&2
        exit 1
      fi
      WAIT_SEC="$2"
      shift 2
      ;;
    --no-wait-boot)
      WAIT_BOOT=0
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --status-only)
      STATUS_ONLY=1
      shift
      ;;
    -h|--help)
      sed -n '2,20p' "$0"
      exit 0
      ;;
    --)
      shift
      POST_CMD=("$@")
      break
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      exit 1
      ;;
  esac
done

if ! [[ "$WAIT_SEC" =~ ^[0-9]+$ ]] || [[ "$WAIT_SEC" -lt 10 ]]; then
  echo "ERROR: --wait must be an integer >= 10 (got '$WAIT_SEC')" >&2
  exit 1
fi

CORE_LOCAL="$ROOT/tools/android/opd-switch/opd_switch_core.sh"
if [[ ! -f "$CORE_LOCAL" ]]; then
  echo "ERROR: missing $CORE_LOCAL" >&2
  exit 1
fi

# Acquire cross-worktree L3 (exclusive-boot) device lease before rebooting tablet into macOS.
if [[ "$DRY_RUN" -eq 0 && "$STATUS_ONLY" -eq 0 && -z "${OPD_LEASE_MACOS_WRAPPED:-}" && "${OPD_LEASE_BYPASS:-0}" != "1" && -f "$ROOT/scripts/device_lease.py" ]]; then
  export OPD_LEASE_MACOS_WRAPPED=1
  if [[ ${#ORIG_ARGS[@]} -gt 0 ]]; then
    exec python3 "$ROOT/scripts/device_lease.py" run \
      --mode exclusive-boot \
      --owner "${OPD_LEASE_OWNER:-reboot_to_macos}" \
      --wait "${OPD_LEASE_WAIT_SEC:-300}" \
      -- bash "$0" "${ORIG_ARGS[@]}"
  else
    exec python3 "$ROOT/scripts/device_lease.py" run \
      --mode exclusive-boot \
      --owner "${OPD_LEASE_OWNER:-reboot_to_macos}" \
      --wait "${OPD_LEASE_WAIT_SEC:-300}" \
      -- bash "$0"
  fi
fi

if [[ -f "$ROOT/work/toolchain/env.sh" ]]; then
  # shellcheck disable=SC1091
  source "$ROOT/work/toolchain/env.sh"
fi

find_serial_port() {
  python3 -c '
import glob
ports = sorted(glob.glob("/dev/cu.usbmodem*"))
for p in ports:
    if "OPD2515" in p:
        print(p)
        raise SystemExit(0)
if ports:
    print(ports[0])
'
}

find_adb_online() {
  command -v adb >/dev/null 2>&1 || return 0
  adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1; exit}'
}

SER_NOW="$(find_serial_port || true)"
ADB_SER="$(find_adb_online || true)"

if [[ -n "$SER_NOW" && -z "$ADB_SER" && "$STATUS_ONLY" -eq 0 && "$DRY_RUN" -eq 0 ]]; then
  echo "==> Tablet already running macOS (USB-C serial online: $SER_NOW)"
  if [[ ${#POST_CMD[@]} -gt 0 ]]; then
    exec "${POST_CMD[@]}"
  fi
  exit 0
fi

if [[ -z "$ADB_SER" ]]; then
  echo "ERROR: no online Android ADB device found (connect tablet running rooted stock Android)" >&2
  exit 2
fi

REMOTE_CORE="/data/local/tmp/opd_switch_core.sh"
adb -s "$ADB_SER" push "$CORE_LOCAL" "$REMOTE_CORE" >/dev/null
adb -s "$ADB_SER" shell "chmod 0755 $REMOTE_CORE" >/dev/null

if [[ "$STATUS_ONLY" -eq 1 ]]; then
  adb -s "$ADB_SER" shell "su -c 'sh $REMOTE_CORE status'"
  exit $?
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  adb -s "$ADB_SER" shell "su -c 'sh $REMOTE_CORE status && sh $REMOTE_CORE to-macos --dry-run'"
  exit $?
fi

START_TS=$(date +%s)
echo "==> Triggering verified 0-button Android -> macOS switch on $ADB_SER..."
SW_LOG="$(mktemp)"
trap 'rm -f "$SW_LOG"' EXIT
SW_RC=0
python3 - "$ADB_SER" "$REMOTE_CORE" "$SW_LOG" <<'PY' || SW_RC=$?
import subprocess, sys
ser, remote_core, log_path = sys.argv[1:4]
cmd = ["adb", "-s", ser, "shell", f"su -c 'sh {remote_core} to-macos'"]
try:
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=20)
    out = r.stdout or ""
    with open(log_path, "w", encoding="utf-8") as fh:
        fh.write(out)
    sys.stdout.write(out)
    sys.exit(r.returncode)
except subprocess.TimeoutExpired as exc:
    out = (exc.stdout or "")
    if isinstance(out, bytes):
        out = out.decode("utf-8", errors="replace")
    with open(log_path, "w", encoding="utf-8") as fh:
        fh.write(out)
    sys.stdout.write(out)
    sys.exit(124)
PY

if [[ "$SW_RC" -ne 0 ]]; then
  # When Android reboots via `svc power reboot` / `reboot`, adbd drops USB mid-command and
  # returns non-zero (typically 255/1/124) AFTER printing `==> Rebooting into macOS`.
  if grep -q "==> Rebooting into macOS" "$SW_LOG" 2>/dev/null; then
    echo "==> Android USB disconnected during reboot (expected, adb rc=$SW_RC)"
  else
    echo "ERROR: Android -> macOS switch refused or failed before reboot (rc=$SW_RC)" >&2
    exit "$SW_RC"
  fi
fi

if [[ "$WAIT_BOOT" -eq 0 ]]; then
  echo "==> Switch triggered (--no-wait-boot set)."
  exit 0
fi

echo "==> Waiting up to ${WAIT_SEC}s for macOS USB-C serial (/dev/cu.usbmodemOPD25151)..."
DEADLINE=$(( START_TS + WAIT_SEC ))
SER_PORT=""
while [[ $(date +%s) -lt $DEADLINE ]]; do
  SER_PORT="$(find_serial_port || true)"
  if [[ -n "$SER_PORT" ]]; then
    break
  fi
  sleep 1
done

if [[ -z "$SER_PORT" ]]; then
  echo "ERROR: timed out after ${WAIT_SEC}s waiting for macOS USB-C serial" >&2
  exit 3
fi

ELAPSED=$(( $(date +%s) - START_TS ))
if [[ -f "$ROOT/scripts/device_lease.py" ]]; then
  python3 "$ROOT/scripts/device_lease.py" state set \
    --os macos \
    --repo-root "$ROOT" \
    --owner "${OPD_LEASE_OWNER:-reboot_to_macos}" >/dev/null 2>&1 || true
fi
echo "==> macOS online in ${ELAPSED}s (serial=$SER_PORT)"

if [[ ${#POST_CMD[@]} -gt 0 ]]; then
  echo "==> Executing post-command: ${POST_CMD[*]}"
  exec "${POST_CMD[@]}"
fi
