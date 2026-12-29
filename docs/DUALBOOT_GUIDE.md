# 💽 脱离电脑线无损双系统完整教程（Android ↔ macOS）

完成本教程后，你的 OPPO Pad Mini 将彻底告别电脑数据线：
- **平时按电源键直接启动默认系统**（自动记住你上次选择的 Android 或 macOS）；
- **0 按键双向自如互切（Android ↔ macOS，原版与新版 `BDS.efi` 全兼容）**：
  - **macOS → Android（0 按键）**：在 macOS 桌面点 `OPDTouchControl`「重启到 Android」（或 `sysctl -w kern.opd2515_reboot_gbl=2` / 串口 `reboot android`），内核经严格只读校验（无 LUN0 `EF00` 冲突、`MZ`+`SFB1` 校验、非异物槽位）后安全更新 `efisp` 尾 4 KiB 扇区默认启动槽（槽位 0，原版/新版 `BDS.efi` 100% 通用；若已是 Android 则 0 写盘）并附带 `0x3e` 兜底，直接 0 按键进入原厂 Android；
  - **Android → macOS（0 按键，详见 [docs/ANDROID_SWITCH_GUIDE.md](ANDROID_SWITCH_GUIDE.md)）**：三种入口复用同一套安全引擎（[opd_switch_core.sh](../tools/android/opd-switch/opd_switch_core.sh)），均执行全量只读体检、安全更新 `efisp` 尾槽并内存态解绑 `qcom-reboot-reason` 清理 `sdam@7148` 后 0 按键直启 macOS：
    1. **独立桌面 App + 下拉快捷开关（推荐，极简开源 APK）**：执行 `bash tools/android/build_companion_apk.sh out/opd2515-os-switch.apk` 安装到原厂 Android，在 KernelSU 管理器授予本应用 Root 权限后（若未看到请下拉刷新超级用户列表），可点桌面 **「切换 macOS」** 图标、长按快捷方式或在下拉控制中心添加 **「切换 macOS」** 瓷贴一键切换；
    2. **KernelSU 模块（免装 App）**：执行 `bash tools/android/build_ksu_module.sh` 在 KernelSU 管理器安装模块后，点 **▶ Action** 或打开 **WebUI**；
    3. **插电脑宿主机命令**：执行 `bash scripts/reboot_to_macos.sh`；
- **开机按住「音量上键」1 秒**弹出 SuperFb 引导菜单，自由切换 **`macOS 27.3`** 与 **`Normal Boot`（原厂 Android）**；
- **内置双内核保底槽位（`Stable` + `Next / Canary`）与双槽 Boot Guard 自动回退**：UniXNU 竖屏菜单内置 `[ui] scale = 4` 一屏完整显示全部选项；启用 `[boot] fallback = "macos-stable"` + `max_failures = 2` 后，`next` 槽位若在 `WindowServer` 就绪前、或开机 180 秒内连续启动失败，会自动回退 `Stable` 槽位，永不失联（已部署双系统的用户升级请直接查看 **[安全升级指南](UPGRADE_GUIDE.md)**）；
- **零破坏原厂系统**：全程 **0 字节改写** `boot_a`、`abl_*`、`xbl_*`、`BDS.efi` 主体与 Android `userdata`（初始双系统部署对 `sde88` 0 字节写入；后续使用 0 按键双向切换时仅经完整体检后原子更新 `sde88` 尾 4 KiB SuperFb 默认槽位 0，与开头 `BDS.efi` 物理隔离 2.78 MiB）！

---

## ⚠️ 动手前必读：三条生死红线

1. **【极其关键】`p17 unixnu_esp` 绝对不能设为 `EF00`（EFI System Partition），必须设为 `0700`（Microsoft Basic Data）！**
   - **原因**：SuperFb / GBL 启动时会按 LUN0 → LUN4 顺序扫描第一个类型为 `EF00` 的分区作为 `efisp` 配置存储区。如果在 LUN0（`sda`）上新建一个 `EF00` 分区，会抢占 LUN4 原厂 `efisp`（`sde88`），导致引导菜单与 `sfb-oneshot` 错乱！
   - **正解**：将 `p17 unixnu_esp` 设为 **`0700` Microsoft Basic Data（`EBD0A0A2-B9E5-4433-87C0-68B6B72699C7`）+ FAT32（4096 B 扇区）**。UEFI `SimpleFileSystemProtocol` 原生挂载所有 FAT32 分区，而 SuperFb 只认 `EF00`，二者 100% 物理隔离！
