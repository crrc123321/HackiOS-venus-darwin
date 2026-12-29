<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
<div align="center">

# 小米 11 运行原生 iOS 27

**`HackiOS-venus-darwin` · XNU 12377（`xnu-12377.121.6`）+ 原版 iOS 27.2（iPhone 11 Pro Max 规格）**

基于 [HackiOS](https://github.com/oosexgang/hakios-xnu-kernel) 将 Apple 开源 XNU 内核与未修改的 iOS 27 用户态移植到 **小米 11（Xiaomi Mi 11，骁龙 888 / SM8350，代号 `venus`）**，支持保留原厂 Android / HyperOS 的脱机双系统切换。

[![Docs & Tools: MITNC-1.1](https://img.shields.io/badge/Venus%20Additions-MITNC--1.1-red.svg)](LICENSES/other/MITNC-1.1)
[![Upstream XNU: APSL-2.0](https://img.shields.io/badge/Upstream%20XNU-APSL--2.0-blue.svg)](LICENSES/other/APSL-2.0)
![Device](https://img.shields.io/badge/Device-Xiaomi%20Mi%2011%20(venus)-lightgrey)

[核心亮点](#1-核心亮点) · [硬件与功能支持状态](#2-硬件与功能支持状态) · [已知限制与不修复项](#3-已知限制与不修复项) · [快速构建与双启动](#4-快速构建与双启动) · [三仓架构与工作原理](#5-三仓架构与工作原理) · [AI-Agent-协作入口](#6-ai-agent-协作入口) · [致谢与许可](#7-致谢与许可)

</div>

> [!WARNING]
> **实验性项目 · 编译与刷机前必读**
>
> - 本项目仅在 **小米 11（`venus`）12GB + 256GB** 机型上完成完整真机验证。**本仓库与配套仓库均不分发预编译镜像、Apple IPSW 或高通/小米闭源固件**，建议直接克隆源码（或交给你的 AI Agent 按 [`AGENTS.md`](AGENTS.md) 读取本仓库）在本地编译。
> - **8GB 内存版本**：底层 UEFI 内存保留区需按 [`HackiOS-UEFI-venus`](https://github.com/crrc123321/HackiOS-UEFI-venus) 指引核对修改。
> - **128GB / 其他分区布局**：编译 `loader.efi` 前必须先将 [`arch/arm64/boot/dts/venus/board.dts`](arch/arm64/boot/dts/venus/board.dts) 中 `storage { }` 的 `unique-guid`、`first-lba`、`last-lba` 替换为你本机 UFS `darwin` 分区的真实 GPT 表项，否则安全校验会拒绝写盘。
> - **双系统 B 槽 `devcfg_b` 一致性**：若 Slot A 刷有解锁温控的 2021 `devcfg_a` 而 Slot B 残留 2024 版小米 `devcfg_b`（含 `/dev/oem/limits` 72.7℃ 锁频），切至 B 槽进 iOS 会在开机数秒后被硬件 `cpucp` 压死至 710/844 MHz；刷入双系统前请按 [`docs/venus/dualboot.md`](docs/venus/dualboot.md) 核对并同步 `devcfg_b`。

## 1. 核心亮点

- **iPhone 11 Pro Max 点对点级画质**：移植目标规格切换为 iPhone 11 Pro Max，渲染分辨率从 `1792×828` 提升至 `2688×1242`（像素数提升 2.25 倍），在小米 11 2K OLED 屏上接近点对点显示。
- **APFS 原生数据持久化 & UFS 直启**：采用上游原生 APFS 数据卷方案，直接从 UFS 闪存启动系统，支持正确读取分区容量与跨重启写盘保存应用与设置；并修复大卷 `apfs_w_queues_full()` 误判导致的写盘提交风暴，`/var/jb` 挂载耗时从 ~35 s 降至 ~2 s，UFS 轮询开销下降 95%+。
- **ARMv8 硬件密码学指令加速、高通多核邮箱硬中断与内核健壮性升级**：合并上游 ARMv8 硬件加密引擎（`crypto/`），在骁龙 888 真机实测启用 **`aes` / `ghash` / `sha1` / `sha256`** 硬件指令（SHA-256 验签提速 ~10×，并补齐 AES-XTS、AES-GCM、ChaCha20-Poly1305，7,584 项测试向量零失败）；新增并默认开启高通共享邮箱中断 **`ipcc_irq=1`**（GIC SPI 261，替代 ADSP/SLPI/Wi-Fi 周期轮询）；同步合入默认开启 `gpu_recover=1`（GPU 挂起自愈）、`apfs_rw` `DKIOCSYNCHRONIZE` 结构体与 `listxattr` 修复、`ufshc` `UNIT ATTENTION` 重试、`wifi.c` GLINK 内存屏障、关机/重启统一 `darwin_drivers_stop()` 优雅关停 GPU/Wi-Fi/ADSP、外设超时时钟先采修正，以及 `venus` ADSP `battmgr` 电流符号规范化（正确上报负放电电流与充放电净流状态）。
- **Arcturus Engine 全局 Metal（`metal_all=1`）与多轮深度性能优化**：支持 `Adreno 660` 硬件 Fence IRQ（100% 零轮询）、RBBM 硬件时钟门控与 5 档按需 DVFS（315–840 MHz，触摸直冲 676 MHz / 50 ms 快速响应）、激活 SM8350 3 MB LLCC 系统缓存（CPUSS 3 MB + GPUHTW 1 MB + GPU SCID 12 1 MB）、实现全格式片上清屏的零 DRAM 延迟分配 `MTLStorageModeMemoryless`、**池化 2D RenderTarget 延迟按需清零（Lazy Zeroing）**、**移除开机着色器编译弹窗并改为后台静默自动预热**、**着色器缓存按确定性编译器源码哈希解耦**（避免修改 Metal 运行时后缓存大面积失效）、AIR 编译器 sRGB 曲线与 `calculate_*_lod` 纹理 LOD 修复、**SpringBoard 控制中心图标视图保活与遮挡截图屏蔽**（`inject_sb.c`）、**Adreno 660 GPU 原生 2-plane YCbCr（`NV12`/`P010`）直转 UBWC `RGBA8`/`RGBA16F`（零 CPU 拷贝、零 `IOSurfaceLock`、`format 540` 硬件直采）**，并升级 120 Hz 高优先级无抖动 VSync 与 TE 精准翻页唤醒；真机实测峰值达 **123.8 fps**（多段满秒持续 **120 fps**、帧间隔中位 `< 9 ms`、95% 帧 `≤ 15 ms`）。
- **SM8350 VPU 2.0 原生硬件视频解码（8-bit H.264/HEVC + 10-bit HEVC Main 10）**：自研 SM8350 Venus / Iris2 VPU 2.0 驱动（`/dev/darwin-video`，0 Hz 纯中断唤醒）与纯内核 `AppleVideoToolboxParavirtualizationDriver`（零用户态 dylib 注入）直连原版 `VideoToolbox` / `videocodecd` → `MiniIOSurface`（`420v`/`420f`/`x420`/`xf20`）→ Adreno 660 GPU 原生 2-plane UBWC 渲染全链路；实测 Safari / B 站多视频连续硬解 100% 帧吐出、10-bit HEVC Main 10 P010 逐像素与 FFmpeg 比特级一致、零 SMMU 故障与零 IOVA 泄漏，默认开启 `video=1`。
- **应用生态与基础 Apple 服务**：修复 App Store、天气等部分 Apple 服务加载；集成 Jailbroken 环境与 TrollStore Lite，支持开机自动注册 `/var/jb/Applications` 与侧载应用，并在 `libdarwin-lsreg.dylib` 中拦截 **Rebuild Icon Cache** 自动重注册，彻底解决重启或刷新图标缓存后 TrollStore Lite 及侧载应用消失的问题。
- **iPhone 16 Pro Max 规格灵动岛、原生 `DynamicSplit` 状态栏与全局实时活动**：将 `SBUISystemApertureLayoutMetrics` 对齐 iPhone 16 Pro Max 规格（`125.33 × 36.67 pt`，距顶部 `14.00 pt`，3x 整数像素无模糊），并在 SpringBoard 中通过 `UISDisplayContext` 向全系统广播 `exclusionArea`（`144.33, 14.00, 125.33, 36.67`）与安全区（`peripheryInsets.top = 50.67 pt`、`safeAreaInsetsPortrait.top = 62.00 pt`），自动切换全系统状态栏至原生 **`STUIStatusBarVisualProvider_DynamicSplit`**（`53.67 pt` 高、16 pt 字体、与灵动岛垂直居中并带挤压避让动画，左侧针对小米 11 挖孔保留 `32 pt` 避让）；同时解锁全系统 `DeviceSupportsDynamicIsland`（全部 `@apps` + `ClockAngel` / `ActivityProgressUI` / `MediaRemoteUI` / `ReplayKitAngel` / `mobiletimerd` / `mediaremoted` / `liveactivitiesd` / `chronod` / `replayd` / `voicememod`），计时器、秒表、语音备忘录、媒体播放、录屏、下载进度与手电筒/充电均已原生上岛。
- **原生 D431 三摄多流架构、Apple 官方小黄花自动微距与并行双边降噪 ISP**：彻底移除旧版全局 `cropMode/rotation` 补丁，完整实现 `BWFigCaptureSynchronizedStreamsGroup` + `BWBravoStreamSelector` 单 IFE 原生三摄调度（主摄 `S5KHMX` 27.14 MP 2×2 标准 Bayer、超广角 `OV13B10` 13.13 MP、长焦微距 `S5K5E9YX04 + DW9800` AF 与前摄 `S5K3T2` 2×2），并将 Apple 官方 `CAMAutoMacroButton` 小黄花自动微距状态机原生移花接木到小米 11 长焦微距镜头（0–10 cm 近景自动弹出、默认开启、单击开关切换、拉远单跳 `3 → 0` 直回主摄）；在 `cameracaptured` 与 `Camera.app` 中系统级修复 `1:1` 方像素取景与非超取景框原生布局（拍照 4:3 `1.000×` 零裁切、视频 16:9 原生比例、放大器与三方 App 均无拉伸），并接入 OIS 低噪曝光曲线（`4.0×` 增益拐点）、2×2 区域降采样对角 Bayer 均值与 8 核并行移位双边 Y+UV 降噪，预览稳定 `20–29 fps`、`4032×3024` 静图清晰干净。
- **完整日常外设与真实断电关机**：触屏（接入 TLMM 硬件中断）、双扬声器、听筒、麦克风、18W 有线充 + 无线充电、线性马达全局触感、手电筒、前后多摄、Wi-Fi、蓝牙音频及 iOS 内真实 PSCI 断电关机均已打通。
- **原生去补丁亮度与自动亮度（`AppleARMBacklight` + 原生 `AABC`）**：自研纯内核 IOKit 驱动 `AppleARMBacklight`（`drivers/iokit/BoardBacklight.cpp`）与虚拟 ALS HID 代理（`{0xff00, 0x04}`，`BoardSPU.cpp`），直接将原版 `CoreBrightness` / `BrightnessControl` / `AABC` 与 `MobileGestalt` 桥接至小米 11 三星 E4 OLED（MIPI DCS `0x51`，`DBV 4..2047`、`2..600 nits` Gamma 2.2 感知曲线），彻底移除 `libdarwin-brightness.dylib` 用户态 Hook；同步修复 `AppleSPUTimesync` 缺失 `"ap-cont"`/`"calendar"` 键导致的亮屏唤醒 `SpringBoard` `SIGSEGV`，并加入 `darwin_backlight_wake_hint()` 预唤醒显示 VSync 消除熄屏唤醒阻塞。
- **CPU 深度休眠、息屏省电与全栈温控治理**：修复 PSCI 24 MHz→19.2 MHz 广播定时器换算与小核 SPI 路由（`CPU_SUSPEND` 从 0 跃升至 **3,300+ 次/10 s**）、修复上游 Linux `ath11k` `dp_rx.c` 空环返回 1 导致的 1 kHz 轮询锁死并加入息屏 10 Hz 退避（PCIe MMIO 写入量降低 **92.5%+**）、新增息屏 GPU 运行时 Slumber（GX/GMU/RSCC 断电休眠、亮屏 ~10 ms 无缝唤醒）、息屏 0 Hz VSync 与 0 Hz 功放休眠、打通 `kern.darwin.thermal_pressure` → `/darwin/bin/thermald` 系统温控压力上报，并参考 iDroid 精简 78 个无效后台守护进程（`497` 任务、`0` `failed lookup`）。真机息屏实测 `kernel_task` CPU 耗时暴降 **92.4%**（`7,433 ms → 567 ms` / 10 s），SoC 回落至 **45–47℃**、电池 **34–36℃**、待机电流 **68–265 mA**。
- **脱机双系统切换**：内置图形化 UEFI 双启动菜单（`boot_b`，当前支持音量键选择 + 电源键确认，暂不支持触屏），配合 Android 侧 [SwitchToiOS](https://github.com/crrc123321/SwitchToiOS) 实现脱离电脑在 HyperOS 与 iOS 27 之间双向切换。

## 2. 硬件与功能支持状态

✅ 可用　🟡 部分可用 / 仍有优化空间　❌ 不支持 / 确定不修复

| 状态 | 模块 | 当前实测表现 |
| :---: | --- | --- |
| ✅ | 触控与按键 | STMicroelectronics FTS 多点触控（已接入 TLMM 硬件中断 `INTID 240`，空闲 SPI 轮询降低 99.9%）、电源键与音量键（自适应 `64 ms / 16 ms` 轮询）正常 |
| ✅ | 存储与持久化 | UFS 闪存原生启动，APFS 原生数据卷支持读取容量与跨重启持久化 |
| ✅ | 充电与电量 | 电量百分比显示、18W 有线充电、**无线充电状态显示**可用；已规范化 `venus` ADSP `battmgr` 充放电电流符号，净放电电流与剩余时间估算准确上报 |
| ✅ | 音频基础通路 | CS35L41 双扬声器、听筒、WCD938x 内置麦克风可用 |
| ✅ | 显示与亮度 | 2688×1242 渲染、**纯内核原生 `AppleARMBacklight` + 虚拟 ALS HID 代理**（彻底移除 `libdarwin-brightness.dylib` 补丁），支持设置与控制中心滑块双向同步（设置内 120 fps 跟手）、原版 iOS `AABC` 自动亮度与「显示与文字大小」自动亮度开关、OLED 平滑亮灭屏渐变、手电筒；已修复 `AppleSPUTimesync` 亮屏唤醒 `SpringBoard` 崩溃并接入唤醒 VSync 预热 |
| ✅ | 震动与触感 | AW8697 线性马达与 iOS 系统全局触感反馈可用 |
| ✅ | 运动与姿态 | 陀螺仪、加速度计、自动旋转、抬手亮屏可用 |
| ✅ | 电源管理与温控 | PSCI 深度休眠（`CPU_SUSPEND` 3,300+ 次/10 s）、高通多核邮箱共享中断 **`ipcc_irq=1`**（默认启用）、息屏 GPU/VSync/功放/Wi-Fi 联合降耗与 `/darwin/bin/thermald` 温控上报生效，息屏 SoC 45–47℃ / 电池 34–36℃ / 电流 68–265 mA；iOS 内关机可实现**真实断电**（支持关机充电） |
| ✅ | 越狱与三方应用 | Jailbroken 环境 + TrollStore Lite，开机自动注册应用且支持 **Rebuild Icon Cache** 后自动保留图标，可稳定安装第三方 `.ipa` |
| 🟡 | Wi-Fi | 支持普通家用 WPA2/WPA3 搜索、连接与上网，实测峰值约 ~300 Mbps；可在进入锁屏 **18 秒内自动连上已保存 Wi-Fi**，并已修复上游 `ath11k` 1 kHz 轮询锁死与加入息屏 10 Hz 退避。企业级加密（WPA-Enterprise）未实测；设置页中 Wi-Fi 6 仍显示为 Wi-Fi 5 |
| 🟡 | 蓝牙 | 支持搜索、配对与蓝牙音频播放，已修复“扬声器发声后再切回蓝牙音频导致蓝牙挂死/反复重启”的 Bug；**蓝牙麦克风不可用** |
| 🟡 | Metal 与流畅度 | 已打通 `metal_all=1` 全局 Metal（Arcturus Engine 2.0 / Adreno 660），完成全栈深度优化（3 MB LLCC、GPU 硬件 Fence IRQ + 50 ms 响应 5 档 DVFS + 默认 `gpu_recover=1`、零 DRAM `Memoryless` 与池化 RenderTarget 延迟按需清零、无弹窗后台静默预热与编译器哈希缓存解耦、AIR sRGB/LOD 修复、SpringBoard 控制中心图标保活与遮挡屏蔽、GPU 原生 2-plane NV12/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝转换、`work_interval` 联动预升频、高优先级无合并抖动 120 Hz VSync/TE 翻页唤醒等）；真机实测峰值 **123.8 fps**（帧间隔中位 `< 9 ms`、95% 帧 `≤ 15 ms`），发热较早期明显改善 |
| ✅ | 摄像头 | 原生 D431 四流多摄架构（主摄 `S5KHMX` 27.14 MP / 超广角 `OV13B10` 13.13 MP / 长焦微距 `S5K5E9YX04 + DW9800` AF / 前摄 `S5K3T2`），已彻底移除旧版全局拉伸补丁并系统级修复相机/放大器取景比例（照片 4:3 零裁切 `1.000×`、视频 16:9 原生比例）；原生解锁 Apple 官方**小黄花自动微距**（0–10 cm 自动弹出、默认开启、支持单击开关，拉远单跳直回主摄），配合 OIS 低噪曝光曲线与 8 核并行双边 Y+UV 降噪，预览稳定 `20–29 fps`、`4032×3024` 拍照正常出片（受高通单 IFE 限制，跨镜头硬件切换有短暂黑帧过渡） |
| ✅ | 灵动岛与状态栏 | 已按 **iPhone 16 Pro Max** 规格重构灵动岛（`125.33 × 36.67 pt @ y=14.0 pt`）、系统级原生 **`DynamicSplit` 状态栏**（`53.67 pt` 高、16 pt 字体、挤压避让动画 + 小米 11 左上角挖孔 `32 pt` 避让）与 `62.0 pt` App 顶部安全区；全局解锁 `DeviceSupportsDynamicIsland` 后，**计时器、秒表、语音备忘录、音频播放、录屏、Safari 下载、充电、手电筒、铃声调节**等实时活动均已正常上岛 |
| 🟡 | 双启动引导器 | 脱机图形菜单（HyperOS / iOS 27、10 秒无闪烁倒计时）已可用，仅支持音量键/电源键交互，暂不支持触屏 |
| 🟡 | 指南针与自动锁屏 | 静态方向基本稳定，但转动机身时指南针方位角仍存在跳变；1 分钟自动熄屏/锁屏计时器暂未完全生效（待后续排查） |
| ✅ | 视频硬解（VPU 2.0） | **Phase 1–4 全链路实机验证通过（默认开启 `video=1`）**：自研 SM8350 Venus / Iris2 VPU 2.0 驱动（`/dev/darwin-video`，0 Hz 纯中断唤醒、并发 DRC 序列化保护）与纯内核 `AppleVideoToolboxParavirtualizationDriver`（`BoardVideoParavirt.cpp`，零用户态注入）完整打通 **8-bit H.264 / HEVC（NV12 `420v`/`420f`）** 及 **10-bit HEVC Main 10（`TP10_UBWC` DPB + 线性 P010 `x420`/`xf20`）** 原生 `VideoToolbox` 硬解，并接入 **Adreno 660 GPU 原生 2-plane YCbCr/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝渲染**（`backboardd` 实测零回落、96.5 fps 流畅合成，10-bit HEVC 6/6 帧 P010 与 FFmpeg 逐像素比特级一致，0 超时 / 0 SMMU 故障 / 0 IOVA 泄漏）；`<128×128` 缩略图及 12-bit/4:4:4 自动回退软解（SM8350 硬件不含 AV1；VP9/硬编待选扩展） |
| ❌ | NFC / 接近传感器 / 基带 / LDAC / 蓝牙麦 | 架构或硬件层面限制，详见下方[已知限制与不修复项](#3-已知限制与不修复项) |

## 3. 已知限制与不修复项

以下功能已评估确认在现有框架下**无法修复或性价比极低**，暂不列入当前目标：

- **NFC**：与 `AppleSEPStorage`、Apple Pay 及 Apple 服务端校验深度绑定，iOS 系统层存在多重安全检查，即便强行绕过也几乎无可用功能。
- **接近传感器（通话黑屏）**：小米 11 采用**听筒超声波方案**测距，而 iOS 内部仅适配红外接近传感器，无超声波调用链路；即便底层读出数值，系统也无法直接调用。
- **蜂窝基带**：高通通信协议与 iOS 原生 `CommCenter` 不兼容，完整原生支持需逆向重写整套通信框架；若走上游现有简化路径仅能数据联网而无短信/通话/VoLTE，实用意义有限。
- **LDAC**：iOS 原生不支持 LDAC 蓝牙音频编码。
- **蓝牙麦克风**：高通芯片与 Apple 博通芯片私有指令及 SCO/HFP 专有扩展不互通，修复成本极高且成功率低。

> 注：**视频硬解**已完成 Phase 1–4 全链路真机验证并默认启用 `video=1`（SM8350 VPU 2.0 / HFI Gen1 硬件驱动 + 纯内核 `AppleVideoToolboxParavirtualizationDriver` + Adreno 660 GPU 原生 2-plane YCbCr/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝渲染，支持 8-bit H.264/HEVC 与 10-bit HEVC Main 10 P010 硬解；SM8350 硬件支持 H.264/HEVC/VP9/VP8，不含 AV1）。

更多当前可继续排查优化的待办项（如指南针转动跳变、自动锁屏、视频硬解后续阶段、持续发热优化）见 [`docs/venus/known-issues.md`](docs/venus/known-issues.md)。

## 4. 快速构建与双启动

> 本项目不提供预编译镜像；所有构建命令均在 Linux 主机上执行，且需要你自行准备官方 iPhone 11 Pro Max iOS 27 IPSW 与本机提取的固件目录（通过环境变量 `IOS=/path/to/ios27` 传入）。

```bash
# 1. 在 HackiOS-UEFI-venus 中编译小米 11 底层 UEFI 三件套，复制到 firmware/venus/uefi/
# 2. 核对并修改 arch/arm64/boot/dts/venus/board.dts 中的 storage { } 为本机 darwin 分区 GUID/LBA
# 3. 编译 Wi-Fi 驱动、内核、独立 loader.efi、ArcturusEngine 与用户态镜像（每条命令均需带 IOS=...，需 LLVM 20）
IOS=/path/to/ios27 kernel/lx/build.sh
XNU_CLANG_DIR=/usr/lib/llvm-20/bin IOS=/path/to/ios27 kernel/build.sh
IOS=/path/to/ios27 arch/arm64/boot/build.sh
PATH="/usr/lib/llvm-20/bin:$PATH" IOS=/path/to/ios27 darwin/userland/arcturus.sh
XNU_CLANG_DIR=/usr/lib/llvm-20/bin IOS=/path/to/ios27 darwin/userland/inj26.sh
IOS=/path/to/ios27 darwin/userland/root26-darwin.sh

# 4. 打包脱机双启动镜像（$IOS/ios-boot.img 刷入 boot_b，$IOS/ios-payload.bin 写入 UFS darwin）
IOS=/path/to/ios27 arch/arm64/boot/mkdualboot.sh
```

详细操作手册：
- **从零构建指南**：[`docs/venus/building.md`](docs/venus/building.md)
- **脱机双启动与分区安装**：[`docs/venus/dualboot.md`](docs/venus/dualboot.md)
- **已知问题与待优化清单**：[`docs/venus/known-issues.md`](docs/venus/known-issues.md)
- **上游原始文档索引**：[`Documentation/README.md`](Documentation/README.md)

## 5. 三仓架构与工作原理

本项目由三个职责清晰的仓库协同构成（均面向 **Xiaomi Mi 11 / `venus`**）：

| 仓库 | 职责 | 协议 |
| --- | --- | --- |
| **[`HackiOS-venus-darwin`](https://github.com/crrc123321/HackiOS-venus-darwin)**（本仓库） | XNU 12377 内核、SM8350 / `venus` 板级驱动、Arcturus Engine GPU、用户态 shim、独立 `loader.efi` 及图形双启动菜单 | 上游 APSL-2.0 / MIT + 小米 11 原创文件 MITNC-1.1 |
| **[`HackiOS-UEFI-venus`](https://github.com/crrc123321/HackiOS-UEFI-venus)** | 轻量化 `Mu-Silicium` UEFI 补丁与一键构建仓库（输出 `SILICIUM_UEFI.fd`、`BootShim.bin`、`device-tree.dtb`） | 原创脚本/文档 MITNC-1.1 + 上游补丁 BSD-2-Clause-Patent |
| **[`SwitchToiOS`](https://github.com/crrc123321/SwitchToiOS)** | Android 侧 Root 一键切 B 槽重启应用（Slot A HyperOS → Slot B 双启动菜单） | MITNC-1.1 |

启动链路概览：
1. Android 下点击 `SwitchToiOS` 切换活动槽位至 Slot B 并重启；
2. 高通 ABL 从 `boot_b` 启动 `ios-boot.img`（`BootShim` + `Mu-Silicium UEFI` + `loader.efi`）；
3. `loader.efi` 渲染图形双启动菜单（默认 10 秒倒计时进 HyperOS，音量键切换、电源键确认）：
   - 选 **HyperOS**：安全改写 LUN 4 GPT 切回 Slot A 并重启回 Android；
   - 选 **iOS 27**：从 UFS `darwin` 分区 LBA `2800000` 脱机读取 `ios-payload.bin`（XNU 内核 + 小镜像 + 常驻 `flashboot.apfs` + 启动参数），拉起满血 8 核 XNU 并挂载原生 APFS 系统/数据卷进入 iOS 27。

## 6. AI Agent 协作入口

如果你打算让自己的 AI Agent 接手编译、适配 **8GB / 128GB 版本小米 11** 或继续排查剩余 Bug，请先让它阅读根目录的 **[`AGENTS.md`](AGENTS.md)**：其中汇总了本机 `cmdline` 608 字节上限、`sound_gain=0` 扬声器保护、bench 复位规则、板级文件位置、脱敏检查命令与当前待办清单。

## 7. 致谢与许可

### 鸣谢
- **[HackiOS (`oosexgang/hakios-xnu-kernel`)](https://github.com/oosexgang/hakios-xnu-kernel)**：本项目直接基于上游 `darwin` 分支构建，感谢原作者开源 XNU 移植、loader、Arcturus Engine 与用户态基础框架。
- **[iDroid (`tiann/iDroid`)](https://github.com/tiann/iDroid)**：为用户态守护进程精简与系统优化提供了重要参考方向。
- **[K90-iOS26 (`iola1999/hackios-redmi-k90-annibale`)](https://github.com/iola1999/hackios-redmi-k90-annibale)**：为 iOS 内真实 PSCI 断电关机、双启动体验以及 AI-Agent 友好型仓库组织提供了宝贵思路。
- **[Project-Silicium (`Mu-Silicium`)](https://github.com/Project-Silicium/Mu-Silicium)**：提供底层骁龙 888 / `venus` EDK2 UEFI 基础平台。

### 许可协议与免责声明

- **混合许可边界**（详见 [`NOTICE.md`](NOTICE.md)）：
  - 上游原有及衍生自 Apple XNU、HackiOS `xnuloader` 与用户态的代码严格保留原有的 **[APSL-2.0](LICENSES/other/APSL-2.0)** 与 **[MIT](LICENSES/preferred/MIT)** 许可；
  - 由 `crrc123321` 针对小米 11 独立原创的新增文档、Agent 指南、板级配置及标有 `SPDX-License-Identifier: LicenseRef-MITNC-1.1` 的独立工具脚本，采用 **[MIT + No Capture License (MITNC-1.1)](LICENSES/other/MITNC-1.1)**。
- **免责声明**：本项目与 Apple Inc.、Xiaomi 及 Qualcomm 无任何关联，仓库不包含任何 Apple 系统文件、IPSW、厂商固件或预编译二进制。解锁 Bootloader、调整 UFS 分区与刷写 `boot` 分区存在数据丢失或变砖风险，操作前请务必自行完整备份并承担全部风险。
