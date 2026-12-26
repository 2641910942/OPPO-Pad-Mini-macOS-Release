#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install, uninstall, or remotely deploy the Data-volume SkyLight Display Override
# (`DisplayVendorID-610/DisplayProductID-2515`) enabling 2.5x / 2.625x HiDPI scaling
# on OPPO Pad Mini (OPD2515) without modifying the Sealed System Volume (SSV).
#
# Usage:
#   # On the tablet itself (as root / sudo; --dry-run does not require root):
#   sudo bash install-opd-display-override.sh [--dry-run]
#   sudo bash install-opd-display-override.sh --uninstall [--force] [--dry-run]
#
#   # From Mac host (StrictHostKeyChecking=yes requires host in ~/.ssh/known_hosts;
#   # passing --sudo-file or OPD_SUDO_PW strictly requires an explicit --host):
#   bash install-opd-display-override.sh --deploy [--host macos@<addr>] [--sudo-file <path>] [--dry-run]
#   bash install-opd-display-override.sh --deploy --uninstall [--host macos@<addr>] [--sudo-file <path>] [--force] [--dry-run]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SRC_PLIST="${SCRIPT_DIR}/DisplayVendorID-610/DisplayProductID-2515"

OVERRIDE_DIR="/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610"
DST_PLIST="${OVERRIDE_DIR}/DisplayProductID-2515"
BAK_PLIST="${OVERRIDE_DIR}/DisplayProductID-2515.pre-opd-override.bak"
REMOTE_LOCK_FILE="/var/run/opd-display-override.lock"
LOCK_FILE="${OPD_OVERRIDE_LOCK_FILE:-${REMOTE_LOCK_FILE}}"
ACTIVATION_NOTE="NOTE: Log out and back in (or restart WindowServer / reboot) for the display override change to take effect."

DEPLOY=0
UNINSTALL=0
DRY_RUN=0
FORCE=0
SSH_HOST=""
SUDO_FILE=""

while [ $# -gt 0 ]; do
    case "$1" in
        --deploy) DEPLOY=1; shift ;;
        --uninstall) UNINSTALL=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --force) FORCE=1; shift ;;
        --host)
            [ $# -ge 2 ] || { echo "ERROR: --host requires an argument" >&2; exit 2; }
            SSH_HOST="$2"; shift 2
            ;;
        --sudo-file)
            [ $# -ge 2 ] || { echo "ERROR: --sudo-file requires an argument" >&2; exit 2; }
            SUDO_FILE="$2"; shift 2
            ;;
        -h|--help)
            sed -n '2,15p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

# Acquire an exclusive kernel advisory lock (auto-released on exit, SIGKILL, or disconnect),
# clear FD_CLOEXEC so the lock FD persists across exec, then exec the critical section.
LOCK_EXEC_PERL='
my $lock = shift @ARGV;
sysopen(my $fh, $lock, O_RDWR | O_CREAT | O_NOFOLLOW, 0600)
    or die "ERROR: cannot open lock $lock: $!\n";
flock($fh, LOCK_EX)
    or die "ERROR: cannot flock $lock: $!\n";
fcntl($fh, F_SETFD, 0)
    or die "ERROR: cannot clear FD_CLOEXEC on $lock: $!\n";
exec(@ARGV)
    or die "ERROR: exec failed for $ARGV[0]: $!\n";
'

# Single-source-of-truth root install critical section (runs inside LOCK_EX for both local and remote).
INSTALL_CRITICAL_SH='
set -eu
staged="$1"
expected_sha="$2"
override_dir="/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610"
dst_plist="${override_dir}/DisplayProductID-2515"
bak_plist="${override_dir}/DisplayProductID-2515.pre-opd-override.bak"
tmp_plist=""
bak_tmp=""
cleanup_root() {
    if [ -n "$tmp_plist" ]; then
        rm -f -- "$tmp_plist" >/dev/null 2>&1 || true
    fi
    if [ -n "$bak_tmp" ]; then
        rm -f -- "$bak_tmp" >/dev/null 2>&1 || true
    fi
}
trap cleanup_root EXIT INT TERM

