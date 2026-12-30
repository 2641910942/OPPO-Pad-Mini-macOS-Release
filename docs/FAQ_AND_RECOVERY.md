# 🛡️ 安全红线、已知限制、路线图与紧急恢复手册

---

## 一、绝对不可触碰的安全红线

1. **绝不盲刷底层引导分区**：日常体验、开发与调试期间严禁对 `boot_a`、`abl_*`、`xbl_*`、`efisp`（`sde88`）、`persist` 执行 `fastboot flash` / `erase` / `format`，一律使用 `fastboot boot`（纯内存临时启动）。仅在首次部署 GBL（阶段 3.2）异常导致无法进入 Android、需用阶段 3.1 已核验原始备份退回原厂时，才按 **[docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md) 3.3 节**在 GBL SuperFb Fastboot 下按序回滚（先保 `efisp`、先恢复 `abl_<SLOT>`）。
2. **双系统 `unixnu_esp` 严禁设为 `EF00`**：在 LUN0（`sda`）上新建的 `p17 unixnu_esp` 必须为 **`0700` Microsoft Basic Data**，绝不可使用 `EF00`，否则会劫持 LUN4 原厂 `efisp`。
3. **保留原厂救砖通道**：永远保持 `/mnt/vendor/persist/efisp/ABL_normal.efi` 与按键进 GBL Fastboot 完整可用。

---

## 二、已知限制与后续进化路线图

虽然这台 8.8 寸掌上 macOS 已经具备极高的日常移动生产力可用度，但以下硬件能力仍在持续打磨推进中（按优先级排序）：

| 模块 | 当前状态 | 说明与规划 |
|---|---|---|
| **USB-C Host (xHCI)、DisplayPort 外接屏与有线音频** | ✅ 已完备 | 冷启默认保持 USB-C 串口 + `en1` 高速直连网卡并自动监听只读 UCSI 2.1 / AltMode PAN：插**有源 PD-IN / DP 扩展坞**时**免开 OTG 自动即插即用**拉起外接双屏（扩展/镜像、正反插自适应、息屏唤醒恢复，默认最高 `2560×1440@60Hz`，`v0.5.4` 起开启 `s6 tune display.wide 1` 最高 **`3840×2160@60Hz`**；暂不支持 5K / DSC / 外接 HiDPI，详见下文 Q3.5）+ 扩展坞键鼠/U 盘 + DP 音频（ADSP `DISPLAY_PORT-RX-0`）+ PD 边充边用（零 5V 升压、无 10 分钟超时）；插**无源外设 / Type-C 耳机**（原生 `AppleUSBAudio`）时在 **OPPO Pad 控制中心** 开启 **USB-C OTG** 提供 5V 反向供电；拔线自动干净回退单屏、内置扬声器与串口/`en1` |
| **真深度休眠（`CL5/SS3` `< 800 mW`）与 DDR 动态调频** | 🟡 持续调优中 | `v0.2.5` 已默认开启 OLED 面板真休眠（`0x28/0x10` + 5-lane DSI ULPS，短时最低 `539 mW`）与锁屏节流；`v0.3.0` 已落盘 CPU/DDR 解耦调频（含 UFS 4.0 DDR QoS 护栏）、Wi-Fi STA PS 与 `CL5` 深睡底座，断充持续息屏已由早期 `2028 mW` 降至 **`1291–1550 mW`**；`v0.5.3` 起内核默认支持整机 `SS3` 深睡，`v0.5.4` 起由 `opd-sleepd` 在息屏后自动进入（用电池时；有音乐、下载或已接 USB 设备时不睡）；后续继续调优功耗与唤醒 |
| **SuperVOOC v5 & 第三方 USB-PD/PPS 快充** | ✅ 已完备 | `v0.2.0` 已打通原厂 **SuperVOOC v5 67W 快充**（`WAS4783` + 双并联 `SC8547D`，默认 `opd-fastchg=61`），`v0.2.5`（PR #14）已补齐**第三方标准 USB-PD PPS 双电荷泵直充 + Fixed 9V/12V 降压回退**，均带 USB Host/OTG fail-closed 互锁与 **80% 充电上限滞回护电池** |
| **主动手写笔与磁吸无线笔充** | ✅ 已完备 | `v0.2.1` 已打通 **OPPO Pencil 3** 原生 Stylus HID（Goodix GT9966 压感/倾斜/手掌防误触 + 150 ms 笔优先 + 16× 亚像素 + 双模式单击镜像）与 **`MT5806@0x2b` 磁吸无线笔充**（100% 停充 / 80% 回充），配套 `OPDPenBridge-kit.tar.zst`（液态玻璃灵动岛 HUD + BLE 电量/双击侧键） |
| **前后摄像头（13MP + 8MP）与后置手电筒** | ✅ 已完备 | `v0.4.0` 已打通后置 4 档手电筒（`PM8550` SPMI + 五重安全护栏）与前置 8MP（`SC820CS`）/后置 13MP（`SC1320CS`）原生 `CMIOExtension` 30 fps 视频流（QuickTime / Chrome WebRTC 实测通过，配套 `OPDCamera-kit.tar.zst`） |
| **原生 AirPods 深度弹窗 / 企业级 802.1X Wi-Fi** | 🚧 持续完善 | 通用蓝牙耳机（A2DP AAC + HFP 16 kHz mSBC 通话麦）已完备；WPA2/WPA3-Personal 与 Tier-1「所有人」AirDrop 已完备 |
| **Xcode iOS Simulator（Cryptex 运行时）** | 暂不支持 | 当前 XNU 默认 `deny-exec` 列表包含 `/usr/libexec/cryptexd`（见 `0015-opd2515-awdl-allow-wifip2pd.patch`），因此依赖 Cryptex 挂载的 iOS Simulator 运行时（如 iOS 27.3 Simulator）会在 `simctl` 注册阶段卡住，请避免重复下载大体积 Simulator 镜像 |

