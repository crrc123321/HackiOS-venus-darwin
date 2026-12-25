#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
"""Pull XNU's 96 MiB raw circular log from UFS partition `darwin` via a clean loader (`oem read`)."""

import argparse
import fcntl
import os
import struct
import subprocess
import sys
import tempfile
import zlib

RAW_LOG_MAGIC = 0x4D3639474F4C4B48
RAW_LOG_VERSION = 1
RAW_LOG_BLOCK_SIZE = 4096
DEFAULT_BASE_LBA = 3121152  # UFS_VAR_FIRST (3145728) - 24576 blocks (96 MiB)
MAX_OEM_READ = 2 * 1024 * 1024

FLAG_NAMES = (
    (1 << 0, "ACTIVE"),
    (1 << 1, "CLEAN_RETURN"),
    (1 << 2, "PANIC"),
    (1 << 3, "WRAPPED"),
)


def format_flags(flags: int) -> str:
    names = [name for bit, name in FLAG_NAMES if flags & bit]
    return "|".join(names) if names else "NONE"


def fastboot_read(part: str, offset: int, length: int, lock_path: str | None) -> bytes:
    if offset % RAW_LOG_BLOCK_SIZE != 0 or length % RAW_LOG_BLOCK_SIZE != 0 or length <= 0 or length > MAX_OEM_READ:
        raise ValueError(f"invalid chunk offset={offset:#x} len={length:#x}")

    with tempfile.NamedTemporaryFile(prefix="darwin-rawlog-", delete=False) as tf:
        tmp = tf.name

    try:
        def run_pair() -> None:
            cmd1 = ["timeout", "15", "fastboot", "oem", "read", part, f"{offset:x}", f"{length:x}"]
            r1 = subprocess.run(cmd1, capture_output=True, text=True)
            out1 = (r1.stdout or "") + (r1.stderr or "")
            if r1.returncode != 0 or "OKAY" not in out1:
                raise RuntimeError(f"fastboot oem read {part} {offset:x} {length:x} failed: {out1.strip()}")

            cmd2 = ["timeout", "40", "fastboot", "get_staged", tmp]
            r2 = subprocess.run(cmd2, capture_output=True, text=True)
            if r2.returncode != 0:
                out2 = (r2.stdout or "") + (r2.stderr or "")
                raise RuntimeError(f"fastboot get_staged failed: {out2.strip()}")

        if lock_path:
            os.makedirs(os.path.dirname(lock_path) or ".", exist_ok=True)
            with open(lock_path, "w") as lf:
                fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
                run_pair()
        else:
            run_pair()

        with open(tmp, "rb") as f:
            data = f.read()
        if len(data) != length:
            raise RuntimeError(f"short read at {offset:#x}: expected {length}, got {len(data)}")
        return data
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def read_span(part: str, base_bytes: int, start: int, length: int, lock_path: str | None) -> bytes:
    out = bytearray()
    pos = start
    rem = length
    while rem > 0:
        step = min(rem, MAX_OEM_READ)
        out.extend(fastboot_read(part, base_bytes + pos, step, lock_path))
        pos += step
        rem -= step
    return bytes(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", help="Output log file path")
    ap.add_argument("--part", default="darwin", help="GPT partition name (default: darwin)")
    ap.add_argument("--base-lba", type=int, default=DEFAULT_BASE_LBA, help="Start LBA (4K blocks) inside partition")
    ap.add_argument("--lock", default=None, help="Optional flock path shared with ./bench")
    args = ap.parse_args()

    area_off = args.base_lba * RAW_LOG_BLOCK_SIZE
    hdr_bytes = fastboot_read(args.part, area_off, RAW_LOG_BLOCK_SIZE, args.lock)

    magic, version, header_bytes, boot_seq, epoch, data_bytes, write_bytes, flags, hdr_crc = struct.unpack(
        "<QIIQQQQII", hdr_bytes[:56]
    )
    if magic != RAW_LOG_MAGIC:
        sys.stderr.write(f"fetchlog: bad magic {magic:#018x} at {args.part}+{area_off:#x} (expected {RAW_LOG_MAGIC:#018x})\n")
        return 1
    if version != RAW_LOG_VERSION or header_bytes != RAW_LOG_BLOCK_SIZE:
        sys.stderr.write(f"fetchlog: unsupported version={version} header_bytes={header_bytes}\n")
        return 1

    calc_crc = zlib.crc32(hdr_bytes[:52] + b"\x00\x00\x00\x00") & 0xFFFFFFFF
    if calc_crc != hdr_crc:
        sys.stderr.write(f"fetchlog: header CRC mismatch (got {hdr_crc:#010x}, expected {calc_crc:#010x})\n")
        return 1

    data_base = area_off + RAW_LOG_BLOCK_SIZE
    tail_pad = (RAW_LOG_BLOCK_SIZE - (write_bytes % RAW_LOG_BLOCK_SIZE)) % RAW_LOG_BLOCK_SIZE

    if write_bytes == 0:
        payload = b""
    elif write_bytes <= data_bytes:
        aligned = write_bytes + tail_pad
        raw = read_span(args.part, data_base, 0, aligned, args.lock)
        payload = raw[:write_bytes]
    else:
        aligned_end = write_bytes + tail_pad
        oldest_off = aligned_end % data_bytes
        if tail_pad == 0:
            raw1 = read_span(args.part, data_base, oldest_off, data_bytes - oldest_off, args.lock)
            raw2 = read_span(args.part, data_base, 0, oldest_off, args.lock) if oldest_off > 0 else b""
            payload = raw1 + raw2
        else:
            raw1 = read_span(args.part, data_base, oldest_off, data_bytes - oldest_off, args.lock)
            head_end = ((write_bytes % data_bytes) + tail_pad)
            raw2 = read_span(args.part, data_base, 0, head_end, args.lock)
            combined = raw1 + raw2
            payload = combined[:-tail_pad]

    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(payload)

    print(
        f"fetchlog: seq={boot_seq} epoch={epoch} flags={format_flags(flags)} "
        f"written={write_bytes}B pulled={len(payload)}B -> {args.out}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