2. **初始部署严禁手工改写原厂 `sde88`（`efisp` 块设备）**：`BOOTENTRIES` 位于 `/mnt/vendor/persist/efisp/`，只需往该目录拷入 `UniXNU.efi` 并追加一行菜单即可，保持 `Normal Boot:ABL_normal.efi` 默认项不变；切勿手工 `dd` 或刷写 `sde88`（仅允许由内核驱动或本仓 `opd_switch_core.sh` 在全量校验通过后原子更新 `sde88` 尾 4 KiB 扇区中的 SuperFb 槽位 0）。
3. **改盘前必须完成只读备份**：务必先通过 Root ADB 备份 LUN0/LUN4 主备 GPT 扇区与原始 `BOOTENTRIES` 至电脑本地，保留 1 分钟 100% 还原能力。

---

## 一、无损分区布局参考（LUN0 `/dev/block/sda`，4096 B 扇区）

| 分区号 | 分区名 | 512 GB 机型参考 | 256 GB 机型参考（`128 GiB` / `96 GiB` 种子） | GPT 类型 | 说明 |
|---|---|---|---|---|---|
| `p1..p15` | 原厂分区 / `userdata` | **原样不变（0 字节改动）** | **原样不变（0 字节改动）** | 原样不变 | 原厂 Android 系统与全部数据 0 风险 |
| `p16` | `unixnu` | 收缩尾部 `512 MiB`（`328.0 → 327.5 GiB`） | 收缩尾部 `512 MiB`（`150.0 → 149.5 GiB` 或 `118.0 → 117.5 GiB`） | 原样不变 | 仅回收尾部未分配余量，距 `SHNGDATA` 仍有 `~1.5 GiB` 安全保护带 |
| **`p17`（新增）** | **`unixnu_esp`** | 尾部 **`512.00 MiB`**（1 MiB 对齐） | 尾部 **`512.00 MiB`**（1 MiB 对齐） | **`0700` Microsoft Basic Data** | 4096 B 扇区 FAT32，存放双内核套件与 `DarwinBoot.efi` |

> **空间精算**：单套内核套件（`kernel.macho` + `.gpuaddon` + `.trustcache` + `.adt` + `.vroot`）约 `145.8 MiB`，双槽位（`kernel-stable` + `kernel-next`）+ 共享 `scratch-data.img`（512 GB 默认 `18.99 MiB`，256 GB 自定义种子约 `19 MiB`，`PersistOverlay` 必需不可省略）合计约 **`310.7 MiB`**，`512 MiB` 分区余量充裕。**256 GB 机型**部署时，请将 `Payloads/scratch-data.img` 替换为你装机时使用的自定义 `.dbr` 种子（如解压后的 `data-128g.dbr` 或 `data-96g.dbr`）。

---

## 二、第 1 步：全量只读备份（在原厂 Android Root ADB 下执行）

```bash
mkdir -p backup-dualboot
adb shell su -c '
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-primary.bin bs=4096 count=6
  LAST_LBA=$(blockdev --getsize64 /dev/block/sda | awk "{print int(\$1 / 4096)}")
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-backup.bin bs=4096 skip=$((LAST_LBA - 5)) count=5
  dd if=/dev/block/by-name/efisp of=/data/local/tmp/efisp-orig.bin bs=4096
  cp /mnt/vendor/persist/efisp/BOOTENTRIES /data/local/tmp/BOOTENTRIES.orig
'
adb pull /data/local/tmp/sda-gpt-primary.bin backup-dualboot/
adb pull /data/local/tmp/sda-gpt-backup.bin  backup-dualboot/
adb pull /data/local/tmp/efisp-orig.bin      backup-dualboot/
adb pull /data/local/tmp/BOOTENTRIES.orig    backup-dualboot/
shasum -a 256 backup-dualboot/* > backup-dualboot/SHA256SUMS.txt
```

> 注：不同固件/存储版本下 `/dev/block/by-name/efisp` 可能指向 `sde88` 或 `sdf88`，统一使用 `/dev/block/by-name/efisp` 备份更稳妥（严禁改写原厂 `efisp` 块设备）。

