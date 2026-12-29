# 🚀 零写盘快速引导教程（`fastboot boot` 纯内存启动）

本教程带你以**最高安全性（零改写 `boot_a` / `abl` / `efisp` / `xbl`）**在 OPPO Pad Mini（`OPD2515`）上通过 USB-C 数据线直接启动原生 macOS 27.3。重启即可秒回原厂 Android，适合首次验证与日常尝鲜。

---

> **首次全新装机提醒**：本页假定你的平板已完成 `p16 unixnu` 分区（512 GB 机型 `328 GiB` / **12+256 GB 机型**推荐 `150` 或 `118 GiB`）与 **`16.395 GiB` `SHNGROOT v2` macOS 27.3 根镜像**写入。如果这是一台全新的 OPPO Pad Mini，单靠 `184 MiB` `boot.img` 无法开机，请先完成 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)**！

## 一、软硬件前置条件

| 项目 | 要求说明 |
|---|---|
| **设备型号（实机验证）** | **OPPO Pad Mini（`OPD2515` / `OP6548L1` / `ivy`，高通 SM8845P / 12 GB LPDDR5X / 512 GB 或 256 GB UFS 4.0 / BOE XN254 8.8" OLED / 基线固件 `OPD2515_16.0.8.310(CN01)`）** |
| **Bootloader & GBL** | 已解锁 Bootloader，且已部署支持 AArch64 EFI 启动的 **GBL / SuperFb（`product=canoe`）** 环境 |
| **macOS 磁盘镜像分区** | LUN0 `p16 unixnu` 已写入对应版本的只读 `VerifiedRoot` 系统镜像（`macOS 27.3 26C5035r`）与持久化 `SHNGDATA` APFS `Data` 卷 |
| **宿主机工具** | macOS / Linux 宿主机安装 `fastboot`（Android Platform-Tools）、`zstd`、`python3`（可选，用于串口调试） |

### 快速只读自检（0 写盘，强烈建议先跑）

在执行任何引导命令前，先运行仓库自带的只读体检脚本自动核验工具链、镜像校验、机型与设备状态：

```bash
bash scripts/check_prereqs.sh
```

> 也可以直接把项目交给支持 `AGENTS.md` 的 AI 助手（Claude Code / Codex / Cursor / Antigravity / T3 Code），发送 `README.md` 中的一句话提示词让 AI 自动帮你体检并安全引导！

> **极其重要：我们仅支持 GBL SuperFb Fastboot，不支持 Android 原厂/旧签名 ABL Fastboot！**
> - **支持**：**GBL SuperFb Fastboot**（通过 `Vol+ + 电源` → `Boot Menu` → `Enter Fastboot` 进入：`product=canoe` 且**不返回** `current-slot` / `unlocked` / `is-userspace`）。
> - **不支持（高危陷阱，参见 #118）**：通过 `adb reboot bootloader` 或「电源键 + 音量下键」进入的是 **Android ABL Fastboot**——已刷 `abl-original-signed.img` 的设备在此模式下**同样会返回 `product=canoe`**，但会同时返回 `current-slot` 与 `unlocked`！在此状态下强行 `fastboot boot` 无法启动 `UniXNU.efi`，还可能触发 A/B 切槽掉入 `900E`！请务必通过 `scripts/boot_macos.sh` 或 `python3 scripts/fastboot_guard.py probe` 核验。

### 如何进入 GBL Fastboot（分步操作指南）

1. **关机或重启平板**：将平板完全关机（或点击重启；死机时可长按电源键 10 秒强制断电）。
2. **按住「音量上键」进入 Boot Menu**：
   - 关机状态下，**先按住「音量上键（Vol+）」不放，再按「电源键」开机**（重启时则在屏幕黑屏/刚亮起时持续按住「音量上键」）。
   - 待屏幕黑底白字出现 **`Entering Boot Menu`** 时**立即松开所有按键**，静等约 3 秒保护延时（避免按住的按键误触菜单）。
   - **冷启动漏检时的备选时机**：如果关机按键直接出现 `Booting Normal Boot` 进了 ColorOS，可先正常进入 Android，再在**触发正常重启前就按住「音量上键」**，看到 `Entering Boot Menu` 立刻松手（无需切换 Android A/B 槽位）。
3. **选中 `Enter Fastboot`**：
   - 屏幕出现 **`Boot Menu`** 后，使用 **音量上 / 下键** 移动光标至 **`Enter Fastboot`**，按 **电源键** 确认。
   - 屏幕切换为黑底白字 **`FASTBOOT MODE`**，此时用 USB-C 数据线连接电脑。
