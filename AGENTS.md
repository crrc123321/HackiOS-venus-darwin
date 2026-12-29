<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
# AGENTS.md — `HackiOS-venus-darwin` AI Agent 协作手册

本文件面向接手本仓库进行编译、真机调试、8GB/128GB 适配或继续修 Bug 的 AI Agent 与开发者。开始修改代码或执行刷机命令前，请先完整通读以下红线与目录地图。

---

## 1. 必须严格遵守的硬性红线

1. **环境变量 `IOS` 与 LLVM 20 必填**：运行 `make`、`./bench`、`kernel/lx/build.sh`、`kernel/build.sh`、`arch/arm64/boot/build.sh`、`arch/arm64/boot/mkdualboot.sh` 或 `darwin/userland/*.sh` 前，必须传入 `IOS=/path/to/your/ios27-dir`（指向已解包官方 IPSW、固件与 `root26-darwin.apfs` / `flashboot.apfs` 的本地目录）；编译内核与 `darwin/userland/inj26.sh` 需传 `XNU_CLANG_DIR=/usr/lib/llvm-20/bin`（Clang 18 缺少 `__builtin_clzg` 与 `ptrauth.h`），编译 `darwin/userland/arcturus.sh` 需将 `/usr/lib/llvm-20/bin` 加入 `PATH` 以提供 `llvm-ar`。修改 `kernel/lx/` 后需先运行 `kernel/lx/build.sh` 再编内核。
2. **`cmdline` 长度绝对不能超过 608 字节（`BOOT_LINE_LENGTH`）**：小米 11 默认启动参数已接近上限；新增任何启动/调试参数前必须核对字节数，超限会触发 `arch/arm64/boot/src/run.c` 拒绝启动并导致看门狗直接将手机复位回 Android。
3. **临时精简参数时绝对不要删除 `sound_gain=0`**：配合 `BENCH_PLAIN=1` 精简非关键调试参数时，必须保留 `sound_gain=0`，否则启动前 1 分钟 CS35L41 扬声器会出现严重破音/过载。
4. **每次 `./bench` 跑完后必须复位 Bootloader**：在连续调试轮次之间执行 `fastboot reboot bootloader` 回到干净的 ABL 环境再引导下一轮；否则残留内存状态或双内核叠加会导致第二个内核直接崩溃复位。手机若掉回 Android，可用 `./bench enter` 自动进 Fastboot 并拉起常驻 Loader。
5. **严禁遗留临时调试 trace**：确认某项测试或功能验证完毕后，立刻清理临时日志打印、诊断钩子与测试文件，不要把噪声带入正式提交。
6. **严禁提交任何敏感/闭源资产**：绝不提交 Apple IPSW、`DeviceTree.bin`、`identity.h`、`firmware/` 下的闭源固件与 UEFI 二进制、Wi-Fi 密码、SSH 私钥、个人设备序列号/哈希或本地绝对路径。每次提交前**必须**运行：
   ```bash
   ./tools/check-publishable.sh
   ```
7. **切勿直接把作者的 `storage { }` 刷到另一台手机**：`arch/arm64/boot/dts/venus/board.dts` 中的 `storage { unique-guid / first-lba / last-lba }` 是作者 256GB 设备的 UFS `darwin` 分区表项。在另一台小米 11 上启用 `ufs_write=1` 前，必须先替换为该机自身的 GPT 分区信息（`own_partition.c` 会逐字段校验，不匹配会拒绝写盘）。
8. **排查小米 11 掉帧前先核对 Slot A/B `devcfg` 与 `group 2` LUT**：若真机日志出现 `cpufreq: group 2: the rows' core counts 4444444444444444433`（而非全 `444`），且 `tl: h` 在仅 ~72.7℃ 时就出现 `limit 1804,710,844` 远低于 `asked 1804,2419,2841`，根因是当前槽位加载了含 `/dev/oem/limits` + `/cpucp/cpucpcfg` 的 2024 版小米 `devcfg`（硬件强制锁频，任何内核调频都无法覆盖）；先对比 `sha256sum /dev/block/by-name/devcfg_{a,b}`，勿盲改软件温控。