if [ -f "$dst_plist" ]; then
    dst_sha="$(shasum -a 256 "$dst_plist" | awk "{print \$1}")"
    if [ "$dst_sha" = "$expected_sha" ]; then
        echo "PASS: OPD2515 display override already installed at ${dst_plist} (SHA-256: ${expected_sha})."
        exit 0
    fi
    if [ ! -e "$bak_plist" ]; then
        echo "==> Backing up existing display override to ${bak_plist}..."
        bak_tmp="$(mktemp "${override_dir}/.DisplayProductID-2515.bak.XXXXXX")"
        cp "$dst_plist" "$bak_tmp"
        chmod 0644 "$bak_tmp"
        chown root:wheel "$bak_tmp"
        cmp -s "$dst_plist" "$bak_tmp"
        mv -n "$bak_tmp" "$bak_plist"
        if [ -e "$bak_tmp" ]; then
            rm -f -- "$bak_tmp"
        fi
        bak_tmp=""
    else
        echo "==> Preserving existing original backup at ${bak_plist}."
    fi
fi

mkdir -p "$override_dir"
tmp_plist="$(mktemp "${override_dir}/.DisplayProductID-2515.tmp.XXXXXX")"
cp "$staged" "$tmp_plist"
plutil -lint "$tmp_plist" >/dev/null
chmod 0644 "$tmp_plist"
chown root:wheel "$tmp_plist"
mv -f "$tmp_plist" "$dst_plist"
tmp_plist=""
echo "PASS: Installed OPD2515 display override to ${dst_plist} (SHA-256: ${expected_sha})."
'

# Single-source-of-truth root uninstall critical section (runs inside LOCK_EX for both local and remote).
UNINSTALL_CRITICAL_SH='
set -eu
expected_sha="$1"
force="$2"
override_dir="/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610"
dst_plist="${override_dir}/DisplayProductID-2515"
bak_plist="${override_dir}/DisplayProductID-2515.pre-opd-override.bak"

if [ ! -e "$dst_plist" ]; then
    if [ -f "$bak_plist" ]; then
        if [ "$force" -ne 1 ]; then
            echo "ERROR: refusing to restore ${bak_plist}: ${dst_plist} is absent (cannot verify ownership of active override). Re-run with --force to restore backup." >&2
            exit 1
        fi
        echo "==> Restoring pre-existing display override from ${bak_plist} (--force)..."
        mv -f "$bak_plist" "$dst_plist"
        echo "PASS: Restored original display override to ${dst_plist}."
        exit 0
    fi
    if [ -d "$override_dir" ]; then
        rmdir "$override_dir" 2>/dev/null || true
    fi
    echo "PASS: OPD2515 display override is already absent (${dst_plist})."
    exit 0
fi

dst_sha="$(shasum -a 256 "$dst_plist" | awk "{print \$1}")"
if [ "$force" -ne 1 ]; then
    if [ -z "$expected_sha" ] || [ "$dst_sha" != "$expected_sha" ]; then
        echo "ERROR: refusing to uninstall ${dst_plist}: current SHA-256 (${dst_sha}) does not match repository plist (${expected_sha:-unknown}); refusing to overwrite or delete a custom/third-party override. Re-run with --force to override." >&2
        exit 1
    fi
fi

if [ -f "$bak_plist" ]; then
    echo "==> Restoring pre-existing display override from ${bak_plist}..."
    mv -f "$bak_plist" "$dst_plist"
    echo "PASS: Restored original display override to ${dst_plist}."
    exit 0
fi

echo "==> Removing ${dst_plist}..."
rm -f "$dst_plist"
if [ -d "$override_dir" ]; then
    rmdir "$override_dir" 2>/dev/null || true
fi
echo "PASS: Uninstalled OPD2515 display override."
'

sha256_file() {
    shasum -a 256 "$1" | awk '{print $1}'
}