请确认 `backup-dualboot/` 四个文件全部非空并妥善保存！

---

## 三、第 2 步：在电脑端一键解包双系统 ESP 文件树

本仓库提供了零依赖脚本 `scripts/extract_esp_kit.py`，可直接从你本地构建的 `out/opd2515-stage6b.img` 中拆出全部双系统所需文件：

```bash
# 1. 先按 docs/BUILD_FROM_SOURCE.md 在本地构建 out/opd2515-stage6b.img
# 2. 提取 UniXNU.efi 与 FAT32 payload-ramdisk.fat32.img（如已安装 mtools 会自动展开 ::/EFI）
python3 scripts/extract_esp_kit.py out/opd2515-stage6b.img --out esp-stage
```

若未安装 `mtools`，在 macOS 宿主机可直接挂载 `esp-stage/payload-ramdisk.fat32.img`：
```bash
hdiutil attach esp-stage/payload-ramdisk.fat32.img
```

按以下标准目录结构整理到你待写入 `p17 unixnu_esp` 的 FAT32 根目录（双槽位 `kernel-stable` 与 `kernel-next` 首次部署可放同一份已验稳内核）：

```text
/EFI/
├── BOOT/
│   └── BOOTAA64.EFI              (= releases/efi/UniXNU.efi)
└── UniXNU/
    ├── UniXNU.efi                (= releases/efi/UniXNU.efi)
    ├── unixnu.toml               (基于 releases/efi/unixnu.toml.template，填入 payload 中的 kernel_args)
    ├── Drivers/
    │   └── DarwinBoot.efi        (= releases/efi/DarwinBoot.efi)
    └── Payloads/
        ├── kernel-stable.macho   (及同名 .adt / .vroot / .trustcache / .gpuaddon)
        ├── kernel-next.macho     (及同名 .adt / .vroot / .trustcache / .gpuaddon)
        └── scratch-data.img      (18.99 MiB，PersistOverlay 必须保留)
```

---

## 四、第 3 步：创建 `p17 unixnu_esp`（`0700` FAT32）并写入双内核

1. 在原厂 Android（Root）下用 `sgdisk` 确认 `p16 unixnu` 末尾至少有约 `~2 GiB` 未使用保护余量（默认 `328 GiB unixnu` + `306 GiB Data` 实测余量约 `1.99 GiB`，收缩 `512 MiB` 后距 `SHNGDATA` 仍保留约 `1.49 GiB` 保护带，远高于 `check_prereqs.sh` 的 `1 GiB` 护栏），无损收缩 `p16` 末尾 `512 MiB`（`131,072` 个 4096 B 扇区），并在紧随其后的空间新建 `p17`：
   - 分区名：`unixnu_esp`
   - 类型代码：**`0700`（Microsoft Basic Data，严禁 `EF00`！）**
   - 执行 `sgdisk --verify /dev/block/sda` 确认输出 `No problems found`。
2. 格式化 `/dev/block/sda17` 为 **4096 B 扇区 FAT32**（`mkfs.fat -F 32 -S 4096 -n UNIXNU_ESP`），并将上一步整理好的 `/EFI/` 完整目录拷入（建议拷完后核对关键文件 SHA-256 一致性并 `sync`）。

---

## 五、第 4 步：零改写 `sde88`，接入 SuperFb 开机引导菜单

在原厂 Android（Root ADB）下，将 `releases/efi/UniXNU.efi` 推入 `/mnt/vendor/persist/efisp/`，并在 `BOOTENTRIES` 追加 `macOS 27.3` 启动项：

```bash
adb push releases/efi/UniXNU.efi /data/local/tmp/UniXNU.efi
adb shell su -c '
  cp /data/local/tmp/UniXNU.efi /mnt/vendor/persist/efisp/UniXNU.efi
  grep -q "macOS 27.3:UniXNU.efi" /mnt/vendor/persist/efisp/BOOTENTRIES || \
    printf "\nmacOS 27.3:UniXNU.efi\n" >> /mnt/vendor/persist/efisp/BOOTENTRIES
  cat /mnt/vendor/persist/efisp/BOOTENTRIES
  sync
'
```