4. **电脑端核验确认为真正的 GBL SuperFb Fastboot**：
   ```bash
   python3 scripts/fastboot_guard.py probe
   # 必须确认 product=canoe 且不存在 current-slot / unlocked / is-userspace
   ```
   > 若平板已在运行本版 macOS，可直接点桌面菜单栏 `OPDTouchControl.app` 底部「GBL Fastboot」按钮，或在串口执行 `reboot gbl`（约 7 秒免按键直进 `FASTBOOT MODE`）。

---

## 二、第 1 步：安装宿主机依赖

**macOS（Homebrew）：**
```bash
brew install zstd android-platform-tools
```

**Ubuntu / Debian Linux：**
```bash
sudo apt update && sudo apt install -y zstd android-tools-fastboot python3
```

---

## 三、第 2 步：构建并引导本地启动镜像

> **合规说明**：本仓库不再分发预编译 `boot.img.zst`。请先按 **[docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md)** 在本地构建生成 `out/opd2515-stage6b.img`（也可通过 `--image` 指定已有本地镜像路径）。

### 推荐：直接使用一键脚本（自动完成校验 + Fastboot 探活 + 内存启动）

```bash
# 仅校验镜像与设备就绪态（不执行引导）
bash scripts/boot_macos.sh --dry-run

# 【仅全新装机第一次启动】初始化 306 GiB 持久化 SHNGDATA Data 卷（切勿日常重复使用！）
bash scripts/boot_macos.sh --init-data

# 【日常每次启动】设备进入 GBL Fastboot 后，直接执行纯内存启动（保留全部 Data 数据）
bash scripts/boot_macos.sh
# （也可显式指定镜像路径：bash scripts/boot_macos.sh --image /path/to/boot.img）
```

### 手动分步命令

```bash
# 1. 校验仓库内开源 EFI 与随行套件 SHA-256
(cd releases && shasum -a 256 -c SHA256SUMS.txt)

# 2. 确认处于真正的 GBL SuperFb Fastboot（严禁仅凭 product=canoe 判断，必须排除 current-slot / unlocked！）
python3 scripts/fastboot_guard.py probe

# 3. 纯内存临时启动本地构建的镜像（严禁使用 fastboot flash！）
fastboot boot out/opd2515-stage6b.img
```

发送完 184 MiB 镜像后（USB 3.x 约需 4–6 秒），平板会自动由 `UniXNU.efi → DarwinBoot → XNU` 引导进入原生 macOS 27.3！

> **初始账户与密码**：本镜像初始登录账户名和密码均为 **`macos`**（用户名：`macos`，密码：`macos`，同时适用于 SSH 与 `sudo`；建议首次进入系统后自行修改密码）。

---

## 四、第 3 步：安装随行 iPadOS 交互套件（首次必装）

进入 macOS 桌面后，将本仓库 `releases/companion/` 中的两个核心交互套件安装到持久化 `Data` 卷，即可获得完整类 iPadOS 触控生产力体验：

### 1. 安装 `OPDTouchControl.app`（液态玻璃控制中心 + 类 iPadOS 虚拟键盘 + 自动旋屏 + 双系统切换）

```bash
# 在宿主机解压并通过 USB-C en1 SSH（或 AirDrop）传至平板 /Applications/
zstd -d releases/companion/OPDTouchControl.app.tar.zst -c | tar -xf - -C /tmp/
# 拷贝 /tmp/OPDTouchControl.app 到平板的 /Applications/OPDTouchControl.app 后双击打开
```

- 首次打开后，在菜单栏右上角会出现**手势图标**，点击即可弹出 1:1 清透 Liquid Glass 控制中心。
- 如需「点击输入框自动弹出虚拟键盘」，请在 **系统设置 → 隐私与安全性 → 辅助功能** 中勾选 `OPDTouchControl`。
- 可在 **系统设置 → 通用 → 登录项** 中将 `OPDTouchControl` 设为开机自启。
- **自动深睡（`opd-sleepd` 替换 `caffeinate`）**：`OPDTouchControl.app` 已内置 `opd-sleepd`；在执行 `sudo opd-updater install-daemon` 或通过 OTA 升级套件时会自动启用 `org.unixnu.opd-sleepd` 并停用 `org.unixnu.desktop-awake`（`caffeinate`），也可在控制中心 **设置 → 显示与传感器 → 自动深睡（opd-sleepd）** 一键开启或恢复常亮。

