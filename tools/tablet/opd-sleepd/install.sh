#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# install.sh install <path of the built opd-sleepd> [opd-sleepd options] | ensure <path> | remove | status      run on the tablet as root
# Puts automatic sleep in place of org.unixnu.desktop-awake (caffeinate, which keeps the tablet awake for good). "remove" brings that back.

L=org.unixnu.opd-sleepd
OLD=org.unixnu.desktop-awake

if [ "$(id -u)" = 0 ]; then
    PATH=/usr/bin:/bin:/usr/sbin:/sbin
    export PATH
    ROOT=""
    LAUNCHCTL=/bin/launchctl
    SYSCTL=/usr/sbin/sysctl
    PLUTIL=/usr/bin/plutil
    INSTALL_BIN=/usr/bin/install
    IS_ROOT=1
    DWELL_S=1
    STALE_LOCK_AGE_S=3
    LOCK_DIR="/var/run/opd-sleepd.install.lock"
elif [ -n "${OPD_SLEEPD_TEST_ROOT:-}" ]; then
    ROOT="$OPD_SLEEPD_TEST_ROOT"
    TEST_BIN="${OPD_SLEEPD_TEST_BIN:-}"
    LAUNCHCTL="${TEST_BIN:+$TEST_BIN/}launchctl"
    SYSCTL="${TEST_BIN:+$TEST_BIN/}sysctl"
    PLUTIL="${TEST_BIN:+$TEST_BIN/}plutil"
    INSTALL_BIN="${TEST_BIN:+$TEST_BIN/}install"
    [ -x "$LAUNCHCTL" ] || LAUNCHCTL=launchctl
    [ -x "$SYSCTL" ] || SYSCTL=sysctl
    [ -x "$PLUTIL" ] || PLUTIL=plutil
    [ -x "$INSTALL_BIN" ] || INSTALL_BIN=/usr/bin/install
    IS_ROOT=0
    DWELL_S="${OPD_SLEEPD_TEST_DWELL:-0.2}"
    STALE_LOCK_AGE_S="${OPD_SLEEPD_TEST_LOCK_AGE:-3}"
    LOCK_DIR="$ROOT/var/run/opd-sleepd.install.lock"
else
    echo "needs root" >&2
    exit 1
fi

PLIST_DIR="$ROOT/Library/LaunchDaemons"
BIN_DIR="$ROOT/usr/local/libexec"
STATE_DIR="$ROOT/Library/Application Support/org.unixnu.opd-sleepd"
P="$PLIST_DIR/$L.plist"
OLD_P="$PLIST_DIR/$OLD.plist"
B="$BIN_DIR/opd-sleepd"
LOG="$ROOT/var/log/opd-sleepd.log"
OPT_OUT="$STATE_DIR/disabled"
LOCK_HELD=0

release_lock() {
    if [ "$LOCK_HELD" = 1 ]; then
        LOCK_HELD=0
        owner=$(cat "$LOCK_DIR/pid" 2>/dev/null || true)
        if [ "$owner" = "$$" ]; then
            reclaim="$LOCK_DIR.release.$$"
            if mv "$LOCK_DIR" "$reclaim" 2>/dev/null; then
                rm -rf "$reclaim" 2>/dev/null || true
            fi
        fi
    fi
}

lock_age_ge() {
    mtime=$(stat -f %m "$1" 2>/dev/null || echo "")
    now=$(date +%s 2>/dev/null || echo "")
    case "$mtime" in ''|*[!0-9]*) return 1 ;; esac
    case "$now" in ''|*[!0-9]*) return 1 ;; esac
    [ "$mtime" -gt 0 ] && [ "$now" -ge "$mtime" ] && [ $((now - mtime)) -ge "$STALE_LOCK_AGE_S" ]
}

