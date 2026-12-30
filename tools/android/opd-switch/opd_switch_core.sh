#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# OPPO Pad Mini (OPD2515): Universal 0-Button Android <-> macOS Switch Engine.
#
# Runs natively on rooted stock Android (POSIX sh / mksh + toybox, zero external
# binaries) and is also host-testable in Gate C via OPD_SW_* path overrides.
#
# How it works on ALL BDS.efi versions (both stock d485e2de... and patched 0x3d/0x3e):
#   1. Runs strict read-only preflight checks (OPD2515 model, verified LUN0 GPT with
#      no EF00 conflict, p17 unixnu_esp 0700+FAT32, BOOTENTRIES exact-case parse with
#      path-traversal/ASCII validation, UniXNU.efi & ABL_normal.efi MZ validation,
#      efisp size/MZ/SFB1/slot0 sanity, and qcom-reboot-reason/sdam writability).
#   2. Under a cross-process atomic lock, RMW-updates ONLY bytes [2048..3072)
#      (SFB_STORE_DEFAULT) of the very last 4 KiB sector of /dev/block/by-name/efisp,
#      preserving [0..2048) and slot 1 [3072..4096) bit-for-bit, with full 4 KiB
#      readback verify and automatic rollback on mismatch or downstream failure.
#   3. Unbinds qcom-reboot-reason in RAM only and clears PMK8550 sdam@7148 bits[7:1]
#      to 0x00 (preserving bit 0) before rebooting to macOS so stock Android's
#      fallback reason "other"=0x3e cannot hijack patched BDS.efi back to Android.
#
# Usage:
#   opd_switch_core.sh status [--json]
#   opd_switch_core.sh to-macos [--dry-run] [--no-reboot]
#   opd_switch_core.sh to-gbl [--dry-run] [--no-reboot]
#   opd_switch_core.sh set-default <android|macos> [--dry-run]

set -eu

if [ -d "/data/adb/ksu/bin" ]; then
  PATH="/data/adb/ksu/bin:$PATH"
  export PATH
fi

EFISP_DEV="${OPD_SW_EFISP_DEV:-/dev/block/by-name/efisp}"
SDA_DEV="${OPD_SW_SDA_DEV:-/dev/block/sda}"
UNIXNU_ESP_DEV="${OPD_SW_UNIXNU_ESP_DEV:-/dev/block/by-name/unixnu_esp}"
PERSIST_EFISP="${OPD_SW_PERSIST_EFISP:-/mnt/vendor/persist/efisp}"
NVMEM_ROOT="${OPD_SW_NVMEM_ROOT:-/sys/bus/nvmem/devices}"
REBOOT_DRV="${OPD_SW_REBOOT_DRV:-/sys/bus/platform/drivers/qcom-reboot-reason}"
SKIP_ROOT_CHECK="${OPD_SW_SKIP_ROOT_CHECK:-0}"
TMP_BASE="${OPD_SW_TMP_DIR:-/data/local/tmp}"
if [ ! -d "$TMP_BASE" ] || [ ! -w "$TMP_BASE" ]; then
  TMP_BASE="${TMPDIR:-/tmp}"
fi

WORK_TMP=""
LOCK_DIR=""
EFISP_MODIFIED=0
UNBOUND_REBOOT_DEVS=""

cleanup_tmp() {
  if [ -n "$LOCK_DIR" ] && [ -d "$LOCK_DIR" ] && [ ! -L "$LOCK_DIR" ] &&
     [ "$(cat "$LOCK_DIR/pid" 2>/dev/null)" = "$$" ] &&
     [ "$(cat "$LOCK_DIR/v2" 2>/dev/null)" = "v2:$$" ]; then
    move_marker "$LOCK_DIR" "$WORK_TMP/done-marker" 2>/dev/null || true
  fi
  if [ -n "$WORK_TMP" ] && [ -d "$WORK_TMP" ]; then
    rm -rf "$WORK_TMP" 2>/dev/null || true
  fi
}
trap cleanup_tmp EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mk_work_tmp() {
  if [ -n "$WORK_TMP" ]; then
    return 0
  fi
  if command -v mktemp >/dev/null 2>&1; then
    WORK_TMP="$(mktemp -d "$TMP_BASE/opd-sw.XXXXXX")"
  else
    candidate="$TMP_BASE/opd-sw.$$.$(date +%s 2>/dev/null || echo 0)"
    mkdir -m 700 "$candidate" || return 74
    WORK_TMP="$candidate"
  fi
}

ensure_root_for_write() {
  if [ "$SKIP_ROOT_CHECK" = "1" ]; then
    return 0
  fi
  if [ "$(id -u 2>/dev/null || echo 1)" -ne 0 ]; then
    echo "ERROR: root privileges required for write operation" >&2
    return 10
  fi
  return 0
}

# The guard is an advisory flock on the open TMP_BASE directory itself.
# It covers only cooperating writers; no replaceable lock file or PID is
# authoritative. All APK invocations use the same /data/local/tmp inode.
# The kernel releases it on last close or reboot. mksh sets CLOEXEC on
# 'exec 9<...', so pass the same open description to flock on stdin and
# to device-writing dd processes on fd 8 in case their parent is killed.
take_guard() {
  # Never let an Android caller split the guard with TMPDIR overrides.
  if [ -d /system/bin ] && [ "$TMP_BASE" != /data/local/tmp ]; then return 74; fi
  [ -d "$TMP_BASE" ] && [ ! -L "$TMP_BASE" ] || return 74
  exec 9<"$TMP_BASE" || return 74
  if [ -x /system/bin/flock ]; then
    # Toybox writes a diagnostic on syscall errors, but not for contention.
    reason="$(/system/bin/flock -n 0 <&9 2>&1)" || {
      if [ -n "$reason" ]; then echo "$reason" >&2; return 74; fi
      return 75
    }
  elif [ -n "${OPD_SW_TMP_DIR:-}" ] && [ ! -d /system/bin ]; then
    # Host regression tests only. macOS does not ship a flock utility.
    python3 -c 'import fcntl,sys
try: fcntl.flock(8, fcntl.LOCK_EX|fcntl.LOCK_NB)
except BlockingIOError: sys.exit(75)' 8<&9 || return $?
  else
    return 74
  fi
}

# Stage and withdraw complete directories on the same filesystem. A crash
# must never leave a half-published marker indistinguishable from a live
# legacy mkdir. On Android, -nT also prevents nesting in a competing lock.
move_marker() {
  [ ! -e "$2" ] && [ ! -L "$2" ] || return 75
  if [ -x /system/bin/mv ]; then
    /system/bin/mv -nT "$1" "$2" 8<&9 || return 74
  elif [ -n "${OPD_SW_TMP_DIR:-}" ] && [ ! -d /system/bin ]; then
    python3 -c 'import os,sys; os.rename(sys.argv[1],sys.argv[2])' "$1" "$2" 8<&9 || return 74
  else
    return 74
  fi
  [ ! -e "$1" ] && [ -d "$2" ] || return 75
}

