<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
# 小米 11（`venus`）从零构建指南

本指南说明如何在 Linux 主机上从源码构建小米 11 运行原生 iOS 27 所需的全部产物：底层 UEFI、XNU 内核、独立 `loader.efi`（含图形双启动菜单）、用户态镜像与脱机双启动容器。

> [!IMPORTANT]
> 本项目**不分发**任何 Apple IPSW、iOS 系统文件、高通/小米闭源固件或预编译二进制；下列命令中涉及的 `IOS=/path/to/ios27` 目录与 `firmware/venus/` 均需由你在本地合法获取并提取。

---

## 1. 准备目录与底层 UEFI

1. **准备 `$IOS` 目录**（示例路径 `/path/to/ios27`）：
   - 自行下载官方 **iPhone 11 Pro Max（iOS 27.2）** IPSW，并按上游 [`Documentation/building.md`](../../Documentation/building.md) 与 `darwin/tools/unpack.sh` 解包，生成 `DeviceTree.bin` 与系统根镜像。
2. **提取本机厂商固件**：
   - 按 [`firmware/README.zh.md`](../../firmware/README.zh.md) 与 [`Documentation/porting.md`](../../Documentation/porting.md) 从你的小米 11 提取 ADSP/SLPI、Adreno 660、WCN685x Wi-Fi/BT、摄像头、音频以及 VPU 2.0 视频固件（`/vendor/firmware/vpu20_4v.mdt` 与 `.b*` 放入 `firmware/venus/fw/`）等厂商固件至本地未跟踪的 `firmware/venus/` 目录。
3. **编译并放入底层 UEFI 三件套**：
   - 克隆 [`HackiOS-UEFI-venus`](https://github.com/crrc123321/HackiOS-UEFI-venus)，按其 `README.md` / `AGENTS.md`（8GB 机型请先核对内存保留地址）执行：
     ```bash
     OUT_DIR=/path/to/HackiOS-venus-darwin/firmware/venus/uefi ./build.sh
     ```
   - 确认 `firmware/venus/uefi/` 下已存在：
     - `SILICIUM_UEFI.fd`（`0x200000` 字节）
     - `BootShim.bin`（含 `XNUP` 载荷搬运）
     - `device-tree.dtb`
4. **生成本机唯一设备身份种子**：
   ```bash
   python3 tools/identity.py venus
   ```

---

## 2. 核对板级配置（`board.dts`）

打开 [`arch/arm64/boot/dts/venus/board.dts`](../../arch/arm64/boot/dts/venus/board.dts)，检查并修改与**你这台手机绑定**的参数：

- **`storage { }`**：将 `unique-guid`、`first-lba`、`last-lba` 改为你本机 UFS LUN 0 中 `darwin` 分区的真实 GPT 表项（例如在 Android Root shell 下运行 `sgdisk -i <编号> /dev/block/sda` 获取）。`own_partition.c` 会在允许写入前逐字段校验，不匹配会拒绝写盘。
- **`uefi { }` / `loader { fb-base }`**: 若为 8GB 版本调整过 UEFI 基址或帧缓冲地址，须同步保持一致。

验证 DTS 语法无误：

```bash
python3 tools/boards.py check
```

---

## 3. 编译内核、Loader 与用户态小镜像

每条构建命令都必须带上 `IOS=/path/to/ios27`：

```bash
export IOS=/path/to/ios27
export PATH="/usr/lib/llvm-20/bin:$PATH"

# 1. 编译 QCA6490 Wi-Fi 驱动对象（自动拉取并打补丁，含上游 ath11k dp_rx.c 1 kHz 轮询修复）
IOS="$IOS" kernel/lx/build.sh

# 2. 编译 XNU 12377 内核（需 Clang 20，输出至上级 ../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837）
XNU_CLANG_DIR=/usr/lib/llvm-20/bin IOS="$IOS" kernel/build.sh

# 3. 编译独立 UEFI 加载器与图形双启动菜单（输出 arch/arm64/boot/loader.efi）
#    若 8GB 机型修改过 PAYLOAD_BASE，请额外传入 LOADER_CFLAGS="-DPAYLOAD_BASE=0x...ULL"
IOS="$IOS" arch/arm64/boot/build.sh

# 4. 编译 ArcturusEngine Metal 运行时（arm64e，需 llvm-ar 在 PATH 中）
IOS="$IOS" darwin/userland/arcturus.sh

# 5. 编译 iOS 用户态注入库（Wi-Fi、SPU、lsreg、音频、相机、状态栏、壁纸等）
IOS="$IOS" darwin/userland/inj26.sh

# 6. 打包小镜像（$IOS/root26-darwin.apfs，含裁剪后 /darwin/xpc/launchd.plist 与 thermald）与常驻 Loader 镜像（$IOS/flashboot.apfs）
IOS="$IOS" darwin/userland/root26-darwin.sh
```

---

## 4. RAM 试启调试（`./bench`，不写分区）

首次验证新编译内核或驱动时，推荐先用 `./bench` 从内存启动，不改写手机 `boot` 分区：

```bash
# 手机进入 Fastboot 后（若在 Android 中且已开 ADB 可用 ./bench enter）
IOS="$IOS" BENCH_BOARD=venus ./bench run
```

> [!CAUTION]
> - 每次 `./bench` 运行结束后，务必执行 `fastboot reboot bootloader` 回到干净的 ABL 环境再做下一轮，避免残留状态引发崩溃。
> - 若临时使用 `BENCH_PLAIN=1` 精简启动参数，**绝对不要去掉 `sound_gain=0`**（否则前 1 分钟扬声器会严重破音/过载），且总 `cmdline` 长度不得超过 **608 字节**。

---

## 5. 打包脱机双启动镜像

确认调试稳定后，使用 [`arch/arm64/boot/mkdualboot.sh`](../../arch/arm64/boot/mkdualboot.sh) 一键生成脱机双启动产物：

```bash
IOS="$IOS" arch/arm64/boot/mkdualboot.sh
```

默认生成：
- `$IOS/ios-boot.img`：图形双启动 UEFI 镜像（刷入 `boot_b` 或先用 `fastboot boot` 试启）
- `$IOS/ios-payload.bin`：包含 XNU 内核、小镜像、`flashboot.apfs` 与启动参数的 XNUP 容器（写入 UFS `darwin` 分区 LBA `2800000`）

刷写与双系统切换步骤见 [`dualboot.md`](dualboot.md)。
