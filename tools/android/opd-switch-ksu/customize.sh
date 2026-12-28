#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# KernelSU module installer for OPD2515 0-Button OS Switcher.

SKIPUNZIP=0

MODEL="$(getprop ro.product.model 2>/dev/null | tr -d '\r\n')"
case "$MODEL" in
  OPD2515*|OP6548*)
    ui_print "- Detected OPPO Pad Mini ($MODEL)"
    ;;
  *)
    abort "! Refusing to install: unsupported device model '${MODEL:-unknown}' (OPD2515 only)"
    ;;
esac

chmod 0755 "$MODPATH/action.sh" "$MODPATH/opd_switch_core.sh" 2>/dev/null || true
chmod 0644 "$MODPATH/webroot/index.html" 2>/dev/null || true

ui_print "- Running read-only dual-boot health check..."
sh "$MODPATH/opd_switch_core.sh" status | while IFS= read -r ln; do
  ui_print "  $ln"
done

ui_print "- Installed! In KernelSU Manager -> Modules:"
ui_print "    * Tap Action (▶) for instant 0-button switch to macOS"
ui_print "    * Tap Open (WebUI) to view health status or switch OS"
