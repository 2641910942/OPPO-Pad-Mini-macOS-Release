#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# KernelSU Manager 1-tap Action button: 0-button switch from Android -> macOS.
# Runs full read-only preflight first; refuses cleanly without rebooting if any
# safety invariant fails.

MODDIR="${0%/*}"
CORE="$MODDIR/opd_switch_core.sh"

echo "=========================================="
echo " OPD2515 0-Button Switch: Android -> macOS"
echo "=========================================="

if [ ! -f "$CORE" ]; then
  echo "ERROR: opd_switch_core.sh missing in $MODDIR"
  exit 1
fi

sh "$CORE" status
echo ""
echo "Starting verified 0-button switch to macOS..."
exec sh "$CORE" to-macos