validate_source_plist() {
    if [ ! -f "$SRC_PLIST" ]; then
        echo "ERROR: source display override plist not found: ${SRC_PLIST}" >&2
        exit 1
    fi
    plutil -lint "$SRC_PLIST" >/dev/null
}

resolve_source_sha256() {
    if [ -f "$SRC_PLIST" ]; then
        validate_source_plist
        sha256_file "$SRC_PLIST"
        return 0
    fi
    if [ "$UNINSTALL" -eq 1 ] && [ "$FORCE" -eq 1 ]; then
        printf ''
        return 0
    fi
    echo "ERROR: source display override plist not found: ${SRC_PLIST}" >&2
    exit 1
}

install_local() {
    local src_sha
    src_sha="$(resolve_source_sha256)"

    if [ "$DRY_RUN" -eq 1 ]; then
        if [ "$UNINSTALL" -eq 1 ]; then
            echo "DRY-RUN: local uninstall"
            echo "  Target:        ${DST_PLIST}"
            echo "  Backup path:   ${BAK_PLIST}"
            echo "  Lock file:     ${LOCK_FILE} (flock LOCK_EX)"
            echo "  Source plist:  ${SRC_PLIST} (SHA-256: ${src_sha:-<unavailable>})"
            echo "  Force delete:  ${FORCE}"
            if [ ! -e "$DST_PLIST" ]; then
                if [ -f "$BAK_PLIST" ]; then
                    if [ "$FORCE" -eq 1 ]; then
                        echo "  Planned action: acquire ${LOCK_FILE}; target absent and --force set; atomically restore ${BAK_PLIST} -> ${DST_PLIST}"
                    else
                        echo "  Planned action: acquire ${LOCK_FILE}; target absent while backup exists; refuse restore without --force"
                    fi
                else
                    echo "  Planned action: acquire ${LOCK_FILE}; target absent (idempotent no-op; prune empty ${OVERRIDE_DIR} if present)"
                fi
            else
                local cur_sha=""
                if [ -r "$DST_PLIST" ]; then
                    cur_sha="$(sha256_file "$DST_PLIST")"
                fi
                echo "  Planned step 1: acquire exclusive flock on ${LOCK_FILE}"
                echo "  Planned step 2: verify ${DST_PLIST} SHA-256 matches ${src_sha:-<required>} (or --force); refuse if modified by third party"
                if [ -f "$BAK_PLIST" ]; then
                    echo "  Planned step 3: once ownership is verified, atomically restore ${BAK_PLIST} -> ${DST_PLIST}"
                else
                    echo "  Planned step 3: once ownership is verified, remove ${DST_PLIST} and prune empty ${OVERRIDE_DIR}"
                fi
                if [ -n "$cur_sha" ] && [ -n "$src_sha" ]; then
                    if [ "$cur_sha" = "$src_sha" ]; then
                        echo "  Current status: target SHA-256 matches repo plist (${cur_sha})"
                    else
                        echo "  Current status: target SHA-256 (${cur_sha}) differs from repo plist (would refuse unless --force)"
                    fi
                fi
            fi
            echo "$ACTIVATION_NOTE"
            return 0
        fi

        echo "DRY-RUN: local install"
        echo "  Source plist:  ${SRC_PLIST}"
        echo "  Source SHA256: ${src_sha}"
        echo "  Target:        ${DST_PLIST}"
        echo "  Backup path:   ${BAK_PLIST}"
        echo "  Lock file:     ${LOCK_FILE} (flock LOCK_EX)"
        if [ -f "$DST_PLIST" ] && [ -r "$DST_PLIST" ]; then
            local cur_sha
            cur_sha="$(sha256_file "$DST_PLIST")"
            if [ "$cur_sha" = "$src_sha" ]; then
                echo "  Planned action: acquire ${LOCK_FILE}; target already matches repo SHA-256 (idempotent no-op)"
            else
                echo "  Planned step 1: acquire exclusive flock on ${LOCK_FILE}"
                if [ ! -e "$BAK_PLIST" ]; then
                    echo "  Planned step 2: atomically back up existing ${DST_PLIST} (SHA-256: ${cur_sha}) via mktemp + chmod 0644 + chown root:wheel + cmp -s + mv -n -> ${BAK_PLIST}"
                else
                    echo "  Planned step 2: preserve existing backup ${BAK_PLIST}"
                fi
                echo "  Planned step 3: write temp file in ${OVERRIDE_DIR}, validate with plutil -lint, chmod 0644, chown root:wheel, atomic mv -f -> ${DST_PLIST}"
            fi
        else
            echo "  Planned step 1: acquire exclusive flock on ${LOCK_FILE} and ensure directory ${OVERRIDE_DIR} exists"
            echo "  Planned step 2: if target exists with different SHA-256 and no backup exists, atomically publish backup via mktemp + cmp -s + mv -n -> ${BAK_PLIST}"
            echo "  Planned step 3: write temp file in ${OVERRIDE_DIR}, validate with plutil -lint, chmod 0644, chown root:wheel, atomic mv -f -> ${DST_PLIST}"
        fi
        echo "$ACTIVATION_NOTE"
        return 0
    fi

    if [ "$(id -u)" -ne 0 ]; then
        echo "ERROR: local install/uninstall requires root (run with sudo)." >&2
        exit 1
    fi

    if [ "$UNINSTALL" -eq 1 ]; then
        /usr/bin/perl -MFcntl=:DEFAULT,:flock -e "$LOCK_EXEC_PERL" \
            "$LOCK_FILE" /bin/sh -c "$UNINSTALL_CRITICAL_SH" _ "$src_sha" "$FORCE"
    else
        /usr/bin/perl -MFcntl=:DEFAULT,:flock -e "$LOCK_EXEC_PERL" \
            "$LOCK_FILE" /bin/sh -c "$INSTALL_CRITICAL_SH" _ "$SRC_PLIST" "$src_sha"
    fi
    echo "$ACTIVATION_NOTE"
}

