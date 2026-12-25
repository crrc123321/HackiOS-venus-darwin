// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Qualcomm Venus / Iris2 VPU 2.0 Host-Firmware Interface (HFI Gen1) wire protocol
 * and lockless shared-memory ring queues.
 *
 * Pure freestanding C header with no kernel dependencies so that packet layout,
 * queue ring wrap-around, and response parsers can be verified by host unit tests
 * (workbench/video_hfi_test.c) as well as compiled directly into drivers/board/video.c.
 */
#ifndef _DARWIN_VIDEO_HFI_GEN1_H
#define _DARWIN_VIDEO_HFI_GEN1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- Shared queue geometry inside the VPU UC_REGION window ------------------------------ */

enum {
	VIDEO_HFI_Q_CMD = 0,                    /* host -> VPU firmware commands */
	VIDEO_HFI_Q_MSG = 1,                    /* VPU firmware -> host responses & events */
	VIDEO_HFI_Q_DBG = 2,                    /* VPU firmware -> host debug log strings */
	VIDEO_HFI_Q_COUNT = 3,
};

#define VIDEO_HFI_QHDR_DEFAULT_TYPE     0x01010000u     /* upper 16 bits of qhdr.type; low 16 = queue id */
#define VIDEO_HFI_MAX_PKT_BYTES         4096u           /* upper bound for a single parsed message */
#define VIDEO_HFI_RING_BYTES            (64u * 1024u)   /* 64 KiB per ring (16384 dwords) */
#define VIDEO_HFI_SFR_BYTES             4096u           /* 4 KiB Subsystem Failure Reason page */

/* Fixed offsets inside the contiguous uncached DMA block mapped at VIDEO_IOVA_BASE. */
#define VIDEO_HFI_OFF_QTBL              0x00000u
#define VIDEO_HFI_OFF_CMDQ              0x01000u
#define VIDEO_HFI_OFF_MSGQ              (VIDEO_HFI_OFF_CMDQ + VIDEO_HFI_RING_BYTES)
#define VIDEO_HFI_OFF_DBGQ              (VIDEO_HFI_OFF_MSGQ + VIDEO_HFI_RING_BYTES)
#define VIDEO_HFI_OFF_SFR               (VIDEO_HFI_OFF_DBGQ + VIDEO_HFI_RING_BYTES)
#define VIDEO_HFI_DMA_TOTAL_BYTES       0x40000u        /* 256 KiB (16 x 16 KiB XNU pages) */
#define VIDEO_HFI_UC_REGION_SIZE        0x100000u       /* 1 MiB (hardware requires 1 MiB alignment) */

/* Queue table header (24 bytes), immediately followed by 3 queue headers (3 * 56 = 168 bytes). */
struct video_hfi_qtable_hdr {
	uint32_t version;
	uint32_t size;                          /* total bytes of table header + all queue headers (192) */
	uint32_t qhdr0_offset;                  /* byte offset of qhdr[0] from start of table (24) */
	uint32_t qhdr_size;                     /* byte size of one queue header (56) */
	uint32_t num_q;                         /* total queues (3) */
	uint32_t num_active_q;                  /* active queues (3) */
};

/* Per-queue ring descriptor shared between host CPU and VPU Xtensa core (56 bytes). */
struct video_hfi_qhdr {
	uint32_t status;                        /* 1 = active, 0 = inactive */
	uint32_t start_addr;                    /* 32-bit VPU IOVA of the ring buffer */
	uint32_t type;                          /* VIDEO_HFI_QHDR_DEFAULT_TYPE | queue_id */
	uint32_t q_size;                        /* ring capacity in 32-bit words (dwords) */
	uint32_t pkt_size;                      /* 0 = variable-length packets */
	uint32_t pkt_drop_cnt;
	uint32_t rx_wm;                         /* receiver watermark (1) */
	uint32_t tx_wm;                         /* sender watermark (1) */
	uint32_t rx_req;                        /* 1 = receiver wants IRQ when data arrives */
	uint32_t tx_req;                        /* 1 = sender wants IRQ when space frees */
	uint32_t rx_irq_status;
	uint32_t tx_irq_status;
	uint32_t read_idx;                      /* consumer index in 32-bit words */
	uint32_t write_idx;                     /* producer index in 32-bit words */
};

struct video_hfi_qtable {
	struct video_hfi_qtable_hdr hdr;
	struct video_hfi_qhdr qhdr[VIDEO_HFI_Q_COUNT];
};