# Keep the legacy marker during all writes so older module/CLI clients
# see a live PID. A complete v2 marker without the guard is necessarily
# stale, even if a new process now has that PID. Never kill any process.
retire_marker() {
  old="$1"
  [ -d "$old" ] && [ ! -L "$old" ] || return 74
  for part in "$old/pid" "$old/v2"; do
    [ ! -L "$part" ] || return 74
    [ ! -e "$part" ] || [ -f "$part" ] || return 74
  done
  entries="$(ls -A "$old")" || return 74
  case "$entries" in
    ""|pid|v2|"$(printf 'pid\nv2')") ;;
    *) return 74 ;;
  esac
  owner=""
  version=""
  if [ -f "$old/pid" ]; then owner="$(cat "$old/pid")" || return 74; fi
  if [ -f "$old/v2" ]; then version="$(cat "$old/v2")" || return 74; fi
  case "$owner" in
    "") # A legacy writer may still be between mkdir and publishing pid.
      # Only reclaim interrupted v2 publication under the kernel guard.
      case "$version" in
        v2:[1-9]*) case "${version#v2:}" in *[!0-9]*) return 74 ;; esac ;;
        *) return 75 ;;
      esac ;;
    *[!0-9]*|0*) return 74 ;;
    *) if [ "$version" != "v2:$owner" ]; then
         if kill -0 "$owner" 2>/dev/null || [ -d "/proc/$owner" ]; then
           return 75
         fi
       fi ;;
  esac
  # Only retire a recognized marker. Recheck the owner before moving it.
  # Full exclusion requires all writers to participate in take_guard.
  [ ! -L "$old" ] && [ -d "$old" ] || return 74
  [ "$(cat "$old/pid" 2>/dev/null || true)" = "$owner" ] || return 75
  [ "$(cat "$old/v2" 2>/dev/null || true)" = "$version" ] || return 75
  move_marker "$old" "$WORK_TMP/old-marker" || return $?
  echo "已自动回收上次中断留下的切换标记。"
}

acquire_rmw_lock() {
  target_lock="$TMP_BASE/opd-sw-rmw.lock"
  take_guard || {
    rc=$?
    if [ "$rc" = 75 ]; then
      echo "另一任务持有切换锁，请等待完成后刷新。未写入启动项。" >&2
    else
      echo "无法获取系统文件锁，请检查系统支持和访问权限。未写入启动项。" >&2
    fi
    return "$rc"
  }
  mk_work_tmp || return 74
  if [ -e "$target_lock" ] || [ -L "$target_lock" ]; then
    retire_marker "$target_lock" || {
      rc=$?
      if [ "$rc" = 75 ]; then
        echo "另一切换任务仍在运行或标记已变化，未写入启动项。" >&2
      else
        echo "切换标记异常或无权访问。已保留现场，未写入启动项。" >&2
      fi
      return "$rc"
    }
  fi
  # From here to the end of the transaction, never drop the lock or
  # discard the readback backup on a catchable termination signal.
  # Keep the original verification, rollback and reboot paths intact.
  trap '' HUP INT TERM
  mkdir -m 700 "$WORK_TMP/new-marker" || return 74
  (set -C; printf 'v2:%s\n' "$$" > "$WORK_TMP/new-marker/v2" &&
           printf '%s\n' "$$" > "$WORK_TMP/new-marker/pid") || return 74
  move_marker "$WORK_TMP/new-marker" "$target_lock" || return $?
  LOCK_DIR="$target_lock"
  [ "$(cat "$LOCK_DIR/pid")" = "$$" ] && [ "$(cat "$LOCK_DIR/v2")" = "v2:$$" ] || return 74
}

get_prop() {
  key="$1"
  if command -v getprop >/dev/null 2>&1; then
    getprop "$key" 2>/dev/null | tr -d '\r\n'
  else
    printf ''
  fi
}

get_dev_size() {
  dev="$1"
  sz=""
  if [ -b "$dev" ] && command -v blockdev >/dev/null 2>&1; then
    sz="$(blockdev --getsize64 "$dev" 2>/dev/null | tr -d ' \t\r\n' || true)"
  elif [ -f "$dev" ] && [ -r "$dev" ]; then
    sz="$(wc -c < "$dev" 2>/dev/null | tr -d ' \t\r\n' || true)"
  fi
  case "$sz" in
    ''|*[!0-9]*) printf '0' ;;
    *) printf '%s' "$sz" ;;
  esac
}

# Check PE/COFF "MZ" header (0x4d 0x5a) and minimum size
is_valid_efi_file() {
  f="$1"
  [ -f "$f" ] && [ -r "$f" ] && [ ! -L "$f" ] || return 1
  sz="$(wc -c < "$f" 2>/dev/null | tr -d ' \t\r\n')"
  [ -n "$sz" ] && [ "$sz" -ge 16384 ] || return 1
  magic="$(dd if="$f" bs=2 count=1 2>/dev/null | od -An -tx1 | tr -d ' \t\r\n')"
  [ "$magic" = "4d5a" ]
}