> 注：经实机设备树与拆机核验，OPPO Pad Mini 硬件本体**不配备**振动马达、蜂窝基带、TF 卡槽、指纹传感器或 NFC，因此不在适配范围内。

---

## 三、常见问答（FAQ）

### Q0：为什么仓库不直接提供 `opd2515-macos-27.3-boot.img` 下载？单靠本地编出来的 `184 MiB` `boot.img` 就能启动 macOS 吗？
- **不分发预编译 `boot.img`**：为遵守开源许可证（`BSD-2-Clause-Patent`、`GPL-2.0-only`）与第三方版权合规规范，本仓库与 GitHub Releases 仅分发纯开源源码、EFI 与随行套件，请按 **[docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md)** 在 Apple Silicon Mac（或个人私有 GitHub Actions `macos-26` Runner）本地构建 `out/opd2515-stage6b.img`。
- **单靠 `184 MiB` `boot.img` 也不能直接启动全新平板！** 它只包含 `UniXNU.efi`、`DarwinBoot.efi`、XNU 内核、OPD2515 硬件驱动、GPU 插件与 `19 MiB` 空白 Data 稀疏种子，**不含** Apple 版权所有的 `16.395 GiB` macOS 27.3 操作系统本体。
- 新机器必须按 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)** 用 `scripts/build_shngroot.py` 从 Apple 官方 `26C5035r` IPSW 构建并校验 `16.395 GiB SHNGROOT v2` 写入 `p16 unixnu`，用 `scripts/extract_vendor_fw.sh --for-build` 提取本机固件，用 `scripts/prepare_runtime_inputs.py build-data-seed --gib <306|128|96>` 与 `build-gpu-and-trust` 准备好本地 `runtime/` 并编译 `out/opd2515-stage6b.img`，再执行首次 `bash scripts/boot_macos.sh --init-data` 初始化 `SHNGDATA` 持久层；已有旧版的存量用户则按 **[docs/UPGRADE_GUIDE.md](UPGRADE_GUIDE.md)** 3 秒导入旧 `p17` `runtime/` 或启用平板本机免电脑双槽 OTA（严禁 `--init-data`）。

