<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
# 小米 11（`venus`）已知问题与待优化方向

本文档记录当前仍处于待解决/可优化状态的问题，并附上已排查到的根因线索与代码入口，方便社区开发者与 AI Agent 直接接力。

> 已确认在现有框架下**无法修复或无修复价值**的项（NFC、超声波接近传感器、蜂窝基带、LDAC、蓝牙麦克风）详见顶层 [`README.md`](../../README.md#3-已知限制与不修复项)。

---

## 1. 指南针转动时方位角跳变

- **现象**：手机静置桌面时指南针方位角基本稳定，但转动机身时读数仍会出现较明显跳变。
- **已查明线索**：
  - 已切换至原生 `AppleSPUHID` 栈与 SLPI 硬件融合传感器（`rotv` / `game_rv` / `mag_cal`，`kern.darwin.motion_fusion`），并修复了俯仰奇点翻转与 `CoreMotion` `0..6` 校准等级映射；
  - 日志定位到转动跳变主要源于 SLPI `mag_cal` 在线磁偏置收敛时的单帧阶跃（例如收敛瞬间偏移约 30°），当前已在 `userland/userland/src/spu_fusion.h` 加入陀螺仪辅助变化率限幅，但动态旋转手感仍未完全顺滑。
- **排查入口**：
  - `drivers/board/ssc.c`（SLPI 传感器上报与时间戳）
  - `userland/userland/src/spu_fusion.h`（融合与限幅算法）
  - `userland/userland/src/inject.c`（虚拟 SPU HID 事件分发）

## 2. 1 分钟自动锁屏 / 熄屏未完全生效

- **现象**：在设置中将自动锁定设为 1 分钟后，亮屏静置超过 1 分钟（包含锁屏界面）仍常亮不自动熄屏。
- **已查明线索**：
  - 已排查并移除 `userland/userland/src/inject.c` 中每 1 秒定时重发方向与环境光 HID 事件的逻辑（此前该定时器会每秒重置 `SBBacklightIdleTimer`，移除后抬手亮屏自动退回已恢复）；
  - 已在 `inject.c` / `inject_sb.c` 中合入上游 `ca_log=TEXT`（`os_log_set_hook` 转发）与 `touch_lat=1`（`say_endless` 无结束时间循环 CA 动画捕获）诊断钩子，后续可直接上机抓取阻止 `SBBacklightIdleTimer` 或让 `backboardd` 持续活跃的元凶。
- **排查入口**：
  - `userland/userland/src/inject.c`
  - `components/brightness/inject_backlight.c`
  - `drivers/iokit/BoardSPU.cpp` / `drivers/iokit/BoardBattery.cpp`

## 3. 极限重负载下的功耗墙与视频硬解进度

- **现状**：
  - **息屏深度休眠与待机功耗已彻底打通**：完成 PSCI `CPU_SUSPEND`（24 MHz→19.2 MHz 广播定时器换算 + 5 ms 驻留 + 最低 MPIDR 小核 SPI 路由，实测 3,300+ 次/10 s）、默认开启高通共享多核邮箱中断 `ipcc_irq=1`（GIC SPI 261，替代 ADSP/SLPI/Wi-Fi 周期轮询）、APFS `apfs_w_queues_full()` 大卷提交风暴修复、上游 Linux `ath11k` `dp_rx.c` 1 kHz 轮询锁死修复与息屏 10 Hz 退避、息屏 GPU 运行时 Slumber（GX/GMU/RSCC 断电休眠）、息屏 0 Hz VSync 与 0 Hz CS35L41 功放休眠、`kern.darwin.thermal_pressure` → `/darwin/bin/thermald` 压力通知及 78 个无效守护进程精简；真机息屏实测 `kernel_task` CPU 耗时下降 **92.4%**（`7,433 ms → 567 ms` / 10 s），SoC 稳定在 **45–47℃**、电池 **34–36℃**、待机电流 **68–265 mA**。
  - **亮屏交互性能、原生亮度链路与 B 槽 `devcfg_b` 硬件锁频根治**：配合 SM8350 3 MB LLCC、ARMv8 硬件加密指令（`aes`/`ghash`/`sha1`/`sha256`）、Adreno 660 硬件 Fence IRQ + RBBM 时钟门控 + 50 ms 响应 5 档按需 DVFS + 平滑 GPU 温控阶梯（`<76℃` 840 MHz / `<82℃` 676 MHz / `<86℃` 540 MHz）+ 默认 `gpu_recover=1`、池化 2D RenderTarget 延迟按需清零、无弹窗后台静默着色器预热与编译器哈希解耦缓存、SpringBoard 控制中心图标保活与遮挡截图屏蔽、纯内核 `AppleARMBacklight` + 虚拟 ALS HID 代理（彻底去除 `libdarwin-brightness.dylib` 补丁、修复 `AppleSPUTimesync` 亮屏唤醒 `SpringBoard` `SIGSEGV`、加入 `darwin_backlight_wake_hint()` 预唤醒）、GPU 写面跳过冗余刷出、SMMU `dma-coherent`、EL0 时间基快速陷阱、`work_interval` Op 6/7/8 预升频、`cpufreq` 8 ms 触摸/帧直驱 DDR 升频（`darwin_ddr_boost`，消除 1 s 轮询滞后与 `4096↔16383` 抖动）、`board.dts` 温控调优（`trip=800 / clear=740 / critical=930 / floor-mhz=<1094 1555 1900>`，避免常规 62–80℃ 突发触发 `thermal_pressure >= 2` 强制锁 60 Hz）、零 DRAM `MTLStorageModeMemoryless` 与 GPU 原生 2-plane NV12/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝转换；并已查明并根治双系统 B 槽 `devcfg_b` 残留 2024 小米 `/dev/oem/limits` 72.7℃ 硬件锁频（曾导致 B 槽进入 iOS 数秒后 A78/X1 被压死至 710/844 MHz、帧率暴跌至 19.6 fps，详见 [`dualboot.md`](dualboot.md)）。同步 `devcfg_b` 后在 **Slot B 直接实测** 0 次硬件锁频，持续交互达 **100–120 fps**（单秒峰值 **119.7–123.8 fps**、帧间隔中位 `< 9–10 ms`、95% 帧 `≤ 16–18 ms`，SoC 均值 80.0℃、电池稳定 35℃）。
  - **视频硬解（SM8350 VPU 2.0 / Iris2）**：Phase 1（硬件起振与 HFI Gen1 握手）、Phase 2（HFI Gen1 Split Mode H.264/HEVC 硬解与 DRC）、Phase 3（纯内核 `AppleVideoToolboxParavirtualizationDriver` 直连原版 `VideoToolbox`/`videocodecd` → `MiniIOSurface`）与 **Phase 4（Adreno 660 GPU 原生 2-plane NV12/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝渲染 + 10-bit HEVC Main 10 `TP10_UBWC` DPB / 线性 P010 `x420`/`xf20` 硬解 + 并发 DRC 序列化保护 + 同步 B 帧解耦修复）**均已真机验证通过并默认启用 `video=1`；实测并发播放 B 站 720p H.264（500/500 + 1,100/1,100 帧，`backboardd` 稳定走 GPU 原生 UBWC 零拷贝转换、96.5 fps 合成）与 10-bit HEVC Main 10（6/6 帧 P010 与 FFmpeg 逐像素比特级一致，GPU `P010-505` → UBWC `RGBA16F` 色块回读精准），0 SMMU 故障 / 0 IOVA 泄漏。
- **剩余优化空间**：
  - 长时间运行大型 3D 渲染时，骁龙 888 在 `2688×1242` 渲染下仍会触及温控回落；视频硬解后续可选扩展 VP9 解码与硬件编码（SM8350 硬件不支持 AV1）；
  - 后续可继续深挖亮屏期后台用户态唤醒与跟进社区 `NativeMetal` 路线对比评估。

## 4. 图形双启动菜单暂不支持触屏

- **现象**：`boot_b` 图形双启动菜单已支持离屏局部重绘无闪烁倒计时与 PMIC 物理按键交互（音量键选系统、电源键确认），但暂不支持直接点击卡片选择。
- **排查入口**：`arch/arm64/boot/src/bootmenu.c`（可接入小米 11 STMicroelectronics FTS SPI 触控的简单轮询读取）。

## 5. Wi-Fi、多摄与第三方应用细节瑕疵

- **Wi-Fi**：已实现锁屏 18 秒内自动回连且 WPA2/WPA3 稳定上网，但设置内 Wi-Fi 6 仍显示为 Wi-Fi 5，且企业级 WPA-Enterprise 未实测。
- **多摄硬件切换**：前摄与后置三摄（主摄 `S5KHMX` 27.14 MP / 超广角 `OV13B10` 13.13 MP / 长焦微距 `S5K5E9YX04 + DW9800`）已迁至原生 D431 同步流组架构，打通 Apple 官方 0–10 cm 小黄花自动微距、系统级 1:1 比例取景（含放大器）与 8 核并行双边 Y+UV 降噪；因高通单 IFE 一次仅能驱动一颗物理传感器，镜头切换时仍存在一次传感器上下电的短暂过渡。
- **显示与亮屏细节**：
  - 原生 `AppleARMBacklight` 已接管亮度调节，设置页滑块可满帧 120 fps 跟手，但控制中心内手动拖动滑块仍受 iOS 27 液态玻璃多通道背景模糊（`CABackdropLayer`）GPU 合成负载限制（约 25–28 fps），且原生原彩显示与色彩滤镜暂未接入底层 LUT/色彩矩阵；
  - 熄屏后按电源键亮屏仍偶有约 1–2 秒响应等待（已通过 `darwin_backlight_wake_hint()` 消除 VSync 停滞，剩余耗时待排查息屏后 `SpringBoard` / `BacklightServicesHost` 唤醒链路）。
- **第三方 B 站客户端（PiliPlus / `Runner`）播放视频闪退**：实机日志已捕获 `Runner` 退出信号 `signal 5`（`esr f2000001`，`brk #1` 断言陷阱，而非 GPU/SMMU 故障），待后续结合符号表或运行时日志定位具体触发点。