# Parse /mnt/vendor/persist/efisp/BOOTENTRIES identically to SuperFbEntries.c:SfbParseBootEntryLine,
# plus strict SFB1 safety filtering: rejects path traversal (".."), "|", and non-printable/non-ASCII bytes.
# Prints lines: <kind>\t<desc>\t<bs_rel_path>\t<fs_rel_path>
parse_bootentries() {
  be_file="$1"
  [ -f "$be_file" ] && [ -r "$be_file" ] || return 1
  LC_ALL=C awk '
    function is_safe_sfb_ascii(s,   i, c) {
      if (s == "") return 0
      for (i = 1; i <= length(s); i++) {
        c = substr(s, i, 1)
        if (c == "|" || c < " " || c > "~") return 0
      }
      return 1
    }
    {
      line = $0
      sub(/\r$/, "", line)
      sub(/^[ \t]+/, "", line)
      if (line == "" || substr(line, 1, 1) == "#") next
      first = substr(line, 1, 1)
      if (first == "%") next
      if (first == "$") {
        line = substr(line, 2)
      }
      colon = index(line, ":")
      if (colon <= 1) next
      name = substr(line, 1, colon - 1)
      sub(/[ ]+$/, "", name)
      if (!is_safe_sfb_ascii(name)) next
      rel = substr(line, colon + 1)
      sub(/^[ \t]+/, "", rel)
      if (rel == "" || substr(rel, 1, 1) == "#") next
      while (substr(rel, 1, 1) == "/" || substr(rel, 1, 1) == "\\") {
        rel = substr(rel, 2)
      }
      gsub(/\//, "\\", rel)
      sub(/[ \\]+$/, "", rel)
      if (!is_safe_sfb_ascii(rel)) next
      # Reject any ".." or "." traversal segments
      if (rel == ".." || rel == "." || rel ~ /(^|\\)\.\.(\\|$)/ || rel ~ /(^|\\)\.(\\|$)/) next
      fs_rel = rel
      gsub(/\\/, "/", fs_rel)
      lo_rel = tolower(rel)
      lo_name = tolower(name)
      kind = "other"
      if (lo_rel ~ /(^|\\)abl_normal\.efi$/ || lo_name == "normal boot") {
        kind = "android"
      } else if (lo_rel ~ /(^|\\)unixnu\.efi$/ || lo_rel ~ /(^|\\)bootaa64\.efi$/ || index(lo_name, "macos") > 0) {
        kind = "macos"
      }
      printf "%s\t%s\t%s\t%s\n", kind, name, rel, fs_rel
    }
  ' "$be_file"
}

# Inspect LUN0 primary GPT (4096 B sectors): detect accidental EF00 conflict and p17 unixnu_esp (0700).
# Fail-closed: rejects ent_lba < 2 or truncated GPT entry arrays by returning lun0_gpt_ok=0.
# Outputs: lun0_gpt_ok=<0|1> lun0_ef00=<0|1> p17_found=<0|1> p17_guid_0700=<0|1> p17_first=<n> p17_last=<n>
inspect_lun0_gpt() {
  if [ ! -e "$SDA_DEV" ] || [ ! -r "$SDA_DEV" ]; then
    printf 'lun0_gpt_ok=0 lun0_ef00=0 p17_found=0 p17_guid_0700=0 p17_first=0 p17_last=0\n'
    return 0
  fi
  mk_work_tmp
  dd if="$SDA_DEV" of="$WORK_TMP/sda_gpt.bin" bs=4096 count=10 2>/dev/null || {
    printf 'lun0_gpt_ok=0 lun0_ef00=0 p17_found=0 p17_guid_0700=0 p17_first=0 p17_last=0\n'
    return 0
  }
  od -An -v -tx1 "$WORK_TMP/sda_gpt.bin" 2>/dev/null | awk '
    BEGIN {
      idx = 0
      hex = "0123456789abcdef"
      for (i = 0; i < 16; i++) hv[substr(hex, i + 1, 1)] = i
    }
    {
      for (i = 1; i <= NF; i++) {
        b[idx++] = tolower($i)
      }
    }
    function hex2(s) {
      return hv[substr(s, 1, 1)] * 16 + hv[substr(s, 2, 1)]
    }
    function u32(off) {
      return hex2(b[off]) + hex2(b[off+1])*256 + hex2(b[off+2])*65536 + hex2(b[off+3])*16777216
    }
    function u64(off) {
      return u32(off) + u32(off+4)*4294967296
    }
    function guid_hex(off,   k, out) {
      out = ""
      for (k = 0; k < 16; k++) out = out b[off + k]
      return out
    }
    function utf16_name(off,   k, lo, hi, out) {
      out = ""
      for (k = 0; k < 36; k++) {
        lo = hex2(b[off + 2*k])
        hi = hex2(b[off + 2*k + 1])
        if (lo == 0 && hi == 0) break
        if (hi == 0 && lo >= 32 && lo < 127) out = out sprintf("%c", lo)
        else out = out "?"
      }
      return out
    }
    END {
      if (idx < 8192) {
        print "lun0_gpt_ok=0 lun0_ef00=0 p17_found=0 p17_guid_0700=0 p17_first=0 p17_last=0"
        exit 0
      }
      sig = ""
      for (k = 0; k < 8; k++) sig = sig b[4096 + k]
      if (sig != "4546492050415254") {
        print "lun0_gpt_ok=0 lun0_ef00=0 p17_found=0 p17_guid_0700=0 p17_first=0 p17_last=0"
        exit 0
      }
      ent_lba = u64(4096 + 72)
      num_ent = u32(4096 + 80)
      ent_sz  = u32(4096 + 84)
      base = ent_lba * 4096
      if (ent_sz != 128 || num_ent == 0 || num_ent > 128 || ent_lba < 2 || base + num_ent * 128 > idx) {
        print "lun0_gpt_ok=0 lun0_ef00=0 p17_found=0 p17_guid_0700=0 p17_first=0 p17_last=0"
        exit 0
      }
      ef00_guid = "28732ac11ff8d211ba4b00a0c93ec93b"
      basic_guid = "a2a0d0ebe5b9334487c068b6b72699c7"
      lun0_ef00 = 0
      p17_found = 0
      p17_0700 = 0
      p17_first = 0
      p17_last = 0
      for (i = 0; i < num_ent; i++) {
        e = base + i * 128
        first = u64(e + 32)
        last  = u64(e + 40)
        if (first == 0 && last == 0) continue
        g = guid_hex(e)
        if (g == ef00_guid) lun0_ef00 = 1
        nm = utf16_name(e + 56)
        if (nm == "unixnu_esp") {
          p17_found = 1
          if (g == basic_guid) p17_0700 = 1
          p17_first = first
          p17_last = last
        }
      }
      printf "lun0_gpt_ok=1 lun0_ef00=%d p17_found=%d p17_guid_0700=%d p17_first=%.0f p17_last=%.0f\n",
             lun0_ef00, p17_found, p17_0700, p17_first, p17_last
    }
  '
}

# Validate FAT32 BPB on a 512-byte sector file (0=ok, 1=bad)
check_fat32_bpb_file() {
  f="$1"
  [ -f "$f" ] || return 1
  od -An -v -tx1 "$f" 2>/dev/null | awk '
    BEGIN { idx = 0 }
    { for (i = 1; i <= NF; i++) b[idx++] = tolower($i) }
    END {
      if (idx < 512) exit 1
      if (b[510] != "55" || b[511] != "aa") exit 1
      if (!((b[0] == "eb" && b[2] == "90") || b[0] == "e9")) exit 1
      # FAT32 ASCII at offset 82..86: 46 41 54 33 32
      if (b[82] == "46" && b[83] == "41" && b[84] == "54" && b[85] == "33" && b[86] == "32") exit 0
      exit 1
    }
  '
}

# Classify a 1024-byte slot 0 file into: empty | android | macos | other | foreign
# Prints: <kind>\t<record_text>
classify_slot0_file() {
  f="$1"
  [ -f "$f" ] || { printf 'foreign\t\n'; return 0; }
  od -An -v -tx1 "$f" 2>/dev/null | awk '
    BEGIN {
      idx = 0
      hex = "0123456789abcdef"
      for (i = 0; i < 16; i++) hv[substr(hex, i + 1, 1)] = i
    }
    {
      for (i = 1; i <= NF; i++) b[idx++] = tolower($i)
    }
    function hex2(s) { return hv[substr(s, 1, 1)] * 16 + hv[substr(s, 2, 1)] }
    END {
      if (idx != 1024) { printf "foreign\t\n"; exit 0 }
      all0 = 1; allff = 1
      for (i = 0; i < 1024; i++) {
        if (b[i] != "00") all0 = 0
        if (b[i] != "ff") allff = 0
      }
      if (all0 || allff) { printf "empty\t\n"; exit 0 }
      rec = ""
      len = 0
      for (i = 0; i < 1024; i++) {
        v = hex2(b[i])
        if (v == 0) { len = i; break }
        if (v < 32 || v > 126) { printf "foreign\t\n"; exit 0 }
        rec = rec sprintf("%c", v)
      }
      if (len < 7 || len >= 1024) { printf "foreign\t\n"; exit 0 }
      for (i = len; i < 1024; i++) {
        if (b[i] != "00") { printf "foreign\t\n"; exit 0 }
      }
      if (substr(rec, 1, 5) != "SFB1|") { printf "foreign\t\n"; exit 0 }
      n = split(rec, parts, "[|]")
      if (n != 4 || parts[1] != "SFB1" || substr(parts[3], 1, 1) != "\\") {
        printf "foreign\t\n"; exit 0
      }
      lo_path = tolower(parts[3])
      lo_desc = tolower(parts[4])
      kind = "other"
      if (index(lo_path, "abl_normal.efi") > 0 || index(lo_desc, "normal boot") > 0) kind = "android"
      else if (index(lo_path, "unixnu.efi") > 0 || index(lo_path, "bootaa64.efi") > 0 || index(lo_desc, "macos") > 0) kind = "macos"
      printf "%s\t%s\n", kind, rec
    }
  '
}

# Find unique PMK8550 sdam@7100 nvmem device carrying restart@48.
find_sdam71_nvmem() {
  found=""
  matches=0
  for d in "$NVMEM_ROOT"/*; do
    [ -e "$d" ] || continue
    if [ -d "$d/of_node/restart@48" ] || [ -d "$d/device/of_node/restart@48" ]; then
      found="$d/nvmem"
      matches=$((matches + 1))
    fi
  done
  if [ "$matches" -eq 1 ] && [ -r "$found" ]; then
    printf '%s' "$found"
    return 0
  fi
  return 1
}

# Scan first <= 512 KiB of efisp for BDS.efi signatures (MZ, SFB1, sfb-oneshot, 0x3d,0x3e).
scan_efisp_bds() {
  BDS_MZ=0; BDS_SFB1=0; BDS_0X3D=0; BDS_0X3E=0
  mk_work_tmp
  scan_blks="$EFISP_BLOCKS"
  if [ "$scan_blks" -gt 128 ]; then
    scan_blks=128
  fi
  dd if="$EFISP_DEV" of="$WORK_TMP/bds_head.bin" bs=4096 count="$scan_blks" 2>/dev/null || return 1
  magic="$(dd if="$WORK_TMP/bds_head.bin" bs=2 count=1 2>/dev/null | od -An -tx1 | tr -d ' \t\r\n')"
  if [ "$magic" = "4d5a" ]; then
    BDS_MZ=1
  fi
  if LC_ALL=C grep -a -F -q "SFB1" "$WORK_TMP/bds_head.bin" 2>/dev/null; then
    BDS_SFB1=1
  fi
  if LC_ALL=C grep -a -F -q "sfb-oneshot" "$WORK_TMP/bds_head.bin" 2>/dev/null; then
    BDS_0X3D=1
  fi
  if LC_ALL=C grep -a -F -q "0x3d,0x3e" "$WORK_TMP/bds_head.bin" 2>/dev/null; then
    BDS_0X3E=1
  fi
  return 0
}

# Populate complete read-only probe state into shell globals.
probe_all() {
  mk_work_tmp

  MODEL="${OPD_SW_MODEL:-$(get_prop ro.product.model)}"
  SLOT="${OPD_SW_SLOT:-$(get_prop ro.boot.slot_suffix)}"
  BUILD_ID="${OPD_SW_BUILD_ID:-$(get_prop ro.build.display.id)}"
  UID_NOW="$(id -u 2>/dev/null || echo 1)"
  IS_ROOT=0
  if [ "$SKIP_ROOT_CHECK" = "1" ] || [ "$UID_NOW" = "0" ]; then
    IS_ROOT=1
  fi

  MODEL_OK=0
  case "$MODEL" in
    OPD2515*|OP6548*) MODEL_OK=1 ;;
    "") MODEL_OK=0 ;;
  esac

  EFISP_EXISTS=0
  EFISP_SIZE=0
  EFISP_BLOCKS=0
  EFISP_TAIL_LBA=0
  EFISP_GEOM_OK=0
  BDS_MZ=0; BDS_SFB1=0; BDS_0X3D=0; BDS_0X3E=0
  CUR_KIND="foreign"
  CUR_RECORD=""

  if [ -e "$EFISP_DEV" ] && [ -r "$EFISP_DEV" ]; then
    EFISP_EXISTS=1
    EFISP_SIZE="$(get_dev_size "$EFISP_DEV")"
    if [ -n "$EFISP_SIZE" ] && [ "$EFISP_SIZE" -ge 1048576 ] && [ "$EFISP_SIZE" -le 67108864 ] && [ $((EFISP_SIZE % 4096)) -eq 0 ]; then
      EFISP_BLOCKS=$((EFISP_SIZE / 4096))
      EFISP_TAIL_LBA=$((EFISP_BLOCKS - 1))
      EFISP_GEOM_OK=1
      scan_efisp_bds || true
      if dd if="$EFISP_DEV" of="$WORK_TMP/tail_ro.bin" bs=4096 skip="$EFISP_TAIL_LBA" count=1 2>/dev/null; then
        dd if="$WORK_TMP/tail_ro.bin" of="$WORK_TMP/slot0_ro.bin" bs=1 skip=2048 count=1024 2>/dev/null
        s0_out="$(classify_slot0_file "$WORK_TMP/slot0_ro.bin")"
        CUR_KIND="$(printf '%s' "$s0_out" | awk -F '\t' '{print $1}')"
        CUR_RECORD="$(printf '%s' "$s0_out" | awk -F '\t' '{print $2}')"
      fi
    fi
  fi

  # LUN0 GPT & p17 unixnu_esp checks
  LUN0_GPT_OK=0; LUN0_EF00=0; P17_FOUND=0; P17_GUID_0700=0; P17_FIRST=0; P17_LAST=0
  gpt_line="$(inspect_lun0_gpt)"
  for kv in $gpt_line; do
    k="${kv%%=*}"; v="${kv#*=}"
    case "$k" in
      lun0_gpt_ok) LUN0_GPT_OK="$v" ;;
      lun0_ef00) LUN0_EF00="$v" ;;
      p17_found) P17_FOUND="$v" ;;
      p17_guid_0700) P17_GUID_0700="$v" ;;
      p17_first) P17_FIRST="$v" ;;
      p17_last) P17_LAST="$v" ;;
    esac
  done

  P17_FAT32_OK=0
  if [ -e "$UNIXNU_ESP_DEV" ] && [ -r "$UNIXNU_ESP_DEV" ]; then
    if dd if="$UNIXNU_ESP_DEV" of="$WORK_TMP/p17_bpb.bin" bs=512 count=1 2>/dev/null; then
      if check_fat32_bpb_file "$WORK_TMP/p17_bpb.bin"; then
        P17_FAT32_OK=1
      fi
    fi
  elif [ "$P17_FOUND" = "1" ] && [ "$P17_FIRST" -gt 0 ] && [ -e "$SDA_DEV" ] && [ -r "$SDA_DEV" ]; then
    if dd if="$SDA_DEV" of="$WORK_TMP/p17_blk0.bin" bs=4096 skip="$P17_FIRST" count=1 2>/dev/null; then
      dd if="$WORK_TMP/p17_blk0.bin" of="$WORK_TMP/p17_bpb.bin" bs=512 count=1 2>/dev/null
      if check_fat32_bpb_file "$WORK_TMP/p17_bpb.bin"; then
        P17_FAT32_OK=1
      fi
    fi
  fi

  # Parse BOOTENTRIES and verify EFI targets exist & have MZ header
  MACOS_ENTRY_RECORD=""
  MACOS_ENTRY_DESC=""
  MACOS_ENTRY_PATH=""
  MACOS_EFI_OK=0
  ANDROID_ENTRY_RECORD=""
  ANDROID_ENTRY_DESC=""
  ANDROID_ENTRY_PATH=""
  ANDROID_EFI_OK=0

  if [ -f "$PERSIST_EFISP/BOOTENTRIES" ] && [ -r "$PERSIST_EFISP/BOOTENTRIES" ]; then
    parse_bootentries "$PERSIST_EFISP/BOOTENTRIES" > "$WORK_TMP/entries.tsv" || true
    while IFS="$(printf '\t')" read -r ekind edesc erel efsrel; do
      [ -n "$ekind" ] || continue
      if [ "$ekind" = "macos" ] && [ "$MACOS_EFI_OK" = "0" ]; then
        if is_valid_efi_file "$PERSIST_EFISP/$efsrel"; then
          MACOS_EFI_OK=1
          MACOS_ENTRY_DESC="$edesc"
          MACOS_ENTRY_PATH="\\efisp\\$erel"
          MACOS_ENTRY_RECORD="SFB1||\\efisp\\$erel|$edesc"
        fi
      elif [ "$ekind" = "android" ] && [ "$ANDROID_EFI_OK" = "0" ]; then
        if is_valid_efi_file "$PERSIST_EFISP/$efsrel"; then
          ANDROID_EFI_OK=1
          ANDROID_ENTRY_DESC="$edesc"
          ANDROID_ENTRY_PATH="\\efisp\\$erel"
          ANDROID_ENTRY_RECORD="SFB1||\\efisp\\$erel|$edesc"
        fi
      fi
    done < "$WORK_TMP/entries.tsv"
  fi

  # Fallback for Android entry if BOOTENTRIES omitted it but standard ABL_normal.efi exists
  if [ "$ANDROID_EFI_OK" = "0" ] && is_valid_efi_file "$PERSIST_EFISP/ABL_normal.efi"; then
    ANDROID_EFI_OK=1
    ANDROID_ENTRY_DESC="Normal Boot"
    ANDROID_ENTRY_PATH="\\efisp\\ABL_normal.efi"
    ANDROID_ENTRY_RECORD="SFB1||\\efisp\\ABL_normal.efi|Normal Boot"
  fi

  # SDAM nvmem & qcom-reboot-reason status
  SDAM_DEV=""
  SDAM_OK=0
  SDAM_WR_OK=0
  SDAM_48_HEX=""
  if SDAM_DEV="$(find_sdam71_nvmem 2>/dev/null)"; then
    sz_b="$(dd if="$SDAM_DEV" bs=1 skip=68 count=1 2>/dev/null | od -An -tu1 | tr -d ' \t\r\n')"
    if [ "$sz_b" = "4" ]; then
      SDAM_OK=1
      if [ -w "$SDAM_DEV" ]; then
        SDAM_WR_OK=1
      fi
      SDAM_48_HEX="$(dd if="$SDAM_DEV" bs=1 skip=72 count=1 2>/dev/null | od -An -tx1 | tr -d ' \t\r\n')"
    fi
  fi

  REBOOT_DRV_WR_OK=1
  if [ -d "$REBOOT_DRV" ] && [ ! -w "$REBOOT_DRV/unbind" ]; then
    REBOOT_DRV_WR_OK=0
  fi

  # Compute readiness & blockers (strictly fail-closed on LUN0 GPT and 0x3e unbind)
  READY_MACOS=1
  BLOCKERS_MACOS=""
  add_blocker() {
    if [ -z "$BLOCKERS_MACOS" ]; then
      BLOCKERS_MACOS="$1"
    else
      BLOCKERS_MACOS="$BLOCKERS_MACOS; $1"
    fi
    READY_MACOS=0
  }

  [ "$IS_ROOT" = "1" ] || add_blocker "root_required"
  [ "$MODEL_OK" = "1" ] || add_blocker "unsupported_model(${MODEL:-unknown})"
  [ "$EFISP_EXISTS" = "1" ] || add_blocker "efisp_missing"
  [ "$EFISP_GEOM_OK" = "1" ] || add_blocker "efisp_bad_size(${EFISP_SIZE})"
  [ "$BDS_MZ" = "1" ] || add_blocker "bds_mz_missing"
  [ "$BDS_SFB1" = "1" ] || add_blocker "bds_sfb1_missing"
  [ "$LUN0_GPT_OK" = "1" ] || add_blocker "lun0_gpt_unreadable"
  [ "$LUN0_EF00" = "0" ] || add_blocker "lun0_ef00_conflict"
  [ "$CUR_KIND" != "foreign" ] || add_blocker "efisp_slot0_foreign"
  [ "$MACOS_EFI_OK" = "1" ] || add_blocker "unixnu_efi_missing"
  [ "$P17_FOUND" = "1" ] || add_blocker "p17_unixnu_esp_missing"
  if [ "$P17_FOUND" = "1" ] && [ "$P17_GUID_0700" != "1" ]; then
    add_blocker "p17_not_0700"
  fi
  [ "$P17_FAT32_OK" = "1" ] || add_blocker "p17_unixnu_esp_not_fat32"
  if [ "$BDS_0X3E" = "1" ]; then
    [ "$SDAM_WR_OK" = "1" ] || add_blocker "sdam_unwritable_with_0x3e_bds"
    [ "$REBOOT_DRV_WR_OK" = "1" ] || add_blocker "qcom_reboot_reason_unbind_unwritable"
  fi

  READY_ANDROID=1
  BLOCKERS_ANDROID=""
  if [ "$IS_ROOT" != "1" ] || [ "$MODEL_OK" != "1" ] || [ "$EFISP_GEOM_OK" != "1" ] || \
     [ "$BDS_MZ" != "1" ] || [ "$BDS_SFB1" != "1" ] || [ "$LUN0_GPT_OK" != "1" ] || \
     [ "$LUN0_EF00" != "0" ] || [ "$CUR_KIND" = "foreign" ] || [ "$ANDROID_EFI_OK" != "1" ]; then
    READY_ANDROID=0
    BLOCKERS_ANDROID="efisp_or_lun0_gpt_or_abl_normal_not_ready"
  fi

  READY_GBL=0
  if [ "$IS_ROOT" = "1" ] && [ "$MODEL_OK" = "1" ] && [ "$BDS_0X3D" = "1" ] && \
     [ "$SDAM_WR_OK" = "1" ] && [ "$REBOOT_DRV_WR_OK" = "1" ]; then
    READY_GBL=1
  fi
}

json_escape() {
  printf '%s' "$1" | LC_ALL=C awk '
    BEGIN { ORS = "" }
    {
      if (NR > 1) printf "\\n"
      s = $0
      n = length(s)
      for (i = 1; i <= n; i++) {
        c = substr(s, i, 1)
        if (c == "\\") printf "\\\\"
        else if (c == "\"") printf "\\\""
        else if (c == "\t") printf "\\t"
        else if (c == "\r") printf "\\r"
        else if (c < " ") printf " "
        else printf "%s", c
      }
    }
  '
}

cmd_status() {
  as_json=0
  if [ "${1:-}" = "--json" ]; then
    as_json=1
  fi
  probe_all
  if [ "$as_json" = "1" ]; then
    printf '{'
    printf '"model":"%s","model_ok":%s,"slot":"%s","build_id":"%s","is_root":%s,' \
      "$(json_escape "$MODEL")" "$MODEL_OK" "$(json_escape "$SLOT")" "$(json_escape "$BUILD_ID")" "$IS_ROOT"
    printf '"efisp_dev":"%s","efisp_size":%s,"efisp_blocks":%s,"efisp_tail_lba":%s,"efisp_ok":%s,' \
      "$(json_escape "$EFISP_DEV")" "$EFISP_SIZE" "$EFISP_BLOCKS" "$EFISP_TAIL_LBA" "$EFISP_GEOM_OK"
    printf '"bds_mz":%s,"bds_sfb1":%s,"bds_0x3d":%s,"bds_0x3e":%s,' \
      "$BDS_MZ" "$BDS_SFB1" "$BDS_0X3D" "$BDS_0X3E"
    printf '"lun0_gpt_ok":%s,"lun0_ef00":%s,"p17_found":%s,"p17_guid_0700":%s,"p17_fat32_ok":%s,' \
      "$LUN0_GPT_OK" "$LUN0_EF00" "$P17_FOUND" "$P17_GUID_0700" "$P17_FAT32_OK"
    printf '"cur_kind":"%s","cur_record":"%s",' \
      "$(json_escape "$CUR_KIND")" "$(json_escape "$CUR_RECORD")"
    printf '"macos_efi_ok":%s,"macos_record":"%s","android_efi_ok":%s,"android_record":"%s",' \
      "$MACOS_EFI_OK" "$(json_escape "$MACOS_ENTRY_RECORD")" "$ANDROID_EFI_OK" "$(json_escape "$ANDROID_ENTRY_RECORD")"
    printf '"sdam_ok":%s,"sdam_wr_ok":%s,"reboot_drv_wr_ok":%s,"sdam_7148_hex":"%s",' \
      "$SDAM_OK" "$SDAM_WR_OK" "$REBOOT_DRV_WR_OK" "$(json_escape "$SDAM_48_HEX")"
    printf '"ready_macos":%s,"ready_android":%s,"ready_gbl":%s,"blockers_macos":"%s"' \
      "$READY_MACOS" "$READY_ANDROID" "$READY_GBL" "$(json_escape "$BLOCKERS_MACOS")"
    printf '}\n'
  else
    printf 'OPD2515 0-Button OS Switch Status\n'
    printf '  model=%s (ok=%s) slot=%s build=%s root=%s\n' "${MODEL:-?}" "$MODEL_OK" "${SLOT:-?}" "${BUILD_ID:-?}" "$IS_ROOT"
    printf '  efisp=%s size=%sB blocks=%s tail_lba=%s mz=%s sfb1=%s 0x3d=%s 0x3e=%s\n' \
      "$EFISP_DEV" "$EFISP_SIZE" "$EFISP_BLOCKS" "$EFISP_TAIL_LBA" "$BDS_MZ" "$BDS_SFB1" "$BDS_0X3D" "$BDS_0X3E"
    printf '  lun0_gpt=%s lun0_ef00=%s p17_found=%s p17_0700=%s p17_fat32=%s\n' \
      "$LUN0_GPT_OK" "$LUN0_EF00" "$P17_FOUND" "$P17_GUID_0700" "$P17_FAT32_OK"
    printf '  cur_default=%s (%s)\n' "$CUR_KIND" "${CUR_RECORD:-empty}"
    printf '  macos_target=%s (%s)\n' "$MACOS_EFI_OK" "${MACOS_ENTRY_RECORD:-missing}"
    printf '  android_target=%s (%s)\n' "$ANDROID_EFI_OK" "${ANDROID_ENTRY_RECORD:-missing}"
    printf '  sdam_ok=%s sdam_wr=%s reboot_drv_wr=%s sdam_7148=0x%s\n' "$SDAM_OK" "$SDAM_WR_OK" "$REBOOT_DRV_WR_OK" "${SDAM_48_HEX:-??}"
    printf '  ready_macos=%s ready_android=%s ready_gbl=%s\n' "$READY_MACOS" "$READY_ANDROID" "$READY_GBL"
    if [ -n "$BLOCKERS_MACOS" ]; then
      printf '  blockers_macos=%s\n' "$BLOCKERS_MACOS"
    fi
  fi
}

rollback_efisp_tail() {
  if [ "$EFISP_MODIFIED" = "1" ] && [ -n "$WORK_TMP" ] && [ -f "$WORK_TMP/orig.bin" ]; then
    echo "WARN: rolling back efisp tail_lba=$EFISP_TAIL_LBA to original sector..." >&2
    dd if="$WORK_TMP/orig.bin" of="$EFISP_DEV" bs=4096 seek="$EFISP_TAIL_LBA" count=1 conv=notrunc 8<&9 2>/dev/null || true
    sync
    if [ -b "$EFISP_DEV" ] && command -v blockdev >/dev/null 2>&1; then
      blockdev --flushbufs "$EFISP_DEV" 2>/dev/null || true
    fi
    EFISP_MODIFIED=0
  fi
}

rebind_reboot_drv() {
  if [ -n "$UNBOUND_REBOOT_DEVS" ] && [ -w "$REBOOT_DRV/bind" ]; then
    for bn in $UNBOUND_REBOOT_DEVS; do
      printf '%s' "$bn" > "$REBOOT_DRV/bind" 2>/dev/null || true
    done
    UNBOUND_REBOOT_DEVS=""
  fi
}

# Build 1024-byte NUL-padded slot 0 buffer and safely RMW only the tail 4 KiB sector of efisp.
write_efisp_slot0() {
  target_record="$1"
  dry_run="$2"

  rec_len="$(printf '%s' "$target_record" | wc -c | tr -d ' \t\r\n')"
  if [ "$rec_len" -lt 7 ] || [ "$rec_len" -ge 1024 ]; then
    echo "ERROR: invalid SFB1 record length ($rec_len)" >&2
    return 1
  fi

  mk_work_tmp
  EFISP_MODIFIED=0
  if ! dd if="$EFISP_DEV" of="$WORK_TMP/orig.bin" bs=4096 skip="$EFISP_TAIL_LBA" count=1 2>/dev/null; then
    echo "ERROR: efisp tail read failed (tail_lba=$EFISP_TAIL_LBA)" >&2
    return 1
  fi
  orig_sz="$(wc -c < "$WORK_TMP/orig.bin" | tr -d ' \t\r\n')"
  if [ "$orig_sz" -ne 4096 ]; then
    echo "ERROR: efisp tail read returned $orig_sz bytes (expected 4096)" >&2
    return 1
  fi

  dd if="$WORK_TMP/orig.bin" of="$WORK_TMP/slot0_chk.bin" bs=1 skip=2048 count=1024 2>/dev/null
  s0_chk="$(classify_slot0_file "$WORK_TMP/slot0_chk.bin")"
  s0_kind="$(printf '%s' "$s0_chk" | awk -F '\t' '{print $1}')"
  s0_rec="$(printf '%s' "$s0_chk" | awk -F '\t' '{print $2}')"
  if [ "$s0_kind" = "foreign" ]; then
    echo "ERROR: REFUSED to overwrite foreign non-SFB1 bytes in efisp tail slot 0" >&2
    return 2
  fi
  if [ "$s0_rec" = "$target_record" ]; then
    printf '==> efisp tail slot 0 already matches target (0 flash writes): %s\n' "$target_record"
    return 0
  fi

  # Assemble 1024-byte NUL-padded slot 0
  dd if=/dev/zero of="$WORK_TMP/slot0_new.bin" bs=1024 count=1 2>/dev/null
  printf '%s' "$target_record" | dd of="$WORK_TMP/slot0_new.bin" bs=1 conv=notrunc 2>/dev/null

  # Verify assembled slot 0 classifies cleanly
  s0_new_kind="$(classify_slot0_file "$WORK_TMP/slot0_new.bin" | awk -F '\t' '{print $1}')"
  if [ "$s0_new_kind" = "foreign" ] || [ "$s0_new_kind" = "empty" ]; then
    echo "ERROR: generated slot 0 failed SFB1 validation ($s0_new_kind)" >&2
    return 1
  fi

  # Assemble 4096-byte sector preserving [0..2048) and [3072..4096) bit-for-bit
  dd if="$WORK_TMP/orig.bin" of="$WORK_TMP/prefix.bin" bs=1024 count=2 2>/dev/null
  dd if="$WORK_TMP/orig.bin" of="$WORK_TMP/slot1.bin" bs=1024 skip=3 count=1 2>/dev/null
  cat "$WORK_TMP/prefix.bin" "$WORK_TMP/slot0_new.bin" "$WORK_TMP/slot1.bin" > "$WORK_TMP/new.bin"

  new_sz="$(wc -c < "$WORK_TMP/new.bin" | tr -d ' \t\r\n')"
  if [ "$new_sz" -ne 4096 ]; then
    echo "ERROR: assembled tail sector size $new_sz != 4096" >&2
    return 1
  fi

  # Double-check prefix and slot 1 preservation before touching disk
  dd if="$WORK_TMP/new.bin" of="$WORK_TMP/chk_prefix.bin" bs=1024 count=2 2>/dev/null
  dd if="$WORK_TMP/new.bin" of="$WORK_TMP/chk_slot1.bin" bs=1024 skip=3 count=1 2>/dev/null
  if ! cmp -s "$WORK_TMP/prefix.bin" "$WORK_TMP/chk_prefix.bin" || ! cmp -s "$WORK_TMP/slot1.bin" "$WORK_TMP/chk_slot1.bin"; then
    echo "ERROR: internal sanity check failed (prefix or slot 1 mutated)" >&2
    return 1
  fi

  if [ "$dry_run" = "1" ]; then
    printf '==> [dry-run] Would write 4096 B at tail_lba=%s of %s: %s\n' "$EFISP_TAIL_LBA" "$EFISP_DEV" "$target_record"
    return 0
  fi

  if ! dd if="$WORK_TMP/new.bin" of="$EFISP_DEV" bs=4096 seek="$EFISP_TAIL_LBA" count=1 conv=notrunc 8<&9 2>/dev/null; then
    echo "ERROR: dd write to efisp tail_lba=$EFISP_TAIL_LBA failed" >&2
    return 3
  fi
  EFISP_MODIFIED=1
  sync
  if [ -b "$EFISP_DEV" ] && command -v blockdev >/dev/null 2>&1; then
    blockdev --flushbufs "$EFISP_DEV" 2>/dev/null || true
  fi

  if ! dd if="$EFISP_DEV" of="$WORK_TMP/rb.bin" bs=4096 skip="$EFISP_TAIL_LBA" count=1 2>/dev/null || \
     ! cmp -s "$WORK_TMP/new.bin" "$WORK_TMP/rb.bin"; then
    echo "ERROR: efisp tail readback failed or MISMATCH — attempting rollback!" >&2
    rollback_efisp_tail
    return 4
  fi

  printf '==> efisp tail slot 0 verified (tail_lba=%s): %s\n' "$EFISP_TAIL_LBA" "$target_record"
  return 0
}

# Unbind qcom-reboot-reason in RAM only and program PMK8550 sdam@7148 bits[7:1] = reason (preserving bit 0).
# For macOS boot: reason=0x00 (clears 0x3e so patched BDS.efi does not force Android).
# For GBL Fastboot: reason=0x3d (0x7a).
program_sdam_reason() {
  reason_7bit="$1"
  dry_run="$2"

  if [ "$SDAM_WR_OK" != "1" ] || [ -z "$SDAM_DEV" ]; then
    return 1
  fi

  old="$(dd if="$SDAM_DEV" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d ' \t\r\n')"
  if [ -z "$old" ]; then
    return 1
  fi
  new=$(( (old & 1) | ((reason_7bit << 1) & 254) ))

  if [ "$dry_run" = "1" ]; then
    echo "==> [dry-run] Would unbind $REBOOT_DRV and set sdam@7148 ($SDAM_DEV): $old -> $new (reason=$reason_7bit)"
    return 0
  fi

  # Unbind qcom-reboot-reason (RAM-only) so Android shutdown does not overwrite sdam@7148 with "other"=0x3e
  UNBOUND_REBOOT_DEVS=""
  if [ -d "$REBOOT_DRV" ]; then
    if [ ! -w "$REBOOT_DRV/unbind" ]; then
      echo "ERROR: $REBOOT_DRV/unbind is not writable" >&2
      return 2
    fi
    for dev in "$REBOOT_DRV"/*; do
      [ -L "$dev" ] || [ -d "$dev" ] || continue
      bn="$(basename "$dev")"
      case "$bn" in
        module|uevent|bind|unbind) continue ;;
      esac
      printf '%s' "$bn" > "$REBOOT_DRV/unbind" 2>/dev/null || {
        echo "ERROR: failed to unbind $bn from qcom-reboot-reason" >&2
        rebind_reboot_drv
        return 2
      }
      UNBOUND_REBOOT_DEVS="$UNBOUND_REBOOT_DEVS $bn"
      echo "==> Unbound $bn from qcom-reboot-reason (RAM-only)"
    done
  fi

  oct="$(printf '%03o' "$new")"
  if ! printf "\\$oct" | dd of="$SDAM_DEV" bs=1 seek=72 count=1 conv=notrunc 8<&9 2>/dev/null; then
    echo "ERROR: sdam@7148 write failed" >&2
    rebind_reboot_drv
    return 3
  fi
  rb="$(dd if="$SDAM_DEV" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d ' \t\r\n')"
  if [ "$rb" != "$new" ]; then
    echo "ERROR: sdam@7148 verify mismatch (wr=$new rb=${rb:-empty})" >&2
    rebind_reboot_drv
    return 3
  fi
  echo "==> sdam@7148 ($SDAM_DEV): $old -> $rb (reason=$reason_7bit)"
  return 0
}

trigger_android_reboot() {
  sync
  if [ -n "${OPD_SW_REBOOT_CMD:-}" ]; then
    sh -c "$OPD_SW_REBOOT_CMD"
    return $?
  fi
  if command -v svc >/dev/null 2>&1; then
    svc power reboot && return 0
  fi
  if command -v setprop >/dev/null 2>&1; then
    setprop sys.powerctl reboot && return 0
  fi
  reboot
}

cmd_to_macos() {
  dry_run=0
  no_reboot=0
  for arg in "$@"; do
    case "$arg" in
      --dry-run) dry_run=1 ;;
      --no-reboot) no_reboot=1 ;;
      *) echo "ERROR: unknown option: $arg" >&2; return 2 ;;
    esac
  done

  if [ "$dry_run" = "0" ]; then
    ensure_root_for_write || return $?
    acquire_rmw_lock || return $?
  fi

  probe_all
  if [ "$READY_MACOS" != "1" ]; then
    echo "ERROR: 0-button switch to macOS refused (blockers: $BLOCKERS_MACOS)" >&2
    return 10
  fi

  write_efisp_slot0 "$MACOS_ENTRY_RECORD" "$dry_run" || return $?

  # Clear sdam@7148 bits[7:1] to 0x00 and unbind qcom-reboot-reason so Android shutdown
  # does not write fallback "other"=0x3e (which patched BDS.efi would route back to Android).
  if [ "$no_reboot" = "0" ]; then
    if ! program_sdam_reason 0 "$dry_run"; then
      if [ "$BDS_0X3E" = "1" ]; then
        rollback_efisp_tail
        rebind_reboot_drv
        echo "ERROR: patched BDS.efi (0x3e) detected, but failed to unbind qcom-reboot-reason / clear sdam@7148; rolled back efisp and aborted reboot!" >&2
        return 11
      fi
      echo "WARN: sdam@7148 clear skipped (stock BDS.efi ignores 0x3e; proceeding safely)"
    fi
  fi

  if [ "$dry_run" = "1" ] || [ "$no_reboot" = "1" ]; then
    echo "==> Done (reboot skipped: dry_run=$dry_run no_reboot=$no_reboot)"
    return 0
  fi

  echo "==> Rebooting into macOS (0 buttons)..."
  if ! trigger_android_reboot; then
    rebind_reboot_drv
    return 13
  fi
}

cmd_to_gbl() {
  dry_run=0
  no_reboot=0
  for arg in "$@"; do
    case "$arg" in
      --dry-run) dry_run=1 ;;
      --no-reboot) no_reboot=1 ;;
      *) echo "ERROR: unknown option: $arg" >&2; return 2 ;;
    esac
  done

  if [ "$dry_run" = "0" ]; then
    ensure_root_for_write || return $?
    acquire_rmw_lock || return $?
  fi

  probe_all
  if [ "$READY_GBL" != "1" ]; then
    if [ "$BDS_MZ" = "1" ] && [ "$BDS_0X3D" = "0" ]; then
      echo "ERROR: stock BDS.efi does not support 0x3d one-shot GBL Fastboot. Hold Volume Up during power-on -> Enter Fastboot." >&2
    else
      echo "ERROR: 0-button GBL Fastboot unavailable (root=$IS_ROOT model_ok=$MODEL_OK bds_0x3d=$BDS_0X3D sdam_wr=$SDAM_WR_OK reboot_drv_wr=$REBOOT_DRV_WR_OK)" >&2
    fi
    return 12
  fi

  program_sdam_reason 61 "$dry_run" || return $?

  if [ "$dry_run" = "1" ] || [ "$no_reboot" = "1" ]; then
    echo "==> Done (reboot skipped: dry_run=$dry_run no_reboot=$no_reboot)"
    return 0
  fi

  echo "==> Rebooting into GBL Fastboot (0x3d, 0 buttons)..."
  if ! trigger_android_reboot; then
    rebind_reboot_drv
    return 13
  fi
}

cmd_set_default() {
  target="${1:-}"
  shift || true
  dry_run=0
  for arg in "$@"; do
    case "$arg" in
      --dry-run) dry_run=1 ;;
      *) echo "ERROR: unknown option: $arg" >&2; return 2 ;;
    esac
  done

  if [ "$dry_run" = "0" ]; then
    ensure_root_for_write || return $?
    acquire_rmw_lock || return $?
  fi

  probe_all
  case "$target" in
    macos)
      if [ "$READY_MACOS" != "1" ]; then
        echo "ERROR: cannot set default to macOS (blockers: $BLOCKERS_MACOS)" >&2
        return 10
      fi
      write_efisp_slot0 "$MACOS_ENTRY_RECORD" "$dry_run"
      ;;
    android)
      if [ "$READY_ANDROID" != "1" ]; then
        echo "ERROR: cannot set default to Android ($BLOCKERS_ANDROID)" >&2
        return 10
      fi
      write_efisp_slot0 "$ANDROID_ENTRY_RECORD" "$dry_run"
      ;;
    *)
      echo "Usage: opd_switch_core.sh set-default <android|macos> [--dry-run]" >&2
      return 2
      ;;
  esac
}

SUBCMD="${1:-status}"
shift || true

case "$SUBCMD" in
  status)      cmd_status "$@" ;;
  to-macos)    cmd_to_macos "$@" ;;
  to-gbl)      cmd_to_gbl "$@" ;;
  set-default) cmd_set_default "$@" ;;
  -h|--help|help)
    sed -n '2,25p' "$0"
    ;;
  *)
    echo "ERROR: unknown subcommand: $SUBCMD" >&2
    echo "Usage: $0 {status|to-macos|to-gbl|set-default}" >&2
    exit 2
    ;;
esac