---

## 2. 三仓库联动关系

| 仓库 | 位置 / 关系 | 交互接口 |
| --- | --- | --- |
| **`HackiOS-venus-darwin`**（本仓） | 内核、驱动、用户态、`loader.efi` 与图形双启动菜单 | 从 `firmware/venus/uefi/` 读取底层 UEFI 三件套 |
| **`HackiOS-UEFI-venus`** | 底层 `Mu-Silicium` UEFI 补丁与构建脚本 | 编译输出 `SILICIUM_UEFI.fd`、`BootShim.bin`、`device-tree.dtb` 放入本仓 `firmware/venus/uefi/` |
| **`SwitchToiOS`** | Android 侧 Root 一键切 B 槽 APK | 执行 `bootctl set-active-boot-slot 1 && sync && reboot` 唤醒 `boot_b` 双启动菜单 |

---

## 3. 仓库核心代码地图（小米 11 重点修改位置）

| 路径 | 职责 |
| --- | --- |
| `arch/arm64/boot/dts/venus/` | 小米 11 板级描述（`board.dts`）与 SM8350 SoC 寄存器/时钟基址（`soc.dtsi`） |
| `arch/arm64/boot/src/bootmenu.c` & `bootmenu_icons.h` | 脱机图形双启动菜单（HyperOS / iOS 27、PMIC SPMI 按键轮询、离屏局部重绘倒计时、LUN4 GPT 切回 A 槽、读取 UFS LBA 2800000 脱机载荷） |
| `arch/arm64/boot/mkdualboot.sh` | 一键打包 `ios-boot.img`（`boot_b`）与 `ios-payload.bin`（UFS `darwin` LBA 2800000） |
| `arch/arm64/kernel/psci_smp.c` & `gic_v3_irq.c` | 满血 8 核拉起、PSCI 深度休眠（24 MHz→19.2 MHz `CNTV` 广播换算 + 5 ms 驻留阈值）、最低 MPIDR 小核 SPI 路由与真实 PSCI 断电关机 |
| `crypto/` & `workbench/minicrypto_test.c` | ARMv8 硬件密码学指令引擎（骁龙 888 真机启用 `aes` / `ghash` / `sha1` / `sha256`，支持 AES-XTS/GCM 与 ChaCha20-Poly1305，7,584 项测试向量通过） |
| `fs/apfs/apfs_w.c` & `apfs_rw.c` | 原生 APFS 写入引擎（修复大卷 `apfs_w_queues_full()` 误判引发的写盘提交风暴；亮屏 5 s / 息屏 10 s 后台批量提交；`DKIOCSYNCHRONIZE` 传有效 `dk_synchronize_t` 与 `listxattr` 重试保护） |
| `kernel/lx/build.sh`、`src/lx_base.c` & `src/lx_bus.c` | QCA6490 `ath11k` 补丁构建（含上游 `dp_rx.c` `quota--` 越界 1 kHz 轮询修复）、事件驱动 LinuxKPI 定时器与息屏 10 Hz Wi-Fi 轮询退避 |
| `drivers/board/video.c`、`video.h`、`video_hfi_gen1.h`、`drivers/iokit/BoardVideoParavirt.cpp`、`BoardVideoParavirtWire.h` & `workbench/{video_hfi,vtpv_wire}_test.c` | SM8350 Venus / Iris2 VPU 2.0 硬件解码驱动与纯内核 `AppleVideoToolboxParavirtualizationDriver`（MITNC-1.1 独立实现：`videocc` 720 MHz PLL/GDSC、256 MiB `apps_smmu` 4 KiB 离散页动态 IOVA 池、PAS 9 + `SCM_MP_VIDEO_VAR`、0 Hz 中断驱动 GIC SPI 174、HFI Gen1 Split Mode 8-bit NV12 与 10-bit `TP10_UBWC`+`P010` H.264/HEVC 解码引擎、并发 DRC 序列化保护、零中间拷贝 `MiniIOSurface`（`420v`/`420f`/`x420`/`xf20`）回调、iOS 27.2 `'vtpv'`/`bplist00`/大端 `ImageDescription` 协议层及宿主机单测） |
| `drivers/board/` | SM8350/小米 11 板级驱动（`adreno.c` 硬件 Fence IRQ + RBBM 时钟门控 + 息屏 GX/GMU Slumber + 5 档 DVFS + 默认 `gpu_recover=1`、`ipcc.{c,h}` 高通多核共享邮箱中断 `ipcc_irq=1`（默认启用，驱动 `adsp.c`/`slpi.c`/`wifi.c`）、`cpufreq.c` 3 MB LLCC + 息屏小核亲和、`backlight.c` 原生 `darwin_backlight_set_native()` + 原子防抖 `darwin_backlight_wake_hint()` 预唤醒与亮灭屏联动、`adsp.c`/`slpi.c` SMEM 缓存与 `venus` `battmgr` 电流符号规范化、`sound_venus.inc`/`venus_cs35_output.inc` 静音暂停与息屏 0 Hz 功放休眠、`thermal.c` `kern.darwin.thermal_pressure` 上报、`goodix.c` TLMM 硬中断与单击预唤醒、`buttons.c` 电源键预唤醒、`ufshc.c` `UNIT ATTENTION` 重试、`drivers.c` 关机统一 `darwin_drivers_stop()`、`wifi.c`/`wifi_pcie.c`、`bt_*` 等） |
| `drivers/iokit/BoardBacklight.cpp` | 纯内核 `AppleARMBacklight` IOKit 服务（MITNC-1.1 原创）：注册 `backlight-control=true` 与三星 E4 OLED Gamma 2.2 感知亮度表（`2..600 nits` ↔ `DBV 4..2047`），直接承接原版 `CoreBrightness` / `BrightnessControl` 的 Q16.16 `brightness-nits` 写入并转发至 `backlight.c`，替代 `libdarwin-brightness.dylib` |
| `drivers/iokit/BoardGPU.cpp`、`MiniIOSurface.cpp` & `MiniIOMobileFramebuffer.cpp` | GPU 提交与息屏延迟 Slumber / 唤醒、`shownWaits`、小 BO 池、GPU 写面跳过冗余缓存刷出、split-pipe 零拷贝显示翻页与息屏 0 Hz VSync |
| `drivers/iokit/BoardSPU.cpp` & `userland/userland/src/spu_fusion.h` | 原生 `AppleSPUHID` 栈（含前置 ALS `{0xff00, 0x04}` 代理属性，供 `AABC` 与 `MobileGestalt` 原生识别）、`AppleSPUTimesync` 完整 `"ap-cont"`/`"calendar"` 时钟字典（修复亮屏唤醒 `SpringBoard` `SIGSEGV`）与 SLPI 硬件融合传感器（`rotv`/`game_rv`/`mag_cal`） |
| `graphics/arcturus/` | Arcturus Engine 2.0（Adreno 660 渲染管线、零 DRAM 延迟分配 `MTLStorageModeMemoryless`、池化 2D RenderTarget 延迟按需清零、无弹窗开机后台静默预热、按确定性编译器源码哈希 `IOS_CACHE_BUILD` + `a6xx::kChipId` 解耦的 `.stage` 缓存键、AIR sRGB 曲线与 `calculate_*_lod` 修复、GPU 原生 2-plane NV12/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝转换与 `format 540` 硬件直采、`CommandBuffer::prepend`、0 Hz 空闲 watchdog 退避与 AIR→NIR→IR3 编译器） |
| `userland/userland/src/inject_sb.c` & `inject.c` | SpringBoard 主屏与控制中心图标视图保活、屏蔽控制中心主屏遮挡截图、虚拟 ALS HID 服务（绑定 `BoardSPU` `{0xff00, 0x04}` 代理并响应 `IOHIDALSContinuousMode` 周期上报喂给原生 `AABC`），以及按需诊断钩子（`ca_log=TEXT`、`touch_lat=1` 无限动画捕获、`waitstack=N`） |
| `components/camera/src/` & `drivers/board/camera.c` | 原生 D431 四流相机栈与小米 11 多摄驱动：内核 `S5KHMX` 27.14 MP / `OV13B10` 13.13 MP 模式解锁与 CSID/IFE 瞬态卡顿自恢复、`BWFigCaptureSynchronizedStreamsGroup` + `BWBravoStreamSelector` 单 IFE 调度、Apple 官方 `CAMAutoMacroButton` 0–10 cm 小黄花自动微距移花接木（拉远 `3 → 0` 单跳回主摄）、`CAMFullscreenViewfinder` 非超取景框 `1:1` 布局、`BWImageQueueSinkNode` `IOSurface` 种子推进、OIS `4.0×` 低噪曝光曲线、对角 Bayer 降采样均值与 8 核并行移位双边 Y+UV 降噪 |
| `components/island/inject_island.c` & `components/statusbar/inject_statusbar.c` | iPhone 16 Pro Max 规格灵动岛（`125.33 × 36.67 pt @ y=14.0 pt`）、SpringBoard `UISDisplayContext` 广播（原生 `STUIStatusBarVisualProvider_DynamicSplit` 状态栏 + `62.0 pt` 顶部安全区）、`DynamicSplit` 圆角偏移补偿与小米 11 左侧挖孔 `32 pt` 避让，以及全系统 `DeviceSupportsDynamicIsland` 解锁（全部 `@apps` 与 `ClockAngel`/`MediaRemoteUI`/`ReplayKitAngel`/`ActivityProgressUI`/`mobiletimerd`/`mediaremoted`/`liveactivitiesd`/`chronod`/`replayd`/`voicememod`） |
| `userland/userland/mkjobs.py`、`src/thermald.c` & `init/init.c` | iDroid 参考的 78 守护进程精简（`/darwin/xpc/launchd.plist` bindfs 覆盖，零 `failed lookup`）与用户态温控压力守护进程 `/darwin/bin/thermald` |
| `darwin/userland/` | 用户态构建脚本（`arcturus.sh`、`inj26.sh`、`root26-darwin.sh` 含一次性越狱初始化与开机 `uicache` 自动注册）与小米 11 独立 shim（`inject_wifid.c`、`inject_lsreg.m` 含 Rebuild Icon Cache 重注册钩子、`inject_mictuning.c`、`apple_spu_shim.c`、`iohidlib_shim.c`、`stage_sysapps.m`） |
| `kernel/patches/` | 面向 Apple XNU 12377 的内核补丁（含 `locore.s` EL0 时间基快速陷阱、`status.c` EL0 `FEAT_SSBS`、`proc_reg.h` Inner-Shareable、`sched_clutch.c` UI 关键线程组、`sys_work_interval.c` Op 6/7/8 与 `bootargs.c` 内核默认 boot-arg 表） |
| `tools/fetchlog.py` | 从 UFS `darwin` 分区拉取 96 MiB 环形原始内核日志 |