discover_repo_ssh_target() {
    local harness="${REPO_ROOT}/scripts/ui_harness.py"
    if [ ! -f "$harness" ]; then
        printf ''
        return 0
    fi
    python3 - "${REPO_ROOT}/scripts" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from ui_harness import discover_en1_ssh_target
_, t = discover_en1_ssh_target(10.0)
print("macos@" + t if t else "")
PY
}

report_ssh_hostkey_hint() {
    local rc="$1"
    local target="$2"
    if [ "$rc" -eq 255 ]; then
        echo "ERROR: SSH failed (rc=255). StrictHostKeyChecking=yes requires ${target} to be present and verified in ~/.ssh/known_hosts; first run \`ssh ${target}\` interactively to verify its host key fingerprint." >&2
    fi
}

deploy_remote() {
    local has_sudo_pw=0
    local sudo_pw=""
    if [ -n "$SUDO_FILE" ]; then
        has_sudo_pw=1
    elif [ -n "${OPD_SUDO_PW:-}" ]; then
        has_sudo_pw=1
    fi

    if [ "$has_sudo_pw" -eq 1 ] && [ -z "$SSH_HOST" ]; then
        echo "ERROR: --sudo-file and OPD_SUDO_PW require an explicit --host macos@<addr> (auto-discovery is disabled when supplying a sudo password)." >&2
        exit 2
    fi

    if [ -n "$SUDO_FILE" ]; then
        if [ ! -r "$SUDO_FILE" ]; then
            echo "ERROR: cannot read sudo password file: ${SUDO_FILE}" >&2
            exit 1
        fi
        sudo_pw="$(cat "$SUDO_FILE")"
    elif [ -n "${OPD_SUDO_PW:-}" ]; then
        sudo_pw="${OPD_SUDO_PW}"
    fi

    local src_sha
    src_sha="$(resolve_source_sha256)"

    local target="$SSH_HOST"
    local auto_discovered=0
    if [ -z "$target" ]; then
        if [ "$DRY_RUN" -eq 1 ]; then
            target="<auto-discover via ${REPO_ROOT}/scripts/ui_harness.py>"
        else
            target="$(discover_repo_ssh_target)"
            auto_discovered=1
        fi
    fi
    if [ -z "$target" ]; then
        echo "ERROR: could not discover tablet SSH target via ${REPO_ROOT}/scripts/ui_harness.py; pass --host macos@<addr>" >&2
        exit 1
    fi
    if [ "$auto_discovered" -eq 1 ]; then
        echo "==> Auto-discovered tablet SSH target: ${target}"
    fi

    if [ "$DRY_RUN" -eq 1 ]; then
        if [ "$UNINSTALL" -eq 1 ]; then
            echo "DRY-RUN: remote uninstall"
            echo "  Target host:   ${target}"
            echo "  SSH policy:    StrictHostKeyChecking=yes (host must already be verified in ~/.ssh/known_hosts)"
            echo "  Target path:   ${DST_PLIST}"
            echo "  Backup path:   ${BAK_PLIST}"
            echo "  Lock file:     ${REMOTE_LOCK_FILE} (flock LOCK_EX)"
            echo "  Source plist:  ${SRC_PLIST} (SHA-256: ${src_sha:-<unavailable>})"
            echo "  Force delete:  ${FORCE}"
            echo "  Planned step 1: via sudo, acquire exclusive flock on ${REMOTE_LOCK_FILE}"
            echo "  Planned step 2: verify ${DST_PLIST} SHA-256 == ${src_sha:-<required>} (or --force) before modifying target (even if ${BAK_PLIST} exists)"
            echo "  Planned step 3: once ownership is verified, atomically restore ${BAK_PLIST} -> ${DST_PLIST} if present, otherwise delete ${DST_PLIST} and prune empty ${OVERRIDE_DIR}"
            echo "$ACTIVATION_NOTE"
            return 0
        fi

        echo "DRY-RUN: remote install"
        echo "  Target host:   ${target}"
        echo "  SSH policy:    StrictHostKeyChecking=yes (host must already be verified in ~/.ssh/known_hosts)"
        echo "  Source plist:  ${SRC_PLIST}"
        echo "  Source SHA256: ${src_sha}"
        echo "  Target path:   ${DST_PLIST}"
        echo "  Backup path:   ${BAK_PLIST}"
        echo "  Lock file:     ${REMOTE_LOCK_FILE} (flock LOCK_EX)"
        echo "  Planned step 1: single SSH invocation creates private remote dir via mktemp -d /tmp/opd-display-override.XXXXXX, registers EXIT/INT/TERM/HUP trap immediately, then chmod 700"
        echo "  Planned step 2: decode base64 plist positional argument (keeping stdin exclusively for sudo -S), verify remote SHA-256 + plutil -lint before sudo"
        echo "  Planned step 3: via sudo, acquire exclusive flock on ${REMOTE_LOCK_FILE}; skip if target SHA-256 matches; otherwise atomically publish backup via mktemp + chmod 0644 + chown root:wheel + cmp -s + mv -n -> ${BAK_PLIST}, then stage same-dir temp file, plutil -lint, chmod 0644, chown root:wheel, atomic mv -f -> ${DST_PLIST}"
        echo "  Planned step 4: remote EXIT trap unconditionally removes private staging dir on success or failure"
        echo "$ACTIVATION_NOTE"
        return 0
    fi

    local ssh_opts=(-o BatchMode=yes -o StrictHostKeyChecking=yes -o ConnectTimeout=8)
    if [[ "$target" == *:* ]]; then
        ssh_opts=(-6 "${ssh_opts[@]}")
    fi

    local rc=0
    if [ "$UNINSTALL" -eq 1 ]; then
        echo "==> Uninstalling OPD2515 display override on ${target}..."
        local remote_invocation
        remote_invocation="/usr/bin/perl -MFcntl=:DEFAULT,:flock -e $(printf '%q' "$LOCK_EXEC_PERL") $(printf '%q' "$REMOTE_LOCK_FILE") /bin/sh -c $(printf '%q' "$UNINSTALL_CRITICAL_SH") _ $(printf '%q' "$src_sha") $(printf '%q' "$FORCE")"
        if [ -n "$sudo_pw" ]; then
            printf '%s\n' "$sudo_pw" | ssh "${ssh_opts[@]}" "$target" "sudo -S -p '' ${remote_invocation}" || rc=$?
        else
            ssh -t "${ssh_opts[@]}" "$target" "sudo ${remote_invocation}" || rc=$?
        fi
        if [ "$rc" -ne 0 ]; then
            report_ssh_hostkey_hint "$rc" "$target"
            exit "$rc"
        fi
        echo "$ACTIVATION_NOTE"
        return 0
    fi

    echo "==> Deploying OPD2515 display override to ${target} (SHA-256: ${src_sha})..."
    local plist_b64
    plist_b64="$(/usr/bin/base64 < "$SRC_PLIST" | tr -d '\r\n')"
    local use_sudo_stdin="0"
    if [ -n "$sudo_pw" ]; then
        use_sudo_stdin="1"
    fi

    local remote_outer_cmd='
set -eu
plist_b64="$1"
expected_sha="$2"
use_sudo_stdin="$3"
lock_perl="$4"
lock_file="$5"
root_cmd="$6"

stage_dir=""
cleanup_stage() {
    if [ -n "${stage_dir:-}" ]; then
        rm -rf -- "$stage_dir" >/dev/null 2>&1 || true
    fi
}
stage_dir="$(mktemp -d /tmp/opd-display-override.XXXXXX)"
trap cleanup_stage EXIT INT TERM HUP
chmod 700 "$stage_dir"

staged="${stage_dir}/DisplayProductID-2515"
(umask 077 && printf "%s" "$plist_b64" | /usr/bin/base64 -D > "$staged")

actual_sha="$(shasum -a 256 "$staged" | awk "{print \$1}")"
if [ "$actual_sha" != "$expected_sha" ]; then
    echo "ERROR: remote staged SHA-256 mismatch (got ${actual_sha}, expected ${expected_sha})" >&2
    exit 1
fi
plutil -lint "$staged" >/dev/null

if [ "$use_sudo_stdin" = "1" ]; then
    sudo -S -p "" /usr/bin/perl -MFcntl=:DEFAULT,:flock -e "$lock_perl" "$lock_file" /bin/sh -c "$root_cmd" _ "$staged" "$expected_sha"
else
    sudo /usr/bin/perl -MFcntl=:DEFAULT,:flock -e "$lock_perl" "$lock_file" /bin/sh -c "$root_cmd" _ "$staged" "$expected_sha"
fi
'

    local remote_outer_invocation
    remote_outer_invocation="/bin/sh -c $(printf '%q' "$remote_outer_cmd") _ $(printf '%q' "$plist_b64") $(printf '%q' "$src_sha") $(printf '%q' "$use_sudo_stdin") $(printf '%q' "$LOCK_EXEC_PERL") $(printf '%q' "$REMOTE_LOCK_FILE") $(printf '%q' "$INSTALL_CRITICAL_SH")"
    if [ -n "$sudo_pw" ]; then
        printf '%s\n' "$sudo_pw" | ssh "${ssh_opts[@]}" "$target" "${remote_outer_invocation}" || rc=$?
    else
        ssh -t "${ssh_opts[@]}" "$target" "${remote_outer_invocation}" || rc=$?
    fi
    if [ "$rc" -ne 0 ]; then
        report_ssh_hostkey_hint "$rc" "$target"
        exit "$rc"
    fi
    echo "$ACTIVATION_NOTE"
}

if [ "$DEPLOY" -eq 1 ]; then
    deploy_remote
else
    install_local
fi
