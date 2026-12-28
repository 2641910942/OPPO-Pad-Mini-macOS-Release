# 📲 原厂 Android 端「切换 macOS」配置与使用指南（0 按键）

> 本指南面向已经完成 **[脱离电脑线无损双系统部署](DUALBOOT_GUIDE.md)** 的 OPPO Pad Mini（`OPD2515`）用户，介绍如何在**原厂 ColorOS / Android** 下配置并使用 **「切换 macOS」**（`OPD 控制面板` Android 伴侣 App / KernelSU 模块），实现像 macOS 菜单栏一样 **0 按键一键切回 macOS**。

---

## 一、适用前提与核心亮点

- **全版本 `BDS.efi` 通用**：无论你的平板刷的是原版 `BDS.efi`（`d485e2de...`）、早期仅含 `0x3d` 的补丁 `BDS.efi`，还是新版 `0x3d/0x3e` `BDS.efi`，均可正常 0 按键直切 macOS（并自动在内存态解绑 `qcom-reboot-reason`、清零 `sdam@7148`，彻底避免新版 `BDS.efi` 弹回 Android）。
- **绝对安全（Fail-Closed）**：切换前自动执行 6 项只读体检（机型与槽位、LUN0 GPT 与 `EF00` 冲突检测、`p17 unixnu_esp` `0700`+FAT32 校验、`UniXNU.efi` 存在性、`BDS.efi` 能力与 `efisp` 尾槽异物保护）；**绝不触碰 `BDS.efi` 主体或任何 Android 系统分区**，仅原子更新 `efisp` 最后一个 4 KiB 块的 SuperFb 槽位 0 并做全 4 KiB 回读校验，失败自动回滚。
- **使用前需满足的 2 个前提**：
  1. 已按 [docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md) 完成脱线双系统部署（存在 `0700` FAT32 的 `p17 unixnu_esp` 分区与 `/mnt/vendor/persist/efisp/UniXNU.efi`）；
     > 纯电脑线 RAMDisk 临时启动用户（未部署 `p17`）打开 App 时会自动被安全拦截，不会误写分区。
  2. 原厂 Android 已具备 **KernelSU Root** 权限（按 [docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md) 配置）。

### 三种切换入口对比

| 方式 | 体验与入口 | 适合人群 |
|---|---|---|
| **方式 A：「切换 macOS」桌面 App（推荐）** | 桌面图标 + **下拉 ColorOS 控制中心快捷瓷贴** + 长按快捷方式，`OPDTouchControl` 同款液态玻璃界面 | 所有日常双系统用户（最顺手，脱离电脑） |
| **方式 B：KernelSU 模块（免装 App）** | 在 KernelSU 管理器模块页点 **▶ Action** 一键直切，或点 **WebUI** 查看体检状态 | 习惯全套用 KernelSU 管理、不想多装 App 的用户 |
| **方式 C：宿主机 1 条命令** | 插 USB-C 线在电脑执行 `bash scripts/reboot_to_macos.sh` | 开发者 / 联调测试场景 |

---

## 二、方式 A：「切换 macOS」桌面 App 配置教程（推荐，3 分钟完成）

### 第 1 步：编译并安装 APK

本应用为纯开源极简原生 APK（仅 ~55 KB，零 Gradle / 零第三方依赖），直接内嵌同源核心脚本 `tools/android/opd-switch/opd_switch_core.sh`。

在已安装 **JDK 11+** 与 **Android SDK（`build-tools` + `android-34/35/36`）** 的 Mac 或 Linux 电脑上执行：

```bash
# 1. 从源码编译并签名（约 2 秒；本机自动持久化 ~/.android/opd2515-debug.keystore 以便后续无损覆盖升级）
bash tools/android/build_companion_apk.sh out/opd2515-os-switch.apk

# 2. 通过 USB 线直接安装到处于原厂 Android 的平板（也可把 APK 拷到平板本地点击安装）
adb install -r out/opd2515-os-switch.apk
```

