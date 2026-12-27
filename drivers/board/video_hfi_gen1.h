// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Qualcomm Venus / Iris2 VPU 2.0 Host-Firmware Interface (HFI Gen1) wire protocol,
 * lockless shared-memory ring queues, decode session packets, and VPU 2.0 buffer
 * size equations.
 *
 * Pure freestanding C header with no kernel dependencies so that packet layout,
 * queue ring wrap-around, sequence-change parsing, and buffer sizing can be
 * verified by host unit tests (workbench/video_hfi_test.c) as well as compiled
 * directly into drivers/board/video.c.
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

/* ---- HFI Gen1 packet IDs, properties, buffer types, and codec bitmasks ------------------ */

#define VIDEO_HFI_ARCH_OX                       0x00000001u
#define VIDEO_HFI_SESSION_TYPE_ENC              1u
#define VIDEO_HFI_SESSION_TYPE_DEC              2u
#define VIDEO_HFI_CORE_ID_1                     1u
#define VIDEO_HFI_WORK_MODE_STAGE_2             2u
#define VIDEO_HFI_SM8350_VPP_PIPES              4u

/* Error codes */
#define VIDEO_HFI_ERR_NONE                      0x00000000u
#define VIDEO_HFI_ERR_UNSUPPORTED_SETTING       0x00001008u
#define VIDEO_HFI_ERR_UNSUPPORTED_STREAM        0x0000100du

/* System commands (host -> firmware) */
#define VIDEO_HFI_CMD_SYS_INIT                  0x00010001u
#define VIDEO_HFI_CMD_SYS_PC_PREP               0x00010002u
#define VIDEO_HFI_CMD_SYS_SET_PROPERTY          0x00010005u
#define VIDEO_HFI_CMD_SYS_GET_PROPERTY          0x00010006u
#define VIDEO_HFI_CMD_SYS_SESSION_INIT          0x00010007u
#define VIDEO_HFI_CMD_SYS_SESSION_END           0x00010008u

/* Session commands (host -> firmware) */
#define VIDEO_HFI_CMD_SESSION_SET_PROPERTY      0x00011001u
#define VIDEO_HFI_CMD_SESSION_SET_BUFFERS       0x00011002u
#define VIDEO_HFI_CMD_SESSION_LOAD_RESOURCES    0x00211001u
#define VIDEO_HFI_CMD_SESSION_START             0x00211002u
#define VIDEO_HFI_CMD_SESSION_STOP              0x00211003u
#define VIDEO_HFI_CMD_SESSION_EMPTY_BUFFER      0x00211004u
#define VIDEO_HFI_CMD_SESSION_FILL_BUFFER       0x00211005u
#define VIDEO_HFI_CMD_SESSION_FLUSH             0x00211008u
#define VIDEO_HFI_CMD_SESSION_GET_PROPERTY      0x00211009u
#define VIDEO_HFI_CMD_SESSION_RELEASE_BUFFERS   0x0021100bu
#define VIDEO_HFI_CMD_SESSION_RELEASE_RESOURCES 0x0021100cu
#define VIDEO_HFI_CMD_SESSION_CONTINUE          0x0021100du

/* System & session messages (firmware -> host) */
#define VIDEO_HFI_MSG_SYS_INIT                  0x00020001u
#define VIDEO_HFI_MSG_SYS_PC_PREP               0x00020002u
#define VIDEO_HFI_MSG_SYS_SESSION_INIT          0x00020006u
#define VIDEO_HFI_MSG_SYS_SESSION_END           0x00020007u
#define VIDEO_HFI_MSG_SYS_DEBUG                 0x00020008u
#define VIDEO_HFI_MSG_SYS_COV                   0x00020009u
#define VIDEO_HFI_MSG_SYS_PROPERTY_INFO         0x0002000au
#define VIDEO_HFI_MSG_EVENT_NOTIFY              0x00021001u
#define VIDEO_HFI_MSG_SESSION_LOAD_RESOURCES    0x00221001u
#define VIDEO_HFI_MSG_SESSION_START             0x00221002u
#define VIDEO_HFI_MSG_SESSION_STOP              0x00221003u
#define VIDEO_HFI_MSG_SESSION_FLUSH             0x00221006u
#define VIDEO_HFI_MSG_SESSION_EMPTY_BUFFER      0x00221007u
#define VIDEO_HFI_MSG_SESSION_FILL_BUFFER       0x00221008u
#define VIDEO_HFI_MSG_SESSION_PROPERTY_INFO     0x00221009u
#define VIDEO_HFI_MSG_SESSION_RELEASE_RESOURCES 0x0022100au
#define VIDEO_HFI_MSG_SESSION_RELEASE_BUFFERS   0x0022100cu

/* Event IDs & event_data1 values inside HFI_MSG_EVENT_NOTIFY */
#define VIDEO_HFI_EVENT_SYS_ERROR               0x00000001u
#define VIDEO_HFI_EVENT_SESSION_ERROR           0x00000002u
#define VIDEO_HFI_EVENT_SEQ_SUFFICIENT          0x01000001u
#define VIDEO_HFI_EVENT_SEQ_INSUFFICIENT        0x01000002u
#define VIDEO_HFI_EVENT_SESSION_SEQ_CHANGED     0x01000003u

/* Buffer types (HFI Gen1 / VPU 2.0) */
#define VIDEO_HFI_BUF_INPUT                     0x1u
#define VIDEO_HFI_BUF_OUTPUT                    0x2u    /* UBWC DPB in split mode */
#define VIDEO_HFI_BUF_OUTPUT2                   0x3u    /* linear NV12 output in split mode */
#define VIDEO_HFI_BUF_INTERNAL_PERSIST          0x4u
#define VIDEO_HFI_BUF_INTERNAL_PERSIST_1        0x5u
#define VIDEO_HFI_BUF_INTERNAL_SCRATCH          0x6u    /* BIN buffer */
#define VIDEO_HFI_BUF_INTERNAL_SCRATCH_1        0x7u    /* COMV + NON_COMV + LINE */
#define VIDEO_HFI_BUF_INTERNAL_SCRATCH_2        0x8u

/* Uncompressed pixel formats (verified against SM8350 vpu20_4v.mbn firmware) */
#define VIDEO_HFI_FMT_NV12                      0x0002u
#define VIDEO_HFI_FMT_P010                      0x4003u /* 10-bit linear semi-planar P010 (OUTPUT2) */
#define VIDEO_HFI_FMT_NV12_UBWC                 0x8002u /* 8-bit UBWC DPB (OUTPUT) */
#define VIDEO_HFI_FMT_YUV420_TP10_UBWC          0xc002u /* 10-bit TP10 UBWC DPB (OUTPUT) */

/* HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH values (packed as luma in [15:0], chroma in [31:16]) */
#define VIDEO_HFI_BITDEPTH_8                    0u
#define VIDEO_HFI_BITDEPTH_9                    1u
#define VIDEO_HFI_BITDEPTH_10                   2u