try_reclaim_stale_lock() {
    [ -d "$LOCK_DIR" ] || return 0
    reclaim_lock="$LOCK_DIR.reclaim"
    if ! mkdir "$reclaim_lock" 2>/dev/null; then
        # Reclaim an abandoned reclaim guard itself only if aged past grace.
        if lock_age_ge "$reclaim_lock"; then
            rm -rf "$reclaim_lock" 2>/dev/null || true
        fi
        return 0
    fi
    stale=0
    if [ -d "$LOCK_DIR" ]; then
        if [ -f "$LOCK_DIR/pid" ]; then
            holder=$(cat "$LOCK_DIR/pid" 2>/dev/null || true)
            case "$holder" in
                ''|0|0*|*[!0-9]*)
                    # Empty/zero/malformed pid file: only reclaim once aged past grace.
                    lock_age_ge "$LOCK_DIR" && stale=1
                    ;;
                *)
                    if ! kill -0 "$holder" 2>/dev/null; then
                        stale=1
                    fi
                    ;;
            esac
        else
            # Missing pid file (e.g. SIGKILL right after mkdir); reclaim once aged past grace.
            lock_age_ge "$LOCK_DIR" && stale=1
        fi
        if [ "$stale" = 1 ]; then
            mv "$LOCK_DIR" "$reclaim_lock/old" 2>/dev/null || true
        fi
    fi
    rm -rf "$reclaim_lock" 2>/dev/null || true
}

acquire_lock() {
    lock_parent=$(dirname "$LOCK_DIR")
    mkdir -p "$lock_parent" || { echo "could not create lock directory parent" >&2; exit 1; }
    i=0
    max_tries="${OPD_SLEEPD_LOCK_TRIES:-100}"
    [ "$IS_ROOT" = 1 ] && max_tries=100
    while ! mkdir "$LOCK_DIR" 2>/dev/null; do
        if [ "$i" -ge 1 ]; then
            try_reclaim_stale_lock
        fi
        i=$((i + 1))
        if [ "$i" -ge "$max_tries" ]; then
            echo "another opd-sleepd operation is in progress" >&2
            exit 1
        fi
        sleep 0.1
    done
    # Atomic pid-file write so concurrent waiters never observe a 0-byte truncated pid file.
    if printf '%s\n' "$$" > "$LOCK_DIR/.pid.$$" 2>/dev/null && mv -f "$LOCK_DIR/.pid.$$" "$LOCK_DIR/pid" 2>/dev/null; then
        LOCK_HELD=1
    else
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        echo "could not record lock owner pid" >&2
        exit 1
    fi
    trap 'release_lock' EXIT
    trap 'release_lock; exit 129' HUP
    trap 'release_lock; exit 130' INT
    trap 'release_lock; exit 143' TERM
}

validate_src() {
    src="$1"
    [ -f "$src" ] && [ -x "$src" ] && [ ! -L "$src" ] || { echo "no executable file at $src" >&2; exit 1; }
    [ "$src" -ef "$B" ] && { echo "give the built program, not the installed one" >&2; exit 1; }
}

is_running() {
    "$LAUNCHCTL" print "system/$1" 2>/dev/null | awk '
        !seen && $1 == "state" && $2 == "=" { seen = 1; found = ($3 == "running"); exit }
        END { exit !found }
    '
}

get_pid() {
    "$LAUNCHCTL" print "system/$1" 2>/dev/null | awk '
        !seen_state && $1 == "state" && $2 == "=" { seen_state = 1; run = ($3 == "running") }
        !pid && $1 == "pid" && $2 == "=" && $3 ~ /^[0-9]+$/ { pid = $3 }
        END { if (run && pid != "") print pid }
    '
}

# Wait until service $1 reports state = running (with PID != $2 when $2 is non-empty),
# then dwell DWELL_S and re-verify the same PID is still running (catches crash-on-exec).
wait_running() {
    svc="$1"
    avoid_pid="${2:-}"
    i=0
    pid=""
    while [ "$i" -lt 10 ]; do
        cand=$(get_pid "$svc")
        if [ -n "$cand" ] && [ "$cand" != "$avoid_pid" ]; then
            pid="$cand"
            break
        fi
        sleep 0.2
        i=$((i + 1))
    done
    [ -n "$pid" ] || return 1
    sleep "$DWELL_S"
    after=$(get_pid "$svc")
    [ -n "$after" ] && [ "$after" = "$pid" ]
}