### 2. 安装 `OPDUnlock`（8.8 寸大按钮 Liquid Glass PIN & 九宫格手势锁屏解锁）

```bash
# 解压释放组件包（包含 OPDUnlockPlugin.bundle、opd-unlockd、opd-unlock-ctl 与紧急逃生脚本 restore_authdb.sh）
mkdir -p /tmp/opdunlock && zstd -d releases/companion/OPDUnlock-kit.tar.zst -c | tar -xf - -C /tmp/opdunlock
```

安装完成后，可在 `OPDTouchControl` → **触控解锁** 面板中设置 4 位 PIN 码、3×3 九宫格手势、单手偏置（偏左/居中/偏右）及隐私隐藏连线模式。首次启用时（App 内开启或 `sudo opd-unlock-ctl enable-authdb`）会**自动把当前原厂 `system.login.console` / `system.login.screensaver` 备份到 `/Library/Application Support/org.unixnu.OPDUnlock/backup/`（0600 root）**，无需手工备份；已有备份永不覆盖，若检测到当前 authdb 已被插件改过但备份缺失会明确拒绝。如遇任何锁屏异常，可随时通过 SSH 运行包内附带的 `sudo bash restore_authdb.sh`（或备份目录内同名脚本）在 1 秒内无损恢复系统原生登录界面。

### 3. 安装 `opd-hw-check`（零依赖硬件体检 CLI）

```bash
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/
# 拷贝至平板 ~/bin/opd-hw-check 并 chmod +x
~/bin/opd-hw-check --doctor
```

> 已有 `v0.1.0`–`v0.3.1` 环境的用户请直接查阅 **[安全升级至 v0.3.2 完整指南](UPGRADE_GUIDE.md)**（无需重建根盘或清空数据，512 GB 与 12+256 GB 机型通用）。

---

## 五、附：USB-C 单线串口日志与免配 IPv6 SSH 联调

本启动镜像内置 **USB-C 复合设备**（一根 Type-C 线同时提供 **CDC-ACM 调试串口** + **CDC-ECM 高速虚拟网卡 `en1`**）：

1. **实时查看内核串口日志 / 运行热调试命令**：
   ```bash
   # macOS 宿主机串口设备固定名为 /dev/cu.usbmodemOPD25151
   python3 scripts/usb_console.py
   ```
   常用内置只读体检命令：
   - `sys snap`：一键打印电量、功耗、TSENS 温度、CPU/GPU 频率、IFPC/C-state 占比、背光与 SMMU 错账（健康态 `smmu_err=0`）。
   - `s6 why`：电源芯片自己的记录：最近几次为什么关机、为什么开机（长按电源键、欠压、过流、过热、芯片自己的看门狗、插充电器等）。分不出“有人要求重启”和“卡死后被看门狗重启”，这两种的记录一样。开机时也会写进系统日志，过几天仍能查：`log show --last 3d --predicate "processID == 0" | grep "last run ended"`。
   - `reboot`：干净软断开 USB 并重启回原厂 Android。
   - `reboot gbl`：0 按键直进 GBL Fastboot（无需长按实体按键）。

2. **免路由器 USB-C 直连 SSH（IPv6 Link-Local）**：
   - 插入 USB-C 线后，Mac 宿主机将自动出现 `OPD2515` 以太网口（无需配置 IPv4、不抢默认上网路由），可直接用 `ping6 ff02::1%<enX>` 发现平板 IPv6 地址并 `ssh -6 macos@fe80::...%<enX>` 登录。
   - **注意**：USB 网卡就绪与平板 SSH 服务开启是两个独立前提。若首次连接提示 `Connection refused`，请先在平板 **「系统设置 → 通用 → 共享」** 中临时开启 **「远程登录」**（限制授权用户，用完可关闭）。

3. **无实体键盘时通过 Mac USB 实时转发键盘输入**：
   - 首次开机尚未安装 `OPDTouchControl` 虚拟键盘且停留在锁屏密码框时，可在宿主机仓库根目录运行：
     ```bash
     python3 scripts/usb_console.py --kbd
     ```
   - 确认平板输入框已获得焦点、宿主机切至英文输入法并保持终端在前台即可直接打字；完成后按 **`Ctrl + ]`**，松开再按 **`q`** 退出。

---

下一步：想彻底拔掉电脑线、随时随地揣兜里一键切换 Android 与 macOS？请继续阅读 👉 **[脱离电脑线无损双系统完整教程](DUALBOOT_GUIDE.md)**！
