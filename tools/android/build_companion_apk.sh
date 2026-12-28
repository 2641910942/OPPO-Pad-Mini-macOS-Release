#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the minimal open-source OPPO Pad Mini (OPD2515) Android Companion APK
# (desktop launcher icon + Quick Settings tile + app shortcut) directly from
# source using Android SDK build-tools (aapt2, d8, zipalign, apksigner) + JDK,
# with ZERO Gradle or third-party AAR dependencies.
#
# Bundles the exact single-source tools/android/opd-switch/opd_switch_core.sh
# into assets/opd_switch_core.sh.
#
# Usage:
#   bash tools/android/build_companion_apk.sh [output.apk]
#
# Optional env vars:
#   ANDROID_HOME / ANDROID_SDK_ROOT   Path to Android SDK (auto-detected if unset)
#   OPD_APK_KEYSTORE                  Optional JKS/PKCS12 keystore path for signing
#   OPD_APK_KEY_ALIAS                 Key alias (default: opdswitch)
#   OPD_APK_KEY_PASS                  Keystore/key password (default: opd2515debug)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP_DIR="$ROOT/tools/android/opd-switch-app"
CORE_SH="$ROOT/tools/android/opd-switch/opd_switch_core.sh"
OUT_APK="${1:-$ROOT/out/opd2515-os-switch.apk}"

if [[ ! -f "$CORE_SH" ]]; then
  echo "ERROR: missing $CORE_SH" >&2
  exit 1
fi
if [[ ! -f "$APP_DIR/AndroidManifest.xml" ]]; then
  echo "ERROR: missing $APP_DIR/AndroidManifest.xml" >&2
  exit 1
fi

SDK_DIR=""
for cand in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$HOME/Library/Android/sdk" "$HOME/Android/Sdk" "/usr/local/lib/android/sdk"; do
  if [[ -n "$cand" && -d "$cand/build-tools" && -d "$cand/platforms" ]]; then
    SDK_DIR="$cand"
    break
  fi
done
if [[ -z "$SDK_DIR" ]]; then
  echo "ERROR: Android SDK not found (set ANDROID_HOME or install Android SDK build-tools + platform >= 34)" >&2
  exit 2
fi

BT_DIR="$(ls -1d "$SDK_DIR"/build-tools/* 2>/dev/null | sort -V | tail -n 1)"
PLAT_JAR=""
for api in 36 35 34; do
  if [[ -f "$SDK_DIR/platforms/android-$api/android.jar" ]]; then
    PLAT_JAR="$SDK_DIR/platforms/android-$api/android.jar"
    break
  fi
done
if [[ -z "$BT_DIR" || ! -x "$BT_DIR/aapt2" || ! -x "$BT_DIR/d8" || ! -x "$BT_DIR/zipalign" || ! -x "$BT_DIR/apksigner" ]]; then
  echo "ERROR: incomplete Android SDK build-tools under $SDK_DIR/build-tools" >&2
  exit 2
fi
if [[ -z "$PLAT_JAR" ]]; then
  echo "ERROR: Android platform android-34/35/36 android.jar not found under $SDK_DIR/platforms" >&2
  exit 2
fi

for tool in javac keytool jar; do
  command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: JDK tool '$tool' not found in PATH" >&2; exit 2; }
done

mkdir -p "$(dirname "$OUT_APK")"
OUT_ABS="$(cd "$(dirname "$OUT_APK")" && pwd)/$(basename "$OUT_APK")"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# 1. Stage single-source opd_switch_core.sh into assets/
mkdir -p "$WORK/assets" "$WORK/res_flat" "$WORK/gen" "$WORK/classes" "$WORK/dex"
cp "$CORE_SH" "$WORK/assets/opd_switch_core.sh"

# 2. Compile & link Android resources + manifest + assets with aapt2
"$BT_DIR/aapt2" compile --dir "$APP_DIR/res" -o "$WORK/res_flat/resources.zip"
"$BT_DIR/aapt2" link \
  -I "$PLAT_JAR" \
  --manifest "$APP_DIR/AndroidManifest.xml" \
  -A "$WORK/assets" \
  --java "$WORK/gen" \
  -o "$WORK/unsigned.apk" \
  "$WORK/res_flat/resources.zip"

# 3. Compile Java sources (bytecode level 11 for clean d8 desugaring)
JAVA_SRCS=()
while IFS= read -r f; do
  JAVA_SRCS+=("$f")
done < <(find "$APP_DIR/src" "$WORK/gen" -name '*.java' | sort)

javac --release 11 \
  -Xlint:all -Werror \
  -classpath "$PLAT_JAR" \
  -d "$WORK/classes" \
  "${JAVA_SRCS[@]}"

# 4. Convert .class files -> classes.dex via d8
CLASS_FILES=()
while IFS= read -r f; do
  CLASS_FILES+=("$f")
done < <(find "$WORK/classes" -name '*.class' | sort)

"$BT_DIR/d8" --min-api 31 --lib "$PLAT_JAR" --output "$WORK/dex" "${CLASS_FILES[@]}"

# 5. Add classes.dex into APK, zipalign, and sign (v2/v3)
cp "$WORK/unsigned.apk" "$WORK/with_dex.apk"
(cd "$WORK/dex" && jar uf "$WORK/with_dex.apk" classes.dex)

"$BT_DIR/zipalign" -f -p 4 "$WORK/with_dex.apk" "$WORK/aligned.apk"

KEYSTORE="${OPD_APK_KEYSTORE:-}"
KEY_ALIAS="${OPD_APK_KEY_ALIAS:-opdswitch}"
KEY_PASS="${OPD_APK_KEY_PASS:-opd2515debug}"
export _OPD_SIGN_PASS="$KEY_PASS"
if [[ -z "$KEYSTORE" ]]; then
  if mkdir -p "$HOME/.android" 2>/dev/null && [[ -w "$HOME/.android" ]]; then
    KEYSTORE="$HOME/.android/opd2515-debug.keystore"
  else
    KEYSTORE="$WORK/debug.keystore"
  fi
fi
if [[ ! -f "$KEYSTORE" ]]; then
  (
    umask 077
    keytool -genkeypair -noprompt \
      -keystore "$KEYSTORE" \
      -storetype PKCS12 \
      -storepass:env _OPD_SIGN_PASS \
      -alias "$KEY_ALIAS" \
      -keyalg RSA -keysize 2048 -validity 3650 \
      -dname "CN=OPD2515 OS Switch Debug,O=OPD2515,C=US" >/dev/null 2>&1
  )
fi

"$BT_DIR/apksigner" sign \
  --ks "$KEYSTORE" \
  --ks-key-alias "$KEY_ALIAS" \
  --ks-pass "env:_OPD_SIGN_PASS" \
  --key-pass "env:_OPD_SIGN_PASS" \
  --out "$OUT_ABS" \
  "$WORK/aligned.apk"

"$BT_DIR/apksigner" verify "$OUT_ABS"

SZ="$(wc -c < "$OUT_ABS" | tr -d ' \t\r\n')"
if command -v shasum >/dev/null 2>&1; then
  SHA="$(shasum -a 256 "$OUT_ABS" | awk '{print $1}')"
elif command -v sha256sum >/dev/null 2>&1; then
  SHA="$(sha256sum "$OUT_ABS" | awk '{print $1}')"
else
  SHA="unknown"
fi
echo "PASS: Built $OUT_ABS (${SZ} bytes, SHA256=${SHA})"
