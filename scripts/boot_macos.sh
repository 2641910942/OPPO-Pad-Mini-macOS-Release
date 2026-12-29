#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Zero-Write Memory-Only macOS 27.3 Fastboot Launcher
#
# Safety guarantees:
#   - Boots a locally built boot.img (default: out/opd2515-stage6b.img or --image FILE).
#   - Probes GBL SuperFb Fastboot (`product == canoe` AND no Android ABL/fastbootd
#     variables such as `current-slot`/`unlocked`/`is-userspace`) via fastboot_guard.py.
#   - Strictly runs `fastboot boot` (RAM-only). NEVER flashes/erases any partition!
#   - Optional `--seed <file.dbr[.zst]>` swaps the scratch-data.img seed in a temporary
#     copy (e.g. 96 GiB / 128 GiB seed for 256 GB models).
#   - Optional `--image <file.img[.zst]>` boots a specific local boot image directly.
#   - Optional `--init-data` creates a temporary patched copy with `data-reset=1` for
#     FIRST-TIME initialization of a blank SHNGDATA persistent volume on p16 unixnu.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEFAULT_LOCAL_IMG="${REPO_DIR}/out/opd2515-stage6b.img"
CUSTOM_IMAGE=""

DECOMPRESS_ONLY=0
DRY_RUN=0
INIT_DATA=0
ASSUME_YES=0
CUSTOM_SEED=""
LOG_CAPTURE=0
LOG_FILE=""

