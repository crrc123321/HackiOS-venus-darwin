#!/usr/bin/env bash
# Build standalone offline dual-boot images for Xiaomi Mi 11 (venus):
#   $IOS/ios-boot.img    -> graphical UEFI menu (for boot_b or `fastboot boot`)
#   $IOS/ios-payload.bin -> XNUP payload (written to UFS darwin LBA 2800000)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
IOS=${IOS:-/media/caorui/仓库/ios27-11pm}
KERNEL=${KERNEL:-$TOP/../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837}
RAMDISK=${RAMDISK:-$IOS/root26-darwin.apfs}
FLASHBOOT=${FLASHBOOT:-$IOS/flashboot.apfs}
LOADER=${LOADER:-$HERE/loader.efi}
OUT_BOOT=${OUT_BOOT:-$IOS/ios-boot.img}
OUT_PAYLOAD=${OUT_PAYLOAD:-$IOS/ios-payload.bin}

CMDLINE="loader_return_after=0 gpu=1 metal=1 gpu_recover=1 adreno_speed=4 metal_all=1 fb_hz=120 wifi=1 adsp=1 sensors=1 sound=4 sound_gain=0 mic=4 mic_adc_gain=12 mic_hpf=1 mic_unmute_ms=750 haptic=5 cpufreq=1 thermal=2 ddr=2 battery=1 touchscreen=1 buttons=1 launchd_unsecure_cache=1 backlight=2 bt=2 bt_fw=1 bootcpu=7 root_apfs=ufs_darwin ufs=2 ufs_native=1 ufs_write=1 torch=3 cam=5 psci_idle=2 cpus=8 identity=e453dc02d7ef8663"

if [ "${#CMDLINE}" -gt 608 ]; then
	echo "mkdualboot.sh: cmdline too long (${#CMDLINE} > 608 bytes)" >&2
	exit 1
fi

python3 "$HERE/mkpayload.py" -o "$OUT_PAYLOAD" \
	"kernel=$KERNEL" \
	"ramdisk=$RAMDISK" \
	"resident=$FLASHBOOT" \
	--cmdline "$CMDLINE"

python3 - "$OUT_PAYLOAD" <<'PY'
import os, sys
p = sys.argv[1]
sz = os.path.getsize(p)
rem = sz % 4096
if rem:
    with open(p, "ab") as f:
        f.write(b"\0" * (4096 - rem))
    sz += 4096 - rem
print(f"padded {p}: {sz} bytes ({sz // 4096} blocks)")
PY

TMP_MENU=$(mktemp /tmp/menu-payload.XXXXXX.bin)
trap 'rm -f "$TMP_MENU"' EXIT
python3 "$HERE/mkpayload.py" -o "$TMP_MENU" \
	"loader.efi=$LOADER" --menu
python3 "$HERE/mkboot.py" --board venus --payload "$TMP_MENU" -o "$OUT_BOOT"
ls -lh "$OUT_BOOT" "$OUT_PAYLOAD"