_Static_assert(sizeof(struct video_hfi_qtable_hdr) == 24, "HFI queue table header must be 24 bytes");
_Static_assert(sizeof(struct video_hfi_qhdr) == 56, "HFI queue header must be 56 bytes");
_Static_assert(sizeof(struct video_hfi_qtable) == 192, "HFI queue table must be 192 bytes");

/* ---- HFI Gen1 packet IDs, properties, and codec bitmasks -------------------------------- */

#define VIDEO_HFI_ARCH_OX                       0x00000001u

/* Error codes */
#define VIDEO_HFI_ERR_NONE                      0x00000000u

/* System commands (host -> firmware) */
#define VIDEO_HFI_CMD_SYS_INIT                  0x00010001u
#define VIDEO_HFI_CMD_SYS_PC_PREP               0x00010002u
#define VIDEO_HFI_CMD_SYS_SET_PROPERTY          0x00010005u
#define VIDEO_HFI_CMD_SYS_GET_PROPERTY          0x00010006u

/* System messages (firmware -> host) */
#define VIDEO_HFI_MSG_SYS_INIT                  0x00020001u
#define VIDEO_HFI_MSG_SYS_PC_PREP               0x00020002u
#define VIDEO_HFI_MSG_SYS_DEBUG                 0x00020008u
#define VIDEO_HFI_MSG_SYS_COV                   0x00020009u
#define VIDEO_HFI_MSG_SYS_PROPERTY_INFO         0x0002000au
#define VIDEO_HFI_MSG_EVENT_NOTIFY              0x00021001u

/* System & common parameter property IDs (HFI Gen1) */
#define VIDEO_HFI_PROP_SYS_CODEC_POWER_PLANE    0x00000005u
#define VIDEO_HFI_PROP_SYS_IMAGE_VERSION        0x00000006u
#define VIDEO_HFI_PROP_PARAM_CODEC_SUPPORTED    0x00001009u
#define VIDEO_HFI_PROP_PARAM_MAX_SESSIONS       0x00001010u

/* Codec capability bits reported in HFI_PROPERTY_PARAM_CODEC_SUPPORTED (HFI Gen1 / v6) */
#define VIDEO_HFI_CODEC_H264                    0x00000002u
#define VIDEO_HFI_CODEC_MPEG1                   0x00000008u
#define VIDEO_HFI_CODEC_MPEG2                   0x00000010u
#define VIDEO_HFI_CODEC_VP8                     0x00001000u
#define VIDEO_HFI_CODEC_HEVC                    0x00002000u
#define VIDEO_HFI_CODEC_VP9                     0x00004000u
#define VIDEO_HFI_CODEC_HEIC                    0x00008000u

#define VIDEO_HFI_FW_VERSION_MAX                128u

/* Wire packet definitions */
struct video_hfi_pkt_hdr {
	uint32_t size;                          /* total packet size in bytes (multiple of 4) */
	uint32_t pkt_type;
};

struct video_hfi_sys_init_pkt {
	struct video_hfi_pkt_hdr hdr;
	uint32_t arch_type;
};

struct video_hfi_sys_pc_prep_pkt {
	struct video_hfi_pkt_hdr hdr;
};

struct video_hfi_sys_get_prop_pkt {
	struct video_hfi_pkt_hdr hdr;
	uint32_t num_properties;
	uint32_t property;
};

struct video_hfi_sys_set_u32_prop_pkt {
	struct video_hfi_pkt_hdr hdr;
	uint32_t num_properties;
	uint32_t property;
	uint32_t value;
};

struct video_hfi_msg_sys_init_hdr {
	struct video_hfi_pkt_hdr hdr;
	uint32_t error_type;
	uint32_t num_properties;
};

struct video_hfi_msg_sys_prop_hdr {
	struct video_hfi_pkt_hdr hdr;
	uint32_t num_properties;
	uint32_t property;
};

struct video_hfi_msg_event_hdr {
	struct video_hfi_pkt_hdr hdr;
	uint32_t session_id;
	uint32_t event_id;
	uint32_t event_data1;
	uint32_t event_data2;
};

struct video_hfi_msg_debug_hdr {
	struct video_hfi_pkt_hdr hdr;
	uint32_t msg_type;
	uint32_t msg_size;
	uint32_t timestamp_hi;
	uint32_t timestamp_lo;
};

/* Decoded summary of HFI_MSG_SYS_INIT_DONE. */
struct video_hfi_sys_caps {
	uint32_t error_type;
	uint32_t num_properties;
	uint32_t dec_codecs;
	uint32_t enc_codecs;
	uint32_t max_sessions;
	bool     have_codecs;
	bool     have_max_sessions;
};

