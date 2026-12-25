#!/usr/bin/env bash
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
#
# Build standalone offline dual-boot images for Xiaomi Mi 11 (venus):
#   $IOS/ios-boot.img    -> graphical UEFI menu (for boot_b or `fastboot boot`)
#   $IOS/ios-payload.bin -> XNUP payload (written to UFS darwin LBA 2800000)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
: "${IOS:?set IOS to your IPSW/images directory (e.g. IOS=/path/to/ios27)}"
KERNEL=${KERNEL:-$TOP/../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837}
RAMDISK=${RAMDISK:-$IOS/root26-darwin.apfs}
FLASHBOOT=${FLASHBOOT:-$IOS/flashboot.apfs}
LOADER=${LOADER:-$HERE/loader.efi}
OUT_BOOT=${OUT_BOOT:-$IOS/ios-boot.img}
OUT_PAYLOAD=${OUT_PAYLOAD:-$IOS/ios-payload.bin}
IDENTITY_BIN=${IDENTITY_BIN:-$TOP/firmware/venus/identity.bin}

if [ -n "${IDENTITY:-}" ]; then
	IDENTITY_ARG="identity=$IDENTITY"
elif [ -s "$IDENTITY_BIN" ]; then
	IDENTITY_ARG="identity=$(sha256sum "$IDENTITY_BIN" | cut -c1-16)"
elif [ -f "$TOP/tools/identity.py" ]; then
	IDENTITY_ARG="$(python3 "$TOP/tools/identity.py" venus | sed -n '1p')"
else
	IDENTITY_ARG=""
fi

# Kernel-only finished-feature defaults live in pexpert/gen/bootargs.c (DARWIN_BOOT_DEFAULTS;
# boot_defaults=0 disables them). Only loader-read and userland kern.bootargs words stay here.
CMDLINE="loader_return_after=0 bootcpu=7 cpus=8 root_apfs=ufs_darwin ufs=2 ufs_native=1 ufs_write=1 battery=1 torch=3 cam=5 metal=1 metal_all=1 sensors=1 launchd_unsecure_cache=1${IDENTITY_ARG:+ $IDENTITY_ARG}"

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
