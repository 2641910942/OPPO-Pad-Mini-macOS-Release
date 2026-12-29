#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Pure Read-Only Prerequisite & Readiness Checker
#
# Safety guarantee: 100% READ-ONLY. Never flashes, erases, formats, or writes
# to any device partition, GPT sector, or system setting.
set -uo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PASS_CNT=0
WARN_CNT=0
FAIL_CNT=0
DATA_GIB=306
DATA_GIB_EXPLICIT=0
SEED_FILE=""

usage() {
    cat <<'EOF'
Usage: bash scripts/check_prereqs.sh [options]

Options:
  --data-gib N   Check p16 unixnu capacity against a custom N GiB Data seed
                 (3..1024, e.g. 96 or 128 for 256 GB models; default: 306).
  --seed FILE    Auto-read Data seed size & verify UUID from a DBRDISK1 .dbr
                 (or .dbr.zst) file.
  -h, --help     Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --data-gib)
            [[ $# -ge 2 ]] || { echo "ERROR: --data-gib requires an integer" >&2; exit 2; }
            DATA_GIB="$2"; DATA_GIB_EXPLICIT=1; shift 2 ;;
        --seed)
            [[ $# -ge 2 ]] || { echo "ERROR: --seed requires a file path" >&2; exit 2; }
            SEED_FILE="$2"; DATA_GIB_EXPLICIT=1; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

if [[ -n "$SEED_FILE" ]]; then
    if [[ ! -f "$SEED_FILE" ]]; then
        echo "ERROR: Seed file not found: $SEED_FILE" >&2
        exit 2
    fi
    DATA_GIB=$(python3 - "$SEED_FILE" "${REPO_DIR}/scripts" <<'PY'
import pathlib, sys
sys.path.insert(0, sys.argv[2])
import patch_bootimg_args as p
try:
    seed = p.inspect_dbr(pathlib.Path(sys.argv[1]), allow_zstd=True)
except (OSError, RuntimeError):
    sys.exit(f"ERROR: 自定义种子校验失败，请检查文件、zstd、DBRDISK1 格式及 UUID {p.DEFAULT_DATA_VOLUME_UUID}")
print(seed["logical_bytes"] // (1024**3))
PY
    ) || exit 1
fi

if ! [[ "$DATA_GIB" =~ ^[0-9]+$ ]] || [[ "$DATA_GIB" -lt 3 || "$DATA_GIB" -gt 1024 ]]; then
    echo "ERROR: --data-gib must be an integer between 3 and 1024 (got: $DATA_GIB)" >&2
    exit 2
fi

ok()   { printf "  \033[1;32m[PASS]\033[0m %s\n" "$1"; PASS_CNT=$((PASS_CNT + 1)); }
warn() { printf "  \033[1;33m[WARN]\033[0m %s\n" "$1"; WARN_CNT=$((WARN_CNT + 1)); }
fail() { printf "  \033[1;31m[FAIL]\033[0m %s\n" "$1"; FAIL_CNT=$((FAIL_CNT + 1)); }
info() { printf "  \033[1;36m[INFO]\033[0m %s\n" "$1"; }

run_with_timeout() {
    local sec="$1"; shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "${sec}" "$@"
    elif command -v gtimeout >/dev/null 2>&1; then
        gtimeout "${sec}" "$@"
    else
        python3 -c '
import subprocess, sys
t = float(sys.argv[1])
try:
    p = subprocess.run(sys.argv[2:], timeout=t)
    sys.exit(p.returncode)
except subprocess.TimeoutExpired:
    sys.exit(124)
' "$sec" "$@"
    fi
}

echo "========================================================================"
echo "  OPPO Pad Mini (OPD2515) macOS 27.3 — 只读前置条件体检 (Read-Only)"
echo "========================================================================"

echo ""
echo "[1/3] 宿主机工具与发布文件校验"
for bin in zstd fastboot python3; do
    if command -v "$bin" >/dev/null 2>&1; then
        ok "已安装 ${bin}: $(command -v "$bin")"
    else
        fail "缺少必需工具 ${bin}（macOS 可运行: brew install zstd android-platform-tools）"
    fi
done

if command -v adb >/dev/null 2>&1; then
    ok "已安装 adb: $(command -v adb)（用于 Android 侧体检与脱线双系统部署）"
else
    warn "未检测到 adb（仅内存尝鲜 fastboot boot 非必需；部署脱线双系统时需要安装 android-platform-tools）"
fi

if command -v mcopy >/dev/null 2>&1; then
    ok "已安装 mtools (mcopy)（脱线双系统一键展开 FAT32 Payloads）"
else
    info "未安装 mtools（macOS 宿主机可直接用 hdiutil attach 挂载，无需强制安装）"
fi

if [[ -f "${REPO_DIR}/releases/SHA256SUMS.txt" ]]; then
    if (cd "${REPO_DIR}/releases" && shasum -a 256 -c SHA256SUMS.txt >/dev/null 2>&1 || sha256sum -c SHA256SUMS.txt >/dev/null 2>&1); then
        ok "releases/ 开源 EFI、随行套件与许可证清单 SHA-256 校验 100% 通过"
    else
        fail "releases/SHA256SUMS.txt 校验失败，请重新拉取仓库或检查文件完整性"
    fi
else
    fail "缺少 releases/SHA256SUMS.txt"
fi

if [[ -f "${REPO_DIR}/out/opd2515-stage6b.img" ]]; then
    ok "检测到本地构建启动镜像: out/opd2515-stage6b.img"
else
    info "未检测到本地构建的 out/opd2515-stage6b.img（如尚未本地编译，请按 docs/BUILD_FROM_SOURCE.md 构建，或使用 boot_macos.sh --image 指定已有本地镜像）"
fi

if [[ -n "$SEED_FILE" ]]; then
    ok "自定义种子校验通过: $(basename "$SEED_FILE") (${DATA_GIB} GiB, UUID 匹配)"
elif [[ "$DATA_GIB_EXPLICIT" -eq 1 ]]; then
    info "已指定自定义目标 Data 容量: ${DATA_GIB} GiB"
fi

echo ""
echo "[2/3] 实机连接状态探测（只读，不阻塞）"
DETECTED_MODE="none"
DATA_STATE="unchecked"
SLOT_POISON_PILL=0
SLOT_INACTIVE_BLANK=0

# 2A. Check Fastboot (strictly distinguish GBL SuperFb from Android ABL / fastbootd)
if command -v fastboot >/dev/null 2>&1; then
    FB_OK="0"
    FB_STATUS="no_device"
    FB_DEVS=""
    FB_PROD=""
    FB_MARKERS=""
    FB_MSG=""
    if command -v python3 >/dev/null 2>&1; then
        FB_PROBE_JSON=$(python3 "${REPO_DIR}/scripts/fastboot_guard.py" probe --timeout 4.0 --json) || true
        eval "$(python3 - "$FB_PROBE_JSON" <<'PY'
import json, shlex, sys
try:
    data = json.loads(sys.argv[1])
    if not isinstance(data, dict):
        raise TypeError("expected JSON object")
except Exception:
    data = {"ok": False, "status": "probe_error", "devices": [], "product": "", "abl_markers": {}, "message": "fastboot_guard 探测返回异常"}
devs = " | ".join(data.get("devices") or [])
markers = ", ".join(f"{k}={v}" for k, v in (data.get("abl_markers") or {}).items())
for k, v in (
    ("FB_OK", "1" if data.get("ok") else "0"),
    ("FB_STATUS", str(data.get("status") or "probe_error")),
    ("FB_DEVS", devs),
    ("FB_PROD", str(data.get("product") or "")),
    ("FB_MARKERS", markers),
    ("FB_MSG", str(data.get("message") or "")),
):
    print(f"{k}={shlex.quote(v)}")
PY
        )"
    else
        # Without python3, avoid falsely setting DETECTED_MODE="fastboot" when no Fastboot device is attached.
        if FB_DEVS_RAW=$(fastboot devices 2>/dev/null | awk 'NF >= 2'); then
            if [[ -n "$FB_DEVS_RAW" ]]; then
                FB_STATUS="probe_error"
                FB_DEVS="$FB_DEVS_RAW"
                FB_MSG="缺少 python3，无法运行 fastboot_guard.py 鉴别 GBL / ABL Fastboot"
            fi
        fi
    fi
    if [[ "$FB_STATUS" != "no_device" ]]; then
        DETECTED_MODE="fastboot"
        if [[ -n "$FB_DEVS" ]]; then
            info "Fastboot 设备列表: ${FB_DEVS}"
        fi
        case "$FB_STATUS" in
            gbl_ok)
                ok "Fastboot product = canoe，且未检测到 Android ABL / fastbootd 特征变量（确认为 GBL/SuperFb Fastboot）"
                ;;
            abl_fastboot)
                fail "Fastboot 虽然返回 product=${FB_PROD}，但检测到 Android ABL 特征变量（${FB_MARKERS}），不是 GBL SuperFb Fastboot！"
                info "说明：abl-original-signed.img 的原厂 ABL Fastboot 也会返回 product=canoe，但 GBL SuperFb (BDS.efi) 绝不会返回 current-slot / unlocked / is-userspace。"
                info "严禁在此状态下执行 fastboot boot（易导致 A/B 切槽掉入 900E 变砖，见 #118）；请关机后按住「音量上键 + 电源键」看到 Entering Boot Menu 松手，选 Enter Fastboot。"
                ;;
            fastbootd)
                fail "检测到 Android userspace fastbootd（${FB_MARKERS}），不是 GBL SuperFb Fastboot！请关机后按住「音量上键 + 电源键」进 Boot Menu -> Enter Fastboot。"
                ;;
            wrong_product)
                fail "Fastboot product = '${FB_PROD:-unknown}'（请确认已部署 GBL 并用「电源键 + 音量上键」进入 GBL Fastboot）"
                ;;
            *)
                fail "Fastboot 探测失败或超时：${FB_MSG}"
                ;;
        esac
    fi