/* Buffer & flush flags */
#define VIDEO_HFI_BUF_FLAG_EOS                  0x00000001u
#define VIDEO_HFI_BUF_FLAG_DATACORRUPT          0x00000008u
#define VIDEO_HFI_BUF_FLAG_TIMESTAMPINVALID     0x00000100u
#define VIDEO_HFI_DRAIN_DUMMY_ADDR              0xdeadb000u

#define VIDEO_HFI_FLUSH_OUTPUT                  0x01000002u
#define VIDEO_HFI_FLUSH_OUTPUT2                 0x01000003u
#define VIDEO_HFI_FLUSH_ALL                     0x01000004u

/* System & session property IDs (HFI Gen1) */
#define VIDEO_HFI_PROP_SYS_CODEC_POWER_PLANE    0x00000005u
#define VIDEO_HFI_PROP_SYS_IMAGE_VERSION        0x00000006u
#define VIDEO_HFI_PROP_PARAM_FRAME_SIZE         0x00001001u
#define VIDEO_HFI_PROP_PARAM_PLANE_ACTUAL_INFO  0x00001002u
#define VIDEO_HFI_PROP_PARAM_UNCOMP_FMT_SELECT  0x00001003u
#define VIDEO_HFI_PROP_PARAM_PROFILE_LEVEL      0x00001005u
#define VIDEO_HFI_PROP_PARAM_CODEC_SUPPORTED    0x00001009u
#define VIDEO_HFI_PROP_PARAM_MAX_SESSIONS       0x00001010u
#define VIDEO_HFI_PROP_PARAM_WORK_MODE          0x00001015u
#define VIDEO_HFI_PROP_PARAM_WORK_ROUTE         0x00001017u
#define VIDEO_HFI_PROP_CONFIG_VIDEOCORES_USAGE  0x00002002u
#define VIDEO_HFI_PROP_PARAM_BUF_COUNT_ACTUAL   0x00201001u
#define VIDEO_HFI_PROP_PARAM_PLANE_CONSTRAINTS  0x00201002u
#define VIDEO_HFI_PROP_PARAM_BUF_SIZE_ACTUAL    0x0020100cu
#define VIDEO_HFI_PROP_CONFIG_BUF_REQUIREMENTS  0x00202001u
#define VIDEO_HFI_PROP_PARAM_VDEC_MULTI_STREAM  0x01003001u
#define VIDEO_HFI_PROP_PARAM_VDEC_BITDEPTH      0x01003007u
#define VIDEO_HFI_PROP_PARAM_VDEC_PIC_STRUCT    0x01003009u
#define VIDEO_HFI_PROP_PARAM_VDEC_COLOUR_SPACE  0x0100300au
#define VIDEO_HFI_PROP_PARAM_VDEC_DPB_COUNTS    0x0120300eu
#define VIDEO_HFI_PROP_CONFIG_VDEC_ENTROPY      0x01204004u
#define VIDEO_HFI_INDEX_EXTRADATA_INPUT_CROP    0x0700000eu

/* Codec capability bits reported in HFI_PROPERTY_PARAM_CODEC_SUPPORTED (HFI Gen1 / v6) */
#define VIDEO_HFI_CODEC_H264                    0x00000002u
#define VIDEO_HFI_CODEC_MPEG1                   0x00000008u
#define VIDEO_HFI_CODEC_MPEG2                   0x00000010u
#define VIDEO_HFI_CODEC_VP8                     0x00001000u
#define VIDEO_HFI_CODEC_HEVC                    0x00002000u
#define VIDEO_HFI_CODEC_VP9                     0x00004000u
#define VIDEO_HFI_CODEC_HEIC                    0x00008000u

#define VIDEO_HFI_FW_VERSION_MAX                128u

/* ---- Wire packet definitions ------------------------------------------------------------ */

struct video_hfi_pkt_hdr {
	uint32_t size;                          /* total packet size in bytes (multiple of 4) */
	uint32_t pkt_type;
};

struct video_hfi_session_hdr {
	struct video_hfi_pkt_hdr hdr;
	uint32_t session_id;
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

struct video_hfi_session_open_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t session_domain;
	uint32_t session_codec;
};

struct video_hfi_session_cmd_pkt {
	struct video_hfi_session_hdr shdr;
};

struct video_hfi_session_flush_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t flush_type;
};

/* Session property payloads */
struct video_hfi_framesize {
	uint32_t buffer_type;
	uint32_t width;
	uint32_t height;
};

struct video_hfi_uncomp_fmt {
	uint32_t buffer_type;
	uint32_t format;
};

struct video_hfi_plane_constraint {
	uint32_t stride_multiples;
	uint32_t max_stride;
	uint32_t min_plane_buffer_height_multiple;
	uint32_t buffer_alignment;
};

struct video_hfi_plane_constraints_info {
	uint32_t buffer_type;
	uint32_t num_planes;
	struct video_hfi_plane_constraint plane[2];
};

struct video_hfi_buf_count_actual {
	uint32_t type;
	uint32_t count_actual;
	uint32_t count_min_host;
};

struct video_hfi_buf_size_actual {
	uint32_t type;
	uint32_t size;
};

struct video_hfi_multi_stream {
	uint32_t buffer_type;
	uint32_t enable;
};

struct video_hfi_session_set_u32_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	uint32_t value;
};

struct video_hfi_session_set_framesize_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_framesize fs;
};

struct video_hfi_session_set_uncomp_fmt_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_uncomp_fmt fmt;
};

struct video_hfi_session_set_constraints_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_plane_constraints_info info;
};

struct video_hfi_session_set_buf_count_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_buf_count_actual cnt;
};

struct video_hfi_session_set_buf_size_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_buf_size_actual sz;
};

struct video_hfi_session_set_multistream_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t num_properties;
	uint32_t property;
	struct video_hfi_multi_stream ms;
};

/* Single internal buffer registration (HFI_CMD_SESSION_SET_BUFFERS) */
struct video_hfi_session_set_buf1_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t extradata_size;
	uint32_t min_buffer_size;
	uint32_t num_buffers;
	uint32_t buffer_addr;
};

/* Single internal buffer release (HFI_CMD_SESSION_RELEASE_BUFFERS) */
struct video_hfi_session_rel_buf1_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t extradata_size;
	uint32_t response_req;
	uint32_t num_buffers;
	uint32_t buffer_addr;
};

/* Single output buffer release (HFI_BUFFER_OUTPUT / OUTPUT2 use {addr, extradata_addr}) */
struct video_hfi_session_rel_outbuf1_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t extradata_size;
	uint32_t response_req;
	uint32_t num_buffers;
	uint32_t buffer_addr;
	uint32_t extradata_addr;
};

/* Compressed input buffer queue (HFI_CMD_SESSION_EMPTY_BUFFER) */
struct video_hfi_session_etb_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t time_stamp_hi;
	uint32_t time_stamp_lo;
	uint32_t flags;
	uint32_t mark_target;
	uint32_t mark_data;
	uint32_t offset;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
	uint32_t data;
};