/* Handle to one shared ring queue (uncached CPU view). */
struct video_hfi_ring {
	volatile struct video_hfi_qhdr *qhdr;
	volatile uint8_t               *base;
	uint32_t                        size_bytes;
	uint32_t                        iova;
	uint32_t                        queue_id;
};

static inline void
video_hfi_mb(void)
{
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__asm__ volatile ("" ::: "memory");
#endif
}

/* Volatile-safe byte copy for uncached / write-combine ring memory. */
static inline void
video_hfi_copy_to_ring(volatile uint8_t *dst, const uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	while (i + 4u <= len) {
		uint32_t w;
		memcpy(&w, src + i, 4u);
		*(volatile uint32_t *)(dst + i) = w;
		i += 4u;
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

static inline void
video_hfi_copy_from_ring(uint8_t *dst, const volatile uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	while (i + 4u <= len) {
		uint32_t w = *(const volatile uint32_t *)(src + i);
		memcpy(dst + i, &w, 4u);
		i += 4u;
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

/* Initialize the queue table header, three ring descriptors, and SFR size marker. */
static inline void
video_hfi_rings_init(volatile uint8_t *dma_va, uint32_t dma_iova, struct video_hfi_ring rings[VIDEO_HFI_Q_COUNT])
{
	static const uint32_t ring_offsets[VIDEO_HFI_Q_COUNT] = {
		VIDEO_HFI_OFF_CMDQ, VIDEO_HFI_OFF_MSGQ, VIDEO_HFI_OFF_DBGQ,
	};
	volatile struct video_hfi_qtable *qtbl = (volatile struct video_hfi_qtable *)(dma_va + VIDEO_HFI_OFF_QTBL);
	volatile uint32_t *sfr = (volatile uint32_t *)(dma_va + VIDEO_HFI_OFF_SFR);

	/* Clear table and SFR header first. */
	for (uint32_t i = 0; i < sizeof(struct video_hfi_qtable) / 4u; i++) {
		((volatile uint32_t *)qtbl)[i] = 0;
	}
	qtbl->hdr.version = 0;
	qtbl->hdr.size = sizeof(struct video_hfi_qtable);
	qtbl->hdr.qhdr0_offset = sizeof(struct video_hfi_qtable_hdr);
	qtbl->hdr.qhdr_size = sizeof(struct video_hfi_qhdr);
	qtbl->hdr.num_q = VIDEO_HFI_Q_COUNT;
	qtbl->hdr.num_active_q = VIDEO_HFI_Q_COUNT;

	for (uint32_t q = 0; q < VIDEO_HFI_Q_COUNT; q++) {
		volatile struct video_hfi_qhdr *qh = &qtbl->qhdr[q];
		uint32_t off = ring_offsets[q];

		qh->status = 1u;
		qh->start_addr = dma_iova + off;
		qh->type = VIDEO_HFI_QHDR_DEFAULT_TYPE | q;
		qh->q_size = VIDEO_HFI_RING_BYTES / 4u;
		qh->pkt_size = 0;
		qh->pkt_drop_cnt = 0;
		qh->rx_wm = 1u;
		qh->tx_wm = 1u;
		/* Firmware raises an IRQ on MSGQ packets; debug queue is drained passively. */
		qh->rx_req = (q == VIDEO_HFI_Q_DBG) ? 0u : 1u;
		qh->tx_req = 0u;
		qh->rx_irq_status = 0u;
		qh->tx_irq_status = 0u;
		qh->read_idx = 0u;
		qh->write_idx = 0u;

		rings[q].qhdr = qh;
		rings[q].base = dma_va + off;
		rings[q].size_bytes = VIDEO_HFI_RING_BYTES;
		rings[q].iova = dma_iova + off;
		rings[q].queue_id = q;
	}

	/* First word of SFR tells firmware the available failure-string buffer size. */
	sfr[0] = VIDEO_HFI_SFR_BYTES;
	sfr[1] = 0;
	video_hfi_mb();
}

/* Push a 4-byte-aligned packet into a host->VPU ring. Returns false if full or malformed. */
static inline bool
video_hfi_ring_push(struct video_hfi_ring *ring, const void *pkt, uint32_t pkt_bytes)
{
	uint32_t r_idx, w_idx, r_off, w_off, avail, next_off;

	if (ring == NULL || ring->qhdr == NULL || pkt == NULL || pkt_bytes < sizeof(struct video_hfi_pkt_hdr) ||
	    (pkt_bytes & 3u) != 0 || pkt_bytes >= ring->size_bytes) {
		return false;
	}
	w_idx = ring->qhdr->write_idx;
	r_idx = ring->qhdr->read_idx;
	if (w_idx >= ring->size_bytes / 4u || r_idx >= ring->size_bytes / 4u) {
		return false;
	}
	w_off = w_idx * 4u;
	r_off = r_idx * 4u;
	avail = (w_off < r_off) ? (r_off - w_off) : (ring->size_bytes - (w_off - r_off));
	/* Leave at least 4 bytes unused so write_idx == read_idx unambiguously means empty. */
	if (avail <= pkt_bytes) {
		return false;
	}

	ring->qhdr->tx_req = 0u;
	next_off = w_off + pkt_bytes;
	if (next_off < ring->size_bytes) {
		video_hfi_copy_to_ring(ring->base + w_off, (const uint8_t *)pkt, pkt_bytes);
	} else {
		uint32_t first = ring->size_bytes - w_off;
		uint32_t rest = pkt_bytes - first;
		video_hfi_copy_to_ring(ring->base + w_off, (const uint8_t *)pkt, first);
		if (rest != 0) {
			video_hfi_copy_to_ring(ring->base, (const uint8_t *)pkt + first, rest);
		}
		next_off = rest;
	}

	video_hfi_mb();
	ring->qhdr->write_idx = next_off / 4u;
	video_hfi_mb();
	return true;
}

/*
 * Pop one packet from a VPU->host ring into out_buf (capacity out_cap).
 * Returns:
 *   > 0  : packet byte size copied into out_buf
 *     0  : ring is empty
 *    -1  : corrupted ring header or packet size exceeds out_cap (indices resynced to write_idx)
 */
static inline int
video_hfi_ring_pop(struct video_hfi_ring *ring, void *out_buf, uint32_t out_cap)
{
	uint32_t r_idx, w_idx, r_off, w_off, pkt_bytes, next_off;
	uint32_t want_irq;

	if (ring == NULL || ring->qhdr == NULL || out_buf == NULL || out_cap < sizeof(struct video_hfi_pkt_hdr)) {
		return -1;
	}
	want_irq = (ring->queue_id == VIDEO_HFI_Q_MSG) ? 1u : 0u;
	video_hfi_mb();
	w_idx = ring->qhdr->write_idx;
	r_idx = ring->qhdr->read_idx;
	if (w_idx >= ring->size_bytes / 4u || r_idx >= ring->size_bytes / 4u) {
		return -1;
	}
	if (r_idx == w_idx) {
		ring->qhdr->rx_req = want_irq;
		video_hfi_mb();
		return 0;
	}

	r_off = r_idx * 4u;
	w_off = w_idx * 4u;
	pkt_bytes = *(const volatile uint32_t *)(ring->base + r_off);
	if (pkt_bytes < sizeof(struct video_hfi_pkt_hdr) || (pkt_bytes & 3u) != 0 || pkt_bytes > out_cap ||
	    pkt_bytes >= ring->size_bytes) {
		ring->qhdr->rx_req = want_irq;
		ring->qhdr->read_idx = w_off / 4u;
		video_hfi_mb();
		return -1;
	}

	next_off = r_off + pkt_bytes;
	if (next_off < ring->size_bytes) {
		video_hfi_copy_from_ring((uint8_t *)out_buf, ring->base + r_off, pkt_bytes);
	} else {
		uint32_t first = ring->size_bytes - r_off;
		uint32_t rest = pkt_bytes - first;
		video_hfi_copy_from_ring((uint8_t *)out_buf, ring->base + r_off, first);
		if (rest != 0) {
			video_hfi_copy_from_ring((uint8_t *)out_buf + first, ring->base, rest);
		}
		next_off = rest;
	}

	ring->qhdr->rx_req = want_irq;
	ring->qhdr->read_idx = next_off / 4u;
	video_hfi_mb();
	return (int)pkt_bytes;
}

/* ---- HFI Gen1 system command builders & response parsers -------------------------------- */

static inline void
video_hfi_build_sys_init(struct video_hfi_sys_init_pkt *pkt)
{
	pkt->hdr.size = sizeof(*pkt);
	pkt->hdr.pkt_type = VIDEO_HFI_CMD_SYS_INIT;
	pkt->arch_type = VIDEO_HFI_ARCH_OX;
}

static inline void
video_hfi_build_sys_get_image_version(struct video_hfi_sys_get_prop_pkt *pkt)
{
	pkt->hdr.size = sizeof(*pkt);
	pkt->hdr.pkt_type = VIDEO_HFI_CMD_SYS_GET_PROPERTY;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_SYS_IMAGE_VERSION;
}

static inline void
video_hfi_build_sys_power_plane_ctrl(struct video_hfi_sys_set_u32_prop_pkt *pkt, bool enable)
{
	pkt->hdr.size = sizeof(*pkt);
	pkt->hdr.pkt_type = VIDEO_HFI_CMD_SYS_SET_PROPERTY;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_SYS_CODEC_POWER_PLANE;
	pkt->value = enable ? 1u : 0u;
}

static inline void
video_hfi_build_sys_pc_prep(struct video_hfi_sys_pc_prep_pkt *pkt)
{
	pkt->hdr.size = sizeof(*pkt);
	pkt->hdr.pkt_type = VIDEO_HFI_CMD_SYS_PC_PREP;
}

/*
 * Parse HFI_MSG_SYS_INIT_DONE: extracts error_type and scans the 32-bit property stream
 * for HFI_PROPERTY_PARAM_CODEC_SUPPORTED (0x1009) and HFI_PROPERTY_PARAM_MAX_SESSIONS (0x1010).
 */
static inline bool
video_hfi_parse_sys_init_done(const uint8_t *pkt, uint32_t len, struct video_hfi_sys_caps *out)
{
	struct video_hfi_msg_sys_init_hdr h;
	uint32_t off;

	if (pkt == NULL || out == NULL || len < sizeof(h)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	memcpy(&h, pkt, sizeof(h));
	if (h.hdr.pkt_type != VIDEO_HFI_MSG_SYS_INIT || h.hdr.size < sizeof(h) || h.hdr.size > len) {
		return false;
	}
	out->error_type = h.error_type;
	out->num_properties = h.num_properties;
	off = sizeof(h);

	while (off + 4u <= h.hdr.size && !(out->have_codecs && out->have_max_sessions)) {
		uint32_t word;
		memcpy(&word, pkt + off, 4u);
		off += 4u;
		if (!out->have_codecs && word == VIDEO_HFI_PROP_PARAM_CODEC_SUPPORTED && off + 8u <= h.hdr.size) {
			memcpy(&out->dec_codecs, pkt + off, 4u);
			memcpy(&out->enc_codecs, pkt + off + 4u, 4u);
			out->have_codecs = true;
			off += 8u;
		} else if (!out->have_max_sessions && word == VIDEO_HFI_PROP_PARAM_MAX_SESSIONS && off + 4u <= h.hdr.size) {
			uint32_t val;
			memcpy(&val, pkt + off, 4u);
			/* Reject 0 / huge numbers from dimension capability words (e.g. 4112 == 0x1010). */
			if (val >= 1u && val <= 64u) {
				out->max_sessions = val;
				out->have_max_sessions = true;
				off += 4u;
			}
		}
	}
	return true;
}

/*
 * Parse HFI_MSG_SYS_PROPERTY_INFO carrying HFI_PROPERTY_SYS_IMAGE_VERSION.
 * Firmware returns multiple NUL-separated version strings inside a 128-byte field;
 * internal NUL bytes are converted to spaces and trailing whitespace is trimmed.
 */
static inline bool
video_hfi_parse_image_version(const uint8_t *pkt, uint32_t len, char *out, size_t out_cap)
{
	struct video_hfi_msg_sys_prop_hdr h;
	uint32_t payload_len, copy_len;

	if (pkt == NULL || out == NULL || out_cap < 2u || len < sizeof(h)) {
		return false;
	}
	memcpy(&h, pkt, sizeof(h));
	if (h.hdr.pkt_type != VIDEO_HFI_MSG_SYS_PROPERTY_INFO || h.hdr.size < sizeof(h) ||
	    h.hdr.size > len || h.num_properties == 0 || h.property != VIDEO_HFI_PROP_SYS_IMAGE_VERSION) {
		return false;
	}
	payload_len = h.hdr.size - (uint32_t)sizeof(h);
	if (payload_len == 0 || pkt[sizeof(h)] == '\0') {
		return false;
	}
	copy_len = payload_len;
	if (copy_len > VIDEO_HFI_FW_VERSION_MAX - 1u) {
		copy_len = VIDEO_HFI_FW_VERSION_MAX - 1u;
	}
	if (copy_len > (uint32_t)(out_cap - 1u)) {
		copy_len = (uint32_t)(out_cap - 1u);
	}
	for (uint32_t i = 0; i < copy_len; i++) {
		uint8_t c = pkt[sizeof(h) + i];
		if (c == '\0') {
			out[i] = ' ';
		} else if (c >= 0x20u && c <= 0x7eu) {
			out[i] = (char)c;
		} else {
			out[i] = '?';
		}
	}
	while (copy_len > 0 && out[copy_len - 1u] == ' ') {
		copy_len--;
	}
	out[copy_len] = '\0';
	return copy_len > 0;
}

#endif /* _DARWIN_VIDEO_HFI_GEN1_H */
