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
  - 但 1 分钟常规自动锁屏仍未稳定触发，疑似仍有其他 HID/电源事件、IOKit 活动断言或 `backboardd` / `SpringBoard` 空闲计时依赖未满足。
- **排查入口**：
  - `userland/userland/src/inject.c`
  - `components/brightness/inject_backlight.c`
  - `drivers/iokit/BoardSPU.cpp` / `drivers/iokit/BoardBattery.cpp`

## 3. 极限重负载下的功耗墙与视频硬解进度

- **现状**：
  - **息屏深度休眠与待机功耗已彻底打通**：完成 PSCI `CPU_SUSPEND`（24 MHz→19.2 MHz 广播定时器换算 + 5 ms 驻留 + 最低 MPIDR 小核 SPI 路由，实测 3,300+ 次/10 s）、APFS `apfs_w_queues_full()` 大卷提交风暴修复、上游 Linux `ath11k` `dp_rx.c` 1 kHz 轮询锁死修复与息屏 10 Hz 退避、息屏 GPU 运行时 Slumber（GX/GMU/RSCC 断电休眠）、息屏 0 Hz VSync 与 0 Hz CS35L41 功放休眠、`kern.darwin.thermal_pressure` → `/darwin/bin/thermald` 压力通知及 78 个无效守护进程精简；真机息屏实测 `kernel_task` CPU 耗时下降 **92.4%**（`7,433 ms → 567 ms` / 10 s），SoC 稳定在 **45–47℃**、电池 **34–36℃**、待机电流 **68–265 mA**。
  - **亮屏交互性能**：配合 SM8350 3 MB LLCC、Adreno 660 硬件 Fence IRQ + RBBM 时钟门控 + 50 ms 响应 5 档按需 DVFS、GPU 写面跳过冗余刷出、SMMU `dma-coherent`、EL0 时间基快速陷阱、`work_interval` Op 6/7/8 预升频、零 DRAM `MTLStorageModeMemoryless` 与 NEON YCbCr 转换，300 秒真机实测峰值 **123.8 fps**（多段满秒持续 **120 fps**、活跃中位 **82.1 fps**、90.1% 帧 `≤ 18 ms`）。
  - **视频硬解（SM8350 VPU 2.0 / Iris2）**：Phase 1（`vpu20_4v` PAS 9 认证、720 MHz `video_pll0`、HFI Gen1 握手及 8 核共生卸载）与 Phase 2（`drivers/board/video.c` + `video.h` + `video_hfi_gen1.h`：256 MiB `apps_smmu` 4 KiB 离散页动态 IOVA 池、HFI Gen1 Split Mode UBWC DPB + 线性 NV12 解码引擎、DRC `320×240 → 1280×720`、H.264/HEVC 720p 含 B 帧重排逐像素一致、10× 连续会话压测零 SMMU 故障/零 IOVA 泄漏、`/dev/darwin-video` ioctl 及 `video=3` 独立自检）均已真机验收通过；下一步推进 Phase 3（`AppleVideoToolboxParavirtualizationDriver` + `MiniIOSurface` 零拷贝全系统接入）。
- **剩余优化空间**：
  - 在视频硬解尚未接入 VideoToolbox 前，高清视频播放仍走 CPU 软解；长时间运行大型 3D 渲染时，骁龙 888 在 `2688×1242` 渲染下仍会触及温控回落；
  - 后续可继续深挖亮屏期后台用户态唤醒与跟进社区 `NativeMetal` 路线对比评估。

## 4. 图形双启动菜单暂不支持触屏

- **现象**：`boot_b` 图形双启动菜单已支持离屏局部重绘无闪烁倒计时与 PMIC 物理按键交互（音量键选系统、电源键确认），但暂不支持直接点击卡片选择。
- **排查入口**：`arch/arm64/boot/src/bootmenu.c`（可接入小米 11 STMicroelectronics FTS SPI 触控的简单轮询读取）。

## 5. Wi-Fi 与多摄细节瑕疵

- **Wi-Fi**：已实现锁屏 18 秒内自动回连且 WPA2/WPA3 稳定上网，但设置内 Wi-Fi 6 仍显示为 Wi-Fi 5，且企业级 WPA-Enterprise 未实测。
- **多摄切换**：前摄与后置主摄/超广角/长焦微距（`3.2x`）硬件均已打通，但切换逻辑较临时，视觉过渡有跳动，有待进一步与上游相机管线对齐。