/* Uncompressed output / DPB buffer queue (HFI_CMD_SESSION_FILL_BUFFER) */
struct video_hfi_session_ftb_pkt {
	struct video_hfi_session_hdr shdr;
	uint32_t stream_id;                     /* 0 = UBWC DPB (OUTPUT), 1 = linear NV12 (OUTPUT2) */
	uint32_t offset;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t output_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
	uint32_t data;
};

/* Firmware -> Host messages */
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

struct video_hfi_msg_session_hdr {
	struct video_hfi_session_hdr shdr;
	uint32_t error_type;
};

struct video_hfi_msg_session_flush_done {
	struct video_hfi_msg_session_hdr shdr;
	uint32_t flush_type;
};

struct video_hfi_msg_etb_done {
	struct video_hfi_msg_session_hdr shdr;
	uint32_t offset;
	uint32_t filled_len;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
};

struct video_hfi_msg_ftb_uncomp_done {
	struct video_hfi_session_hdr shdr;
	uint32_t stream_id;
	uint32_t view_id;
	uint32_t error_type;
	uint32_t time_stamp_hi;
	uint32_t time_stamp_lo;
	uint32_t flags;
	uint32_t mark_target;
	uint32_t mark_data;
	uint32_t stats;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t offset;
	uint32_t frame_width;
	uint32_t frame_height;
	uint32_t start_x_coord;
	uint32_t start_y_coord;
	uint32_t input_tag;
	uint32_t input_tag2;
	uint32_t output_tag;
	uint32_t picture_type;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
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

/* Sequence-changed property structures (embedded in HFI_MSG_EVENT_NOTIFY) */
struct video_hfi_profile_level {
	uint32_t profile;
	uint32_t level;
};

struct video_hfi_bit_depth {
	uint32_t buffer_type;
	uint32_t bit_depth;
};

struct video_hfi_pic_struct {
	uint32_t progressive_only;
};

struct video_hfi_colour_space {
	uint32_t colour_space;
};

struct video_hfi_buf_reqs {
	uint32_t type;
	uint32_t size;
	uint32_t region_size;
	uint32_t hold_count;
	uint32_t count_min;
	uint32_t count_actual;
	uint32_t contiguous;
	uint32_t alignment;
};

struct video_hfi_extradata_crop {
	uint32_t size;
	uint32_t version;
	uint32_t port_index;
	uint32_t left;
	uint32_t top;
	uint32_t width;
	uint32_t height;
};

struct video_hfi_dpb_counts {
	uint32_t max_dpb_count;
	uint32_t max_ref_frames;
	uint32_t max_dec_buffering;
	uint32_t max_reorder_frames;
	uint32_t fw_min_count;
};

_Static_assert(sizeof(struct video_hfi_session_open_pkt) == 20, "session_open_pkt size");
_Static_assert(sizeof(struct video_hfi_session_etb_pkt) == 60, "session_etb_pkt size");
_Static_assert(sizeof(struct video_hfi_session_ftb_pkt) == 44, "session_ftb_pkt size");
_Static_assert(sizeof(struct video_hfi_session_set_buf1_pkt) == 36, "session_set_buf1_pkt size");
_Static_assert(sizeof(struct video_hfi_msg_etb_done) == 36, "msg_etb_done size");
_Static_assert(sizeof(struct video_hfi_msg_ftb_uncomp_done) == 100, "msg_ftb_uncomp_done size");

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

/* Decoded summary of HFI_EVENT_SESSION_SEQUENCE_CHANGED. */
struct video_hfi_seq_info {
	uint32_t width;
	uint32_t height;
	uint32_t profile;
	uint32_t level;
	uint32_t bit_depth;
	uint32_t progressive_only;
	uint32_t colour_space;
	uint32_t entropy_mode;
	uint32_t fw_min_count;
	uint32_t crop_left;
	uint32_t crop_top;
	uint32_t crop_width;
	uint32_t crop_height;
	bool     have_size;
	bool     have_crop;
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

static inline uint32_t
video_align_up(uint32_t v, uint32_t a)
{
	return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint32_t
video_div_up(uint32_t v, uint32_t d)
{
	return (v + d - 1u) / d;
}

static inline uint32_t
video_u32_max(uint32_t a, uint32_t b)
{
	return (a > b) ? a : b;
}

static inline uint32_t
video_u32_min(uint32_t a, uint32_t b)
{
	return (a < b) ? a : b;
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
 * Returns > 0 (packet bytes), 0 (empty), or -1 (corrupt/oversized).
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

/* ---- System & session command builders -------------------------------------------------- */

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

static inline void
video_hfi_build_session_open(struct video_hfi_session_open_pkt *pkt, uint32_t session_id, uint32_t codec_hfi)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SYS_SESSION_INIT;
	pkt->shdr.session_id = session_id;
	pkt->session_domain = VIDEO_HFI_SESSION_TYPE_DEC;
	pkt->session_codec = codec_hfi;
}

static inline void
video_hfi_build_session_cmd(struct video_hfi_session_cmd_pkt *pkt, uint32_t session_id, uint32_t pkt_type)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = pkt_type;
	pkt->shdr.session_id = session_id;
}

static inline void
video_hfi_build_session_flush(struct video_hfi_session_flush_pkt *pkt, uint32_t session_id, uint32_t flush_type)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_FLUSH;
	pkt->shdr.session_id = session_id;
	pkt->flush_type = flush_type;
}

static inline void
video_hfi_build_session_set_u32(struct video_hfi_session_set_u32_pkt *pkt, uint32_t session_id,
    uint32_t prop, uint32_t val)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = prop;
	pkt->value = val;
}

static inline void
video_hfi_build_session_set_framesize(struct video_hfi_session_set_framesize_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t width, uint32_t height)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_FRAME_SIZE;
	pkt->fs.buffer_type = buf_type;
	pkt->fs.width = width;
	pkt->fs.height = height;
}

static inline void
video_hfi_build_session_set_uncomp_fmt(struct video_hfi_session_set_uncomp_fmt_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t fmt)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_UNCOMP_FMT_SELECT;
	pkt->fmt.buffer_type = buf_type;
	pkt->fmt.format = fmt;
}

static inline void
video_hfi_build_session_set_nv12_constraints(struct video_hfi_session_set_constraints_pkt *pkt, uint32_t session_id)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_PLANE_CONSTRAINTS;
	pkt->info.buffer_type = VIDEO_HFI_BUF_OUTPUT2;
	pkt->info.num_planes = 2u;
	pkt->info.plane[0].stride_multiples = 128u;
	pkt->info.plane[0].max_stride = 8192u;
	pkt->info.plane[0].min_plane_buffer_height_multiple = 32u;
	pkt->info.plane[0].buffer_alignment = 256u;
	pkt->info.plane[1].stride_multiples = 128u;
	pkt->info.plane[1].max_stride = 8192u;
	pkt->info.plane[1].min_plane_buffer_height_multiple = 16u;
	pkt->info.plane[1].buffer_alignment = 256u;
}