预期 `/mnt/vendor/persist/efisp/BOOTENTRIES` 内容类似：
```text
Normal Boot:ABL_normal.efi
%Android Tools:tools\ENTRIES
macOS 27.3:UniXNU.efi
```

---

## 六、日常脱线双系统使用与安全防护（`scale=4` / `0x3e` / Boot Guard）

- **两层启动菜单辨认对照（拔线开机时如何确认自己在哪一层）**：

  | 层级 | 触发方式 / 出现时机 | 屏幕典型选项 | 作用说明 |
  |---|---|---|---|
  | **第一层：GBL SuperFb Boot Menu** | 关机/重启时按住「音量上键」，看到 `Entering Boot Menu` 后松手 | `Normal Boot`、`macOS 27.3`、`Enter Fastboot`、`Android Tools` | 选择启动 **ColorOS（`Normal Boot`）**、进入 **macOS 引导器（`macOS 27.3`）**，或进入 **GBL Fastboot（`Enter Fastboot`）** 用于联机引导；**SuperFb 会记住你上次的选择**，之后直接按电源键默认进该系统 |
  | **第二层：UniXNU 内核槽位菜单** | 选中 `macOS 27.3`（或默认项已是 macOS）后进入 | `Stable`、`Next`、`Restart`、`Power off`、`UEFI Tools` | **`Stable` 与 `Next` 都是 macOS 双槽内核**（用于 OTA 试飞与自动回退），不负责切回 ColorOS |