### 第 2 步：在 KernelSU 管理器授予 Root 权限（只需配置一次）

安装完成后，首次打开桌面 **「切换 macOS」** 会看到红色提示 `未获取 Root 权限`（KernelSU 默认对未授权 App 隐藏 `su`），按以下 3 步授权：

1. 打开平板上的 **KernelSU 管理器**，切换到底部 **「超级用户」** 标签页；
2. 找到 **「切换 macOS」**（包名 `org.opd2515.osswitch`），打开它的 **超级用户** 授权开关；
   > **⚠️ 常见避坑：如果在「超级用户」里搜不到「切换 macOS」怎么办？**
   > KernelSU 管理器 v3.x 会在内存里缓存应用列表，新安装的 App 不会自动出现在缓存中。**请先退出搜索框，在「超级用户」列表页下拉刷新一下**（或直接划掉后台重新打开 KernelSU 管理器），再搜 `macOS` 或 `opd2515` 即可立即看到！
3. 授权完成后，切回 **「切换 macOS」** App，点击右上角的圆形刷新按钮 **`↻`**。

### 第 3 步：确认 6 项硬件体检全部绿灯

刷新后，顶部状态胶囊显示绿色 **`已就绪`**，卡片中 6 项体检均应呈正常状态：

- **机型与槽位**：`OPD2515 · _a`（或 `_b`）
- **当前默认系统**：`原厂 Android`（或 `macOS`）
- **BDS.efi 引导能力**：`原版 BDS (SFB1 通用兼容)` / `补丁 BDS (SFB1 + 0x3d)` / `新版 BDS (SFB1 + 0x3d/0x3e)`
- **macOS 引导项**：`已就绪`
- **p17 unixnu_esp**：`正常 (0700 FAT32)`
- **LUN0 EF00 冲突检查**：`无冲突`

### 第 4 步：添加下拉控制中心快捷开关（强烈推荐）

配置好下拉瓷贴后，平时在 Android 任意界面下 **下拉一步即可切回 macOS**：

1. 从平板屏幕右上角下滑打开 **ColorOS 控制中心**；
2. 点击右上角 **编辑图标**（铅笔 / 瓷贴管理）；
3. 在下方未添加瓷贴中找到 **「切换 macOS」**（双滑块图标），拖入常用快捷开关区并保存；
4. 以后无论在任何 App 里，下拉点一下 **「切换 macOS」** → 弹出确认框点 **「立即重启进 macOS」**，约 **25 秒** 0 按键直入 macOS 桌面（设计了确认弹窗防止在口袋或误滑时意外重启）。

### 第 5 步：App 内全部功能说明

- **「立即 0 按键切换到 macOS →」**：执行全量体检 → 原子更新 `efisp` 尾槽为 macOS 并做 4 KiB 回读校验 → 内存态解绑 `qcom-reboot-reason` 并清理 `sdam@7148` → 立即重启直进 macOS。
- **「开机默认系统」分段按钮（`原厂 Android` / `macOS`）**：只修改下次冷启动默认进入的系统，**不立即重启**（若已是当前默认项则 0 写盘）。
- **「进入 GBL Fastboot」**：写入 `sdam@7148 = 0x3d` 单次直进 GBL Fastboot（仅新版补丁 `BDS.efi` 可用；原版 `BDS.efi` 自动置灰防误操作）。
- **「查看详细体检与操作日志 ▸」**：默认折叠保持界面清爽；点击可展开查看/复制完整的只读 JSON 体检数据与操作输出，方便反馈 Issue。
- **长按桌面图标**：弹出系统快捷方式 **「0 按键切换到 macOS」**，直达切换确认弹窗。