static inline void
video_hfi_build_session_set_p010_constraints(struct video_hfi_session_set_constraints_pkt *pkt, uint32_t session_id)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_PLANE_CONSTRAINTS;
	pkt->info.buffer_type = VIDEO_HFI_BUF_OUTPUT2;
	pkt->info.num_planes = 2u;
	pkt->info.plane[0].stride_multiples = 256u;
	pkt->info.plane[0].max_stride = 16384u;
	pkt->info.plane[0].min_plane_buffer_height_multiple = 32u;
	pkt->info.plane[0].buffer_alignment = 256u;
	pkt->info.plane[1].stride_multiples = 256u;
	pkt->info.plane[1].max_stride = 16384u;
	pkt->info.plane[1].min_plane_buffer_height_multiple = 16u;
	pkt->info.plane[1].buffer_alignment = 256u;
}

static inline void
video_hfi_build_session_set_buf_count(struct video_hfi_session_set_buf_count_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t actual, uint32_t min_host)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_BUF_COUNT_ACTUAL;
	pkt->cnt.type = buf_type;
	pkt->cnt.count_actual = actual;
	pkt->cnt.count_min_host = min_host;
}

static inline void
video_hfi_build_session_set_buf_size(struct video_hfi_session_set_buf_size_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t size)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_BUF_SIZE_ACTUAL;
	pkt->sz.type = buf_type;
	pkt->sz.size = size;
}

static inline void
video_hfi_build_session_set_multistream(struct video_hfi_session_set_multistream_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, bool enable)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_PROPERTY;
	pkt->shdr.session_id = session_id;
	pkt->num_properties = 1u;
	pkt->property = VIDEO_HFI_PROP_PARAM_VDEC_MULTI_STREAM;
	pkt->ms.buffer_type = buf_type;
	pkt->ms.enable = enable ? 1u : 0u;
}

static inline void
video_hfi_build_session_set_buf1(struct video_hfi_session_set_buf1_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t buf_size, uint32_t iova)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_SET_BUFFERS;
	pkt->shdr.session_id = session_id;
	pkt->buffer_type = buf_type;
	pkt->buffer_size = buf_size;
	pkt->extradata_size = 0u;
	pkt->min_buffer_size = buf_size;
	pkt->num_buffers = 1u;
	pkt->buffer_addr = iova;
}

static inline void
video_hfi_build_session_rel_buf1(struct video_hfi_session_rel_buf1_pkt *pkt, uint32_t session_id,
    uint32_t buf_type, uint32_t buf_size, uint32_t iova, bool response_req)
{
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_RELEASE_BUFFERS;
	pkt->shdr.session_id = session_id;
	pkt->buffer_type = buf_type;
	pkt->buffer_size = buf_size;
	pkt->extradata_size = 0u;
	pkt->response_req = response_req ? 1u : 0u;
	pkt->num_buffers = 1u;
	pkt->buffer_addr = iova;
}

static inline void
video_hfi_build_session_etb(struct video_hfi_session_etb_pkt *pkt, uint32_t session_id,
    uint32_t iova, uint32_t alloc_len, uint32_t filled_len, uint32_t input_tag, uint64_t pts, uint32_t flags)
{
	memset(pkt, 0, sizeof(*pkt));
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_EMPTY_BUFFER;
	pkt->shdr.session_id = session_id;
	pkt->time_stamp_hi = (uint32_t)(pts >> 32);
	pkt->time_stamp_lo = (uint32_t)(pts & 0xffffffffu);
	pkt->flags = flags;
	pkt->alloc_len = alloc_len;
	pkt->filled_len = filled_len;
	pkt->input_tag = input_tag;
	pkt->packet_buffer = iova;
}

static inline void
video_hfi_build_session_drain(struct video_hfi_session_etb_pkt *pkt, uint32_t session_id)
{
	memset(pkt, 0, sizeof(*pkt));
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_EMPTY_BUFFER;
	pkt->shdr.session_id = session_id;
	pkt->flags = VIDEO_HFI_BUF_FLAG_EOS;
	pkt->packet_buffer = VIDEO_HFI_DRAIN_DUMMY_ADDR;
}

static inline void
video_hfi_build_session_ftb(struct video_hfi_session_ftb_pkt *pkt, uint32_t session_id,
    uint32_t stream_id, uint32_t iova, uint32_t alloc_len, uint32_t output_tag)
{
	memset(pkt, 0, sizeof(*pkt));
	pkt->shdr.hdr.size = sizeof(*pkt);
	pkt->shdr.hdr.pkt_type = VIDEO_HFI_CMD_SESSION_FILL_BUFFER;
	pkt->shdr.session_id = session_id;
	pkt->stream_id = stream_id;
	pkt->alloc_len = alloc_len;
	pkt->output_tag = output_tag;
	pkt->packet_buffer = iova;
}

/* ---- HFI Gen1 response parsers ---------------------------------------------------------- */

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
			if (val >= 1u && val <= 64u) {
				out->max_sessions = val;
				out->have_max_sessions = true;
				off += 4u;
			}
		}
	}
	return true;
}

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

/*
 * Parse HFI_MSG_EVENT_NOTIFY carrying HFI_EVENT_SESSION_SEQUENCE_CHANGED.
 * Walks event_data2 packed properties in wire order with strict bounds checks.
 */