usage() {
    cat <<'EOF'
Usage: bash scripts/boot_macos.sh [options]

Options:
  --image FILE        Path to a locally built boot.img (or .img.zst).
                      Default: out/opd2515-stage6b.img (built via docs/BUILD_FROM_SOURCE.md).
  --decompress-only   Only verify/decompress the target image (do not invoke fastboot)
  --dry-run           Verify image & fastboot readiness without booting
  --seed FILE         Use a custom DBRDISK1 Data seed (.dbr or .dbr.zst, e.g. 96 GiB
                      or 128 GiB for 256 GB models) by patching a temporary copy of
                      the local boot image. Never modifies the source image.
  --init-data         FIRST-TIME ONLY: append `data-reset=1` in a temporary boot image copy
                      to initialize (or wipe & recreate) the SHNGDATA persistent Data
                      volume on p16 unixnu. Never use on normal daily boots!
  --yes               Skip interactive confirmation for --init-data
  --log [FILE]        After booting, automatically attach USB-C serial console
                      and save the boot log (default: ./opd2515-boot-<ts>.log)
  -h, --help          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --decompress-only) DECOMPRESS_ONLY=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --seed)
            [[ $# -ge 2 ]] || { echo "ERROR: --seed requires a file path" >&2; exit 2; }
            CUSTOM_SEED="$2"; shift 2 ;;
        --image)
            [[ $# -ge 2 ]] || { echo "ERROR: --image requires a file path" >&2; exit 2; }
            CUSTOM_IMAGE="$2"; shift 2 ;;
        --init-data) INIT_DATA=1; shift ;;
        --yes) ASSUME_YES=1; shift ;;
        --log)
            LOG_CAPTURE=1
            if [[ $# -ge 2 && "$2" != -* ]]; then
                LOG_FILE="$2"; shift 2
            else
                shift
            fi ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

sha256_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        sha256sum "$1" | awk '{print $1}'
    fi
}

TMP_DIR=""
cleanup() {
    if [[ -n "$TMP_DIR" && -d "$TMP_DIR" ]]; then
        rm -rf "$TMP_DIR"
    fi
}
trap cleanup EXIT

TARGET_IMG="${CUSTOM_IMAGE:-$DEFAULT_LOCAL_IMG}"
if [[ ! -f "$TARGET_IMG" ]]; then
    echo "ERROR: Local boot image not found: $TARGET_IMG" >&2
    echo "  Prebuilt kernel/boot images are no longer distributed in Git/Releases." >&2
    echo "  Build your own local boot image first (docs/BUILD_FROM_SOURCE.md):" >&2
    echo "    bash scripts/setup_build.sh" >&2
    echo "    bash scripts/extract_vendor_fw.sh --for-build" >&2
    echo "    bash scripts/build_and_audit.sh" >&2
    echo "  Or pass an existing local image via: bash scripts/boot_macos.sh --image /path/to/boot.img" >&2
    exit 1
fi

if [[ "$TARGET_IMG" == *.zst ]]; then
    if ! command -v zstd >/dev/null 2>&1; then
        echo "ERROR: zstd is required to decompress $TARGET_IMG" >&2
        exit 1
    fi
    TMP_DIR="$(mktemp -d)"
    BASE_IMG="${TMP_DIR}/boot.img"
    echo "[1/4] Decompressing local boot image $TARGET_IMG..."
    zstd -d -f "$TARGET_IMG" -o "$BASE_IMG"
else
    BASE_IMG="$TARGET_IMG"
fi

echo "[1/4] Verifying local boot image..."
echo "  file:   $BASE_IMG ($(wc -c < "$BASE_IMG" | tr -d ' ') bytes)"
echo "  sha256: $(sha256_file "$BASE_IMG")"

BOOT_IMG="$BASE_IMG"

SEED_LABEL="306 GiB"
if [[ -n "$CUSTOM_SEED" ]]; then
    if [[ ! -f "$CUSTOM_SEED" ]]; then
        echo "ERROR: Custom seed file not found: $CUSTOM_SEED" >&2
        exit 1
    fi
    if [[ -z "$TMP_DIR" ]]; then
        TMP_DIR="$(mktemp -d)"
    fi
    SEED_GIB=$(python3 - "$CUSTOM_SEED" "$TMP_DIR" "${REPO_DIR}/scripts" <<'PY'
import pathlib, sys
sys.path.insert(0, sys.argv[3])
import patch_bootimg_args as p
try:
    plain = p.materialize_seed(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
    meta = p.inspect_dbr(plain)
except (OSError, RuntimeError) as exc:
    sys.exit(f"ERROR: {exc}")
print(meta["logical_bytes"] // (1024**3))
PY
    )
    PATCH_SEED="$CUSTOM_SEED"
    if [[ -f "$TMP_DIR/seed.dbr" ]]; then
        PATCH_SEED="$TMP_DIR/seed.dbr"
    fi
    SEED_LABEL="${SEED_GIB} GiB (custom seed: $(basename "$CUSTOM_SEED"))"
    echo "  Custom Data seed: ${SEED_LABEL}"
fi

if [[ "$INIT_DATA" -eq 1 ]]; then
    echo ""
    echo "========================================================================"
    echo "  WARNING: --init-data (data-reset=1) MODE"
    echo "  This initializes the ${SEED_LABEL} SHNGDATA persistent APFS Data volume"
    echo "  on p16 unixnu (starting at offset 20 GiB). If macOS Data already exists"
    echo "  on this tablet, ALL macOS user files/apps inside SHNGDATA will be WIPED."
    echo "  (Android userdata and the 16.4 GiB SHNGROOT OS image are untouched.)"
    echo "========================================================================"
    if [[ "$DRY_RUN" -eq 0 && "$ASSUME_YES" -eq 0 ]]; then
        printf "Type 'INIT-DATA' to continue: "
        read -r CONFIRM
        if [[ "$CONFIRM" != "INIT-DATA" ]]; then
            echo "Aborted."
            exit 1
        fi
    fi
fi

if [[ "$INIT_DATA" -eq 1 || -n "$CUSTOM_SEED" ]]; then
    if [[ -z "$TMP_DIR" ]]; then
        TMP_DIR="$(mktemp -d)"
    fi
    BOOT_IMG="${TMP_DIR}/opd2515-macos-27.3-boot-patched.img"
    PATCH_ARGS=()
    if [[ -n "$CUSTOM_SEED" ]]; then
        PATCH_ARGS+=(--replace-seed "$PATCH_SEED")
    fi
    if [[ "$INIT_DATA" -eq 1 ]]; then
        PATCH_ARGS+=(--add-arg "data-reset=1")
    fi
    echo "Preparing temporary patched boot image..."
    python3 "${REPO_DIR}/scripts/patch_bootimg_args.py" "$BASE_IMG" "$BOOT_IMG" "${PATCH_ARGS[@]}"
fi

if [[ "$DECOMPRESS_ONLY" -eq 1 ]]; then
    echo "Done (--decompress-only)."
    exit 0
fi

if ! command -v fastboot >/dev/null 2>&1; then
    echo "ERROR: fastboot not found in PATH. Install Android Platform-Tools first." >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 not found in PATH (required for GBL vs ABL Fastboot verification)." >&2
    exit 1
fi

echo "[3/4] Checking GBL Fastboot device readiness..."
FB_PROBE_JSON=$(python3 "${REPO_DIR}/scripts/fastboot_guard.py" probe --timeout 4.0 --json) || true
eval "$(python3 - "$FB_PROBE_JSON" <<'PY'
import json, shlex, sys
try:
    data = json.loads(sys.argv[1])
    if not isinstance(data, dict):
        raise TypeError("expected JSON object")
except Exception:
    data = {"ok": False, "status": "probe_error", "devices": [], "product": "", "abl_markers": {}, "message": "fastboot_guard probe failed to return valid JSON"}
devs_list = data.get("devices") or []
devs = " | ".join(devs_list)
first_serial = ""
if len(devs_list) == 1 and isinstance(devs_list[0], str):
    toks = devs_list[0].strip().split()
    if toks:
        first_serial = toks[0]
markers = ", ".join(f"{k}={v}" for k, v in (data.get("abl_markers") or {}).items())
for k, v in (
    ("FB_OK", "1" if data.get("ok") else "0"),
    ("FB_STATUS", str(data.get("status") or "probe_error")),
    ("FB_DEVS", devs),
    ("FB_SERIAL", first_serial),
    ("FB_PROD", str(data.get("product") or "")),
    ("FB_MARKERS", markers),
    ("FB_MSG", str(data.get("message") or "")),
):
    print(f"{k}={shlex.quote(v)}")
PY
)"

if [[ "$FB_STATUS" == "no_device" ]]; then
    echo "ERROR: No GBL Fastboot device detected." >&2
    echo "  How to enter GBL Fastboot (stock Android ABL Fastboot is NOT supported):" >&2
    echo "    1. Power off your OPPO Pad Mini." >&2
    echo "    2. Hold Volume Up (Vol+), then press Power until 'Entering Boot Menu' appears; release keys & wait 3s." >&2
    echo "    3. In 'Boot Menu', use Volume keys to highlight 'Enter Fastboot' and press Power." >&2
    echo "    4. When 'FASTBOOT MODE' appears, connect USB-C and re-run this script." >&2
    exit 1
fi

if [[ -n "$FB_DEVS" ]]; then
    echo "  Detected: $FB_DEVS"
fi
if [[ -n "$FB_PROD" ]]; then
    echo "  Fastboot product: $FB_PROD"
fi

if [[ "$FB_OK" != "1" ]]; then
    if [[ "$FB_STATUS" == "abl_fastboot" ]]; then
        echo "ERROR: Refusing to boot — detected Android ABL Fastboot (${FB_MARKERS}) despite product=${FB_PROD}!" >&2
        echo "  GBL SuperFb (BDS.efi) NEVER publishes current-slot/unlocked/is-userspace." >&2
        echo "  Sending 'fastboot boot' to Android ABL Fastboot fails to launch UniXNU.efi and can trigger A/B slot failover into a 900E crashdump loop (Issue #118)." >&2
        echo "  How to enter real GBL Fastboot:" >&2
        echo "    1. Do NOT use ADB bootloader reboot or Power + Vol-." >&2
        echo "    2. Power off -> hold Volume Up (Vol+) + Power -> release at 'Entering Boot Menu' -> wait 3s -> select 'Enter Fastboot'." >&2
    elif [[ "$FB_STATUS" == "fastbootd" ]]; then
        echo "ERROR: Refusing to boot — detected Android userspace fastbootd (${FB_MARKERS}), NOT GBL Fastboot!" >&2
        echo "  Power off -> hold Volume Up (Vol+) + Power -> Boot Menu -> Enter Fastboot." >&2
    else
        echo "ERROR: ${FB_MSG}" >&2
    fi
    exit 1
fi
echo "  GBL SuperFb verified: no Android ABL/fastbootd markers (current-slot/unlocked/is-userspace absent)"

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[4/4] Dry-run OK. Command that would run:"
    echo "  fastboot boot \"$BOOT_IMG\""
    exit 0
fi

if [[ "$INIT_DATA" -eq 1 ]]; then
    echo "[4/4] Booting macOS 27.3 with data-reset=1 (first-time ${SEED_LABEL} SHNGDATA init)..."
    if [[ -n "$CUSTOM_SEED" ]]; then
        echo "  After macOS reaches desktop, reboot once and run: bash scripts/boot_macos.sh --seed \"$CUSTOM_SEED\""
    else
        echo "  After macOS reaches desktop, reboot once and use normal 'bash scripts/boot_macos.sh' from now on."
    fi
else
    echo "[4/4] Booting macOS 27.3 in RAM (zero writes to boot_a/efisp/GPT)..."
fi
fastboot boot "$BOOT_IMG"

POST_BOOT_CHECK_SEC="${OPD_POST_BOOT_CHECK_SEC:-8.0}"
POST_BOOT_POLL_SEC="${OPD_POST_BOOT_POLL_SEC:-0.5}"
TARGET_FB_SERIAL="${ANDROID_SERIAL:-${FB_SERIAL:-}}"
if [[ "$POST_BOOT_CHECK_SEC" != "0" ]]; then
    # Bounded poll distinguishing slow USB handoff from a device stuck in Fastboot (Issue #339).
    # Never auto-resends `fastboot boot` or `--init-data`, and never treats enumeration errors as disconnected.
    POST_BOOT_RC=0
    POST_BOOT_OUT=$(python3 - "$POST_BOOT_CHECK_SEC" "$POST_BOOT_POLL_SEC" "$TARGET_FB_SERIAL" <<'PY'
import math, subprocess, sys, time

try:
    budget = float(sys.argv[1])
except ValueError:
    budget = 8.0
if not math.isfinite(budget):
    budget = 8.0
if budget <= 0.0:
    print("LEFT_FASTBOOT skipped=1")
    raise SystemExit(0)
try:
    poll_arg = float(sys.argv[2])
except ValueError:
    poll_arg = 0.5
if not math.isfinite(poll_arg) or poll_arg <= 0.0:
    poll_arg = 0.5
poll = max(0.05, min(poll_arg, max(budget / 2.0, 0.05)))
target = sys.argv[3].strip()

start = time.monotonic()
deadline = start + max(budget, 0.0)
last_match = ""
last_err = ""
checked = 0

while True:
    now = time.monotonic()
    rem = deadline - now
    if checked == 0:
        initial_wait = min(poll, max(rem, 0.0))
        if initial_wait > 0:
            time.sleep(initial_wait)
    checked += 1
    cmd_timeout = max(1.0, min(3.0, deadline - time.monotonic() + 1.0))
    try:
        r = subprocess.run(
            ["fastboot", "devices"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=cmd_timeout,
        )
    except Exception as exc:
        last_err = str(exc)
        last_match = ""
    else:
        if r.returncode != 0:
            last_err = (r.stderr or r.stdout or f"rc={r.returncode}").strip()
            last_match = ""
        else:
            last_err = ""
            matched = []
            for raw in r.stdout.splitlines():
                line = raw.strip()
                if not line:
                    continue
                toks = line.split()
                if len(toks) < 2:
                    continue
                if not target or toks[0] == target:
                    matched.append(line)
            if not matched:
                print(f"LEFT_FASTBOOT elapsed={time.monotonic() - start:.2f}s checks={checked}")
                raise SystemExit(0)
            last_match = " | ".join(matched)

    now = time.monotonic()
    if now >= deadline:
        if last_match:
            print(f"STILL_ENUMERATED {last_match}")
            raise SystemExit(1)
        print(f"ENUM_ERROR {last_err or 'fastboot devices failed'}")
        raise SystemExit(2)
    time.sleep(min(poll, max(0.0, deadline - now)))
PY
    ) || POST_BOOT_RC=$?
    if [[ "$POST_BOOT_RC" -eq 1 && "$POST_BOOT_OUT" == STILL_ENUMERATED\ * ]]; then
        STILL_FB="${POST_BOOT_OUT#STILL_ENUMERATED }"
        echo "" >&2
        echo "ERROR: Device is STILL enumerated in Fastboot (${STILL_FB}) ${POST_BOOT_CHECK_SEC}s after 'fastboot boot' returned OKAY!" >&2
        echo "  Real GBL SuperFb disconnects USB Fastboot upon launching UniXNU.efi." >&2
        echo "  STOP HERE: do NOT blindly repeat '--init-data' or repeatedly force-reboot (risk of A/B slot failover to 900E)." >&2
        echo "  Verify you entered GBL Fastboot (Vol+ + Power -> Boot Menu -> Enter Fastboot) and check the boot image integrity." >&2
        exit 1
    elif [[ "$POST_BOOT_RC" -ne 0 ]]; then
        ENUM_ERR="${POST_BOOT_OUT#ENUM_ERROR }"
        echo "" >&2
        echo "WARN: Unable to confirm Fastboot USB disconnect within ${POST_BOOT_CHECK_SEC}s (${ENUM_ERR})." >&2
        echo "  STOP before retrying: check USB serial console or 'fastboot devices' manually — do NOT blindly repeat '--init-data'." >&2
        exit 1
    fi
fi

if [[ "$LOG_CAPTURE" -eq 1 ]]; then
    if [[ -z "$LOG_FILE" ]]; then
        LOG_FILE="opd2515-boot-$(date +%Y%m%d-%H%M%S).log"
    fi
    echo ""
    echo "[log] Waiting for USB-C CDC-ACM console -> $LOG_FILE (Ctrl+C to stop)..."
    if [[ "$(uname -s)" == "Darwin" && -f "${REPO_DIR}/scripts/usb_console.py" ]]; then
        python3 "${REPO_DIR}/scripts/usb_console.py" --wait 30 --log "$LOG_FILE" || true
    elif [[ -f "${REPO_DIR}/scripts/collect_logs.py" ]]; then
        sleep 8
        python3 "${REPO_DIR}/scripts/collect_logs.py" --serial-only --watch 60 --out "${LOG_FILE%.log}.zip" || true
    else
        echo "[log] WARN: no serial console helper found under ${REPO_DIR}/scripts/" >&2
    fi
fi