> **如何从 macOS 切回 Android？**
> 在 macOS 桌面点击菜单栏 **`OPDTouchControl`**（OPD 控制面板）→ **「重启到 Android」**（或终端 `sysctl -w kern.opd2515_reboot_gbl=2`），同样全版本 `BDS.efi` 通用，0 按键直回原厂 Android。

---

## 三、方式 B：使用 KernelSU 模块（免装 App）

如果你不想在桌面多装一个 App，也可以直接刷入本仓自带的 KernelSU v3.x 模块（与桌面 App 底层调用完全相同的安全脚本）：

```bash
# 1. 打包 KernelSU 模块 ZIP
bash tools/android/build_ksu_module.sh out/opd2515-os-switch-ksu.zip

# 2. 推送到平板下载目录（也可手动拷入）
adb push out/opd2515-os-switch-ksu.zip /sdcard/Download/
```

1. 在平板打开 **KernelSU 管理器 → 模块 → 安装**，选择 `/sdcard/Download/opd2515-os-switch-ksu.zip` 刷入；
2. 刷完后在模块列表中找到 **「OPD2515 0-Button OS Switcher」**：
   - 点 **▶ Action**：直接执行体检 + 切换并重启进 macOS；
   - 点 **WebUI**：打开内置状态面板，查看体检结果、切换 macOS、仅改默认启动项或进入 GBL Fastboot。

---

## 四、常见红色拦截提示与排查

| 提示内容 | 原因 | 解决方法 |
|---|---|---|
| **未获取 Root 权限** | KernelSU 尚未给本应用开启超级用户权限 | 打开 KernelSU 管理器 → 超级用户 → **下拉刷新** → 搜索 `切换 macOS` / `opd2515` → 打开开关 → 回到 App 点右上角 `↻` |
| **检测到 LUN0 存在 EF00 分区冲突** | 部署双系统时误把 `p17 unixnu_esp` 设为 `EF00` 而非 `0700`，会抢占原厂 `sde88` 引导配置 | 按 [docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md) 将 `p17` 的 GPT 类型改回 `0700`（`Microsoft Basic Data`）即可解除拦截 |
| **未检测到完整脱线双系统环境** | 平板尚未创建 `p17 unixnu_esp`（FAT32）或 `/mnt/vendor/persist/efisp/` 下缺少 `UniXNU.efi` / `BOOTENTRIES` | 先按 [docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md) 完成脱线双系统部署；纯电脑线 RAMDisk 用户需继续用电脑线引导 |
| **efisp 尾槽存在非 SuperFb 异物字节** | `efisp` 尾 4 KiB 槽位 0 含有非 `SFB1\|` 的未知数据，按安全策略拒绝覆盖 | 开机按住音量上键 1 秒进入 GBL Boot Menu 手动重新选中一次系统以重置 SuperFb 槽位，或检查 `efisp` 备份 |
| **进入 GBL Fastboot 显示「原版 BDS 不可用」** | 原版 `BDS.efi` 不支持 `0x3d` 硬件跳转（**完全不影响 Android ↔ macOS 双向 0 按键切换**） | 需要进 Fastboot 时按物理键兜底：关机后先按住 **音量上键（Vol+）** 再按电源键 → 选 `Enter Fastboot` |
| **更新 APK 时提示签名冲突** | 此前使用临时密钥安装了旧版测试包 | 卸载旧版后重新 `adb install out/opd2515-os-switch.apk` 一次，并重新在 KernelSU 授权；后续在同一台电脑重编会自动复用 `~/.android/opd2515-debug.keystore`，`adb install -r` 无损覆盖且保留 Root 权限 |

### 物理按键 100% 兜底退路
在任何情况下，你都可以通过物理按键随时接管引导：
- **选系统**：关机或重启时按住 **音量上键（Vol+）** 1 秒 → 弹出 SuperFb Boot Menu → 自由选择 **`macOS 27.3`** 或 **`Normal Boot`（原厂 Android）**；
- **强制重启**：若系统卡死，长按 **电源键 10 秒**强制断电重启即可。
