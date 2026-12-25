/*
 * 96 MiB raw circular kernel log area on UFS partition `darwin` (Route 2A).
 *
 * Layout inside `darwin` (blocks of 4096 bytes, immediately preceding UFS_VAR_FIRST = 3145728):
 *   block [0]            : struct raw_log_header (4096 bytes, CRC32 over bytes [0..56) with header_crc32=0)
 *   blocks [1 .. 24575]  : linear/circular byte stream of kernel + msgbuf + panic log text
 */
#ifndef _DARWIN_RAWLOG_H_
#define _DARWIN_RAWLOG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RAW_LOG_MAGIC           0x4d3639474f4c4b48ULL /* "HKLOG96M" */
#define RAW_LOG_VERSION         1U
#define RAW_LOG_BLOCK_SIZE      4096U
#define RAW_LOG_BLOCKS          (96ULL << 20 >> 12)   /* 24576 blocks = 96 MiB */
#define RAW_LOG_HEADER_BLOCKS   1ULL
#define RAW_LOG_DATA_BLOCKS     (RAW_LOG_BLOCKS - RAW_LOG_HEADER_BLOCKS) /* 24575 blocks */
#define RAW_LOG_DATA_BYTES      (RAW_LOG_DATA_BLOCKS * RAW_LOG_BLOCK_SIZE)
#define RAW_LOG_STAGING_SIZE    (2u << 20)            /* 2 MiB continuous RAM ring in loader_return.c */

#define RAW_LOG_FLAG_ACTIVE       (1U << 0)
#define RAW_LOG_FLAG_CLEAN_RETURN (1U << 1)
#define RAW_LOG_FLAG_PANIC        (1U << 2)
#define RAW_LOG_FLAG_WRAPPED      (1U << 3)

struct raw_log_header {
	uint64_t magic;        /* RAW_LOG_MAGIC */
	uint32_t version;      /* RAW_LOG_VERSION */
	uint32_t header_bytes; /* sizeof(struct raw_log_header) == 4096 */
	uint64_t boot_seq;     /* monotonic boot sequence */
	uint64_t epoch;        /* boot epoch (mach_absolute_time at start) */
	uint64_t data_bytes;   /* RAW_LOG_DATA_BYTES */
	uint64_t write_bytes;  /* monotonic bytes written to log data ring for this boot */
	uint32_t flags;        /* RAW_LOG_FLAG_* */
	uint32_t header_crc32; /* IEEE CRC32 over first 56 bytes with header_crc32 = 0 */
	uint8_t  reserved[4040];
};

_Static_assert(sizeof(struct raw_log_header) == 4096, "raw_log_header must be 4096 bytes");
_Static_assert(offsetof(struct raw_log_header, reserved) == 56, "raw_log_header layout mismatch");

static inline uint32_t
raw_log_crc32(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1U));
		}
	}
	return crc ^ 0xffffffffU;
}

static inline uint32_t
raw_log_header_compute_crc(const struct raw_log_header *hdr)
{
	struct raw_log_header tmp;
	const uint8_t *src = (const uint8_t *)hdr;
	uint8_t *dst = (uint8_t *)&tmp;

	for (size_t i = 0; i < offsetof(struct raw_log_header, reserved); i++) {
		dst[i] = src[i];
	}
	tmp.header_crc32 = 0;
	return raw_log_crc32(&tmp, offsetof(struct raw_log_header, reserved));
}

/* Kernel hooks between arch/arm64/kernel/loader_return.c and drivers/board/ufs.c */
size_t darwin_raw_log_copy(uint64_t *cursor, uint8_t *dst, size_t max_len,
    uint64_t *total_out, uint64_t *dropped_out);
void darwin_raw_log_stop(void);
void darwin_raw_log_flush_sync(bool is_panic);

#endif /* _DARWIN_RAWLOG_H_ */