- **竖屏完整菜单（`[ui] scale = 4`）**：最新 `releases/efi/unixnu.toml.template` 已内置 `[ui] scale = 4`，解决 OPD2515 `1680×2520` 竖屏默认 `scale=7` 一屏仅显示 2 项且标题截断的问题，所有菜单项（`Stable`、`Next`、`Restart`、`Power off`、`UEFI Tools`）一屏完整可见。老用户直接向 `p17` 上的 `\EFI\UniXNU\unixnu.toml` 补入 `[ui]` + `scale = 4` 即可生效，无需重编 `UniXNU.efi`。
- **拔线冷开机切换系统**：不插 USB 线，关机状态下**先按住「音量上键」再按电源键开机**，看到 `Entering Boot Menu` 立刻松手进入第一层 SuperFb **Boot Menu**，用音量键选择 **`macOS 27.3`** 或 **`Normal Boot`（Android）** 按电源键启动（SuperFb 会自动记住上次选择作为下次直接按电源键的默认系统）。若冷启动偶发漏检直接显示 `Booting Normal Boot` 进入 ColorOS，可在 ColorOS 下**先按住「音量上键」再触发正常重启**，看到 `Entering Boot Menu` 即松手，无需切换 Android A/B 槽位。
- **macOS 原生关机 / 重启 / 0 按键双向互切（Android ↔ macOS）与 GBL Fastboot（`0x3d`）**：
  - **重启保持当前系统**：点击左上角苹果菜单 **「重新启动…」/「关机…」**（或 `sysctl -w kern.opd2515_reboot_gbl=3` / 串口 `reboot`），通过 XNU `PE_halt_restart` → PSCI `SYSTEM_RESET/SYSTEM_OFF` 干净重启并继续进入当前 BDS 默认系统；
  - **macOS → Android（0 按键，全版本 `BDS.efi` 通用）**：在菜单栏 **`OPDTouchControl.app`** 点击底部 **「重启到 Android」**（或 SSH 执行 `sysctl -w kern.opd2515_reboot_gbl=2` / 串口输入 `reboot android`），内核先通过 `kern.opd2515.switch_status` 核验 LUN4/5 `efisp`（`EF00` + `MZ` + `SFB1` + 无 LUN0 `EF00` 冲突 + 非异物槽位），仅对尾 4 KiB 扇区槽位 0 执行单扇区 FUA 原子写回校验（保留 `[0..2048)` 与自定义槽位 1，绝不触碰前部 `BDS.efi`；若当前已是 Android 则 0 写盘），同时写入 `0x3e` 兜底，**无需任何用户重刷 `BDS.efi`** 即可 0 按键直进原厂 Android！（新版 `BDS.efi` 如需保留 macOS 默认项做一次性切 Android，可使用 `sysctl -w kern.opd2515_reboot_gbl=4` 或串口 `reboot android oneshot`）；
  - **Android → macOS（0 按键，全版本 `BDS.efi` 通用）**：在电脑运行 `bash tools/android/build_ksu_module.sh` 生成 `out/opd2515-os-switch-ksu.zip` 并在平板 **KernelSU 管理器 → 模块** 安装。平时在 Android 端点击模块 **▶ Action** 或打开 **WebUI**（也可连电脑执行 `bash scripts/reboot_to_macos.sh`），脚本先执行全量只读体检（机型、LUN0 无 `EF00` 冲突、`p17` 0700 FAT32、`UniXNU.efi` `MZ` 校验、`efisp` 尾槽校验），再单扇区校验更新 `efisp` 尾槽，并在重启前内存态解绑 `qcom-reboot-reason`、清零 `sdam@7148`（防止原厂 `"other"=0x3e` 拦截新版 `BDS.efi`），0 按键直启 macOS；
  - **0 按键一键直进 GBL Fastboot（`0x3d`）**：需刷入含 `sfb-oneshot` 的 `BDS.efi`（[GuangYiDing/gbl_root_canoe](https://github.com/GuangYiDing/gbl_root_canoe) `opd2515` 分支）；原版 `BDS.efi` 点击 `OPDTouchControl`「GBL Fastboot」会自动给出按住音量上键的清晰引导而不再无效重启。
- **双槽 Boot Guard 失败自动回退 `stable`**：
  - `unixnu.toml` `[boot]` 支持 `fallback = "macos-stable"` 与 `max_failures = 2`（已默认写入 `unixnu.toml.template`）；
  - 当将 `default = "macos-next"` 作为金丝雀槽位试飞时，`UniXNU.efi` 会通过 PMK8550 `sdam@7100@0xb8..0xbb`（带魔数 `0x47` + 校验和 + 异物字节拒写保护）标记 `pending=1`；macOS 内核内置 `WindowServer` 稳定启动看门狗（默认超时 `120 s`，可通过启动参数 `boot-guard-timeout=<30..600>` 调整或 `0` 关闭主动复位），确认 `WindowServer` 稳定运行、并且开机满 180 秒（不含睡眠时间）后自动清零 `pending`（满 180 秒之前正常重启、关机，或在桌面正常时用 `reboot_gbl` / 串口命令重启、切换系统，也算启动成功；此期间内核崩溃、卡死或黑屏后被强制重启则算失败）；若连续失败达 `max_failures` 次，`UniXNU.efi` 会自动切换默认启动项回 `macos-stable` 并在菜单页脚提示；
  - 日常可通过 `sysctl kern.opd2515.boot_guard` 或串口 `bootguard status` 查看当前状态（RAMDisk 联机 `fastboot boot` 启动会自动旁路，不干扰开发调试）。
- **联机开发不冲突**：已内置 RAMDisk 优先补丁——连接电脑执行 `fastboot boot` 时，会自动优先启动内存镜像，不影响磁盘上的 `p17 unixnu_esp`。

---

## 七、1 分钟 100% 无损回滚方案

任何时候想彻底恢复回部署双系统之前的原厂 GPT 与引导菜单，在原厂 Android（Root ADB）下执行：

```bash
adb push backup-dualboot/sda-gpt-primary.bin /data/local/tmp/
adb push backup-dualboot/sda-gpt-backup.bin  /data/local/tmp/
adb push backup-dualboot/BOOTENTRIES.orig    /data/local/tmp/

adb shell su -c '
  dd if=/data/local/tmp/sda-gpt-primary.bin of=/dev/block/sda bs=4096 seek=0 conv=fsync
  LAST_LBA=$(blockdev --getsize64 /dev/block/sda | awk "{print int(\$1 / 4096)}")
  dd if=/data/local/tmp/sda-gpt-backup.bin  of=/dev/block/sda bs=4096 seek=$((LAST_LBA - 5)) conv=fsync
  cp /data/local/tmp/BOOTENTRIES.orig /mnt/vendor/persist/efisp/BOOTENTRIES
  rm -f /mnt/vendor/persist/efisp/UniXNU.efi
  sync
'
adb reboot
```

全程不动 `userdata` 与 `SHNGDATA` 数据区，1 分钟原样还原！