---

## 4. 适配其他小米 11（8GB RAM / 128GB 存储）检查清单

1. **8GB 内存版本**：先到 `HackiOS-UEFI-venus` 按其 `AGENTS.md` / `README.md` 核对 `MemoryMapLib.c` 与 `PAYLOAD_BASE`；若修改了 `PAYLOAD_BASE`（默认 `0xF0000000`），构建本仓 `loader.efi` 时必须同步传入 `LOADER_CFLAGS="-DPAYLOAD_BASE=0x...ULL -DPAYLOAD_MAX_SIZE=0x...ULL"`。
2. **128GB 或自定义 UFS 分区布局**：
   - 更新 `arch/arm64/boot/dts/venus/board.dts` 中 `storage { unique-guid, first-lba, last-lba, write-first }`；
   - 核对 `bootmenu.c` 的 `DARWIN_UFS_BOOT_LBA`（默认 `2800000`，位于 `system27-full.apfs` 与 `rawlog` 之间的空闲段）以及 `tools/fetchlog.py` 的 `DEFAULT_BASE_LBA`（默认 `3121152`）未与自身系统/数据卷重叠。
3. **本机固件与身份**：
   - `firmware/venus/identity.bin`（或 `IDENTITY=<16位hex>`）由 `tools/identity.py venus` 生成，供 `mkdualboot.sh` 注入设备唯一标识，切勿复用他人 ID。
   - `firmware/venus/uefi/` 下的三件套由 `HackiOS-UEFI-venus` 本地编译生成。

