<!-- SPDX-License-Identifier: LicenseRef-MITNC-1.1 -->
<!-- Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1 -->
# Xiaomi Mi 11 (`venus`) Device Package

| 项目 | 参数 |
| --- | --- |
| 机型 | Xiaomi Mi 11 (`venus`) |
| SoC | Qualcomm Snapdragon 888 (`sm8350`，见 `soc.dtsi`) |
| 屏幕 | 1440×3200 OLED Command-Mode DSC DSI（iOS 渲染 2688×1242 / iPhone 11 Pro Max） |
| 实测规格 | 12GB RAM + 256GB UFS 3.1（iOS 27.2） |

## 编译前必改项（`board.dts`）

- **`storage { }`**：其中的 `unique-guid`、`first-lba`、`last-lba` 对应作者本机 UFS LUN 0 上的 `darwin` 分区 GPT 表项。由于 `arch/arm64/boot/src/own_partition.c` 会在允许写入前严格比对全部字段，**其他小米 11 设备（尤其是 128GB / 256GB 差异或自行划分的分区）在编译 `loader.efi` 前必须先替换为本机 `darwin` 分区的真实 GUID 与 LBA**。
- **`uefi { }` 与 `loader { fb-base }`**: 须与 [`HackiOS-UEFI-venus`](https://github.com/crrc123321/HackiOS-UEFI-venus) 中编译的 `FD_BASE`、`FD_SIZE`、`Display Reserved` 保持一致（8GB 内存机型请先按 UEFI 仓库文档核对地址）。

## 不包含在本目录中的文件

- 底层 UEFI 固件三件套（`SILICIUM_UEFI.fd`、`BootShim.bin`、`device-tree.dtb`）：由 [`HackiOS-UEFI-venus`](https://github.com/crrc123321/HackiOS-UEFI-venus) 本地编译后放入 `firmware/venus/uefi/`。
- 高通/小米闭源固件（ADSP/SLPI、Adreno 660、WCN685x Wi-Fi/BT、摄像头/音频校准）与 Apple iOS 27 IPSW / `DeviceTree.bin`：由使用者从自己设备与官方渠道本地提取，永不入库。

完整功能状态、编译教程与双启动安装步骤见顶层 [README.md](../../../../../README.md) 与 [docs/venus/](../../../../../docs/venus/building.md)。
