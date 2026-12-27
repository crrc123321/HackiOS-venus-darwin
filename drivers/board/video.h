// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Public kernel API and /dev/darwin-video ioctl ABI for the SM8350 VPU 2.0
 * hardware video decoder driver (drivers/board/video.c).
 *
 * Designed to serve both:
 *   - Phase 2: standalone CLI/in-kernel H.264 / HEVC / VP9 Annex-B -> linear NV12 verification
 *   - Phase 3: AppleVideoToolboxParavirtualizationDriver (zero-copy MiniIOSurface integration)
 */
#ifndef _DARWIN_VIDEO_H
#define _DARWIN_VIDEO_H

#include <stdint.h>
#include <sys/ioccom.h>

#ifdef KERNEL
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Supported hardware decoder codecs on SM8350 VPU 2.0 (vpu20_4v) */
#define DARWIN_VIDEO_CODEC_H264         1u
#define DARWIN_VIDEO_CODEC_HEVC         2u
#define DARWIN_VIDEO_CODEC_VP9          3u

/* Picture type flags returned in darwin_video_frame_info.pic_type */
#define DARWIN_VIDEO_PIC_I              0x01u
#define DARWIN_VIDEO_PIC_P              0x02u
#define DARWIN_VIDEO_PIC_B              0x04u
#define DARWIN_VIDEO_PIC_IDR            0x08u

/* Frame / input flags */
#define DARWIN_VIDEO_FLAG_EOS           0x01u
#define DARWIN_VIDEO_FLAG_CORRUPT       0x08u
#define DARWIN_VIDEO_FLAG_NO_PTS        0x100u
#define DARWIN_VIDEO_FLAG_P010          0x1000u /* output frame is 10-bit linear P010 (16-bit MSB-aligned samples) */

/* Driver capabilities & firmware version (DARWIN_VIDEO_IOC_INFO) */
struct darwin_video_info {
	uint32_t ready;                 /* 1 when VPU 2.0 hardware & HFI Gen1 are up */
	uint32_t dec_codecs;            /* raw HFI decoder codec mask (0x701a on SM8350) */
	uint32_t enc_codecs;            /* raw HFI encoder codec mask (0xb002 on SM8350) */
	uint32_t max_sessions;          /* concurrent session limit */
	char     fw_version[128];       /* live firmware image version string */
};

/* Open a hardware decode session (DARWIN_VIDEO_IOC_OPEN) */
struct darwin_video_open_req {
	uint32_t codec;                 /* DARWIN_VIDEO_CODEC_* */
	uint32_t width;                 /* initial hint width (e.g. 1280; updated on SEQ_CHANGED) */
	uint32_t height;                /* initial hint height (e.g. 720; updated on SEQ_CHANGED) */
	uint32_t flags;                 /* reserved (0) */
};

/* Queue one Annex-B access unit / compressed packet (DARWIN_VIDEO_IOC_DECODE) */
struct darwin_video_decode_req {
	uint64_t data_ptr;              /* userland pointer to Annex-B bitstream bytes */
	uint32_t data_len;              /* byte length of compressed payload */
	uint32_t flags;                 /* DARWIN_VIDEO_FLAG_* */
	uint64_t pts;                   /* caller presentation timestamp (microseconds) */
};

/* Metadata describing one decoded linear NV12 frame */
struct darwin_video_frame_info {
	uint32_t width;                 /* active coded width */
	uint32_t height;                /* active coded height */
	uint32_t y_stride;              /* bytes per luma row (128-byte aligned on SM8350) */
	uint32_t y_scanlines;           /* luma plane height in rows (32-line aligned) */
	uint32_t uv_stride;             /* bytes per interleaved UV row (128-byte aligned) */
	uint32_t uv_scanlines;          /* UV plane height in rows (16-line aligned) */
	uint32_t crop_left;
	uint32_t crop_top;
	uint32_t crop_width;
	uint32_t crop_height;
	uint32_t filled_len;            /* total NV12 bytes written by VPU */
	uint32_t pic_type;              /* DARWIN_VIDEO_PIC_* */
	uint32_t flags;                 /* DARWIN_VIDEO_FLAG_* */
	uint32_t reserved;
	uint64_t pts;                   /* presentation timestamp echoed by VPU */
};

/* Dequeue one decoded NV12 frame into a caller buffer (DARWIN_VIDEO_IOC_GET_FRAME) */
struct darwin_video_frame_req {
	uint64_t dst_ptr;               /* userland destination buffer (0 to query metadata/EOF) */
	uint32_t dst_cap;               /* capacity of dst_ptr in bytes */
	uint32_t timeout_ms;            /* wait timeout in ms (0 = non-blocking) */
	struct darwin_video_frame_info info;
};

#define DARWIN_VIDEO_IOC_INFO           _IOR('V', 1, struct darwin_video_info)
#define DARWIN_VIDEO_IOC_OPEN           _IOW('V', 2, struct darwin_video_open_req)
#define DARWIN_VIDEO_IOC_DECODE         _IOW('V', 3, struct darwin_video_decode_req)
#define DARWIN_VIDEO_IOC_DRAIN          _IO('V', 4)
#define DARWIN_VIDEO_IOC_GET_FRAME      _IOWR('V', 5, struct darwin_video_frame_req)
#define DARWIN_VIDEO_IOC_CLOSE          _IO('V', 6)

#ifdef KERNEL
struct darwin_video_session;

typedef void (*darwin_video_frame_cb_t)(const uint8_t *nv12, uint32_t nv12_len,
    const struct darwin_video_frame_info *info, void *ctx);

bool darwin_video_is_ready(void);
void darwin_video_get_info(struct darwin_video_info *out);
struct darwin_video_session *darwin_video_session_open(uint32_t codec, uint32_t width, uint32_t height);
int  darwin_video_session_decode(struct darwin_video_session *s, const uint8_t *data, uint32_t len,
    uint64_t pts, uint32_t flags);
int  darwin_video_session_drain(struct darwin_video_session *s);
int  darwin_video_session_pop_frame(struct darwin_video_session *s, uint8_t *dst_nv12, uint32_t dst_cap,
    struct darwin_video_frame_info *info_out, uint32_t timeout_ms);
/*
 * Zero-intermediate-buffer pop: invokes cb(nv12_va, avail_len, info, ctx) WITHOUT holding
 * the session lock (so cb may perform blocking Guest IPC / MiniIOSurface copy), then
 * immediately recycles the VPU output buffer slot back to hardware.
 */
int  darwin_video_session_pop_frame_cb(struct darwin_video_session *s, uint32_t timeout_ms,
    darwin_video_frame_cb_t cb, void *ctx);
void darwin_video_session_abort(struct darwin_video_session *s);
void darwin_video_session_close(struct darwin_video_session *s);

/* Published dynamically by video.c when SM8350 VPU 2.0 is ready (drivers/iokit/BoardVideoParavirt.cpp). */
int  board_video_paravirt_publish(void);
void board_video_paravirt_unpublish(void);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _DARWIN_VIDEO_H */
