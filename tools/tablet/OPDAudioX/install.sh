#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install or uninstall OPDAudioX.driver + opd-audioxd + opd-audiox-ctl on OPD2515 macOS.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"

if [[ "${1:-}" == "--uninstall" ]]; then
    sudo launchctl bootout system /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist 2>/dev/null || true
    sudo rm -f /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist \
               /usr/local/bin/opd-audioxd \
               /usr/local/bin/opd-audiox-cli \
               /usr/local/bin/opd-audiox-ctl \
               /tmp/opd-audiox-shm.v1 \
               /tmp/opd-audiox.status
    sudo rm -rf /Library/Audio/Plug-Ins/HAL/OPDAudioX.driver
    sudo killall coreaudiod 2>/dev/null || true
    echo "OPDAudioX uninstalled."
    exit 0
fi

if [[ ! -d "${BUILD_DIR}/OPDAudioX.driver" ]]; then
    echo "Missing ${BUILD_DIR}/OPDAudioX.driver — run 'make' first." >&2
    exit 1
fi

sudo mkdir -p /usr/local/bin /Library/Audio/Plug-Ins/HAL
sudo rm -rf /Library/Audio/Plug-Ins/HAL/OPDAudioX.driver
sudo cp -R "${BUILD_DIR}/OPDAudioX.driver" /Library/Audio/Plug-Ins/HAL/
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/OPDAudioX.driver

sudo install -m 755 "${BUILD_DIR}/opd-audioxd" /usr/local/bin/opd-audioxd
sudo install -m 755 "${BUILD_DIR}/opd-audiox-cli" /usr/local/bin/opd-audiox-cli
sudo install -m 755 "${BUILD_DIR}/opd-audiox-ctl" /usr/local/bin/opd-audiox-ctl

sudo cp "${SCRIPT_DIR}/org.unixnu.opd-audioxd.plist" /Library/LaunchDaemons/
sudo chown root:wheel /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist
sudo chmod 644 /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist

# Restart coreaudiod so OPDAudioX.driver registers cleanly, then start opd-audioxd
sudo launchctl bootout system /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist 2>/dev/null || true
sudo killall coreaudiod 2>/dev/null || true
sleep 2
sudo launchctl bootstrap system /Library/LaunchDaemons/org.unixnu.opd-audioxd.plist
sleep 1
/usr/local/bin/opd-audiox-ctl select-audiox
/usr/local/bin/opd-audiox-ctl status || true

if [[ "${1:-}" == "--with-desktop-tools" ]]; then
    if [[ -f "${SCRIPT_DIR}/OplusAudioX音效切换.command" ]]; then
        cp "${SCRIPT_DIR}/OplusAudioX音效切换.command" "${HOME}/Desktop/"
        chmod +x "${HOME}/Desktop/OplusAudioX音效切换.command"
    fi
    if [[ -f "${SCRIPT_DIR}/gen_lr_test_wavs.py" ]]; then
        python3 "${SCRIPT_DIR}/gen_lr_test_wavs.py" --out-dir "${HOME}/Desktop"
    fi
    echo "Desktop switcher & L/R test WAVs installed to ${HOME}/Desktop/."
fi