---

## 5. 常用验证命令（无需连接手机）

```bash
# 校验仓库是否误混入闭源固件、Apple 数据或隐私文件
./tools/check-publishable.sh

# 校验 venus 板级 DTS 语法与功能依赖声明
python3 tools/boards.py check
python3 tools/boards.py status venus

# 运行完整 CI 检查套件（与 .github/workflows/check.yml 保持一致，全部应返回 0）
make check && kernel/verify.sh && kernel/syntax-check.sh

# 检查修改过的 Shell / Python 脚本语法
bash -n arch/arm64/boot/build.sh arch/arm64/boot/mkdualboot.sh darwin/userland/inj26.sh darwin/userland/root26-darwin.sh
python3 -m py_compile tools/fetchlog.py arch/arm64/boot/mkboot.py arch/arm64/boot/mkpayload.py
```

---

## 6. 当前已知待解问题（欢迎接力）

详见 [`docs/venus/known-issues.md`](docs/venus/known-issues.md)，优先级较高的方向包括：
1. **指南针转动方位角跳变**：静置已稳，但转动时受 SLPI `mag_cal` 在线偏置收敛阶跃影响仍存在单帧跳变（入口：`drivers/board/ssc.c`、`userland/userland/src/spu_fusion.h`）。
2. **1 分钟自动锁屏/熄屏未生效**：已移除 `inject.c` 中每 1 秒重发方向与环境光的定时器，但 `SBBacklightIdleTimer` 仍未稳定触发自动熄屏。
3. **视频硬解扩展（SM8350 VPU 2.0）**：Phase 1–4 均已真机验证通过并默认启用 `video=1`（含 8-bit H.264/HEVC NV12 + 10-bit HEVC Main 10 `TP10_UBWC`/P010 硬解、并发 DRC 序列化保护与 Adreno 660 GPU 原生 2-plane YCbCr/P010 → UBWC `RGBA8`/`RGBA16F` 零 CPU 拷贝渲染）；后续可选扩展方向为 VP9 硬解接入与硬件视频编码（`VTPV` Encoder）。
4. **极限重负载温控与 NativeMetal 评估**：息屏待机与基础休眠已彻底打通（`CPU_SUSPEND` 3,300+ 次/10 s、息屏 `kernel_task` 降 92.4% 至 567 ms、SoC 45–47℃、电池 34–36℃、待机电流 68–265 mA），亮屏常规交互峰值达 **123.8 fps**（活跃中位 82.1 fps）；持续重负载 3D 场景仍受限于骁龙 888 功耗墙，后续可评估实验性 `NativeMetal` 路线。
5. **图形双启动菜单触屏支持**：目前 `bootmenu.c` 仅支持 PMIC 音量键/电源键交互，可扩展 FTS SPI 触控轮询。

---

## 7. 许可合规提示

修改上游 XNU / `arch/arm64/boot/` 原有文件或 `userland/` 时，**必须保留原文件的 `APSL-2.0` 或 `MIT` 许可头**；仅限全新独立编写的文档、工具脚本与板级描述可标注 `MITNC-1.1`（详见 `NOTICE.md`）。
