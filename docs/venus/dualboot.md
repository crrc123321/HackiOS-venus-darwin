<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
# 小米 11（`venus`）脱机双启动与分区安装手册

本方案在小米 11 的 A/B 分区上实现 **HyperOS（Slot A）+ iOS 27（Slot B UEFI 菜单 + UFS `darwin` 分区）** 脱机双启动，全程不替换原厂 Android 内核。

> [!WARNING]
> **刷写前务必备份**：解锁 Bootloader、缩容 `userdata` 划分 `darwin` 分区以及刷写 `boot_b` 均存在数据丢失风险。操作前请完整备份手机个人数据及原厂 `boot_a`、`boot_b` 分区镜像。

---

## 1. 槽位与 UFS `darwin` 分区布局

### A/B 启动槽位分工
- **Slot A（`boot_a`）**：保持原厂 Android / HyperOS 完整不动（不更换内核，避免部分第三方 ROM 校验不开机）。
- **Slot B（`boot_b`）**：刷入由 `mkdualboot.sh` 生成的图形双启动菜单镜像 `ios-boot.img`。

### UFS LUN 0 `darwin` 分区内部偏移（4 KiB 逻辑块）
在 UFS `sda` 末尾缩容划出独立 GPT 分区 `darwin`（建议 ≥ 64 GiB，作者 256GB 机型约为 96 GiB），内部按 LBA 划分：

| 起始 LBA（4 KiB 块） | 用途 |
| --- | --- |
| `0` 起 | iOS 27 只读系统卷（`system27-full.apfs`） |
| `2800000`（`DARWIN_UFS_BOOT_LBA`） | 脱机 XNUP 启动载荷 `ios-payload.bin`（最大 128 MiB，位于系统卷与 rawlog 之间的安全空隙） |
| `3121152`（`DEFAULT_BASE_LBA`） | 96 MiB 环形内核原始日志 `rawlog`（可用 `tools/fetchlog.py` 拉取） |
| `3145728`（`UFS_VAR_FIRST`）起 | 原生可写 APFS 数据卷（`/private/var`，跨重启保存应用与设置） |

> 若你是 **128GB 存储版本** 或自行规划了更小的 `darwin` 分区，请同步核对 `arch/arm64/boot/dts/venus/board.dts`（`storage { }`）、`arch/arm64/boot/src/bootmenu.c`（`DARWIN_UFS_BOOT_LBA`）与 `tools/fetchlog.py`（`DEFAULT_BASE_LBA`）不存在越界或重叠。

---

## 2. 写入脱机启动载荷与刷入 `boot_b`

### 第一步：先从 RAM 试启验证 `ios-boot.img`（不写分区）
先确保 `ios-payload.bin` 已写入 UFS `darwin` 分区的 LBA `2800000`（可在 Android Root shell 下用 `dd` 精准写入）：

```bash
# 在手机 Android Root shell 中执行（确认 /dev/block/by-name/darwin 存在）
dd if=/data/local/tmp/ios-payload.bin of=/dev/block/by-name/darwin bs=4096 seek=2800000 conv=fsync
```

然后在电脑端先用 `fastboot boot` 验证双启动菜单是否正常显示且能成功进入 iOS 27 与切回 HyperOS：

```bash
fastboot boot "$IOS/ios-boot.img"
```

### 第二步：确认无误后刷入 `boot_b`
```bash
fastboot flash boot_b "$IOS/ios-boot.img"
fastboot set_active a
fastboot reboot
```

### 第三步（小米 11 必检）：核对 `devcfg_a` 与 `devcfg_b` 一致性（避免 B 槽 72.7℃ 硬件锁死降频）

> [!IMPORTANT]
> 小米在 2024 年 3 月后的官方 MIUI 14 / HyperOS 固件中向 `devcfg` 加入了 `/cpucp/cpucpcfg` 与 `/dev/oem/limits`，一旦 CPU 达到 **72.7℃**，硬件 `cpucp`/LMh 会直接绕过操作系统将 A78 大核锁死在 **710 MHz**、X1 超大核锁死在 **844 MHz**（内核日志表现为 `cpufreq: group 2: the rows' core counts` 末尾出现 `...433` 而非 `...444`，且 `tl: h` 中 `limit` 远低于 `asked`）。
> 如果你的 Slot A 刷入了保留 2021 无锁温控 `devcfg_a` 的第三方 ROM，但 Slot B 仍残留 2024 版 `devcfg_b`，切到 B 槽进 iOS 就会出现“仅开机前几秒流畅、随后持续 20–50 fps 严重掉帧”。

在 Android Root shell 中先核对 A/B 槽固件一致性：

```bash
sha256sum /dev/block/by-name/devcfg_a /dev/block/by-name/devcfg_b
```

若二者哈希不同（且其余 `xbl`/`tz`/`hyp`/`aop`/`cpucp` 均一致），务必先备份原 `devcfg_b`，再将当前正常启动的 A 槽 `devcfg_a` 同步至 `devcfg_b`：

```bash
dd if=/dev/block/by-name/devcfg_b of=/sdcard/devcfg_b_backup.img bs=4096
dd if=/dev/block/by-name/devcfg_a of=/dev/block/by-name/devcfg_b bs=4096 conv=fsync && sync
sha256sum /dev/block/by-name/devcfg_a /dev/block/by-name/devcfg_b
```

---

## 3. 日常双向切换操作

- **Android / HyperOS → iOS 27**：
  1. 在 Android 中安装 [`SwitchToiOS`](https://github.com/crrc123321/SwitchToiOS) 并授予 Root 权限（支持 Magisk / KernelSU / APatch）；
  2. 点击桌面图标并在二次确认框中点 **「立即重启」**，手机会自动切至 B 槽并进入图形双启动菜单；
  3. 在菜单中按 **音量+ / 音量-** 选中 `iOS 27`，按 **电源键** 确认启动（10 秒无操作将自动切回 A 槽进入 HyperOS）。
- **iOS 27 → Android / HyperOS**：
  - 在 iOS 内关机（已支持真实 PSCI 断电）或重启后，开机进入图形菜单，等待 10 秒倒计时结束或直接确认 `HyperOS 4`，引导器会安全修改 LUN 4 GPT 切回 Slot A 并重启回 Android。
  - 若需临时脱离图形菜单直接回 Android，可随时进入 Fastboot 执行：
    ```bash
    fastboot set_active a && fastboot reboot
    ```

---

## 4. 调试日志拉取

如果脱机启动 iOS 27 发生异常或 Panic，可重启进 Fastboot，启动常驻调试 Loader 后在主机运行：

```bash
python3 tools/fetchlog.py -o rawlog.txt
```

即可从 `darwin` 分区 LBA `3121152` 拉出上次运行的内核环形日志。