### Q0.5：我没有物理 Mac（只有 Windows / Linux），怎么下载苹果 IPSW 并完成首次安装？
- **下载苹果 IPSW 与生成 `16.395 GiB SHNGROOT v2` 完全不需要 Mac**：
  - 确切文件名：`UniversalMac_27.3_26C5035r_Restore.ipsw`
  - Apple 官方公开直链：`https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw`
  - 在 Windows / Linux 安装 Python 3.11+ 与跨平台 `blacktop/ipsw` 后，直接运行 `python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img --delete-aea` 即可本地下载、解密、校验并写入平板 `unixnu` 分区（无需云端中转 16.4 GiB 大文件）。
- **只有约 `184 MiB` 的 `out/opd2515-stage6b.img` 构建需要 macOS（一次性）**：
  - 将本仓库导入你自己的 **GitHub Private（私有）仓库**，上传从自己平板提取的 5 个构建期固件（约 `150 KiB`），手动运行内置工作流 **`.github/workflows/private-personal-build.yml`** 即可在 `macos-26` Runner 上自动产出约 `90–110 MiB` 的压缩启动镜像供自己下载（或按小时租用云 Mac / 借用朋友的 Mac）；详见 **[docs/FIRST_TIME_INSTALL.md · 没有物理 Mac 的 0→1 装机方案](FIRST_TIME_INSTALL.md#没有物理-mac-的-01-装机方案windows--linux-用户必读)**。
  - 一旦首次进入平板 macOS 27.3 并配置双系统与 `sudo opd-updater init-builder`，后续所有升级均可直接在平板本机完成，再也不需要 Mac！

### Q1：执行 `fastboot boot` 时一直卡在 `< waiting for any device >`、报误进 ABL Fastboot 或发送后没有开机？
- 本项目**仅支持 GBL SuperFb Fastboot**，**不支持** Android 原厂/旧签名 ABL Fastboot（严禁使用 `adb reboot bootloader` 或「电源键 + 音量下键」）。
- **重要避坑（`product=canoe` 假阳性，见 #118）**：刷入 `abl-original-signed.img` 后，即使误用 `adb reboot bootloader` 进了 Android ABL Fastboot，`fastboot getvar product` **同样会返回 `canoe`**！真正的 GBL SuperFb Fastboot（`BDS.efi`）**绝不会发布 `current-slot`、`unlocked`、`is-userspace`**，且没有 `oem device-info` 命令（部分版本也不支持 `fetch`）——看不到这些变量是 GBL SuperFb 的正常现象，而刷 `abl_<SLOT>` 时报 `critical` 分区保护拒写通常说明误进了 Android ABL Fastboot。请务必通过 `python3 scripts/fastboot_guard.py probe`、`bash scripts/check_prereqs.sh` 或 `bash scripts/boot_macos.sh` 自动鉴别，不要手工盲敲 `fastboot boot`；若在阶段 3.2 后黑屏需要回滚原厂，详见 **[docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md) 3.3 节**。
- 正确进入 GBL Fastboot 步骤：① 先关机；② **先按住「音量上键（Vol+）」不放，再按「电源键」开机**，看到 **`Entering Boot Menu`** 立刻松手等待 3 秒；③ 在 **`Boot Menu`** 中用音量键选 **`Enter Fastboot`** 按电源键确认；④ 待屏幕显示 **`FASTBOOT MODE`** 后再连接电脑。
- **若 `fastboot boot` 返回 OKAY 后设备仍停留在 Fastboot**：立即停止，**严禁重复执行 `--init-data` 或反复强启**（易触发 A/B 自动切槽）。

### Q1.5：降级后为什么会「单槽毒丸」变砖？已部署双槽 GBL 保底时若意外切槽怎么 3 秒自救？
- 从 ColorOS 17 降级到 `16.0.8.310` 后，非活动槽仍残留 ColorOS 17 的官方新版 `abl` + `6.12.69` 内核 + `vbmeta`（与 `.310` 共享 `super` 不兼容）。若只给当前槽刷了 `abl-original-signed.img`，一旦意外切槽就会同时丢失 GBL 菜单并因 `dm-verity` panic 陷入 `05C6:900E` 无限循环。
- **预防**：按 **[docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md) 阶段 5.4** 将已验稳的活动槽 `abl` 镜像同步至非活动槽，并用 `bash scripts/check_prereqs.sh` 确认 `[PASS] 双槽 GBL 保底已就绪`。
- **3 秒自救（已做双槽 GBL 保底后若意外切到旧槽）**：
  1. 按住「音量上键 + 电源键」仍可正常进入 GBL Boot Menu（可直接启动 `macOS 27.3`）；
  2. 如需切回原健康 Android 槽位，按住「音量下键 + 电源键」（或进 `Android Tools → Reboot Tools → Reboot to Bootloader`）进入 `abl-original-signed.img` 的 USB Fastboot，电脑端执行 `fastboot getvar current-slot` 核对当前槽位后切回健康槽（例如原健康槽为 `a`）：
     ```bash
     fastboot --set-active=a
     fastboot reboot
     ```
     即可立即恢复正常开机。

### Q2：屏幕卡死或需要强制重启进入 GBL Fastboot 怎么办？
- **优先软重启（如果串口或 SSH 在线）**：
  - USB-C 串口输入 `reboot gbl`（写入 `0x3d`，约 7 秒 0 按键直进 GBL Fastboot，需新版 `0x3d` `BDS.efi`）、`reboot android`（全版本 `BDS.efi` 通用：严格校验后安全更新 `efisp` 尾 4 KiB 槽位 0 并附带 `0x3e` 兜底，0 按键直切原厂 Android）、`reboot android oneshot`（仅新版 `0x3e` `BDS.efi`：单次 `0x3e` 切 Android，不改写默认项），或 `reboot`（重启至当前 BDS 默认系统）。
  - SSH 下可执行 `sysctl -w kern.opd2515_reboot_gbl=1`（直进 GBL `0x3d`）、`=2`（全版本通用 0 按键直切原厂 Android）、`=3`（PSCI 普通重启至 BDS 默认项）或 `=4`（单次 `0x3e` 切 Android，原版 `BDS.efi` 返回 `ENOTSUP`）；只读状态可查 `sysctl kern.opd2515.switch_status`。原厂 Android 侧可通过极简桌面 App / 下拉快捷开关（`bash tools/android/build_companion_apk.sh`）、KernelSU 模块（`bash tools/android/build_ksu_module.sh`）或宿主机 `bash scripts/reboot_to_macos.sh` 0 按键直切回 macOS。
- **物理按键兜底**：长按 **电源键 10 秒**强制断电，然后按住 **音量上键（Vol+）不放 + 按电源键开机** → 看到 **`Entering Boot Menu`** 松手等 3 秒 → 选 **`Enter Fastboot`** 按电源键进入 **`FASTBOOT MODE`**。

### Q3：如何切换显示缩放倍率或强制恢复 144 Hz / 横竖屏？
- 在原生 **系统设置 → 显示器** 中可直接选择 **`144 / 120 / 90 / 60 Hertz`** 与分辨率、`0°/90°/180°/270°` 旋转。
- 也可在菜单栏点击 `OPDTouchControl.app` 一键切换自动旋转、方向锁定与手动旋转。

### Q3.5：外接显示器最高支持什么分辨率与刷新率？DP 链路规格如何？支持 Apple Studio Display（5K60）吗？

外接显示通过 OPPO Pad Mini 的 **USB-C DisplayPort Alt-Mode** 硬件输出（设备**无 Thunderbolt / USB4 控制器**），当前驱动能力与硬上限如下：

| 规格项 | 当前支持状态 | 说明 |
|---|---|---|
| **默认最高分辨率** | `2560×1440 @ 60 Hz`（1×） | 默认单 Layer Mixer（`display.wide = 0`），单 mixer 宽度上限 `2560 px` |
| **宽屏模式最高分辨率（`v0.5.4+`）** | **`3840×2160 @ 60 Hz`（4K60，1×）** | 默认关闭；在终端/串口执行 `s6 tune display.wide 1`（或启动参数 `dp-wide=1`）启用双 Layer Mixer（3D Merge）+ 宽总线 |
| **5K60（如 `5120×2880@60Hz`）** | ❌ **不支持** | 受三重硬上限约束：① 驱动暂不支持 **DSC 压缩**；② SM8845P `dptx0_pixel0_clk` 上限 `675 MHz`；③ 外接直扫帧缓冲槽位上限 **`32 MiB`**（4K `3840×2160×4 B = 31.64 MiB` 刚好落入，5K `5120×2880×4 B = 56.25 MiB` 超出上限） |
| **DP 链路速率 / 通道 / DSC** | **RBR / HBR / HBR2 / HBR3**（2/4-lane），**无 DSC** | 依显示器与线材/扩展坞自动训练链路；仅只读记录 DPCD `dsc`/`fec`，不启用压缩输出 |
| **双屏与外接 HiDPI** | ✅ 内屏 + 外屏同时显示（扩展/镜像） | 暂不支持仅外接息内屏（Clamshell，见 `#309`）与外接 2× HiDPI 缩放（见 `#308`） |
| **DP 音频与 PD 回充** | ✅ 支持 DP 音频与标准 PD 供电 | 为保证硬件安全，DP / USB Host 活跃期间快充驱动默认启用保护互锁，**不会触发高压大功率快充**（详见 `#242`） |

- **关于 Apple Studio Display（5K）**：截至 `v0.5.4` **尚未有实机验证记录**。由于平板无 Thunderbolt 控制器且不支持 5K / DSC，直连时 Studio Display 会降级走 USB-C DP Alt-Mode（按显示器 EDID 协商至不高于 4K/2.5K 的模式，具体取决于 EDID 与 `display.wide=1`）；苹果私有协议控制项（**亮度调节、True Tone、Center Stage**）不支持；背后 USB-C 接口在 4-lane DP 模式下仅剩 USB 2.0 带宽。欢迎有设备的用户实测并反馈日志。

### Q4：如果 `OPDUnlock` 触控锁屏遇到异常无法解锁怎么办？
- 在锁屏界面底部始终保留 **「使用系统密码」** 按钮，可一键退回 macOS 原生密码输入。
- 若需彻底恢复系统默认登录机制，通过 USB-C `en1` 或 Wi-Fi SSH 登录平板后执行：
  ```bash
  sudo bash /path/to/restore_authdb.sh
  ```
  1 秒内即可恢复 macOS 原生 `authorizationdb`。

### Q5：如何确认系统所有硬件均处于零错误健康态？
- 通过 USB-C 串口运行 `sys snap`，检查末尾 **`smmu_err=0`**、`cb3_fsr=0x400`、`cb0_fsr=0x0` 即代表全系统 SMMU 与显示/存储/GPU 零异常运行。

### Q5.5：平板能发文件，但 Mac 或 iPhone 找不到平板怎么办？

先在平板访达的「隔空投送」页确认接收范围，保持平板解锁，用另一个设备试发一个小文件。设备名称短暂出现或弹出投送代码，只说明发现或配对已开始。接收设备实际收到文件，才算该方向通过。投送代码只应输入到发送设备的原生 AirDrop 提示中。[Apple 的 AirDrop 使用说明](https://support.apple.com/zh-cn/102538)

如果平板能发现发送端，但发送端持续看不到平板，可先关闭并重新打开平板的 AirDrop 接收范围，再检查平板和发送端的发现状态。如果同时遇到 Wi‑Fi 明显降速，记录平板的 Wi‑Fi 主信道和 `awdl0` 所用信道。在一台 OPD2515 的 v0.5.3 实测中，两者分别在 157 和 149 时，同一节点下载约 16 Mbps。将自己的 5 GHz 接入点改到主信道 149 后，平板实测约 87–99 Mbps。不同路由器和地区可用信道有差异。改信道会让已连接设备短暂掉线。这一步可用于网速对照，完成后仍需分别验证两个 AirDrop 方向。

在同一次排查中，平板的附近身份注册反复返回 `ServerRegistrationUnsupported`。确认有本地副本后，退出平板的 Apple 账户，重启回正式版，再重新登录该账户。Mac 与平板随后双向收到小文件。测试期间还刷新过接收服务，尚无法归因于某个单独操作。退出 Apple 账户会暂停该设备的 iCloud 同步。该对照适用于仍能使用原生接收范围、且反复遇到相同注册错误的情况。一轮小文件验收无法覆盖长时间或大文件传输。

### Q6：安全更新路径与系统安全机制（SIP / AMFI / Sandbox / Secure Boot / FileVault / Keychain）现状如何？

本项目定位为面向非 Apple Silicon 硬件的开源实验性移植，**不具备原厂 Mac 的硬件级信任根（Apple SEP / CTRR / Secure Boot）**，安全边界如下表所示（建议据此评估设备适合存放的数据级别）：

| 安全维度 | 当前状态 | 事实依据与限制说明 |
|---|---|---|
| **Bootloader / 物理信任链** | 已解锁（非 Apple Secure Boot） | 需解锁 Android Bootloader 并配合 Root/GBL 引导，不存在 Apple iBoot/SEP 硬件签名链；物理接触设备可直接读写未加密分区。 |
| **内核只读保护（CTRR / KTRR）** | 不支持 | SM8845P 无 Apple CTRR 硬件，`board.toml` 显式设置 `kernel-ctrr-to-be-enabled = 0`；内核为开源自编译 `UniXNU` + OPD2515 驱动。 |
| **SIP（System Integrity Protection）** | 部分生效（ROSV 保护启用，无硬件信任根） | 系统卷受 `VerifiedRoot` 签名窗口只读映射（`wr=0`），`Sandbox rootless.conf` 规则有效（见 `L-16`）；但因引导链已解锁且支持自定义内核/boot-args，无法抵御具有底层/Root 权限的篡改。 |
| **AMFI / 代码签名** | 放宽（`cs-lazy=1` + 必要运行时 `text_fixups`） | 启用 `cs-lazy=1` 延迟校验，且通过 `DarwinBoot` `text_fixups` 对少量用户态系统库做了透明指令修补（如显示/Continuity 兼容）；`vmm-present = 1` 用于避免无 Apple PMGR/SEP 导致 AMFI panic。 |
| **macOS App Sandbox** | 基础机制运行 | 内核 Sandbox 策略正常加载，但受上述底层信任链与已解锁引导边界制约。 |
| **FileVault（全盘加密）** | 不支持 | 依赖 Apple SEP/硬件密钥与原生 Preboot 引导链，当前 `SHNGDATA` 持久层为未加密 APFS 卷。 |
| **Keychain / SEP 凭据** | 软件模拟（无硬件 SEP） | 通过 `AppleKeyStoreState` + `SoftwareAES` 提供基础会话/钥匙串兼容，无每用户硬件 SEP keybag（部分需要创建首个 SEP 凭据的流程受限，见 `#97`）。 |
| **macOS 安全更新路径** | 项目双槽 OTA / 源码重编 | 不支持直接走 Apple 系统设置「软件更新」在线升级；Apple 发布新版本后需等待上游 `UniXNU` 与本仓完成内核/offset/IPSW 适配，再通过双槽 OTA 或本地重编升级（无固定 SLA）。 |
| **高通 / OPPO 底层固件 CVE** | 随本机 ColorOS 版本固定 | 底层子系统固件（WPSS/ADSP/GPU/VPU 等）来自用户本机 ColorOS（如 `.310`/`.500`/`.501`）提取，且为保留解锁/引导链需关闭 Android 自动 OTA，因此底层固件安全补丁停留在所驻留的 ColorOS 版本。 |
| **源码可审计性与可复现性** | 内核/驱动/脚本全开源 + `.pins` 校验 | 本仓驱动、7 个配套 Fork 与随行工具均开源可审计；固件与苹果基线镜像通过精确 `(sha256, size)` `.pins` 白名单校验，用户可在本地独立复现构建。 |

### Q6.5：双系统部署 GBL 后，能否在引导层保留「伪回锁 / 启动状态伪装（`verifiedbootstate=green` / `flash.locked=1`）」？
- **不在本项目路线图内**。OPPO Pad Mini 双系统依赖真解锁 Bootloader + GBL/SuperFb 引导链，本项目（含 `gbl_root_canoe` 与 `UniXNU`）**不会**在引导层加入 `verifiedbootstate` / `flash.locked` 伪装或任何针对银行 App / Play Integrity / 完整性校验的绕过功能。
- 如果你在原厂 Android 侧对银行 App、支付风控或硬件 TEE 证明有刚性要求，请在解锁 Bootloader 或部署双系统前充分评估并权衡是否采用独立设备折腾。
