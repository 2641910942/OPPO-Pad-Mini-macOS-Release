#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Package the OPPO Pad Mini (OPD2515) KernelSU v3.x 0-Button OS Switcher module ZIP.
#
# Usage:
#   bash tools/android/build_ksu_module.sh [output_zip_path]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT_ZIP="${1:-$REPO_ROOT/out/opd2515-os-switch-ksu.zip}"

mkdir -p "$(dirname "$OUT_ZIP")"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

cp "$SCRIPT_DIR/opd-switch-ksu/module.prop" "$STAGE/"
cp "$SCRIPT_DIR/opd-switch-ksu/customize.sh" "$STAGE/"
cp "$SCRIPT_DIR/opd-switch-ksu/action.sh" "$STAGE/"
cp "$SCRIPT_DIR/opd-switch/opd_switch_core.sh" "$STAGE/"
mkdir -p "$STAGE/webroot"
cp "$SCRIPT_DIR/opd-switch-ksu/webroot/index.html" "$STAGE/webroot/"

chmod 0755 "$STAGE/customize.sh" "$STAGE/action.sh" "$STAGE/opd_switch_core.sh"
chmod 0644 "$STAGE/module.prop" "$STAGE/webroot/index.html"

rm -f "$OUT_ZIP"
(cd "$STAGE" && zip -q -r "$OUT_ZIP" module.prop customize.sh action.sh opd_switch_core.sh webroot)
SHA="$(shasum -a 256 "$OUT_ZIP" | awk '{print $1}')"
echo "==> Built KernelSU module: $OUT_ZIP"
echo "    sha256=$SHA"