fi

# 2B. Check Android ADB (if not in fastboot)
if [[ "$DETECTED_MODE" == "none" ]] && command -v adb >/dev/null 2>&1; then
    ADB_DEVS=$(run_with_timeout 4 adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}' || true)
    if [[ -n "$ADB_DEVS" ]]; then
        DETECTED_MODE="adb"
        ok "检测到 Android ADB 设备: ${ADB_DEVS}"
        MODEL=$(adb shell getprop ro.product.model 2>/dev/null | tr -d '\r' || true)
        DEVICE=$(adb shell getprop ro.product.device 2>/dev/null | tr -d '\r' || true)
        BUILD=$(adb shell getprop ro.build.display.id 2>/dev/null | tr -d '\r' || true)
        LOCKED=$(adb shell getprop ro.boot.flash.locked 2>/dev/null | tr -d '\r' || true)
        SLOT_SUFFIX=$(adb shell getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r' || true)
        SOC=$(adb shell getprop ro.board.platform 2>/dev/null | tr -d '\r' || true)
        info "机型信息: model=${MODEL:-?} device=${DEVICE:-?} platform=${SOC:-?} slot=${SLOT_SUFFIX:-?} build=${BUILD:-?}"

        if [[ "$MODEL" == *"OPD2515"* || "$DEVICE" == *"OP6548L1"* || "$DEVICE" == *"OPD2515"* ]]; then
            ok "机型核验通过：确认为 OPPO Pad Mini (OPD2515 / OP6548L1)"
        elif [[ "$MODEL" == *"OPD2516"* || "$DEVICE" == *"OPD2516"* ]]; then
            fail "检测到 OPPO Pad Mini 柔光版/衍生型号 '${MODEL:-?}' (${DEVICE:-?})！当前镜像仅实机验证 OPD2515，暂未确认 OPD2516 面板/硬件差异，请勿盲目引导并欢迎在 GitHub Issue 回传 getprop 以便补充适配。"
        else
            fail "机型不匹配（当前: model=${MODEL:-?} device=${DEVICE:-?}）！本镜像仅实机适配 OPPO Pad Mini (OPD2515)，严禁在其他机型上盲目引导！"
        fi

        if [[ "$LOCKED" == "0" ]]; then
            ok "Bootloader 已解锁 (ro.boot.flash.locked=0)"
        else
            fail "Bootloader 尚未解锁 (ro.boot.flash.locked=${LOCKED:-unknown})，必须先解锁 Bootloader"
        fi

        # Optional pure read-only root inspection
        if adb shell su -c "id" 2>/dev/null | grep -q "uid=0"; then
            ok "Root 权限可用（仅执行只读分区与 efisp 检查）"
            if [[ "$SLOT_SUFFIX" == "_a" || "$SLOT_SUFFIX" == "_b" ]]; then
                if command -v python3 >/dev/null 2>&1; then
                    SLOT_TABLE=$(run_with_timeout 6 adb shell -T \
                        "su -c 'for p in abl_a abl_b vbmeta_a vbmeta_b; do sz=\$(blockdev --getsize64 /dev/block/by-name/\$p 2>/dev/null || echo 0); h=\"\"; if [ \"\$sz\" -gt 0 ] 2>/dev/null && [ \"\$sz\" -le 4194304 ] 2>/dev/null; then h=\$(sha256sum /dev/block/by-name/\$p 2>/dev/null); h=\${h%% *}; fi; echo \"\$p \$sz \$h\"; done'" \
                        2>/dev/null | tr -d '\r') || SLOT_TABLE=""
                    SLOT_AUDIT_STATUS="unreadable"
                    SLOT_AUDIT_SEV="warn"
                    SLOT_AUDIT_MSG="双槽 GBL 校验脚本解析异常"
                    SLOT_JSON=$(printf '%s\n' "$SLOT_TABLE" | python3 "${REPO_DIR}/scripts/fastboot_guard.py" audit-slots --slot "$SLOT_SUFFIX" --json) || true
                    eval "$(python3 - "$SLOT_JSON" <<'PY'
import json, shlex, sys
try:
    data = json.loads(sys.argv[1])
    if not isinstance(data, dict):
        raise TypeError("expected JSON object")
except Exception:
    data = {"status": "unreadable", "severity": "warn", "message": "双槽 GBL 校验脚本解析异常"}
for k, v in (
    ("SLOT_AUDIT_STATUS", str(data.get("status") or "unreadable")),
    ("SLOT_AUDIT_SEV", str(data.get("severity") or "warn")),
    ("SLOT_AUDIT_MSG", str(data.get("message") or "")),
):
    print(f"{k}={shlex.quote(v)}")
PY
                    )"
                    case "$SLOT_AUDIT_SEV" in
                        pass) ok "$SLOT_AUDIT_MSG" ;;
                        fail) fail "$SLOT_AUDIT_MSG" ;;
                        info) info "$SLOT_AUDIT_MSG" ;;
                        *)    warn "$SLOT_AUDIT_MSG" ;;
                    esac
                    if [[ "$SLOT_AUDIT_STATUS" == "single_slot_poison_pill" || "$SLOT_AUDIT_STATUS" == "single_slot_abl_only" ]]; then
                        SLOT_POISON_PILL=1
                    elif [[ "$SLOT_AUDIT_STATUS" == "inactive_slot_blank" || "$SLOT_AUDIT_STATUS" == "inactive_slot_incomplete" ]]; then
                        SLOT_INACTIVE_BLANK=1
                    fi
                else
                    warn "缺少 python3，已跳过双槽 GBL 保底核验。"
                fi
            fi
            EFISP_LS=$(adb shell su -c "ls /mnt/vendor/persist/efisp/BOOTENTRIES 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$EFISP_LS" ]]; then
                ok "检测到 GBL/SuperFb 配置: /mnt/vendor/persist/efisp/BOOTENTRIES"
                ENTRIES=$(adb shell su -c "cat /mnt/vendor/persist/efisp/BOOTENTRIES 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
                if echo "$ENTRIES" | grep -q "UniXNU.efi"; then
                    ok "BOOTENTRIES 已接入 macOS 27.3 (UniXNU.efi) 脱线双系统菜单项"
                else
                    info "BOOTENTRIES 尚未添加 macOS 27.3 项（可先用 fastboot boot 尝鲜，或按 docs/DUALBOOT_GUIDE.md 接入双系统）"
                fi
            else
                warn "未在 /mnt/vendor/persist/efisp/ 检测到 GBL/SuperFb BOOTENTRIES，请先确认 GBL 引导环境已就绪"
            fi

            SDA_BYTES=$(adb shell su -c "blockdev --getsize64 /dev/block/sda 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ "$SDA_BYTES" =~ ^[0-9]+$ ]]; then
                SDA_GIB=$(python3 -c "print(f'{int(${SDA_BYTES}) / (1024**3):.1f}')" 2>/dev/null || echo "?")
                info "UFS LUN0 (/dev/block/sda) 总容量: ${SDA_GIB} GiB（当前目标 Data 种子: ${DATA_GIB} GiB）"
            fi

            P16=$(adb shell su -c "ls -l /dev/block/by-name/unixnu 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$P16" ]]; then
                ok "检测到 macOS 系统分区 unixnu: ${P16}"
                P16_BYTES=$(adb shell su -c "blockdev --getsize64 /dev/block/by-name/unixnu 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
                if [[ "$P16_BYTES" =~ ^[0-9]+$ ]]; then
                    read -r P16_GIB MIN_BYTES MIN_GIB MAX_FIT_GIB <<< "$(python3 - "$P16_BYTES" "$DATA_GIB" <<'PY'
import sys
p16 = int(sys.argv[1])
d = int(sys.argv[2])
GIB = 1024**3
def need(gib):
    pages = gib * GIB // 4096
    bb = (pages + 32767) // 32768
    return 20 * GIB + (1 + bb + pages) * 4096 + 1 * GIB
min_b = 351124025344 if d == 306 else need(d)
fit = 0
for g in range(1024, 2, -1):
    if need(g) <= p16:
        fit = g
        break
print(f"{p16 / GIB:.2f} {min_b} {min_b / GIB:.3f} {fit}")
PY
                    )"
                    if [[ "$P16_BYTES" -ge "$MIN_BYTES" ]]; then
                        ok "unixnu 容量充足: ${P16_GIB} GiB（满足 20 GiB 根区 + ${DATA_GIB} GiB 持久化 Data + 1 GiB 尾部护栏）"
                    elif [[ "$DATA_GIB_EXPLICIT" -eq 0 && "$MAX_FIT_GIB" -ge 3 ]]; then
                        fail "unixnu 容量为 ${P16_GIB} GiB，不足以容纳默认 306 GiB 种子（需 >= 327.01 GiB）"
                        info "若你使用的是 256 GB 机型或自定义分区，当前 unixnu 最大可容纳约 ${MAX_FIT_GIB} GiB Data 种子："
                        info "  体检: bash scripts/check_prereqs.sh --data-gib ${MAX_FIT_GIB}  (或 --seed data-${MAX_FIT_GIB}g.dbr.zst)"
                        info "  详见: docs/FIRST_TIME_INSTALL.md（256 GB 机型说明）"
                    else
                        fail "unixnu 容量仅 ${P16_GIB} GiB（${DATA_GIB} GiB 种子要求 >= ${MIN_GIB} GiB / 建议 $((DATA_GIB + 22)) GiB；详见 docs/FIRST_TIME_INSTALL.md）"
                    fi
                fi
                # Match the direct SHNGROOT header checks in Opd2515RootWindows.cpp.
                # Keep dd as the only remote command so pipefail also catches late errors.
                if ! ROOT_VERSION=$(run_with_timeout 6 adb shell -T \
                    "su -c 'dd if=/dev/block/by-name/unixnu bs=4096 count=1 2>/dev/null'" \
                    2>/dev/null | python3 -c '
import hashlib, struct, sys
block = sys.stdin.buffer.read(4097)
if len(block) != 4096:
    sys.exit(1)
magic, version, count = struct.unpack_from("<8sII", block)
if (magic == b"SHNGROOT" and version in (1, 2) and 1 <= count <= 8
        and hashlib.sha256(block[:4064]).digest() == block[4064:]):
    print(version)
'); then
                    fail "无法完整读取 unixnu 前端 SHNGROOT 头块。请检查 ADB、Root 权限和存储状态。"
                elif [[ -n "$ROOT_VERSION" ]]; then
                    ok "unixnu 前端 SHNGROOT v${ROOT_VERSION} 头部魔数、条目数范围与摘要检查通过（未校验完整镜像）"
                else
                    fail "无法确认 unixnu 前端的 SHNGROOT 直置头。请核对分区布局、镜像版本与头块摘要。"
                fi
                # Read one block at 20 GiB. Keep dd as the only remote command so
                # pipefail sees its exit status. Never put raw bytes in a shell variable.
                if ! DATA_STATE=$(run_with_timeout 6 adb shell -T \
                    "su -c 'dd if=/dev/block/by-name/unixnu bs=4096 skip=5242880 count=1 2>/dev/null'" \
                    2>/dev/null | python3 -c '
import sys
block = sys.stdin.buffer.read(4097)
if len(block) != 4096:
    sys.exit(1)
print("present" if block.startswith(b"SHNGDATA") else "unknown")
'); then
                    fail "无法完整读取 unixnu 中段 SHNGDATA 头块。请停止操作，检查 ADB、Root 权限和存储状态，切勿初始化。"
                elif [[ "$DATA_STATE" == "present" ]]; then
                    ok "unixnu 中段检测到 SHNGDATA 标记（未验证 Data 卷完整性），请勿重新初始化"
                else
                    warn "unixnu 中段未识别到 SHNGDATA 标记，不能据此判定 Data 卷为空。若曾安装或不确定，请停止操作并核实备份。"
                fi
            else
                fail "未检测到 /dev/block/by-name/unixnu 分区！单靠 184 MiB boot.img 无法启动 macOS，请先按 docs/FIRST_TIME_INSTALL.md 完成分区与 16.4 GiB SHNGROOT 写入"
            fi

            P17=$(adb shell su -c "ls -l /dev/block/by-name/unixnu_esp 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$P17" ]]; then
                ok "检测到脱线双系统分区 unixnu_esp: ${P17}"
            else
                info "尚未创建 p17 unixnu_esp（内存 fastboot boot 不需要；脱线双系统请按 docs/DUALBOOT_GUIDE.md 创建 0700 FAT32 分区）"
            fi
        else
            warn "未检测到 ADB Root 权限（无法自动检查 unixnu/efisp 分区；如仅测试 fastboot boot，请重启至 GBL Fastboot 后重跑本脚本）"
        fi
    fi
fi

# 2C. Check if already running macOS (USB-C CDC-ACM serial)
if [[ "$DETECTED_MODE" == "none" ]]; then
    if ls /dev/cu.usbmodemOPD2515* >/dev/null 2>&1; then
        DETECTED_MODE="macos"
        ok "检测到平板已处于原生 macOS 运行态: $(ls /dev/cu.usbmodemOPD2515* | head -n 1)"
        info "可用 python3 scripts/usb_console.py 查看实时串口，或输入 reboot gbl 0 按键切入 GBL Fastboot"
    fi
fi

if [[ "$DETECTED_MODE" == "none" ]]; then
    warn "当前未检测到连接的 OPD2515 设备（Fastboot / ADB / macOS 串口均未在线）"
    info "请用支持数据的 USB-C 线连接平板："
    info "  - 检查 Android 分区与解锁状态：开机并开启 USB 调试（ADB）"
    info "  - 进入 GBL Fastboot（仅支持 GBL，不支持原厂 Android Fastboot）："
    info "    1) 关机后先按住「音量上键」再按「电源键」，看到 'Entering Boot Menu' 松手等 3 秒"
    info "    2) 在 'Boot Menu' 中音量键选 'Enter Fastboot' 按电源键，待显示 'FASTBOOT MODE' 后重跑本脚本"
fi

echo ""
echo "[3/3] 体检结果汇总"
echo "------------------------------------------------------------------------"
printf "  PASS: %d  |  WARN: %d  |  FAIL: %d\n" "$PASS_CNT" "$WARN_CNT" "$FAIL_CNT"
echo "------------------------------------------------------------------------"
if [[ "$SLOT_POISON_PILL" -eq 1 && "$FAIL_CNT" -eq 0 ]]; then
    echo "  安全提醒：检测到非活动槽尚未部署 GBL 旧签名 ABL（单槽毒丸风险）。强烈建议先按 docs/UNLOCK_AND_ROOT_GUIDE.md「阶段 5.4：双槽 GBL 保底」加固！"
elif [[ "$SLOT_INACTIVE_BLANK" -eq 1 && "$FAIL_CNT" -eq 0 ]]; then
    echo "  安全提醒：非活动槽关键分区为空白或不完整，当前仅活动槽可用。请保持当前活动槽、切勿切槽，也勿仅靠同步单个 ABL 假定非活动槽可完整启动！"
fi
if [[ "$FAIL_CNT" -gt 0 ]]; then
    echo "  结论：存在未满足的硬性前置条件（FAIL），请先解决上述 [FAIL] 项后再执行引导！"
    exit 1
elif [[ "$DATA_STATE" == "unknown" ]]; then
    echo "  结论：Data 卷状态待确认。仅确认全新装机且无需保留旧数据时，才可按 docs/FIRST_TIME_INSTALL.md 第 6.2 节继续。"
    exit 0
elif [[ "$DATA_STATE" == "present" && "$DATA_GIB_EXPLICIT" -eq 1 ]]; then
    echo "  结论：日常引导请沿用原 Data 种子。若镜像未内置该种子，请用 bash scripts/boot_macos.sh --seed <原种子路径>。"
    exit 0
elif [[ "$DETECTED_MODE" == "fastboot" ]]; then
    if [[ -n "$SEED_FILE" ]]; then
        echo "  结论：前置条件已满足！可直接运行：bash scripts/boot_macos.sh --seed \"$SEED_FILE\""
    else
        echo "  结论：前置条件已满足！可直接运行：bash scripts/boot_macos.sh"
    fi
    exit 0
elif [[ "$DETECTED_MODE" == "macos" ]]; then
    echo "  结论：平板已在运行 macOS 27.3，无需重复引导。"
    exit 0
else
    echo "  结论：宿主机工具与 releases/ 文件校验正常。请按上述提示连接设备或进入 GBL Fastboot 后执行 bash scripts/boot_macos.sh。"
    exit 0
fi