wait_gone() {
    i=0
    while [ "$i" -lt 10 ]; do
        if ! "$LAUNCHCTL" print "system/$1" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

disable_old() {
    "$LAUNCHCTL" disable "system/$OLD" 2>/dev/null || true
    "$LAUNCHCTL" bootout "system/$OLD" 2>/dev/null || true
}

back() {   # the tablet stays awake as before
    "$LAUNCHCTL" enable "system/$OLD" 2>/dev/null || true
    if is_running "$OLD"; then
        return 0
    fi
    if "$LAUNCHCTL" print "system/$OLD" >/dev/null 2>&1; then
        "$LAUNCHCTL" kickstart -k "system/$OLD" 2>/dev/null || true
    elif [ -f "$OLD_P" ]; then
        "$LAUNCHCTL" bootstrap system "$OLD_P" 2>/dev/null || true
    fi
}

fail() {   # also when a new version was to replace one that ran
    rm -f "$P.new" "$B.new" "$B.prev"
    "$LAUNCHCTL" bootout "system/$L" 2>/dev/null || true
    rm -f "$P" "$B"
    back
    echo "$1, the tablet stays awake" >&2
    exit 1
}

install_binary() {
    src="$1"
    mkdir -p "$BIN_DIR" || return 1
    if [ "$IS_ROOT" = 1 ]; then
        "$INSTALL_BIN" -m 755 -o root -g wheel "$src" "$B.new" || { rm -f "$B.new"; return 1; }
    else
        "$INSTALL_BIN" -m 755 "$src" "$B.new" || { rm -f "$B.new"; return 1; }
    fi
    mv -f "$B.new" "$B" || { rm -f "$B.new"; return 1; }
}

backup_existing_binary() {
    rm -f "$B.prev"
    [ -f "$B" ] || return 0
    ln -f "$B" "$B.prev" 2>/dev/null || {
        cp -p "$B" "$B.prev" || { rm -f "$B.prev"; return 1; }
    }
}

xml_escape() {
    printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'
}

restart_service() {
    old_pid="$1"
    "$LAUNCHCTL" enable "system/$L" 2>/dev/null || true
    if "$LAUNCHCTL" print "system/$L" >/dev/null 2>&1; then
        if ! "$LAUNCHCTL" kickstart -k "system/$L" 2>/dev/null; then
            "$LAUNCHCTL" bootout "system/$L" 2>/dev/null || true
            wait_gone "$L" || return 1
            "$LAUNCHCTL" bootstrap system "$P" 2>/dev/null || return 1
        fi
    else
        "$LAUNCHCTL" bootstrap system "$P" 2>/dev/null || return 1
    fi
    wait_running "$L" "$old_pid"
}

do_install() {
    src="$1"
    shift
    validate_src "$src"
    state=$("$SYSCTL" -n kern.opd2515.sleep_status 2>&1 || true)
    case "$state" in
        "stage=2 "*) ;;
        *) echo "this kernel cannot do it: $state" >&2; exit 1 ;;
    esac

    if "$LAUNCHCTL" print "system/$L" >/dev/null 2>&1; then
        "$LAUNCHCTL" bootout "system/$L" 2>/dev/null || true
        wait_gone "$L" || fail "previous service did not unload"
    fi
    install_binary "$src" || fail "could not put it in place"

    args="<string>/usr/local/libexec/opd-sleepd</string>"
    for a in "$@"; do
        esc=$(xml_escape "$a")
        args="$args<string>$esc</string>"
    done
    mkdir -p "$PLIST_DIR" || fail "could not create LaunchDaemons directory"
    cat > "$P.new" <<X
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$L</string>
<key>ProgramArguments</key><array>$args</array>
<key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>ThrottleInterval</key><integer>30</integer>
<key>StandardOutPath</key><string>/var/log/opd-sleepd.log</string><key>StandardErrorPath</key><string>/var/log/opd-sleepd.log</string>
</dict></plist>
X
    if [ "$IS_ROOT" = 1 ]; then
        chown root:wheel "$P.new" || fail "could not set plist ownership"
    fi
    chmod 644 "$P.new" || fail "could not set plist permissions"
    "$PLUTIL" -lint "$P.new" >/dev/null || fail "the job is not valid"
    mv -f "$P.new" "$P" || fail "could not put plist in place"

    # The new one first: while both run the tablet only stays awake. Should it not start, the old one stays or comes back.
    "$LAUNCHCTL" enable "system/$L" 2>/dev/null || true
    "$LAUNCHCTL" bootstrap system "$P" 2>/dev/null || fail "could not bootstrap service"
    if wait_running "$L" ""; then
        rm -f "$OPT_OUT"
        disable_old
        echo "automatic sleep is on"
    else
        fail "it did not start ($LOG)"
    fi
}