static inline bool
video_hfi_parse_seq_changed(const uint8_t *pkt, uint32_t len, struct video_hfi_seq_info *out)
{
	struct video_hfi_msg_event_hdr ev;
	uint32_t off, remaining;

	if (pkt == NULL || out == NULL || len < sizeof(ev)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	memcpy(&ev, pkt, sizeof(ev));
	if (ev.hdr.pkt_type != VIDEO_HFI_MSG_EVENT_NOTIFY ||
	    ev.event_id != VIDEO_HFI_EVENT_SESSION_SEQ_CHANGED ||
	    ev.hdr.size < sizeof(ev) || ev.hdr.size > len) {
		return false;
	}
	out->progressive_only = 1u;
	off = (uint32_t)sizeof(ev);
	remaining = ev.event_data2;

	while (remaining > 0 && off + 4u <= ev.hdr.size) {
		uint32_t ptype;
		memcpy(&ptype, pkt + off, 4u);
		off += 4u;
		remaining--;

		switch (ptype) {
		case VIDEO_HFI_PROP_PARAM_FRAME_SIZE:
			if (off + sizeof(struct video_hfi_framesize) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_framesize fs;
				memcpy(&fs, pkt + off, sizeof(fs));
				out->width = fs.width;
				out->height = fs.height;
				out->have_size = (fs.width > 0 && fs.height > 0);
				off += (uint32_t)sizeof(fs);
			}
			break;
		case VIDEO_HFI_PROP_PARAM_PROFILE_LEVEL:
			if (off + sizeof(struct video_hfi_profile_level) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_profile_level pl;
				memcpy(&pl, pkt + off, sizeof(pl));
				out->profile = pl.profile;
				out->level = pl.level;
				off += (uint32_t)sizeof(pl);
			}
			break;
		case VIDEO_HFI_PROP_PARAM_VDEC_BITDEPTH:
			if (off + sizeof(struct video_hfi_bit_depth) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_bit_depth bd;
				memcpy(&bd, pkt + off, sizeof(bd));
				out->bit_depth = bd.bit_depth;
				off += (uint32_t)sizeof(bd);
			}
			break;
		case VIDEO_HFI_PROP_PARAM_VDEC_PIC_STRUCT:
			if (off + sizeof(struct video_hfi_pic_struct) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_pic_struct ps;
				memcpy(&ps, pkt + off, sizeof(ps));
				out->progressive_only = ps.progressive_only;
				off += (uint32_t)sizeof(ps);
			}
			break;
		case VIDEO_HFI_PROP_PARAM_VDEC_COLOUR_SPACE:
			if (off + sizeof(struct video_hfi_colour_space) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_colour_space cs;
				memcpy(&cs, pkt + off, sizeof(cs));
				out->colour_space = cs.colour_space;
				off += (uint32_t)sizeof(cs);
			}
			break;
		case VIDEO_HFI_PROP_CONFIG_VDEC_ENTROPY:
			if (off + 4u > ev.hdr.size) {
				return out->have_size;
			}
			memcpy(&out->entropy_mode, pkt + off, 4u);
			off += 4u;
			break;
		case VIDEO_HFI_PROP_CONFIG_BUF_REQUIREMENTS:
			if (off + sizeof(struct video_hfi_buf_reqs) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_buf_reqs br;
				memcpy(&br, pkt + off, sizeof(br));
				if (br.count_min > out->fw_min_count) {
					out->fw_min_count = br.count_min;
				}
				off += (uint32_t)sizeof(br);
			}
			break;
		case VIDEO_HFI_INDEX_EXTRADATA_INPUT_CROP:
			if (off + sizeof(struct video_hfi_extradata_crop) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_extradata_crop cr;
				memcpy(&cr, pkt + off, sizeof(cr));
				out->crop_left = cr.left;
				out->crop_top = cr.top;
				out->crop_width = cr.width;
				out->crop_height = cr.height;
				out->have_crop = true;
				off += (uint32_t)sizeof(cr);
			}
			break;
		case VIDEO_HFI_PROP_PARAM_VDEC_DPB_COUNTS:
			if (off + sizeof(struct video_hfi_dpb_counts) > ev.hdr.size) {
				return out->have_size;
			} else {
				struct video_hfi_dpb_counts dc;
				memcpy(&dc, pkt + off, sizeof(dc));
				if (dc.fw_min_count > 0) {
					out->fw_min_count = dc.fw_min_count;
				}
				off += (uint32_t)sizeof(dc);
			}
			break;
		default:
			/* Unknown variable-length property: stop walking safely. */
			remaining = 0;
			break;
		}
	}

	if (!out->have_crop && out->have_size) {
		out->crop_left = 0;
		out->crop_top = 0;
		out->crop_width = out->width;
		out->crop_height = out->height;
	}
	return out->have_size;
}

/* ---- SM8350 VPU 2.0 (Iris2, 4 VPP pipes) buffer geometry & internal scratch sizes ------- */

struct video_vpu2_nv12_geom {
	uint32_t y_stride;
	uint32_t y_scanlines;
	uint32_t uv_stride;
	uint32_t uv_scanlines;
	uint32_t y_bytes;
	uint32_t uv_bytes;
	uint32_t total_bytes;
};

/* Linear NV12 output layout (HFI_BUFFER_OUTPUT2): 128B stride, 32-line Y, 16-line UV, 4 KiB total. */
static inline void
video_vpu2_nv12_layout(uint32_t width, uint32_t height, struct video_vpu2_nv12_geom *g)
{
	g->y_stride = video_align_up(width, 128u);
	g->uv_stride = video_align_up(width, 128u);
	g->y_scanlines = video_align_up(height, 32u);
	g->uv_scanlines = video_align_up((height + 1u) >> 1, 16u);
	g->y_bytes = g->y_stride * g->y_scanlines;
	g->uv_bytes = g->uv_stride * g->uv_scanlines;
	g->total_bytes = video_align_up(g->y_bytes + g->uv_bytes, 4096u);
}

/* Linear P010 10-bit output layout (HFI_BUFFER_OUTPUT2): 256B stride, 32-line Y, 16-line UV, 4 KiB total. */
static inline void
video_vpu2_p010_layout(uint32_t width, uint32_t height, struct video_vpu2_nv12_geom *g)
{
	g->y_stride = video_align_up(width * 2u, 256u);
	g->uv_stride = video_align_up(width * 2u, 256u);
	g->y_scanlines = video_align_up(height, 32u);
	g->uv_scanlines = video_align_up((height + 1u) >> 1, 16u);
	g->y_bytes = g->y_stride * g->y_scanlines;
	g->uv_bytes = g->uv_stride * g->uv_scanlines;
	g->total_bytes = video_align_up(g->y_bytes + g->uv_bytes, 4096u);
}

/* UBWC 8-bit NV12 DPB layout (HFI_BUFFER_OUTPUT / QC08C) required by VPU 2.0 split mode. */
static inline uint32_t
video_vpu2_qc08c_size(uint32_t width, uint32_t height)
{
	uint32_t y_meta_stride = video_align_up(video_div_up(width, 32u), 64u);
	uint32_t y_meta_plane = video_align_up(y_meta_stride * video_align_up(video_div_up(height, 8u), 16u), 4096u);
	uint32_t y_stride = video_align_up(width, 128u);
	uint32_t y_plane = video_align_up(y_stride * video_align_up(height, 32u), 4096u);

	uint32_t uv_meta_stride = video_align_up(video_div_up(width / 2u, 16u), 64u);
	uint32_t uv_meta_plane = video_align_up(uv_meta_stride * video_align_up(video_div_up(height / 2u, 8u), 16u), 4096u);
	uint32_t uv_stride = video_align_up(width, 128u);
	uint32_t uv_plane = video_align_up(uv_stride * video_align_up(height / 2u, 32u), 4096u);

	return video_align_up(y_meta_plane + y_plane + uv_meta_plane + uv_plane, 4096u);
}

/* UBWC 10-bit TP10 DPB layout (HFI_BUFFER_OUTPUT / QC10C, 48x4 Y tiles, 24x4 UV tiles, 192px * 4/3 stride). */
static inline uint32_t
video_vpu2_tp10_ubwc_size(uint32_t width, uint32_t height)
{
	uint32_t y_meta_stride = video_align_up(video_div_up(width, 48u), 64u);
	uint32_t y_meta_plane = video_align_up(y_meta_stride * video_align_up(video_div_up(height, 4u), 16u), 4096u);
	uint32_t y_stride = video_align_up((video_align_up(width, 192u) * 4u) / 3u, 256u);
	uint32_t y_plane = video_align_up(y_stride * video_align_up(height, 32u), 4096u);

	uint32_t cw = (width + 1u) >> 1;
	uint32_t ch = (height + 1u) >> 1;
	uint32_t uv_meta_stride = video_align_up(video_div_up(cw, 24u), 64u);
	uint32_t uv_meta_plane = video_align_up(uv_meta_stride * video_align_up(video_div_up(ch, 4u), 16u), 4096u);
	uint32_t uv_plane = video_align_up(y_stride * video_align_up(ch, 32u), 4096u);

	return video_align_up(y_meta_plane + y_plane + uv_meta_plane + uv_plane, 4096u);
}

/* Internal PERSIST_1 buffer size per codec (allocated once per decode session). */
static inline uint32_t
video_vpu2_persist_size(uint32_t codec_hfi)
{
	if (codec_hfi == VIDEO_HFI_CODEC_H264) {
		/* scaling lists (288*512) + frame display info (66*3328) + SEI (32*4096) */
		return video_align_up(288u * 512u + 66u * 3328u + 32u * 4096u, 256u);
	}
	if (codec_hfi == VIDEO_HFI_CODEC_HEVC) {
		/* scaling lists (100*1024) + display info (48*3072) + tiles ((128*32+1)*4) + SEI (32*4096) */
		return video_align_up(100u * 1024u + 48u * 3072u + (128u * 32u + 1u) * 4u + 32u * 4096u, 256u);
	}
	if (codec_hfi == VIDEO_HFI_CODEC_VP9) {
		/* prob tables (36*3840) + 8K collocated MV + superframe hdr + frame info (32*6144) */
		uint32_t vp9_comv = ((8192u + 63u) >> 6) * ((4320u + 63u) >> 6) * 8u * 8u * 2u * 8u;
		return video_align_up(36u * 3840u, 256u) + video_align_up(vp9_comv, 256u) +
		    video_align_up(34u, 256u) + video_align_up(32u * 6144u, 256u) +
		    video_align_up(3u * 128u, 256u);
	}
	return 0;
}

/* Internal BIN buffer size (HFI_BUFFER_INTERNAL_SCRATCH) for SM8350 VPU 2.0 (num_pipes = 4). */
static inline uint32_t
video_vpu2_bin_size(uint32_t codec_hfi, uint32_t width, uint32_t height, uint32_t num_pipes)
{
	uint32_t aw = video_align_up(width, 16u);
	uint32_t ah = video_align_up(height, 16u);
	uint32_t area = aw * ah;
	const uint32_t thresh = 1280u * 736u;
	uint32_t yuv = (area <= thresh) ? ((thresh * 3u) >> 1) : ((area * 3u) >> 1);
	uint32_t hdr, res;

	if (num_pipes == 0) {
		num_pipes = VIDEO_HFI_SM8350_VPP_PIPES;
	}
	if (codec_hfi == VIDEO_HFI_CODEC_H264) {
		hdr = video_align_up((yuv * 1u) / num_pipes, 256u) * num_pipes;
		res = video_align_up((yuv * 3u) / num_pipes, 256u) * num_pipes;
		return hdr + res;
	}
	if (codec_hfi == VIDEO_HFI_CODEC_HEVC) {
		hdr = video_align_up((yuv * 2u) / num_pipes, 256u) * num_pipes;
		res = video_align_up((yuv * 2u) / num_pipes, 256u) * num_pipes;
		return hdr + res;
	}
	if (codec_hfi == VIDEO_HFI_CODEC_VP9) {
		uint32_t base = video_u32_max((aw * ah * 3u) / 2u, (thresh * 3u) >> 1);
		uint32_t per_pipe = video_align_up((base * 1u / 2u * 2u) / num_pipes, 256u) +
		    video_align_up((base * 3u / 2u * 2u) / num_pipes, 256u);
		return per_pipe * num_pipes;
	}
	return 0;
}

static inline uint32_t
video_vpu2_vpss_lb_size(uint32_t width, uint32_t height)
{
	uint32_t top_y = video_align_up(video_align_up(width, 32u) / 32u * 256u, 256u) + 31u * 256u;
	top_y = video_u32_max(top_y, 32u * video_align_up(height, 8u));
	uint32_t top_uv = top_y;
	uint32_t llb_y = video_align_up((video_align_up(height, 8u) / 2u) * 64u, 32u);
	uint32_t llb_uv = llb_y;
	return top_y + top_uv + llb_y + llb_uv;
}

/* Internal SCRATCH_1 buffer size (COMV + NON_COMV + LINE, with OPB enabled for split-mode NV12). */
static inline uint32_t
video_vpu2_scratch1_size(uint32_t codec_hfi, uint32_t width, uint32_t height,
    uint32_t comv_count, uint32_t num_pipes)
{
	uint32_t comv = 0, non_comv = 0, line = 0;

	if (num_pipes == 0) {
		num_pipes = VIDEO_HFI_SM8350_VPP_PIPES;
	}
	if (comv_count < 4u) {
		comv_count = 32u;
	}

	if (codec_hfi == VIDEO_HFI_CODEC_H264) {
		uint32_t mb_w = video_div_up(width, 16u);
		uint32_t mb_h = video_div_up(height, 16u);
		uint32_t col_zero_w = video_align_up(mb_w << 2, 16u);
		uint32_t col_mv_w = video_align_up(mb_w << 7, 16u);
		uint32_t col_zero = video_align_up(video_align_up(col_zero_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
		uint32_t colloc = video_align_up(video_align_up(col_mv_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
		colloc += col_zero + 256u * 2u;
		comv = colloc * comv_count + 512u;

		uint32_t ah32 = video_align_up(height, 32u);
		uint32_t slices = video_u32_min(video_div_up(ah32, 16u) * 48u, 1800u);
		uint32_t bse = slices * 128u;
		uint32_t vpp = video_u32_min(slices * 512u, 1u << 20);
		non_comv = video_align_up(bse, 256u) + video_align_up(vpp, 256u) +
		    video_align_up(32u * 2048u, 256u);

		uint32_t lb =
		    video_align_up(640u * video_align_up(width, 16u) * 3u, 256u) +
		    video_align_up(64u * mb_w, 256u) +
		    video_align_up(64u * mb_h, 256u) * num_pipes +
		    video_align_up(16u * mb_w, 256u) +
		    video_align_up(16u * mb_h, 256u) * num_pipes +
		    video_align_up(384u * mb_w, 256u) +
		    video_align_up(mb_w << 7, 256u) +
		    video_align_up(video_align_up(height, 16u) * 32u, 256u) * 2u +
		    video_align_up(video_div_up(width, 64u) * video_div_up(height, 64u) * 128u, 256u);
		line = video_align_up(lb + video_vpu2_vpss_lb_size(width, height), 256u);
	} else if (codec_hfi == VIDEO_HFI_CODEC_HEVC) {
		/*
		 * HEVC collocated MV (COMV) storage must be aligned up to 64x64 LCU boundaries
		 * (e.g. 720 -> 768 = 48 16px units); using raw 16px alignment (45) under-sizes
		 * SCRATCH_1 at 720p and causes VPU 2.0 LOAD_RESOURCES to fail with 0x1009.
		 */
		uint32_t mb_w = (width + 15u) >> 4;
		uint32_t lcu64_mb_w = video_align_up(width, 64u) >> 4;
		uint32_t lcu64_mb_h = video_align_up(height, 64u) >> 4;
		comv = video_align_up((lcu64_mb_w * lcu64_mb_h) << 8, 512u) * comv_count + 512u;

		uint32_t lcu_grid = (video_align_up(width, 64u) / 16u) * (video_align_up(height, 64u) / 16u);
		uint32_t bse_n = video_u32_min(video_align_up(lcu_grid * 32u, 256u), 3601u);
		uint32_t bse = 2u * bse_n * (16u * 4u);
		uint32_t vpp_n = video_align_up(bse_n, 4u);
		uint32_t vpp = video_u32_min(2u * vpp_n * 256u, 1u << 20);
		non_comv = video_align_up(bse, 256u) + video_align_up(vpp, 256u) +
		    video_align_up(32u * 20u * 22u * 4u, 256u) +
		    video_align_up(2u * 2u * lcu_grid, 256u) +
		    video_align_up(32u * 2048u, 256u) + 4096u;

		uint32_t se_left = video_u32_max(((height + 15u) / 8u) * 16u,
		    video_u32_max(((height + 31u) / 8u) * 16u, ((height + 63u) / 8u) * 16u));
		uint32_t lb =
		    video_align_up(640u * (video_align_up(width, 64u) + 8u) * 2u, 256u) +
		    video_align_up(64u * (video_align_up(width, 64u) / 16u), 256u) +
		    video_align_up(64u * (video_align_up(height, 64u) / 16u), 256u) * num_pipes +
		    video_align_up(se_left, 256u) * num_pipes +
		    video_align_up(128u * mb_w, 256u) +
		    video_align_up(384u * (video_align_up(width, 16u) / 16u), 256u) +
		    video_align_up(((width + 63u) >> 6) * 128u, 256u) +
		    video_align_up(((height + 63u) >> 6) * 128u, 256u) * num_pipes +
		    video_align_up(video_align_up(height, 16u) * 32u, 256u) * 2u +
		    video_align_up(video_div_up(width, 64u) * video_div_up(height, 64u) * 128u, 256u);
		line = video_align_up(lb + video_vpu2_vpss_lb_size(width, height), 256u);
	} else if (codec_hfi == VIDEO_HFI_CODEC_VP9) {
		uint32_t lcu_w = video_div_up(width, 64u);
		uint32_t lcu_h = video_div_up(height, 64u);
		uint32_t lb =
		    video_align_up(640u * (video_align_up(width, 64u) + 8u) * 2u, 256u) +
		    video_align_up(64u * lcu_w * 4u, 256u) +
		    video_align_up(64u * lcu_h * 4u, 256u) * num_pipes +
		    video_align_up(384u * lcu_w * 4u, 256u) +
		    video_align_up(video_align_up(height, 16u) * 32u, 256u) * 2u +
		    video_align_up(lcu_w * lcu_h * 128u, 256u) + 65536u;
		line = video_align_up(lb + video_vpu2_vpss_lb_size(width, height) + 4096u, 256u);
	}

	return video_align_up(comv + non_comv + line, 4096u);
}

/* ---- Freestanding H.264 Baseline I_PCM test bitstream generator (zero static bloat) ----- */
/*
 * Generates a 100% ITU-T H.264 compliant Baseline Annex-B access unit (SPS + PPS + IDR I_PCM
 * slice with deblocking disabled) of dimensions (width x height, multiples of 16, <= 512x512).
 * Because every macroblock uses I_PCM and every pixel byte lies in video range [16..235],
 * zero start-code emulation prevention bytes are ever needed, and a conformant hardware
 * decoder MUST reproduce every Y, U, and V sample bit-for-bit identically.
 */
struct video_h264_bitwriter {
	uint8_t *buf;
	uint32_t cap;
	uint32_t byte_pos;
	uint8_t  bit_pos;
};

static inline void
video_h264_bw_put_bits(struct video_h264_bitwriter *bw, uint32_t val, uint32_t nbits)
{
	while (nbits > 0) {
		nbits--;
		if (bw->byte_pos >= bw->cap) {
			return;
		}
		if (bw->bit_pos == 0) {
			bw->buf[bw->byte_pos] = 0;
		}
		if ((val >> nbits) & 1u) {
			bw->buf[bw->byte_pos] |= (uint8_t)(1u << (7u - bw->bit_pos));
		}
		bw->bit_pos++;
		if (bw->bit_pos == 8u) {
			bw->bit_pos = 0;
			bw->byte_pos++;
		}
	}
}

static inline void
video_h264_bw_put_ue(struct video_h264_bitwriter *bw, uint32_t v)
{
	uint32_t code = v + 1u;
	uint32_t bits = 0;
	for (uint32_t tmp = code; tmp > 1u; tmp >>= 1) {
		bits++;
	}
	if (bits > 0) {
		video_h264_bw_put_bits(bw, 0u, bits);
	}
	video_h264_bw_put_bits(bw, code, bits + 1u);
}

static inline void
video_h264_bw_put_se(struct video_h264_bitwriter *bw, int32_t v)
{
	uint32_t mapped = (v <= 0) ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1);
	video_h264_bw_put_ue(bw, mapped);
}

static inline void
video_h264_bw_align_zero(struct video_h264_bitwriter *bw)
{
	if (bw->bit_pos != 0) {
		video_h264_bw_put_bits(bw, 0u, 8u - bw->bit_pos);
	}
}

static inline void
video_h264_bw_rbsp_trailing(struct video_h264_bitwriter *bw)
{
	video_h264_bw_put_bits(bw, 1u, 1u);
	video_h264_bw_align_zero(bw);
}

/* Compute deterministic BT.601 color-bar pixel values in [44..240] (never produces 0x00). */
static inline void
video_test_pattern_pixel(uint32_t frame_idx, uint32_t mb_x, uint32_t mb_y,
    uint8_t *y_out, uint8_t *u_out, uint8_t *v_out)
{
	static const uint8_t bars[4][3] = {
		{ 235u, 128u, 128u }, /* white */
		{ 162u,  44u, 142u }, /* yellow */
		{ 131u, 156u,  44u }, /* cyan */
		{  81u,  90u, 240u }, /* red */
	};
	uint32_t idx = ((mb_x / 4u) + frame_idx + ((frame_idx & 1u) ? (mb_y / 4u) : 0u)) & 3u;
	*y_out = bars[idx][0];
	*u_out = bars[idx][1];
	*v_out = bars[idx][2];
}

/*
 * Emit one complete H.264 Baseline Annex-B IDR I_PCM frame (SPS + PPS + IDR slice)
 * into dst (capacity dst_cap). Returns written byte length, or 0 on error.
 */
static inline uint32_t
video_h264_build_ipcm_frame(uint8_t *dst, uint32_t dst_cap, uint32_t width, uint32_t height, uint32_t frame_idx)
{
	uint32_t mb_w = width / 16u;
	uint32_t mb_h = height / 16u;
	struct video_h264_bitwriter bw = { .buf = dst, .cap = dst_cap, .byte_pos = 0, .bit_pos = 0 };

	if (dst == NULL || width < 16u || height < 16u || (width & 15u) != 0 || (height & 15u) != 0) {
		return 0;
	}
	if (dst_cap < 128u + mb_w * mb_h * 386u) {
		return 0;
	}

	/* 1. SPS NAL (type 7, Baseline profile_idc=66, constraint_set0/1=1, level 3.1) */
	video_h264_bw_put_bits(&bw, 0x00000001u, 32u);
	video_h264_bw_put_bits(&bw, 0x67u, 8u);
	video_h264_bw_put_bits(&bw, 66u, 8u);                   /* profile_idc = Baseline */
	video_h264_bw_put_bits(&bw, 0xc0u, 8u);                 /* constraint_set0_flag | constraint_set1_flag */
	video_h264_bw_put_bits(&bw, 31u, 8u);                   /* level_idc = 3.1 */
	video_h264_bw_put_ue(&bw, 0u);                          /* seq_parameter_set_id = 0 */
	video_h264_bw_put_ue(&bw, 0u);                          /* log2_max_frame_num_minus4 = 0 (max 16) */
	video_h264_bw_put_ue(&bw, 2u);                          /* pic_order_cnt_type = 2 (no POC syntax in slice) */
	video_h264_bw_put_ue(&bw, 1u);                          /* max_num_ref_frames = 1 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* gaps_in_frame_num_value_allowed_flag = 0 */
	video_h264_bw_put_ue(&bw, mb_w - 1u);                   /* pic_width_in_mbs_minus1 */
	video_h264_bw_put_ue(&bw, mb_h - 1u);                   /* pic_height_in_map_units_minus1 */
	video_h264_bw_put_bits(&bw, 1u, 1u);                    /* frame_mbs_only_flag = 1 */
	video_h264_bw_put_bits(&bw, 1u, 1u);                    /* direct_8x8_inference_flag = 1 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* frame_cropping_flag = 0 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* vui_parameters_present_flag = 0 */
	video_h264_bw_rbsp_trailing(&bw);

	/* 2. PPS NAL (type 8, CAVLC, deblocking_filter_control_present_flag=1) */
	video_h264_bw_put_bits(&bw, 0x00000001u, 32u);
	video_h264_bw_put_bits(&bw, 0x68u, 8u);
	video_h264_bw_put_ue(&bw, 0u);                          /* pic_parameter_set_id = 0 */
	video_h264_bw_put_ue(&bw, 0u);                          /* seq_parameter_set_id = 0 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* entropy_coding_mode_flag = 0 (CAVLC) */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* bottom_field_pic_order_in_frame_present_flag = 0 */
	video_h264_bw_put_ue(&bw, 0u);                          /* num_slice_groups_minus1 = 0 */
	video_h264_bw_put_ue(&bw, 0u);                          /* num_ref_idx_l0_default_active_minus1 = 0 */
	video_h264_bw_put_ue(&bw, 0u);                          /* num_ref_idx_l1_default_active_minus1 = 0 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* weighted_pred_flag = 0 */
	video_h264_bw_put_bits(&bw, 0u, 2u);                    /* weighted_bipred_idc = 0 */
	video_h264_bw_put_se(&bw, 0);                           /* pic_init_qp_minus26 = 0 */
	video_h264_bw_put_se(&bw, 0);                           /* pic_init_qs_minus26 = 0 */
	video_h264_bw_put_se(&bw, 0);                           /* chroma_qp_index_offset = 0 */
	video_h264_bw_put_bits(&bw, 1u, 1u);                    /* deblocking_filter_control_present_flag = 1 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* constrained_intra_pred_flag = 0 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* redundant_pic_cnt_present_flag = 0 */
	video_h264_bw_rbsp_trailing(&bw);

	/* 3. IDR Slice NAL (type 5, I_PCM macroblocks, disable_deblocking_filter_idc=1) */
	video_h264_bw_put_bits(&bw, 0x00000001u, 32u);
	video_h264_bw_put_bits(&bw, 0x65u, 8u);
	video_h264_bw_put_ue(&bw, 0u);                          /* first_mb_in_slice = 0 */
	video_h264_bw_put_ue(&bw, 7u);                          /* slice_type = 7 (I slice) */
	video_h264_bw_put_ue(&bw, 0u);                          /* pic_parameter_set_id = 0 */
	video_h264_bw_put_bits(&bw, 0u, 4u);                    /* frame_num = 0 (always 0 for IDR!) */
	video_h264_bw_put_ue(&bw, frame_idx & 0xffffu);         /* idr_pic_id */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* no_output_of_prior_pics_flag = 0 */
	video_h264_bw_put_bits(&bw, 0u, 1u);                    /* long_term_reference_flag = 0 */
	video_h264_bw_put_se(&bw, 0);                           /* slice_qp_delta = 0 */
	video_h264_bw_put_ue(&bw, 1u);                          /* disable_deblocking_filter_idc = 1 (off) */

	for (uint32_t my = 0; my < mb_h; my++) {
		for (uint32_t mx = 0; mx < mb_w; mx++) {
			uint8_t yv, uv, vv;
			video_test_pattern_pixel(frame_idx, mx, my, &yv, &uv, &vv);
			video_h264_bw_put_ue(&bw, 25u);         /* mb_type = 25 (I_PCM) */
			video_h264_bw_align_zero(&bw);          /* pcm_alignment_zero_bit */
			if (bw.byte_pos + 384u > bw.cap) {
				return 0;
			}
			memset(bw.buf + bw.byte_pos, yv, 256u);
			bw.byte_pos += 256u;
			memset(bw.buf + bw.byte_pos, uv, 64u);
			bw.byte_pos += 64u;
			memset(bw.buf + bw.byte_pos, vv, 64u);
			bw.byte_pos += 64u;
		}
	}
	video_h264_bw_rbsp_trailing(&bw);
	return bw.byte_pos;
}

/* Verify decoded linear NV12 plane against video_test_pattern_pixel(). Returns mismatch count (0 = bit-exact). */
static inline uint32_t
video_h264_verify_ipcm_nv12(const uint8_t *nv12, uint32_t width, uint32_t height,
    uint32_t y_stride, uint32_t y_scanlines, uint32_t uv_stride, uint32_t frame_idx)
{
	const uint8_t *y_plane = nv12;
	const uint8_t *uv_plane = nv12 + y_stride * y_scanlines;
	uint32_t mismatches = 0;

	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = 0; x < width; x++) {
			uint8_t ey, eu, ev;
			video_test_pattern_pixel(frame_idx, x / 16u, y / 16u, &ey, &eu, &ev);
			if (y_plane[y * y_stride + x] != ey) {
				mismatches++;
			}
			if ((y & 1u) == 0 && (x & 1u) == 0) {
				uint32_t uv_off = (y / 2u) * uv_stride + x;
				if (uv_plane[uv_off] != eu || uv_plane[uv_off + 1u] != ev) {
					mismatches++;
				}
			}
		}
	}
	return mismatches;
}

#endif /* _DARWIN_VIDEO_HFI_GEN1_H */
