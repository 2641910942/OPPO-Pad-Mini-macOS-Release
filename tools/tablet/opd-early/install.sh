#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# as root on the tablet: install.sh [remove]
# Works for agents in LaunchAgents (OPDTouchControl/org.unixnu.opd-touch-ui.plist, OPDPenBridge/org.unixnu.opd-pen-bridge.plist), not for an
# app that is only in the login items.
cd "$(dirname "$0")" || exit 1; L=org.unixnu.opd-early; P=/Library/LaunchDaemons/$L.plist; B=/usr/local/libexec/opd-early.sh
[ "$(id -u)" = 0 ] || { echo "needs root"; exit 1; }
launchctl bootout system/$L 2>/dev/null
if [ "$1" = remove ]; then rm -f "$P" "$B"; echo removed; exit 0; fi
mkdir -p /usr/local/libexec; install -o root -g wheel -m 755 opd-early.sh "$B" && install -o root -g wheel -m 644 $L.plist "$P" && plutil -lint "$P" && launchctl enable system/$L && echo "installed, works from the next start on"