do_ensure() {
    src="$1"
    validate_src "$src"
    if [ -f "$OPT_OUT" ]; then
        echo "automatic sleep opted out by user; keeping $OLD"
        exit 0
    fi
    state=$("$SYSCTL" -n kern.opd2515.sleep_status 2>&1 || true)
    case "$state" in
        "stage=2 "*) ;;
        *) echo "deep sleep not ready ($state); keeping current power daemon"; exit 0 ;;
    esac

    if [ -f "$P" ] && "$PLUTIL" -lint "$P" >/dev/null 2>&1; then
        if [ -f "$B" ] && cmp -s "$src" "$B" 2>/dev/null && is_running "$L"; then
            disable_old
            echo "automatic sleep is already up to date"
            exit 0
        fi
        old_pid=$(get_pid "$L")
        if ! backup_existing_binary; then
            echo "could not back up existing opd-sleepd; keeping current service untouched" >&2
            exit 1
        fi
        if ! install_binary "$src"; then
            rm -f "$B.prev"
            if is_running "$L"; then
                echo "could not update binary; keeping existing opd-sleepd running" >&2
                exit 1
            fi
            fail "could not update binary"
        fi
        if restart_service "$old_pid"; then
            rm -f "$B.prev"
            disable_old
            echo "automatic sleep updated"
            exit 0
        fi
        if [ -f "$B.prev" ] && mv -f "$B.prev" "$B" && restart_service ""; then
            echo "new opd-sleepd failed to start; rolled back to previous binary" >&2
            exit 1
        fi
        fail "it did not start ($LOG)"
    fi

    do_install "$src"
}

case "${1:-}" in
install)
    shift
    [ $# -ge 1 ] || { sed -n 2,3p "$0"; exit 2; }
    acquire_lock
    do_install "$@"
    ;;
ensure)
    [ $# -eq 2 ] || { sed -n 2,3p "$0"; exit 2; }
    acquire_lock
    do_ensure "$2"
    ;;
remove)
    acquire_lock
    "$LAUNCHCTL" bootout "system/$L" 2>/dev/null || true
    rm -f "$P" "$B" "$P.new" "$B.new" "$B.prev"
    back
    mkdir -p "$STATE_DIR" || { echo "could not create state directory" >&2; exit 1; }
    : > "$OPT_OUT" || { echo "could not record opt-out marker" >&2; exit 1; }
    if [ "$IS_ROOT" = 1 ]; then
        chown root:wheel "$STATE_DIR" "$OPT_OUT" || { echo "could not set opt-out ownership" >&2; exit 1; }
    fi
    chmod 644 "$OPT_OUT" || { echo "could not set opt-out permissions" >&2; exit 1; }
    echo "automatic sleep is off, the tablet stays awake as before"
    ;;
status)
    "$LAUNCHCTL" print "system/$L" 2>/dev/null | grep -E 'state =|pid =' | head -2 || true
    "$LAUNCHCTL" print "system/$OLD" 2>/dev/null | grep -E 'state =' | head -1 || true
    [ -f "$OPT_OUT" ] && echo "opt-out: $OPT_OUT"
    tail -12 "$LOG" 2>/dev/null || true
    ;;
*)
    sed -n 2,3p "$0"
    exit 2
    ;;
esac
