// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * AppleVideoToolboxParavirtualizationDriver: clean-room iOS 27.2 VideoToolbox
 * paravirtualization host driver backed by SM8350 VPU 2.0 (drivers/board/video.c)
 * and MiniIOSurface (drivers/iokit/MiniIOSurface.h).
 *
 * When published dynamically by video.c (boot-arg video=1/3), iOS 27.2's stock
 * VideoToolbox.framework automatically discovers this service via
 * VideoToolboxParavirtualizationSupport.framework (zero userland dylib injection,
 * zero PAC vtable spoofing) and routes system-wide H.264 / HEVC 8-bit video
 * decoding (Safari, Photos, AVPlayer, videocodecd, third-party apps) through
 * SM8350 Venus / Iris2 hardware.
 *
 * IOKit transport ABI (verified from iOS 27.2 24B119 VideoToolboxParavirtualizationSupport):
 *   - registerNotificationPort(port, 0, 0): Mach notify port for Host->Guest IOSharedDataQueue
 *   - Selector 0: UpdateBuffersForSize(in[0]=reqG2HSize) -> out[0]=g2hSize, out[1]=g2hVA, out[2]=h2gQueueVA
 *   - Selector 1: RegisterGuestUUID(16-byte struct)
 *   - Selector 2: DeregisterGuestUUID(16-byte struct)
 *   - Selector 3: SendRawMessageToHost(in[0]=msgLen, in[1..5]=IOSurfaceIDs) -> out[0]=OSStatus
 *   - Selector 4: AckHostToGuestQueueDrained()
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODataQueueShared.h>
#include <IOKit/IOSharedDataQueue.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <sys/systm.h>

#include "MiniIOSurface.h"
#include "BoardVideoParavirtWire.h"

/* ---- C bridge to drivers/board/video.c (bsd/dev/board/video.h) -------------------------- */

extern "C" {
void darwin_tl(const char *format, ...) __printflike(1, 2);

#define DARWIN_VIDEO_CODEC_H264         1u
#define DARWIN_VIDEO_CODEC_HEVC         2u
#define DARWIN_VIDEO_CODEC_VP9          3u
#define DARWIN_VIDEO_FLAG_P010          0x1000u
#define VPU_HFI_CODEC_H264              0x0002u
#define VPU_HFI_CODEC_HEVC              0x2000u

struct darwin_video_info {
	uint32_t ready;
	uint32_t dec_codecs;
	uint32_t enc_codecs;
	uint32_t max_sessions;
	char     fw_version[128];
};

struct darwin_video_frame_info {
	uint32_t width;
	uint32_t height;
	uint32_t y_stride;
	uint32_t y_scanlines;
	uint32_t uv_stride;
	uint32_t uv_scanlines;
	uint32_t crop_left;
	uint32_t crop_top;
	uint32_t crop_width;
	uint32_t crop_height;
	uint32_t filled_len;
	uint32_t pic_type;
	uint32_t flags;
	uint32_t reserved;
	uint64_t pts;
};

struct darwin_video_session;
typedef void (*darwin_video_frame_cb_t)(const uint8_t *nv12, uint32_t nv12_len,
    const struct darwin_video_frame_info *info, void *ctx);

bool darwin_video_is_ready(void);
void darwin_video_get_info(struct darwin_video_info *out);
struct darwin_video_session *darwin_video_session_open(uint32_t codec, uint32_t width, uint32_t height);
int  darwin_video_session_decode(struct darwin_video_session *s, const uint8_t *data, uint32_t len,
    uint64_t pts, uint32_t flags);
int  darwin_video_session_drain(struct darwin_video_session *s);
int  darwin_video_session_pop_frame_cb(struct darwin_video_session *s, uint32_t timeout_ms,
    darwin_video_frame_cb_t cb, void *ctx);
void darwin_video_session_abort(struct darwin_video_session *s);
void darwin_video_session_close(struct darwin_video_session *s);

int  board_video_paravirt_publish(void);
void board_video_paravirt_unpublish(void);
}

#define vtpv_log(...) darwin_tl(__VA_ARGS__)

/* ---- Constants & limits ----------------------------------------------------------------- */

#define VTPV_H2G_QUEUE_BYTES            (256u * 1024u)
#define VTPV_G2H_MIN_BYTES              (16u * 1024u)
#define VTPV_G2H_MAX_BYTES              (16u * 1024u * 1024u)
#define VTPV_MAX_SESSIONS_PER_CLIENT    8u
#define VTPV_MAX_PENDING_RPCS           16u
#define VTPV_MAX_INFLIGHT_FRAMES        64u
#define VTPV_RPC_TIMEOUT_MS             5000u
#define VTPV_RPC_KICK_INTERVAL_MS       250u
#define VTPV_DRAIN_WAIT_MS              700u
#define VTPV_DFIN_SETTLE_MS             40u
#define VTPV_GOP_CACHE_MAX_AUS          64u
#define VTPV_GOP_CACHE_MAX_BYTES        (1536u * 1024u)
#define VTPV_PRIME_PTS                  0x7fffffffffffffffULL
#define VTPV_MIN_HW_DIM                 128u
#define VTPV_MAX_HW_WIDTH               4096u
#define VTPV_MAX_HW_HEIGHT              2176u

static inline void
vtpv_cache_clean_range(const void *addr, size_t bytes)
{
	uintptr_t start = (uintptr_t)addr & ~(uintptr_t)63u;
	uintptr_t end = (uintptr_t)addr + bytes;
	for (uintptr_t p = start; p < end; p += 64u) {
		__asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint8_t
vtpv_clamp_u8(int32_t v)
{
	if (v < 0) return 0;
	if (v > 255) return 255;
	return (uint8_t)v;
}

/*
 * Copy VPU 2.0 decoded linear NV12 (8-bit) or P010 (10-bit MSB-aligned) frame into a
 * MiniIOSurface ('420v'/'420f', 'x420'/'xf20', or fallback 'BGRA'), respecting exact crop
 * coordinates, plane offsets, and bytesPerRow strides, then flush CPU cache and advance
 * shared()->seed so CoreAnimation / ArcturusEngine immediately sees the new frame.
 */
static bool
vtpv_copy_nv12_to_surface(MiniIOSurface *surf, const uint8_t *nv12, uint32_t nv12_len,
    const struct darwin_video_frame_info *fi)
{
	if (surf == NULL || nv12 == NULL || fi == NULL || surf->kpixels == NULL) {
		return false;
	}

	uint32_t src_w = fi->crop_width ? fi->crop_width : fi->width;
	uint32_t src_h = fi->crop_height ? fi->crop_height : fi->height;
	uint32_t y_plane_bytes = fi->y_stride * fi->y_scanlines;
	if (src_w == 0 || src_h == 0 || y_plane_bytes > nv12_len) {
		return false;
	}

	bool is_p010 = (fi->flags & DARWIN_VIDEO_FLAG_P010) != 0;
	uint32_t fmt = surf->info.pixelFormat;

	if (is_p010) {
		const uint8_t *src_y = nv12 + fi->crop_top * fi->y_stride + fi->crop_left * 2u;
		const uint8_t *src_uv = nv12 + y_plane_bytes + (fi->crop_top / 2u) * fi->uv_stride + (fi->crop_left & ~1u) * 2u;

		if ((fmt == VTPV_PIXFMT_X420 || fmt == VTPV_PIXFMT_XF20) && surf->info.planeCount >= 2u) {
			uint32_t dst_y_off = surf->planes[0].offset;
			uint32_t dst_y_bpr = surf->planes[0].bytesPerRow;
			uint32_t dst_uv_off = surf->planes[1].offset;
			uint32_t dst_uv_bpr = surf->planes[1].bytesPerRow;

			uint32_t copy_w = src_w < surf->planes[0].width ? src_w : surf->planes[0].width;
			uint32_t copy_h = src_h < surf->planes[0].height ? src_h : surf->planes[0].height;
			uint32_t copy_y_bytes = copy_w * 2u;
			if (copy_y_bytes > dst_y_bpr) copy_y_bytes = dst_y_bpr;
			uint32_t copy_uv_h = copy_h / 2u;
			uint32_t copy_uv_bytes = ((copy_w + 1u) & ~1u) * 2u;
			if (copy_uv_bytes > dst_uv_bpr) copy_uv_bytes = dst_uv_bpr;

			if (!surf->holds(dst_y_off, (uint64_t)copy_h * dst_y_bpr) ||
			    !surf->holds(dst_uv_off, (uint64_t)copy_uv_h * dst_uv_bpr)) {
				return false;
			}
			if ((uint64_t)(fi->crop_top + copy_h) * fi->y_stride > y_plane_bytes ||
			    y_plane_bytes + (uint64_t)(fi->crop_top / 2u + copy_uv_h) * fi->uv_stride > nv12_len) {
				return false;
			}

			uint8_t *dst_y = surf->pixels() + dst_y_off;
			uint8_t *dst_uv = surf->pixels() + dst_uv_off;
			if (fi->crop_left == 0 && dst_y_bpr == fi->y_stride && copy_y_bytes == dst_y_bpr) {
				memcpy(dst_y, src_y, (size_t)copy_h * dst_y_bpr);
			} else {
				for (uint32_t r = 0; r < copy_h; r++) {
					memcpy(dst_y + (size_t)r * dst_y_bpr, src_y + (size_t)r * fi->y_stride, copy_y_bytes);
				}
			}
			if (fi->crop_left == 0 && dst_uv_bpr == fi->uv_stride && copy_uv_bytes == dst_uv_bpr) {
				memcpy(dst_uv, src_uv, (size_t)copy_uv_h * dst_uv_bpr);
			} else {
				for (uint32_t r = 0; r < copy_uv_h; r++) {
					memcpy(dst_uv + (size_t)r * dst_uv_bpr, src_uv + (size_t)r * fi->uv_stride, copy_uv_bytes);
				}
			}
			vtpv_cache_clean_range(surf->pixels(), surf->info.allocSize - surf->info.offset);
			surf->gpuWrittenSeed = 0;
			surf->shared()->seed++;
			return true;
		}

		/* Graceful 10-bit P010 -> 8-bit NV12 ('420v'/'420f') MSB conversion when caller insists on 8-bit surface */
		if ((fmt == VTPV_PIXFMT_420V || fmt == VTPV_PIXFMT_420F) && surf->info.planeCount >= 2u) {
			uint32_t dst_y_off = surf->planes[0].offset;
			uint32_t dst_y_bpr = surf->planes[0].bytesPerRow;
			uint32_t dst_uv_off = surf->planes[1].offset;
			uint32_t dst_uv_bpr = surf->planes[1].bytesPerRow;

			uint32_t copy_w = src_w < surf->planes[0].width ? src_w : surf->planes[0].width;
			uint32_t copy_h = src_h < surf->planes[0].height ? src_h : surf->planes[0].height;
			if (copy_w > dst_y_bpr) copy_w = dst_y_bpr;
			uint32_t copy_uv_h = copy_h / 2u;
			uint32_t copy_uv_w = (copy_w + 1u) & ~1u;
			if (copy_uv_w > dst_uv_bpr) copy_uv_w = dst_uv_bpr;

			if (!surf->holds(dst_y_off, (uint64_t)copy_h * dst_y_bpr) ||
			    !surf->holds(dst_uv_off, (uint64_t)copy_uv_h * dst_uv_bpr) ||
			    (uint64_t)(fi->crop_top + copy_h) * fi->y_stride > y_plane_bytes ||
			    y_plane_bytes + (uint64_t)(fi->crop_top / 2u + copy_uv_h) * fi->uv_stride > nv12_len) {
				return false;
			}
			uint8_t *dst_y = surf->pixels() + dst_y_off;
			uint8_t *dst_uv = surf->pixels() + dst_uv_off;
			for (uint32_t r = 0; r < copy_h; r++) {
				const uint16_t *sy = (const uint16_t *)(src_y + (size_t)r * fi->y_stride);
				uint8_t *dy = dst_y + (size_t)r * dst_y_bpr;
				for (uint32_t x = 0; x < copy_w; x++) {
					dy[x] = (uint8_t)(sy[x] >> 8);
				}
			}
			for (uint32_t r = 0; r < copy_uv_h; r++) {
				const uint16_t *sc = (const uint16_t *)(src_uv + (size_t)r * fi->uv_stride);
				uint8_t *dc = dst_uv + (size_t)r * dst_uv_bpr;
				for (uint32_t x = 0; x < copy_uv_w; x++) {
					dc[x] = (uint8_t)(sc[x] >> 8);
				}
			}
			vtpv_cache_clean_range(surf->pixels(), surf->info.allocSize - surf->info.offset);
			surf->gpuWrittenSeed = 0;
			surf->shared()->seed++;
			return true;
		}
		return false;
	}

	const uint8_t *src_y = nv12 + fi->crop_top * fi->y_stride + fi->crop_left;
	const uint8_t *src_uv = nv12 + y_plane_bytes + (fi->crop_top / 2u) * fi->uv_stride + (fi->crop_left & ~1u);

	if ((fmt == VTPV_PIXFMT_420V || fmt == VTPV_PIXFMT_420F) && surf->info.planeCount >= 2u) {
		uint32_t dst_y_off = surf->planes[0].offset;
		uint32_t dst_y_bpr = surf->planes[0].bytesPerRow;
		uint32_t dst_uv_off = surf->planes[1].offset;
		uint32_t dst_uv_bpr = surf->planes[1].bytesPerRow;

		uint32_t copy_w = src_w < surf->planes[0].width ? src_w : surf->planes[0].width;
		uint32_t copy_h = src_h < surf->planes[0].height ? src_h : surf->planes[0].height;
		if (copy_w > dst_y_bpr) copy_w = dst_y_bpr;
		uint32_t copy_uv_h = copy_h / 2u;
		uint32_t copy_uv_w = (copy_w + 1u) & ~1u;
		if (copy_uv_w > dst_uv_bpr) copy_uv_w = dst_uv_bpr;

		if (!surf->holds(dst_y_off, (uint64_t)copy_h * dst_y_bpr) ||
		    !surf->holds(dst_uv_off, (uint64_t)copy_uv_h * dst_uv_bpr)) {
			return false;
		}
		if ((uint64_t)(fi->crop_top + copy_h) * fi->y_stride > y_plane_bytes ||
		    y_plane_bytes + (uint64_t)(fi->crop_top / 2u + copy_uv_h) * fi->uv_stride > nv12_len) {
			return false;
		}

		uint8_t *dst_y = surf->pixels() + dst_y_off;
		uint8_t *dst_uv = surf->pixels() + dst_uv_off;

		if (fi->crop_left == 0 && dst_y_bpr == fi->y_stride && copy_w == dst_y_bpr) {
			memcpy(dst_y, src_y, (size_t)copy_h * dst_y_bpr);
		} else {
			for (uint32_t r = 0; r < copy_h; r++) {
				memcpy(dst_y + (size_t)r * dst_y_bpr, src_y + (size_t)r * fi->y_stride, copy_w);
			}
		}

		if (fi->crop_left == 0 && dst_uv_bpr == fi->uv_stride && copy_uv_w == dst_uv_bpr) {
			memcpy(dst_uv, src_uv, (size_t)copy_uv_h * dst_uv_bpr);
		} else {
			for (uint32_t r = 0; r < copy_uv_h; r++) {
				memcpy(dst_uv + (size_t)r * dst_uv_bpr, src_uv + (size_t)r * fi->uv_stride, copy_uv_w);
			}
		}

		vtpv_cache_clean_range(surf->pixels(), surf->info.allocSize - surf->info.offset);
		surf->gpuWrittenSeed = 0;
		surf->shared()->seed++;
		return true;
	}

	if (fmt == VTPV_4CC('B','G','R','A')) {
		uint32_t dst_bpr = surf->info.bytesPerRow;
		uint32_t copy_w = src_w < surf->info.width ? src_w : surf->info.width;
		uint32_t copy_h = src_h < surf->info.height ? src_h : surf->info.height;
		if (!surf->holds(0, (uint64_t)copy_h * dst_bpr) || copy_w * 4u > dst_bpr) {
			return false;
		}
		if ((uint64_t)(fi->crop_top + copy_h) * fi->y_stride > y_plane_bytes ||
		    y_plane_bytes + (uint64_t)(fi->crop_top / 2u + copy_h / 2u) * fi->uv_stride > nv12_len) {
			return false;
		}
		uint8_t *dst = surf->pixels();
		for (uint32_t y = 0; y < copy_h; y++) {
			const uint8_t *yr = src_y + (size_t)y * fi->y_stride;
			const uint8_t *uvr = src_uv + (size_t)(y / 2u) * fi->uv_stride;
			uint8_t *dr = dst + (size_t)y * dst_bpr;
			for (uint32_t x = 0; x < copy_w; x++) {
				int32_t c = (int32_t)yr[x] - 16;
				int32_t d = (int32_t)uvr[x & ~1u] - 128;
				int32_t e = (int32_t)uvr[(x & ~1u) + 1u] - 128;
				int32_t yv = 298 * (c < 0 ? 0 : c);
				dr[x * 4u + 0u] = vtpv_clamp_u8((yv + 516 * d + 128) >> 8);
				dr[x * 4u + 1u] = vtpv_clamp_u8((yv - 100 * d - 208 * e + 128) >> 8);
				dr[x * 4u + 2u] = vtpv_clamp_u8((yv + 409 * e + 128) >> 8);
				dr[x * 4u + 3u] = 255u;
			}
		}
		vtpv_cache_clean_range(surf->pixels(), surf->info.allocSize - surf->info.offset);
		surf->gpuWrittenSeed = 0;
		surf->shared()->seed++;
		return true;
	}

	return false;
}

/* ---- Overflow queue node & RPC waiter structs ------------------------------------------- */

struct vtpv_queued_msg {
	struct vtpv_queued_msg *next;
	uint32_t                len;
	uint8_t                *data;
};

struct vtpv_rpc_waiter {
	bool      in_use;
	bool      done;
	bool      canceled;
	uint8_t   session_uuid[16];
	uint64_t  reply_id;
	uint8_t  *reply_data;
	uint32_t  reply_len;
	uint32_t  surface_ids[5];
};

struct vtpv_inflight_frame {
	bool    active;
	bool    do_not_output;
	int64_t frame_ref;
};

class AppleVideoToolboxParavirtualizationUserClient;

/* One VideoToolbox paravirtualized decoder session (keyed by 16-byte guest UUID). */
struct vtpv_decoder_session {
	AppleVideoToolboxParavirtualizationUserClient *owner;
	IOLock                 *lock;
	uint8_t                 uuid[16];
	uint32_t                codec_4cc;      /* 'avc1' or 'hvc1' */
	uint32_t                vpu_codec;      /* DARWIN_VIDEO_CODEC_* */
	int32_t                 width;
	int32_t                 height;
	bool                    full_range;
	bool                    is_10bit;
	bool                    real_time;
	bool                    max_power_eff;
	bool                    started;
	bool                    stopping;

	/* Cached Annex-B parameter sets (VPS/SPS/PPS) from avcC / hvcC */
	uint8_t                 nal_len_size;
	uint8_t                 param_prefix[4096];
	uint32_t                param_prefix_len;
	bool                    need_prefix;

	/* Reusable Annex-B conversion scratch buffer */
	uint8_t                *annexb_buf;
	uint32_t                annexb_cap;

	/*
	 * Per-GOP Annex-B reference-frame cache (AUs since the most recent IDR/IRAP).
	 * Real-world AVPlayer frequently calls FinishDelayedFrames ('dfin') right after
	 * preroll Frame 1 (IDR) and then feeds Frame 2..N (P/B-frames) of the same GOP.
	 * If draining via EOS had to close VPU 2.0, replaying this cache with
	 * VTPV_PRIME_PTS reconstructs the exact DPB before decoding subsequent P/B frames.
	 */
	uint8_t                *gop_buf;
	uint32_t                gop_cap;
	uint32_t                gop_used;
	uint32_t                gop_off[VTPV_GOP_CACHE_MAX_AUS];
	uint32_t                gop_len[VTPV_GOP_CACHE_MAX_AUS];
	uint32_t                gop_count;
	bool                    gop_overflow;

	/* Multi-fragment 'dfrm' accumulation state (for >2 MiB frames) */
	uint8_t                *frag_first_msg;
	uint32_t                frag_first_len;
	uint8_t                *frag_sbuf;
	uint32_t                frag_sbuf_len;
	uint32_t                frag_sbuf_cap;

	/* Underlying SM8350 VPU 2.0 session + emitter thread */
	struct darwin_video_session *vpu;
	bool                    emit_running;
	bool                    emit_exited;

	/* Serialized G2H request queue + worker thread for this session */
	struct vtpv_queued_msg *work_head;
	struct vtpv_queued_msg *work_tail;
	bool                    work_running;
	bool                    work_exited;

	/* In-flight frame tracking (for do_not_output, sync decode, and orphan cleanup on drain) */
	struct vtpv_inflight_frame inflight[VTPV_MAX_INFLIGHT_FRAMES];
	uint32_t                inflight_count;
	uint64_t                vpu_frames_fed; /* frames fed to current s->vpu instance */
	uint64_t                frames_decoded;
	uint64_t                frames_emitted;
};

/*
 * Thin IOSharedDataQueue subclass exposing hasPendingData() / kickIfPending().
 *
 * iOS 27.2's VideoToolboxParavirtualizationSupport dequeue loop aborts early if any
 * delivered message returns a non-zero status (for example, a stale reply after a
 * 1.1 s guest timeout causes ReplyClerkDeliverReply to return an error), then calls
 * Selector 4 (AckHostToGuestQueueDrained) while unread entries still sit in the ring
 * (head != tail). Because XNU's IOSharedDataQueue::enqueue() only sends a Mach wakeup
 * notification on empty->non-empty transitions (tail == head), leaving head != tail
 * without re-kicking would permanently wedge H2G delivery for the entire process.
 */
class VTPVDataQueue : public IOSharedDataQueue
{
	OSDeclareDefaultStructors(VTPVDataQueue);

public:
	static VTPVDataQueue *withCapacity(UInt32 size);
	bool hasPendingData(void) const;
	void kickIfPending(void);
};

OSDefineMetaClassAndStructors(VTPVDataQueue, IOSharedDataQueue);

VTPVDataQueue *
VTPVDataQueue::withCapacity(UInt32 size)
{
	VTPVDataQueue *dq = OSTypeAlloc(VTPVDataQueue);
	if (dq != NULL && !dq->initWithCapacity(size)) {
		dq->release();
		return NULL;
	}
	return dq;
}

bool
VTPVDataQueue::hasPendingData(void) const
{
	if (dataQueue == NULL) {
		return false;
	}
	UInt32 tail = __c11_atomic_load((_Atomic UInt32 *)&dataQueue->tail, __ATOMIC_RELAXED);
	__c11_atomic_thread_fence(__ATOMIC_SEQ_CST);
	UInt32 head = __c11_atomic_load((_Atomic UInt32 *)&dataQueue->head, __ATOMIC_ACQUIRE);
	return head != tail;
}

void
VTPVDataQueue::kickIfPending(void)
{
	if (hasPendingData()) {
		sendDataAvailableNotification();
	}
}

/* ---- IOService & IOUserClient declarations ---------------------------------------------- */

class AppleVideoToolboxParavirtualizationDriver : public IOService
{
	OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient);

public:
	task_t                     fTask;
	char                       fProcName[33];
	int                        fPid;
	volatile bool              fStopping;

	IOLock                    *fBufLock;
	IOBufferMemoryDescriptor  *fG2HMem;
	IOMemoryMap               *fG2HMap;
	uint32_t                   fG2HSize;

	IOLock                    *fQueueLock;
	VTPVDataQueue             *fH2GQueue;
	IOMemoryDescriptor        *fH2GMemDesc;
	IOMemoryMap               *fH2GMap;
	mach_port_t                fNotifyPort;
	struct vtpv_queued_msg    *fOverflowHead;
	struct vtpv_queued_msg    *fOverflowTail;

	IOLock                    *fReplyLock;
	uint64_t                   fNextReplyId;
	struct vtpv_rpc_waiter     fWaiters[VTPV_MAX_PENDING_RPCS];

	IOLock                    *fSessLock;
	struct vtpv_decoder_session *fSessions[VTPV_MAX_SESSIONS_PER_CLIENT];

	virtual bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
	    OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

	/* Transport helpers used by session worker & emitter threads */
	bool sendH2G(const uint8_t *data, uint32_t len);
	void flushOverflowLocked(void);
	void kickH2GIfPending(void);
	void cancelSessionWaiters(const uint8_t uuid[16]);
	bool sendH2GAndWaitReply(const uint8_t session_uuid[16], const uint8_t *req_data,
	    uint32_t req_len, uint64_t reply_id, uint8_t **reply_out, uint32_t *reply_len_out,
	    uint32_t surface_ids_out[5]);
	uint64_t allocReplyId(void);

	/* Selector & message handlers */
	IOReturn handleUpdateBuffers(uint64_t req_size, uint64_t out[3]);
	IOReturn handleSendRawMessage(uint32_t msg_len, const uint32_t surface_ids[5], int32_t *status_out);
	void     handleG2HReply(const struct vtpv_hdr *hdr, const uint8_t *msg, uint32_t len,
	    const uint32_t surface_ids[5]);
	void     handleTopLevelDecs(const struct vtpv_hdr *hdr);
	void     handleTopLevelEmptyList(const struct vtpv_hdr *hdr, uint32_t list_param);
	void     handleCreateDecoder(const struct vtpv_hdr *hdr, const uint8_t *msg, uint32_t len);
	void     destroySessionByUUID(const uint8_t uuid[16]);
	void     destroyAllSessions(void);
	struct vtpv_decoder_session *findSessionLocked(const uint8_t uuid[16]);
};

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService);
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient);

/* ---- Session helper methods (worker + emitter threads) ---------------------------------- */

static void
vtpv_sess_send_err_reply(AppleVideoToolboxParavirtualizationUserClient *uc,
    const struct vtpv_hdr *req, int32_t err)
{
	uint8_t reply[128];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, reply, sizeof(reply), req->msg_type, VTPV_FLAG_H2G_REPLY,
	    req->guest_uuid, req->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, err);
	if (!mb.overflow) {
		uc->sendH2G(reply, (uint32_t)mb.len);
	}
}

static bool
vtpv_sess_record_inflight(struct vtpv_decoder_session *s, int64_t frame_ref, bool do_not_output)
{
	bool ok = false;
	IOLockLock(s->lock);
	for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
		if (!s->inflight[i].active) {
			s->inflight[i].active = true;
			s->inflight[i].do_not_output = do_not_output;
			s->inflight[i].frame_ref = frame_ref;
			s->inflight_count++;
			ok = true;
			break;
		}
	}
	IOLockUnlock(s->lock);
	return ok;
}

static bool
vtpv_sess_peek_inflight(struct vtpv_decoder_session *s, int64_t frame_ref, bool *do_not_output_out)
{
	bool found = false;
	IOLockLock(s->lock);
	for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
		if (s->inflight[i].active && s->inflight[i].frame_ref == frame_ref) {
			if (do_not_output_out != NULL) {
				*do_not_output_out = s->inflight[i].do_not_output;
			}
			found = true;
			break;
		}
	}
	IOLockUnlock(s->lock);
	return found;
}

static bool
vtpv_sess_take_inflight(struct vtpv_decoder_session *s, int64_t frame_ref, bool *do_not_output_out)
{
	bool found = false;
	IOLockLock(s->lock);
	for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
		if (s->inflight[i].active && s->inflight[i].frame_ref == frame_ref) {
			if (do_not_output_out != NULL) {
				*do_not_output_out = s->inflight[i].do_not_output;
			}
			s->inflight[i].active = false;
			if (s->inflight_count > 0) s->inflight_count--;
			found = true;
			break;
		}
	}
	IOLockUnlock(s->lock);
	return found;
}

/* Mark frame fully delivered to Guest (after 'Demt' returns) and wake waiters ('dfin'/sync 'dfrm'). */
static void
vtpv_sess_finish_inflight(struct vtpv_decoder_session *s, int64_t frame_ref)
{
	IOLockLock(s->lock);
	for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
		if (s->inflight[i].active && s->inflight[i].frame_ref == frame_ref) {
			s->inflight[i].active = false;
			if (s->inflight_count > 0) s->inflight_count--;
			break;
		}
	}
	s->frames_emitted++;
	thread_wakeup((event_t)&s->frames_emitted);
	IOLockUnlock(s->lock);
}

static void
vtpv_sess_gop_reset(struct vtpv_decoder_session *s)
{
	s->gop_used = 0;
	s->gop_count = 0;
	s->gop_overflow = false;
}

static void
vtpv_sess_gop_free(struct vtpv_decoder_session *s)
{
	vtpv_sess_gop_reset(s);
	if (s->gop_buf != NULL) {
		kfree_data(s->gop_buf, s->gop_cap);
		s->gop_buf = NULL;
		s->gop_cap = 0;
	}
}

static void
vtpv_sess_gop_record(struct vtpv_decoder_session *s, const uint8_t *au, uint32_t au_len, bool is_key)
{
	if (is_key) {
		vtpv_sess_gop_reset(s);
	} else if (s->gop_overflow || s->gop_count == 0) {
		return;
	}
	if (au == NULL || au_len == 0 ||
	    s->gop_count >= VTPV_GOP_CACHE_MAX_AUS ||
	    s->gop_used + au_len > VTPV_GOP_CACHE_MAX_BYTES) {
		s->gop_overflow = true;
		return;
	}
	uint32_t need = s->gop_used + au_len;
	if (need > s->gop_cap) {
		uint32_t new_cap = (need + 65535u) & ~65535u;
		if (new_cap > VTPV_GOP_CACHE_MAX_BYTES) {
			new_cap = VTPV_GOP_CACHE_MAX_BYTES;
		}
		uint8_t *nb = (uint8_t *)kalloc_data(new_cap, Z_WAITOK);
		if (nb == NULL) {
			s->gop_overflow = true;
			return;
		}
		if (s->gop_buf != NULL) {
			if (s->gop_used > 0) {
				memcpy(nb, s->gop_buf, s->gop_used);
			}
			kfree_data(s->gop_buf, s->gop_cap);
		}
		s->gop_buf = nb;
		s->gop_cap = new_cap;
	}
	memcpy(s->gop_buf + s->gop_used, au, au_len);
	s->gop_off[s->gop_count] = s->gop_used;
	s->gop_len[s->gop_count] = au_len;
	s->gop_used += au_len;
	s->gop_count++;
}

/* Caller MUST hold s->lock. */
static bool
vtpv_sess_is_frame_still_inflight_locked(struct vtpv_decoder_session *s, int64_t frame_ref)
{
	for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
		if (s->inflight[i].active && s->inflight[i].frame_ref == frame_ref) {
			return true;
		}
	}
	return false;
}

/* Host -> Guest 'Demt' (EmitDecodedFrame) */
static void
vtpv_sess_emit_to_guest(struct vtpv_decoder_session *s, int64_t frame_ref,
    int32_t status, uint32_t info_flags, const uint8_t *buf_uuid)
{
	AppleVideoToolboxParavirtualizationUserClient *uc = s->owner;
	if (uc == NULL || uc->fStopping || s->stopping) {
		return;
	}
	uint8_t req[256];
	struct vtpv_msg_builder mb;
	uint64_t rid = uc->allocReplyId();

	vtpv_msg_begin(&mb, req, sizeof(req), VTPV_MSG_DEMT, VTPV_FLAG_H2G_REQ, s->uuid, rid);
	vtpv_msg_add_s64(&mb, VTPV_PARAM_FRM, frame_ref);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, status);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, info_flags);
	if (buf_uuid != NULL) {
		vtpv_msg_add_uuid(&mb, VTPV_PARAM_UUI, buf_uuid);
	}
	if (mb.overflow) {
		return;
	}
	uint8_t *rep = NULL;
	uint32_t rep_len = 0;
	uint32_t sids[5] = { 0 };
	if (uc->sendH2GAndWaitReply(s->uuid, req, (uint32_t)mb.len, rid, &rep, &rep_len, sids)) {
		if (rep != NULL) {
			kfree_data(rep, rep_len);
		}
	}
}

/* Callback invoked by darwin_video_session_pop_frame_cb (with NO VPU lock held!). */
static void
vtpv_on_vpu_frame(const uint8_t *nv12, uint32_t nv12_len,
    const struct darwin_video_frame_info *fi, void *ctx)
{
	struct vtpv_decoder_session *s = (struct vtpv_decoder_session *)ctx;
	AppleVideoToolboxParavirtualizationUserClient *uc = s->owner;

	/* Silently discard internal DPB re-prime reference frames (already emitted prior to drain). */
	if (fi->pts == VTPV_PRIME_PTS) {
		return;
	}

	int64_t frame_ref = (int64_t)fi->pts;
	bool do_not_output = false;

	(void)vtpv_sess_peek_inflight(s, frame_ref, &do_not_output);

	if (uc == NULL || uc->fStopping || s->stopping) {
		(void)vtpv_sess_take_inflight(s, frame_ref, NULL);
		return;
	}

	if (do_not_output) {
		vtpv_sess_emit_to_guest(s, frame_ref, VTPV_ERR_NONE, VTPV_DECODE_INFO_FRAME_DROPPED, NULL);
		vtpv_sess_finish_inflight(s, frame_ref);
		return;
	}

	/* 1. Ask Guest to allocate an IOSurface-backed CVPixelBuffer via 'Dbuf' (flags=2) */
	uint8_t req[128];
	struct vtpv_msg_builder mb;
	uint64_t rid = uc->allocReplyId();
	vtpv_msg_begin(&mb, req, sizeof(req), VTPV_MSG_DBUF, VTPV_FLAG_H2G_REQ, s->uuid, rid);
	vtpv_msg_add_s64(&mb, VTPV_PARAM_FRM, frame_ref);

	uint8_t *rep = NULL;
	uint32_t rep_len = 0;
	uint32_t sids[5] = { 0 };
	int32_t dbuf_err = VTPV_ERR_DECODER_MALFUNCTION;
	uint8_t buf_uuid[16];
	bool have_uuid = false;

	if (!mb.overflow && uc->sendH2GAndWaitReply(s->uuid, req, (uint32_t)mb.len, rid, &rep, &rep_len, sids)) {
		if (rep != NULL) {
			(void)vtpv_get_s32(rep, rep_len, VTPV_PARAM_ERR, &dbuf_err);
			have_uuid = vtpv_get_uuid(rep, rep_len, VTPV_PARAM_UUI, buf_uuid);
			kfree_data(rep, rep_len);
		}
	}

	if (dbuf_err != 0 || !have_uuid || sids[0] == 0) {
		vtpv_log("vtpv: Dbuf failed (err=%d have_uui=%d sid=%u) for frame %lld\n",
		    dbuf_err, have_uuid, sids[0], frame_ref);
		vtpv_sess_emit_to_guest(s, frame_ref, dbuf_err ? dbuf_err : VTPV_ERR_DECODER_MALFUNCTION, 0u, NULL);
		vtpv_sess_finish_inflight(s, frame_ref);
		return;
	}

	/* 2. Copy linear NV12 planes directly into MiniIOSurface (zero intermediate buffer!) */
	MiniIOSurface *surf = MiniIOSurfaceCopy(sids[0]);
	bool copied = false;
	if (surf != NULL) {
		copied = vtpv_copy_nv12_to_surface(surf, nv12, nv12_len, fi);
		MiniIOSurfaceDrop(surf);
	} else {
		vtpv_log("vtpv: MiniIOSurfaceCopy(sid=%u) returned NULL\n", sids[0]);
	}

	/* 3. Emit decoded frame back to VideoToolbox via 'Demt' */
	vtpv_sess_emit_to_guest(s, frame_ref,
	    copied ? VTPV_ERR_NONE : VTPV_ERR_DECODER_MALFUNCTION, 0u, copied ? buf_uuid : NULL);

	vtpv_sess_finish_inflight(s, frame_ref);
}

static void
vtpv_emit_thread_fn(void *arg, wait_result_t __unused wr)
{
	struct vtpv_decoder_session *s = (struct vtpv_decoder_session *)arg;
	thread_set_thread_name(current_thread(), "darwin-vtpv-emit");

	for (;;) {
		IOLockLock(s->lock);
		struct darwin_video_session *vpu = s->vpu;
		bool stop = s->stopping || (s->owner == NULL) || s->owner->fStopping;
		IOLockUnlock(s->lock);

		if (stop || vpu == NULL) {
			break;
		}
		int rc = darwin_video_session_pop_frame_cb(vpu, 200u, vtpv_on_vpu_frame, s);
		if (rc == 0 || (rc < 0 && rc != -ETIMEDOUT)) {
			break;
		}
	}

	IOLockLock(s->lock);
	s->emit_running = false;
	s->emit_exited = true;
	thread_wakeup((event_t)&s->emit_exited);
	thread_wakeup((event_t)&s->frames_emitted);
	IOLockUnlock(s->lock);
}

static bool
vtpv_sess_start_vpu(struct vtpv_decoder_session *s)
{
	if (s->vpu != NULL) {
		return true;
	}
	if (!darwin_video_is_ready()) {
		return false;
	}
	struct darwin_video_session *vpu = darwin_video_session_open(s->vpu_codec,
	    (uint32_t)s->width, (uint32_t)s->height);
	if (vpu == NULL) {
		return false;
	}

	IOLockLock(s->lock);
	s->vpu = vpu;
	s->vpu_frames_fed = 0;
	s->emit_running = true;
	s->emit_exited = false;
	s->need_prefix = true;
	IOLockUnlock(s->lock);

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(vtpv_emit_thread_fn, s, &th) != KERN_SUCCESS) {
		IOLockLock(s->lock);
		s->vpu = NULL;
		s->emit_running = false;
		s->emit_exited = true;
		IOLockUnlock(s->lock);
		darwin_video_session_close(vpu);
		return false;
	}
	thread_deallocate(th);
	return true;
}

static void
vtpv_sess_stop_vpu(struct vtpv_decoder_session *s, bool drain_first)
{
	IOLockLock(s->lock);
	struct darwin_video_session *vpu = s->vpu;
	IOLockUnlock(s->lock);

	if (vpu == NULL) {
		return;
	}

	if (drain_first && !s->stopping && s->owner != NULL && !s->owner->fStopping) {
		(void)darwin_video_session_drain(vpu);
		/*
		 * Wait up to VTPV_DRAIN_WAIT_MS (700 ms) for emitter thread to drain remaining
		 * reordered frames to EOS. Keep well under Apple's 1.1 s DefaultReplyTimeout on
		 * 'dfin' so a stalled drain never produces a stale late reply.
		 */
		uint64_t deadline;
		clock_interval_to_deadline(VTPV_DRAIN_WAIT_MS, NSEC_PER_MSEC, &deadline);
		IOLockLock(s->lock);
		while (s->emit_running && !s->emit_exited && !s->stopping &&
		    (s->owner == NULL || !s->owner->fStopping)) {
			if (mach_absolute_time() >= deadline) {
				break;
			}
			IOLockSleepDeadline(s->lock, &s->emit_exited, deadline, THREAD_UNINT);
		}
		IOLockUnlock(s->lock);
	}

	/* Ensure emitter thread exits cleanly BEFORE closing VPU session. */
	if (!drain_first && s->owner != NULL) {
		s->owner->cancelSessionWaiters(s->uuid);
	}
	darwin_video_session_abort(vpu);
	IOLockLock(s->lock);
	while (s->emit_running && !s->emit_exited) {
		uint64_t nap;
		clock_interval_to_deadline(50u, NSEC_PER_MSEC, &nap);
		IOLockSleepDeadline(s->lock, &s->emit_exited, nap, THREAD_UNINT);
	}
	s->vpu = NULL;
	s->vpu_frames_fed = 0;
	IOLockUnlock(s->lock);

	darwin_video_session_close(vpu);

	/* Release any orphaned in-flight frame refs cleanly on drain so VideoToolbox never hangs. */
	if (drain_first && !s->stopping && s->owner != NULL && !s->owner->fStopping) {
		int64_t orphans[VTPV_MAX_INFLIGHT_FRAMES];
		uint32_t n_orphans = 0;
		IOLockLock(s->lock);
		for (uint32_t i = 0; i < VTPV_MAX_INFLIGHT_FRAMES; i++) {
			if (s->inflight[i].active) {
				orphans[n_orphans++] = s->inflight[i].frame_ref;
				s->inflight[i].active = false;
			}
		}
		s->inflight_count = 0;
		IOLockUnlock(s->lock);

		for (uint32_t i = 0; i < n_orphans; i++) {
			vtpv_sess_emit_to_guest(s, orphans[i], VTPV_ERR_NONE,
			    VTPV_DECODE_INFO_FRAME_DROPPED, NULL);
		}
	}
}

static bool
vtpv_sess_apply_fdsc(struct vtpv_decoder_session *s, const struct vtpv_fdsc_info *fi)
{
	if (fi->codec_type != s->codec_4cc) {
		return false;
	}
	if (fi->width < (int32_t)VTPV_MIN_HW_DIM || fi->height < (int32_t)VTPV_MIN_HW_DIM ||
	    fi->width > (int32_t)VTPV_MAX_HW_WIDTH || fi->height > (int32_t)VTPV_MAX_HW_HEIGHT) {
		return false;
	}
	if (fi->codec_type == VTPV_CODEC_AVC1 && fi->bits_per_comp > 8) {
		return false;
	}
	if (fi->codec_type == VTPV_CODEC_HVC1 && fi->bits_per_comp > 10) {
		return false;
	}

	uint8_t nls = 4u;
	bool is_10bit = false;
	bool unsup = false;
	size_t plen = 0;

	if (fi->codec_type == VTPV_CODEC_AVC1) {
		if (fi->avcc == NULL || fi->avcc_len < 7u) return false;
		plen = vtpv_avcc_to_annexb(fi->avcc, fi->avcc_len, s->param_prefix,
		    sizeof(s->param_prefix), &nls, &unsup);
	} else if (fi->codec_type == VTPV_CODEC_HVC1) {
		if (fi->hvcc == NULL || fi->hvcc_len < 23u) return false;
		plen = vtpv_hvcc_to_annexb(fi->hvcc, fi->hvcc_len, s->param_prefix,
		    sizeof(s->param_prefix), &nls, &is_10bit, &unsup);
	} else {
		return false;
	}

	if (unsup || plen == 0) {
		return false;
	}

	s->width = fi->width;
	s->height = fi->height;
	s->full_range = fi->full_range;
	s->is_10bit = is_10bit;
	s->nal_len_size = nls;
	s->param_prefix_len = (uint32_t)plen;
	s->need_prefix = true;
	return true;
}

static void
vtpv_sess_send_pba(struct vtpv_decoder_session *s)
{
	/* Notify Guest of hardware NV12 ('420v'/'420f') or P010 ('x420'/'xf20') output pool via 'Dpba'. */
	uint8_t pba_bp[512];
	size_t pba_len = vtpv_build_pba_bplist(pba_bp, sizeof(pba_bp), s->width, s->height,
	    s->full_range, s->is_10bit);
	if (pba_len > 0) {
		uint8_t dpba[640];
		struct vtpv_msg_builder mb;
		vtpv_msg_begin(&mb, dpba, sizeof(dpba), VTPV_MSG_DPBA, 0u, s->uuid, 0ull);
		vtpv_msg_add_param(&mb, VTPV_PARAM_PBA, VTPV_TYPE_PLS, pba_bp, pba_len);
		if (!mb.overflow) {
			s->owner->sendH2G(dpba, (uint32_t)mb.len);
		}
	}
}

static void
vtpv_sess_handle_dsta(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	const uint8_t *fds = NULL;
	size_t fds_len = 0;
	struct vtpv_fdsc_info fi;

	if (!vtpv_find_param(msg, len, VTPV_PARAM_FDS, VTPV_TYPE_FDS, &fds, &fds_len) ||
	    !vtpv_parse_fdsc(fds, fds_len, &fi) ||
	    !vtpv_sess_apply_fdsc(s, &fi)) {
		vtpv_log("vtpv: %s[%d] dsta rejected (codec=%#x %dx%d bpc=%d avcc=%zu hvcc=%zu)\n",
		    s->owner->fProcName, s->owner->fPid, fi.codec_type, fi.width, fi.height,
		    fi.bits_per_comp, fi.avcc_len, fi.hvcc_len);
		vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_UNSUPPORTED_FORMAT);
		return;
	}

	vtpv_sess_gop_reset(s);

	if (!vtpv_sess_start_vpu(s)) {
		vtpv_log("vtpv: %s[%d] dsta failed to open VPU session (%dx%d)\n",
		    s->owner->fProcName, s->owner->fPid, s->width, s->height);
		vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_UNAVAILABLE);
		return;
	}
	s->started = true;

	vtpv_sess_send_pba(s);

	vtpv_log("vtpv: %s[%d] session started (%s %dx%d %s, prefix=%uB nls=%u)\n",
	    s->owner->fProcName, s->owner->fPid,
	    s->codec_4cc == VTPV_CODEC_AVC1 ? "H.264" : "HEVC",
	    s->width, s->height,
	    s->is_10bit ? (s->full_range ? "xf20" : "x420") : (s->full_range ? "420f" : "420v"),
	    s->param_prefix_len, s->nal_len_size);
	vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_NONE);
}

static void
vtpv_sess_handle_dfrm_complete(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *meta_msg, uint32_t meta_len, const uint8_t *sbf_data, size_t sbf_len)
{
	int64_t frame_ref = 0;
	uint32_t decode_flags = 0;
	struct vtpv_sbuf_info sb;

	(void)vtpv_get_s64(meta_msg, meta_len, VTPV_PARAM_FRM, &frame_ref);
	(void)vtpv_get_u32(meta_msg, meta_len, VTPV_PARAM_DFL, &decode_flags);

	if (!vtpv_parse_sbuf(sbf_data, sbf_len, &sb)) {
		uint8_t rep[128];
		struct vtpv_msg_builder mb;
		vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
		vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_BAD_DATA);
		vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
		s->owner->sendH2G(rep, (uint32_t)mb.len);
		return;
	}

	if (sb.has_fdsc) {
		int32_t old_w = s->width;
		int32_t old_h = s->height;
		bool old_fr = s->full_range;
		bool old_10 = s->is_10bit;
		if (!vtpv_sess_apply_fdsc(s, &sb.fdsc)) {
			uint8_t rep[128];
			struct vtpv_msg_builder mb;
			vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
			vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_UNSUPPORTED_FORMAT);
			vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
			s->owner->sendH2G(rep, (uint32_t)mb.len);
			return;
		}
		if (s->width != old_w || s->height != old_h || s->full_range != old_fr || s->is_10bit != old_10) {
			if (s->is_10bit != old_10 && s->vpu != NULL) {
				vtpv_sess_stop_vpu(s, true);
			}
			vtpv_sess_gop_reset(s);
			vtpv_sess_send_pba(s);
		}
	}

	/* Lazily reopen VPU session after a prior 'dfin' (seek / preroll reuse). */
	bool vpu_reopened = (s->vpu == NULL);
	bool can_reprime = vpu_reopened && !s->gop_overflow && (s->gop_count > 0);
	if (vpu_reopened && !vtpv_sess_start_vpu(s)) {
		uint8_t rep[128];
		struct vtpv_msg_builder mb;
		vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
		vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_DECODER_MALFUNCTION);
		vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
		s->owner->sendH2G(rep, (uint32_t)mb.len);
		return;
	}

	/* Ensure Annex-B conversion buffer fits prefix + worst-case start-code expansion. */
	uint32_t need_cap = (uint32_t)sb.sdat_len + s->param_prefix_len + 4096u;
	if (need_cap > s->annexb_cap) {
		if (s->annexb_buf != NULL) {
			kfree_data(s->annexb_buf, s->annexb_cap);
			s->annexb_buf = NULL;
			s->annexb_cap = 0;
		}
		uint32_t alloc_cap = (need_cap + 65535u) & ~65535u;
		s->annexb_buf = (uint8_t *)kalloc_data(alloc_cap, Z_WAITOK);
		if (s->annexb_buf == NULL) {
			uint8_t rep[128];
			struct vtpv_msg_builder mb;
			vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
			vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_DECODER_MALFUNCTION);
			vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
			s->owner->sendH2G(rep, (uint32_t)mb.len);
			return;
		}
		s->annexb_cap = alloc_cap;
	}

	/*
	 * vtpv_mp4_to_annexb() unconditionally prepends s->param_prefix on keyframes
	 * (IDR/IRAP) whenever !has_inline_sps, so passing force_prefix = (s->need_prefix &&
	 * !can_reprime) avoids redundant SPS/PPS before a re-primed P/B frame while still
	 * guaranteeing both every gop_buf[0] and every post-seek IDR are self-contained.
	 */
	bool is_key = false;
	size_t alen = vtpv_mp4_to_annexb(s->codec_4cc, sb.sdat, sb.sdat_len, s->nal_len_size,
	    s->param_prefix, s->param_prefix_len, s->need_prefix && !can_reprime,
	    s->annexb_buf, s->annexb_cap, &is_key);
	if (alen == 0) {
		uint8_t rep[128];
		struct vtpv_msg_builder mb;
		vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
		vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_BAD_DATA);
		vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
		s->owner->sendH2G(rep, (uint32_t)mb.len);
		return;
	}

	/*
	 * If VPU was drained & closed on a mid-GOP 'dfin' (e.g. AVPlayer preroll Frame 1
	 * IDR -> FinishDelayedFrames -> Frame 2 P-frame), silently replay the cached GOP
	 * prefix with VTPV_PRIME_PTS so hardware DPB holds the exact IDR/ref frames before
	 * decoding this non-IDR AU (eliminating first-GOP gray veil / reference corruption).
	 */
	if (vpu_reopened && !is_key && can_reprime) {
		for (uint32_t i = 0; i < s->gop_count; i++) {
			if (darwin_video_session_decode(s->vpu, s->gop_buf + s->gop_off[i],
			    s->gop_len[i], VTPV_PRIME_PTS, 0u) != 0) {
				break;
			}
			s->vpu_frames_fed++;
		}
	}
	s->need_prefix = false;

	bool do_not_output = (decode_flags & VTPV_DECODE_FLAG_DO_NOT_OUTPUT) != 0;
	(void)vtpv_sess_record_inflight(s, frame_ref, do_not_output);

	/* Pass guest frame_ref as 64-bit VPU PTS so hardware B-frame reordering preserves exact mapping! */
	int rc = darwin_video_session_decode(s->vpu, s->annexb_buf, (uint32_t)alen,
	    (uint64_t)frame_ref, 0u);
	if (rc != 0) {
		(void)vtpv_sess_take_inflight(s, frame_ref, NULL);
		uint8_t rep[128];
		struct vtpv_msg_builder mb;
		vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
		vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_DECODER_MALFUNCTION);
		vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
		s->owner->sendH2G(rep, (uint32_t)mb.len);
		return;
	}

	vtpv_sess_gop_record(s, s->annexb_buf, (uint32_t)alen, is_key);
	s->frames_decoded++;
	s->vpu_frames_fed++;
	bool is_async = (decode_flags & VTPV_DECODE_FLAG_ASYNC) != 0;

	/*
	 * For synchronous decode requests (no kVTDecodeFrame_EnableAsynchronousDecompression),
	 * wait briefly if this frame can be emitted immediately (e.g. non-reordered / I-frame).
	 * If a B-frame stream still holds the reference frame in DPB past the wait window,
	 * report VTPV_DECODE_INFO_ASYNC so VideoToolbox keeps the frame_ref alive until 'Demt'
	 * arrives on a later frame or FinishDelayedFrames instead of dropping it with -12911.
	 */
	bool still_inflight = false;
	if (!is_async) {
		uint64_t deadline;
		clock_interval_to_deadline(40u, NSEC_PER_MSEC, &deadline);
		IOLockLock(s->lock);
		while (s->emit_running && !s->stopping && vtpv_sess_is_frame_still_inflight_locked(s, frame_ref)) {
			if (mach_absolute_time() >= deadline) {
				break;
			}
			IOLockSleepDeadline(s->lock, &s->frames_emitted, deadline, THREAD_UNINT);
		}
		still_inflight = vtpv_sess_is_frame_still_inflight_locked(s, frame_ref);
		IOLockUnlock(s->lock);
	}

	uint8_t rep[128];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_NONE);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, (is_async || still_inflight) ? VTPV_DECODE_INFO_ASYNC : 0u);
	s->owner->sendH2G(rep, (uint32_t)mb.len);
}

static void
vtpv_sess_clear_frags(struct vtpv_decoder_session *s)
{
	if (s->frag_first_msg != NULL) {
		kfree_data(s->frag_first_msg, s->frag_first_len);
		s->frag_first_msg = NULL;
		s->frag_first_len = 0;
	}
	if (s->frag_sbuf != NULL) {
		kfree_data(s->frag_sbuf, s->frag_sbuf_cap);
		s->frag_sbuf = NULL;
		s->frag_sbuf_len = 0;
		s->frag_sbuf_cap = 0;
	}
}

static void
vtpv_sess_handle_dfrm(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	const uint8_t *sbf = NULL;
	size_t sbf_len = 0;
	bool have_sbf = vtpv_find_param(msg, len, VTPV_PARAM_SBF, VTPV_TYPE_SBF, &sbf, &sbf_len);
	bool more = (hdr->flags & VTPV_FLAG_MORE_FRAGS) != 0;

	if (!more && s->frag_sbuf == NULL) {
		if (!have_sbf) {
			uint8_t rep[128];
			struct vtpv_msg_builder mb;
			vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
			vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_BAD_DATA);
			vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
			s->owner->sendH2G(rep, (uint32_t)mb.len);
			return;
		}
		vtpv_sess_handle_dfrm_complete(s, hdr, msg, len, sbf, sbf_len);
		return;
	}

	/* Multi-fragment accumulation (>2 MiB compressed AU) */
	if (have_sbf && sbf_len > 0) {
		if (s->frag_first_msg == NULL) {
			s->frag_first_msg = (uint8_t *)kalloc_data(len, Z_WAITOK);
			if (s->frag_first_msg != NULL) {
				memcpy(s->frag_first_msg, msg, len);
				s->frag_first_len = len;
			}
		}
		if (s->frag_sbuf_len + sbf_len <= VTPV_G2H_MAX_BYTES) {
			if (s->frag_sbuf_len + sbf_len > s->frag_sbuf_cap) {
				uint32_t new_cap = (uint32_t)((s->frag_sbuf_len + sbf_len + 65535u) & ~65535u);
				uint8_t *nb = (uint8_t *)kalloc_data(new_cap, Z_WAITOK);
				if (nb != NULL) {
					if (s->frag_sbuf != NULL) {
						memcpy(nb, s->frag_sbuf, s->frag_sbuf_len);
						kfree_data(s->frag_sbuf, s->frag_sbuf_cap);
					}
					s->frag_sbuf = nb;
					s->frag_sbuf_cap = new_cap;
				}
			}
			if (s->frag_sbuf != NULL && s->frag_sbuf_len + sbf_len <= s->frag_sbuf_cap) {
				memcpy(s->frag_sbuf + s->frag_sbuf_len, sbf, sbf_len);
				s->frag_sbuf_len += (uint32_t)sbf_len;
			}
		}
	}

	if (!more) {
		if (s->frag_first_msg != NULL && s->frag_sbuf != NULL) {
			vtpv_sess_handle_dfrm_complete(s, hdr, s->frag_first_msg, s->frag_first_len,
			    s->frag_sbuf, s->frag_sbuf_len);
		} else {
			uint8_t rep[128];
			struct vtpv_msg_builder mb;
			vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
			vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_BAD_DATA);
			vtpv_msg_add_u32(&mb, VTPV_PARAM_INF, 0u);
			s->owner->sendH2G(rep, (uint32_t)mb.len);
		}
		vtpv_sess_clear_frags(s);
	}
}

static void
vtpv_sess_handle_dcop(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	const uint8_t *kp = NULL;
	size_t klen = 0;
	struct vtpv_bplist_reader kr;
	char key[128] = "";

	if (!vtpv_find_param(msg, len, VTPV_PARAM_KEY, VTPV_TYPE_PLS, &kp, &klen) ||
	    !vtpv_bp_parse(kp, klen, &kr) ||
	    !vtpv_bp_get_string(&kr, kr.top_object, key, sizeof(key))) {
		vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_PROP_NOT_SUPPORTED);
		return;
	}

	uint8_t val_bp[256];
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, val_bp, sizeof(val_bp));
	uint32_t root = 0;
	bool supported = true;

	if (strcmp(key, "UsingHardwareAcceleratedVideoDecoder") == 0) {
		root = vtpv_bp_bool(&w, true);
	} else if (strcmp(key, "NumberOfFramesBeingDecoded") == 0) {
		IOLockLock(s->lock);
		uint32_t n = s->inflight_count;
		IOLockUnlock(s->lock);
		root = vtpv_bp_int(&w, (int64_t)n);
	} else if (strcmp(key, "OutputPoolRequestedMinimumBufferCount") == 0) {
		root = vtpv_bp_int(&w, 6);
	} else if (strcmp(key, "RealTime") == 0) {
		root = vtpv_bp_bool(&w, s->real_time);
	} else if (strcmp(key, "MaximizePowerEfficiency") == 0) {
		root = vtpv_bp_bool(&w, s->max_power_eff);
	} else if (strcmp(key, "ThreadCount") == 0) {
		root = vtpv_bp_int(&w, 1);
	} else {
		supported = false;
	}

	if (!supported) {
		vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_PROP_NOT_SUPPORTED);
		return;
	}

	size_t vlen = vtpv_bp_finish(&w, root);
	uint8_t rep[384];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_NONE);
	vtpv_msg_add_param(&mb, VTPV_PARAM_VAL, VTPV_TYPE_PLS, val_bp, vlen);
	if (!mb.overflow) {
		s->owner->sendH2G(rep, (uint32_t)mb.len);
	}
}

static void
vtpv_sess_handle_dset(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	const uint8_t *kp = NULL, *vp = NULL;
	size_t klen = 0, vlen = 0;
	struct vtpv_bplist_reader kr, vr;
	char key[128] = "";

	if (vtpv_find_param(msg, len, VTPV_PARAM_KEY, VTPV_TYPE_PLS, &kp, &klen) &&
	    vtpv_bp_parse(kp, klen, &kr) &&
	    vtpv_bp_get_string(&kr, kr.top_object, key, sizeof(key))) {
		bool bval = false;
		if (vtpv_find_param(msg, len, VTPV_PARAM_VAL, VTPV_TYPE_PLS, &vp, &vlen) &&
		    vtpv_bp_parse(vp, vlen, &vr) &&
		    vtpv_bp_get_bool(&vr, vr.top_object, &bval)) {
			if (strcmp(key, "RealTime") == 0) {
				s->real_time = bval;
			} else if (strcmp(key, "MaximizePowerEfficiency") == 0) {
				s->max_power_eff = bval;
			}
		}
	}
	vtpv_sess_send_err_reply(s->owner, hdr, VTPV_ERR_NONE);
}

static void
vtpv_sess_handle_dsup(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr)
{
	uint8_t bp[1024];
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, bp, sizeof(bp));

	uint32_t k_type = vtpv_bp_str(&w, "PropertyType");
	uint32_t k_rw   = vtpv_bp_str(&w, "ReadWriteStatus");
	uint32_t v_bool = vtpv_bp_str(&w, "Boolean");
	uint32_t v_num  = vtpv_bp_str(&w, "Number");
	uint32_t v_ro   = vtpv_bp_str(&w, "ReadOnly");
	uint32_t v_rw   = vtpv_bp_str(&w, "ReadWrite");

	uint32_t dks[2] = { k_type, k_rw };
	uint32_t dvs_ro_bool[2] = { v_bool, v_ro };
	uint32_t dvs_rw_bool[2] = { v_bool, v_rw };
	uint32_t dvs_ro_num[2]  = { v_num, v_ro };
	uint32_t dvs_rw_num[2]  = { v_num, v_rw };

	uint32_t d_hw   = vtpv_bp_dict(&w, dks, dvs_ro_bool, 2u);
	uint32_t d_rt   = vtpv_bp_dict(&w, dks, dvs_rw_bool, 2u);
	uint32_t d_pe   = vtpv_bp_dict(&w, dks, dvs_rw_bool, 2u);
	uint32_t d_nf   = vtpv_bp_dict(&w, dks, dvs_ro_num, 2u);
	uint32_t d_pool = vtpv_bp_dict(&w, dks, dvs_rw_num, 2u);

	uint32_t ks[5] = {
		vtpv_bp_str(&w, "UsingHardwareAcceleratedVideoDecoder"),
		vtpv_bp_str(&w, "RealTime"),
		vtpv_bp_str(&w, "MaximizePowerEfficiency"),
		vtpv_bp_str(&w, "NumberOfFramesBeingDecoded"),
		vtpv_bp_str(&w, "OutputPoolRequestedMinimumBufferCount"),
	};
	uint32_t vs[5] = { d_hw, d_rt, d_pe, d_nf, d_pool };
	uint32_t root = vtpv_bp_dict(&w, ks, vs, 5u);
	size_t blen = vtpv_bp_finish(&w, root);

	uint8_t rep[1280];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_NONE);
	vtpv_msg_add_param(&mb, VTPV_PARAM_SUP, VTPV_TYPE_PLS, bp, blen);
	if (!mb.overflow) {
		s->owner->sendH2G(rep, (uint32_t)mb.len);
	}
}

static void
vtpv_sess_handle_dsav(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr)
{
	uint8_t bp[128];
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, bp, sizeof(bp));
	uint32_t root = vtpv_bp_dict(&w, NULL, NULL, 0u);
	size_t blen = vtpv_bp_finish(&w, root);

	uint8_t rep[256];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_NONE);
	vtpv_msg_add_param(&mb, VTPV_PARAM_PRO, VTPV_TYPE_PLS, bp, blen);
	if (!mb.overflow) {
		s->owner->sendH2G(rep, (uint32_t)mb.len);
	}
}

static void
vtpv_sess_handle_dcan(struct vtpv_decoder_session *s, const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	const uint8_t *fds = NULL;
	size_t fds_len = 0;
	struct vtpv_fdsc_info fi;
	int32_t can = 0;

	if (vtpv_find_param(msg, len, VTPV_PARAM_FDS, VTPV_TYPE_FDS, &fds, &fds_len) &&
	    vtpv_parse_fdsc(fds, fds_len, &fi) &&
	    fi.codec_type == s->codec_4cc &&
	    fi.width >= (int32_t)VTPV_MIN_HW_DIM && fi.height >= (int32_t)VTPV_MIN_HW_DIM &&
	    fi.width <= (int32_t)VTPV_MAX_HW_WIDTH && fi.height <= (int32_t)VTPV_MAX_HW_HEIGHT &&
	    fi.bits_per_comp <= (fi.codec_type == VTPV_CODEC_HVC1 ? 10 : 8)) {
		bool unsup = false;
		bool is_10bit = false;
		uint8_t tmp[4096];
		if (fi.codec_type == VTPV_CODEC_AVC1 && fi.avcc != NULL) {
			can = (vtpv_avcc_to_annexb(fi.avcc, fi.avcc_len, tmp, sizeof(tmp), NULL, &unsup) > 0 && !unsup) ? 1 : 0;
		} else if (fi.codec_type == VTPV_CODEC_HVC1 && fi.hvcc != NULL) {
			/*
			 * Require bit-depth parity with an already-started session so 8-bit <-> 10-bit
			 * transitions rebuild the VPU session and CVPixelBufferPool cleanly
			 * ('420v'/'420f' <-> 'x420'/'xf20').
			 */
			can = (vtpv_hvcc_to_annexb(fi.hvcc, fi.hvcc_len, tmp, sizeof(tmp), NULL, &is_10bit, &unsup) > 0 &&
			    !unsup && (!s->started || is_10bit == s->is_10bit)) ? 1 : 0;
		}
	}

	uint8_t rep[128];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_CAN, can);
	if (!mb.overflow) {
		s->owner->sendH2G(rep, (uint32_t)mb.len);
	}
}

static void
vtpv_sess_process_msg(struct vtpv_decoder_session *s, const uint8_t *msg, uint32_t len)
{
	struct vtpv_hdr hdr;
	if (!vtpv_parse_header(msg, len, &hdr)) {
		return;
	}

	switch (hdr.msg_type) {
	case VTPV_MSG_DSTA:
		vtpv_sess_handle_dsta(s, &hdr, msg, len);
		break;
	case VTPV_MSG_DFRM:
		vtpv_sess_handle_dfrm(s, &hdr, msg, len);
		break;
	case VTPV_MSG_DFIN:
		/*
		 * Real-world AVPlayer / mediaplaybackd frequently calls FinishDelayedFrames
		 * right after StartSession (0 frames fed) or right after preroll Frame 1 (IDR)
		 * before feeding Frame 2..N (P/B-frames) of the same GOP.
		 *
		 * 1) 0 frames fed: 0 ms no-op, keep warm VPU session open.
		 * 2) Frames fed: wait up to VTPV_DFIN_SETTLE_MS (40 ms) for in-flight frames
		 *    to finish emitting; if inflight_count reaches 0, keep VPU & DPB intact!
		 * 3) Delayed reordered frames still buffered: drain & close VPU cleanly; if
		 *    the next frame is non-IDR, gop_cache will re-prime the DPB transparently.
		 */
		if (s->vpu != NULL && s->vpu_frames_fed > 0) {
			uint64_t deadline;
			clock_interval_to_deadline(VTPV_DFIN_SETTLE_MS, NSEC_PER_MSEC, &deadline);
			IOLockLock(s->lock);
			while (s->emit_running && !s->stopping && s->inflight_count > 0) {
				if (mach_absolute_time() >= deadline) {
					break;
				}
				IOLockSleepDeadline(s->lock, &s->frames_emitted, deadline, THREAD_UNINT);
			}
			uint32_t still_inflight = s->inflight_count;
			IOLockUnlock(s->lock);

			if (still_inflight > 0) {
				vtpv_sess_stop_vpu(s, true);
			}
		}
		vtpv_sess_send_err_reply(s->owner, &hdr, VTPV_ERR_NONE);
		break;
	case VTPV_MSG_DINV:
		vtpv_sess_stop_vpu(s, false);
		vtpv_sess_gop_reset(s);
		vtpv_sess_send_err_reply(s->owner, &hdr, VTPV_ERR_NONE);
		break;
	case VTPV_MSG_DCOP:
		vtpv_sess_handle_dcop(s, &hdr, msg, len);
		break;
	case VTPV_MSG_DSET:
		vtpv_sess_handle_dset(s, &hdr, msg, len);
		break;
	case VTPV_MSG_DMUL:
		vtpv_sess_send_err_reply(s->owner, &hdr, VTPV_ERR_NONE);
		break;
	case VTPV_MSG_DSUP:
		vtpv_sess_handle_dsup(s, &hdr);
		break;
	case VTPV_MSG_DSAV:
		vtpv_sess_handle_dsav(s, &hdr);
		break;
	case VTPV_MSG_DCAN:
		vtpv_sess_handle_dcan(s, &hdr, msg, len);
		break;
	default:
		vtpv_log("vtpv: unhandled session msg '%c%c%c%c' flags=0x%x\n",
		    (char)((hdr.msg_type >> 24) & 0xff), (char)((hdr.msg_type >> 16) & 0xff),
		    (char)((hdr.msg_type >> 8) & 0xff), (char)(hdr.msg_type & 0xff), hdr.flags);
		if (hdr.flags & VTPV_FLAG_G2H_REQ) {
			vtpv_sess_send_err_reply(s->owner, &hdr, VTPV_ERR_UNAVAILABLE);
		}
		break;
	}
}

/* Dedicated per-session worker thread: processes G2H messages in order without blocking Selector 3. */
static void
vtpv_work_thread_fn(void *arg, wait_result_t __unused wr)
{
	struct vtpv_decoder_session *s = (struct vtpv_decoder_session *)arg;
	thread_set_thread_name(current_thread(), "darwin-vtpv-work");

	for (;;) {
		IOLockLock(s->lock);
		while (s->work_head == NULL && !s->stopping) {
			IOLockSleep(s->lock, &s->work_head, THREAD_UNINT);
		}
		if (s->stopping) {
			IOLockUnlock(s->lock);
			break;
		}
		struct vtpv_queued_msg *qm = s->work_head;
		s->work_head = qm->next;
		if (s->work_head == NULL) {
			s->work_tail = NULL;
		}
		IOLockUnlock(s->lock);

		vtpv_sess_process_msg(s, qm->data, qm->len);
		if (qm->data != NULL) kfree_data(qm->data, qm->len);
		kfree_type(struct vtpv_queued_msg, qm);
	}

	vtpv_sess_stop_vpu(s, false);
	vtpv_sess_clear_frags(s);

	IOLockLock(s->lock);
	s->work_running = false;
	s->work_exited = true;
	thread_wakeup((event_t)&s->work_exited);
	IOLockUnlock(s->lock);
}

static void
vtpv_sess_enqueue_work(struct vtpv_decoder_session *s, const uint8_t *msg, uint32_t len)
{
	struct vtpv_queued_msg *qm = kalloc_type(struct vtpv_queued_msg, Z_WAITOK);
	uint8_t *copy = (uint8_t *)kalloc_data(len, Z_WAITOK);
	if (qm == NULL || copy == NULL) {
		if (copy != NULL) kfree_data(copy, len);
		if (qm != NULL) kfree_type(struct vtpv_queued_msg, qm);
		return;
	}
	memcpy(copy, msg, len);
	qm->next = NULL;
	qm->len = len;
	qm->data = copy;

	IOLockLock(s->lock);
	if (s->stopping) {
		IOLockUnlock(s->lock);
		kfree_data(copy, len);
		kfree_type(struct vtpv_queued_msg, qm);
		return;
	}
	if (s->work_tail != NULL) {
		s->work_tail->next = qm;
	} else {
		s->work_head = qm;
	}
	s->work_tail = qm;
	thread_wakeup((event_t)&s->work_head);
	IOLockUnlock(s->lock);
}

static void
vtpv_sess_destroy(struct vtpv_decoder_session *s)
{
	if (s == NULL) {
		return;
	}
	IOLockLock(s->lock);
	s->stopping = true;
	struct darwin_video_session *vpu = s->vpu;
	thread_wakeup((event_t)&s->work_head);
	thread_wakeup((event_t)&s->frames_emitted);
	IOLockUnlock(s->lock);

	if (s->owner != NULL) {
		s->owner->cancelSessionWaiters(s->uuid);
	}
	if (vpu != NULL) {
		darwin_video_session_abort(vpu);
	}

	IOLockLock(s->lock);
	while (s->work_running && !s->work_exited) {
		uint64_t nap;
		clock_interval_to_deadline(50u, NSEC_PER_MSEC, &nap);
		IOLockSleepDeadline(s->lock, &s->work_exited, nap, THREAD_UNINT);
	}
	while (s->work_head != NULL) {
		struct vtpv_queued_msg *qm = s->work_head;
		s->work_head = qm->next;
		if (qm->data != NULL) kfree_data(qm->data, qm->len);
		kfree_type(struct vtpv_queued_msg, qm);
	}
	s->work_tail = NULL;
	IOLockUnlock(s->lock);

	vtpv_sess_stop_vpu(s, false);
	vtpv_sess_clear_frags(s);
	vtpv_sess_gop_free(s);
	if (s->annexb_buf != NULL) {
		kfree_data(s->annexb_buf, s->annexb_cap);
		s->annexb_buf = NULL;
		s->annexb_cap = 0;
	}
	if (s->frames_decoded > 0 || s->frames_emitted > 0) {
		vtpv_log("vtpv: %s[%d] session closed (%s %dx%d decoded=%llu emitted=%llu)\n",
		    s->owner ? s->owner->fProcName : "?", s->owner ? s->owner->fPid : 0,
		    s->codec_4cc == VTPV_CODEC_AVC1 ? "H.264" : "HEVC",
		    s->width, s->height, s->frames_decoded, s->frames_emitted);
	}
	IOLockFree(s->lock);
	kfree_type(struct vtpv_decoder_session, s);
}

/* ---- AppleVideoToolboxParavirtualizationUserClient implementation ----------------------- */

bool
AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t owningTask,
    void *securityToken, UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
		return false;
	}
	fTask = owningTask;
	fProcName[0] = '\0';
	proc_selfname(fProcName, sizeof(fProcName));
	fPid = proc_selfpid();
	fStopping = false;
	fBufLock = IOLockAlloc();
	fQueueLock = IOLockAlloc();
	fReplyLock = IOLockAlloc();
	fSessLock = IOLockAlloc();
	fNextReplyId = 0x1000ull;
	if (!fBufLock || !fQueueLock || !fReplyLock || !fSessLock) {
		return false;
	}
	return true;
}

bool
AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	/*
	 * Create Host->Guest IOSharedDataQueue up-front because iOS 27.2's
	 * VTParavirtualizationGuestSupportSetUpWithHandlers calls IOConnectSetNotificationPort
	 * BEFORE Selector 0 (UpdateBuffersForSize).
	 */
	fH2GQueue = VTPVDataQueue::withCapacity(VTPV_H2G_QUEUE_BYTES);
	if (fH2GQueue == NULL) {
		vtpv_log("vtpv: %s[%d] failed to allocate VTPVDataQueue\n", fProcName, fPid);
		return false;
	}
	fH2GMemDesc = fH2GQueue->getMemoryDescriptor();
	if (fH2GMemDesc == NULL) {
		OSSafeReleaseNULL(fH2GQueue);
		return false;
	}
	return true;
}

void
AppleVideoToolboxParavirtualizationUserClient::stop(IOService *provider)
{
	fStopping = true;
	IOLockLock(fReplyLock);
	for (uint32_t i = 0; i < VTPV_MAX_PENDING_RPCS; i++) {
		if (fWaiters[i].in_use) {
			fWaiters[i].done = true;
			thread_wakeup((event_t)&fWaiters[i]);
		}
	}
	IOLockUnlock(fReplyLock);

	destroyAllSessions();

	IOLockLock(fQueueLock);
	while (fOverflowHead != NULL) {
		struct vtpv_queued_msg *qm = fOverflowHead;
		fOverflowHead = qm->next;
		if (qm->data != NULL) kfree_data(qm->data, qm->len);
		kfree_type(struct vtpv_queued_msg, qm);
	}
	fOverflowTail = NULL;
	IOLockUnlock(fQueueLock);

	IOLockLock(fBufLock);
	OSSafeReleaseNULL(fG2HMap);
	OSSafeReleaseNULL(fG2HMem);
	fG2HSize = 0;
	IOLockUnlock(fBufLock);

	IOLockLock(fQueueLock);
	OSSafeReleaseNULL(fH2GMap);
	OSSafeReleaseNULL(fH2GMemDesc);
	OSSafeReleaseNULL(fH2GQueue);
	IOLockUnlock(fQueueLock);

	IOUserClient::stop(provider);
}

void
AppleVideoToolboxParavirtualizationUserClient::free(void)
{
	if (fBufLock != NULL) { IOLockFree(fBufLock); fBufLock = NULL; }
	if (fQueueLock != NULL) { IOLockFree(fQueueLock); fQueueLock = NULL; }
	if (fReplyLock != NULL) { IOLockFree(fReplyLock); fReplyLock = NULL; }
	if (fSessLock != NULL) { IOLockFree(fSessLock); fSessLock = NULL; }
	IOUserClient::free();
}

IOReturn
AppleVideoToolboxParavirtualizationUserClient::clientClose(void)
{
	fStopping = true;
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(mach_port_t port,
    UInt32 __unused type, io_user_reference_t __unused refCon)
{
	IOLockLock(fQueueLock);
	fNotifyPort = port;
	if (fH2GQueue != NULL) {
		fH2GQueue->setNotificationPort(port);
	}
	IOLockUnlock(fQueueLock);
	return kIOReturnSuccess;
}

uint64_t
AppleVideoToolboxParavirtualizationUserClient::allocReplyId(void)
{
	IOLockLock(fReplyLock);
	uint64_t id = ++fNextReplyId;
	IOLockUnlock(fReplyLock);
	return id;
}

void
AppleVideoToolboxParavirtualizationUserClient::flushOverflowLocked(void)
{
	if (fH2GQueue == NULL || fStopping) {
		return;
	}
	while (fOverflowHead != NULL) {
		struct vtpv_queued_msg *qm = fOverflowHead;
		if (!fH2GQueue->enqueue(qm->data, qm->len)) {
			break;
		}
		fOverflowHead = qm->next;
		if (fOverflowHead == NULL) {
			fOverflowTail = NULL;
		}
		if (qm->data != NULL) kfree_data(qm->data, qm->len);
		kfree_type(struct vtpv_queued_msg, qm);
	}
}

bool
AppleVideoToolboxParavirtualizationUserClient::sendH2G(const uint8_t *data, uint32_t len)
{
	if (data == NULL || len == 0 || fStopping) {
		return false;
	}
	IOLockLock(fQueueLock);
	if (fH2GQueue == NULL || fStopping) {
		IOLockUnlock(fQueueLock);
		return false;
	}
	flushOverflowLocked();
	if (fOverflowHead == NULL && fH2GQueue->enqueue((void *)data, len)) {
		IOLockUnlock(fQueueLock);
		return true;
	}
	/* Ring temporarily full: stash on overflow list, drained on Selector 4. */
	struct vtpv_queued_msg *qm = kalloc_type(struct vtpv_queued_msg, Z_WAITOK);
	uint8_t *copy = (uint8_t *)kalloc_data(len, Z_WAITOK);
	if (qm == NULL || copy == NULL) {
		IOLockUnlock(fQueueLock);
		if (copy != NULL) kfree_data(copy, len);
		if (qm != NULL) kfree_type(struct vtpv_queued_msg, qm);
		return false;
	}
	memcpy(copy, data, len);
	qm->next = NULL;
	qm->len = len;
	qm->data = copy;
	if (fOverflowTail != NULL) {
		fOverflowTail->next = qm;
	} else {
		fOverflowHead = qm;
	}
	fOverflowTail = qm;
	IOLockUnlock(fQueueLock);
	return true;
}

void
AppleVideoToolboxParavirtualizationUserClient::kickH2GIfPending(void)
{
	IOLockLock(fQueueLock);
	if (fH2GQueue != NULL && !fStopping) {
		flushOverflowLocked();
		fH2GQueue->kickIfPending();
	}
	IOLockUnlock(fQueueLock);
}

void
AppleVideoToolboxParavirtualizationUserClient::cancelSessionWaiters(const uint8_t uuid[16])
{
	IOLockLock(fReplyLock);
	for (uint32_t i = 0; i < VTPV_MAX_PENDING_RPCS; i++) {
		if (fWaiters[i].in_use && memcmp(fWaiters[i].session_uuid, uuid, 16u) == 0) {
			fWaiters[i].canceled = true;
			fWaiters[i].done = true;
			thread_wakeup((event_t)&fWaiters[i]);
		}
	}
	IOLockUnlock(fReplyLock);
}

bool
AppleVideoToolboxParavirtualizationUserClient::sendH2GAndWaitReply(const uint8_t session_uuid[16],
    const uint8_t *req_data, uint32_t req_len, uint64_t reply_id, uint8_t **reply_out,
    uint32_t *reply_len_out, uint32_t surface_ids_out[5])
{
	struct vtpv_rpc_waiter *w = NULL;

	IOLockLock(fReplyLock);
	for (uint32_t i = 0; i < VTPV_MAX_PENDING_RPCS; i++) {
		if (!fWaiters[i].in_use) {
			w = &fWaiters[i];
			bzero(w, sizeof(*w));
			w->in_use = true;
			memcpy(w->session_uuid, session_uuid, 16u);
			w->reply_id = reply_id;
			break;
		}
	}
	IOLockUnlock(fReplyLock);
	if (w == NULL) {
		return false;
	}

	if (!sendH2G(req_data, req_len)) {
		IOLockLock(fReplyLock);
		w->in_use = false;
		IOLockUnlock(fReplyLock);
		return false;
	}

	uint64_t final_deadline;
	clock_interval_to_deadline(VTPV_RPC_TIMEOUT_MS, NSEC_PER_MSEC, &final_deadline);

	IOLockLock(fReplyLock);
	while (!w->done && !fStopping) {
		uint64_t now = mach_absolute_time();
		if (now >= final_deadline) {
			break;
		}
		uint64_t slice;
		clock_interval_to_deadline(VTPV_RPC_KICK_INTERVAL_MS, NSEC_PER_MSEC, &slice);
		if (slice > final_deadline) {
			slice = final_deadline;
		}
		IOLockSleepDeadline(fReplyLock, w, slice, THREAD_UNINT);
		if (!w->done && !fStopping && mach_absolute_time() < final_deadline) {
			/* Safety net: if guest left unread entries in H2G ring, re-assert Mach wakeup. */
			IOLockUnlock(fReplyLock);
			kickH2GIfPending();
			IOLockLock(fReplyLock);
		}
	}
	bool ok = w->done && !w->canceled && !fStopping && w->reply_data != NULL;
	if (ok) {
		*reply_out = w->reply_data;
		*reply_len_out = w->reply_len;
		memcpy(surface_ids_out, w->surface_ids, sizeof(w->surface_ids));
		w->reply_data = NULL;
		w->reply_len = 0;
	} else if (w->reply_data != NULL) {
		kfree_data(w->reply_data, w->reply_len);
		w->reply_data = NULL;
		w->reply_len = 0;
	}
	w->in_use = false;
	IOLockUnlock(fReplyLock);
	return ok;
}

void
AppleVideoToolboxParavirtualizationUserClient::handleG2HReply(const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len, const uint32_t surface_ids[5])
{
	IOLockLock(fReplyLock);
	for (uint32_t i = 0; i < VTPV_MAX_PENDING_RPCS; i++) {
		struct vtpv_rpc_waiter *w = &fWaiters[i];
		if (w->in_use && !w->done && w->reply_id == hdr->reply_id) {
			uint8_t *copy = (uint8_t *)kalloc_data(len, Z_WAITOK);
			if (copy != NULL) {
				memcpy(copy, msg, len);
				w->reply_data = copy;
				w->reply_len = len;
				memcpy(w->surface_ids, surface_ids, sizeof(w->surface_ids));
			}
			w->done = true;
			thread_wakeup((event_t)w);
			break;
		}
	}
	IOLockUnlock(fReplyLock);
}

struct vtpv_decoder_session *
AppleVideoToolboxParavirtualizationUserClient::findSessionLocked(const uint8_t uuid[16])
{
	for (uint32_t i = 0; i < VTPV_MAX_SESSIONS_PER_CLIENT; i++) {
		if (fSessions[i] != NULL && memcmp(fSessions[i]->uuid, uuid, 16u) == 0) {
			return fSessions[i];
		}
	}
	return NULL;
}

void
AppleVideoToolboxParavirtualizationUserClient::destroySessionByUUID(const uint8_t uuid[16])
{
	struct vtpv_decoder_session *victim = NULL;
	IOLockLock(fSessLock);
	for (uint32_t i = 0; i < VTPV_MAX_SESSIONS_PER_CLIENT; i++) {
		if (fSessions[i] != NULL && memcmp(fSessions[i]->uuid, uuid, 16u) == 0) {
			victim = fSessions[i];
			fSessions[i] = NULL;
			break;
		}
	}
	IOLockUnlock(fSessLock);
	if (victim != NULL) {
		vtpv_sess_destroy(victim);
	}
}

void
AppleVideoToolboxParavirtualizationUserClient::destroyAllSessions(void)
{
	struct vtpv_decoder_session *victims[VTPV_MAX_SESSIONS_PER_CLIENT];
	uint32_t n = 0;

	IOLockLock(fSessLock);
	for (uint32_t i = 0; i < VTPV_MAX_SESSIONS_PER_CLIENT; i++) {
		if (fSessions[i] != NULL) {
			victims[n++] = fSessions[i];
			fSessions[i] = NULL;
		}
	}
	IOLockUnlock(fSessLock);

	for (uint32_t i = 0; i < n; i++) {
		vtpv_sess_destroy(victims[i]);
	}
}

void
AppleVideoToolboxParavirtualizationUserClient::handleTopLevelDecs(const struct vtpv_hdr *hdr)
{
	struct darwin_video_info vi;
	darwin_video_get_info(&vi);
	bool has_h264 = (vi.ready != 0) && ((vi.dec_codecs & VPU_HFI_CODEC_H264) != 0);
	bool has_hevc = (vi.ready != 0) && ((vi.dec_codecs & VPU_HFI_CODEC_HEVC) != 0);

	uint8_t decs_bp[1024];
	size_t bp_len = vtpv_build_decoder_list_bplist(decs_bp, sizeof(decs_bp), has_h264, has_hevc);

	uint8_t rep[1280];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), VTPV_MSG_DECS, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_param(&mb, VTPV_PARAM_DEC, VTPV_TYPE_PLS, decs_bp, bp_len);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_VER, VTPV_PROTOCOL_VERSION);
	if (!mb.overflow) {
		sendH2G(rep, (uint32_t)mb.len);
		vtpv_log("vtpv: %s[%d] queried decoder list -> advertised H.264=%d HEVC=%d (v%u)\n",
		    fProcName, fPid, has_h264, has_hevc, VTPV_PROTOCOL_VERSION);
	}
}

void
AppleVideoToolboxParavirtualizationUserClient::handleTopLevelEmptyList(const struct vtpv_hdr *hdr,
    uint32_t list_param)
{
	uint8_t bp[128];
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, bp, sizeof(bp));
	uint32_t root = vtpv_bp_array(&w, NULL, 0u);
	size_t blen = vtpv_bp_finish(&w, root);

	uint8_t rep[256];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), hdr->msg_type, VTPV_FLAG_H2G_REPLY, hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_param(&mb, list_param, VTPV_TYPE_PLS, bp, blen);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_VER, VTPV_PROTOCOL_VERSION);
	if (!mb.overflow) {
		sendH2G(rep, (uint32_t)mb.len);
	}
}

void
AppleVideoToolboxParavirtualizationUserClient::handleCreateDecoder(const struct vtpv_hdr *hdr,
    const uint8_t *msg, uint32_t len)
{
	int32_t codec_s32 = 0;
	int32_t err = VTPV_ERR_NONE;

	/*
	 * iOS 27.2 '+dec' carries the 4CC codec type in ',cod' (=s32) and the
	 * HostDecoderID string in ',cid' (=pls); fall back to ',cid' (=s32) for
	 * compatibility with older/synthetic test harnesses.
	 */
	if (!darwin_video_is_ready()) {
		err = VTPV_ERR_UNAVAILABLE;
	} else if ((!vtpv_get_s32(msg, len, VTPV_PARAM_COD, &codec_s32) &&
	    !vtpv_get_s32(msg, len, VTPV_PARAM_CID, &codec_s32)) ||
	    ((uint32_t)codec_s32 != VTPV_CODEC_AVC1 && (uint32_t)codec_s32 != VTPV_CODEC_HVC1)) {
		err = VTPV_ERR_UNSUPPORTED_FORMAT;
	}

	if (err == VTPV_ERR_NONE) {
		struct vtpv_decoder_session *s = kalloc_type(struct vtpv_decoder_session, Z_WAITOK_ZERO);
		if (s == NULL) {
			err = VTPV_ERR_DECODER_MALFUNCTION;
		} else {
			s->owner = this;
			s->lock = IOLockAlloc();
			memcpy(s->uuid, hdr->guest_uuid, 16u);
			s->codec_4cc = (uint32_t)codec_s32;
			s->vpu_codec = (s->codec_4cc == VTPV_CODEC_AVC1) ?
			    DARWIN_VIDEO_CODEC_H264 : DARWIN_VIDEO_CODEC_HEVC;
			s->nal_len_size = 4u;
			s->work_running = true;

			if (s->lock == NULL) {
				kfree_type(struct vtpv_decoder_session, s);
				err = VTPV_ERR_DECODER_MALFUNCTION;
			} else {
				bool placed = false;
				IOLockLock(fSessLock);
				for (uint32_t i = 0; i < VTPV_MAX_SESSIONS_PER_CLIENT; i++) {
					if (fSessions[i] == NULL) {
						fSessions[i] = s;
						placed = true;
						break;
					}
				}
				IOLockUnlock(fSessLock);

				thread_t th = THREAD_NULL;
				if (!placed || kernel_thread_start(vtpv_work_thread_fn, s, &th) != KERN_SUCCESS) {
					if (placed) {
						destroySessionByUUID(s->uuid);
					} else {
						IOLockFree(s->lock);
						kfree_type(struct vtpv_decoder_session, s);
					}
					err = VTPV_ERR_UNAVAILABLE;
				} else {
					thread_deallocate(th);
				}
			}
		}
	}

	uint8_t hin_bp[256];
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, hin_bp, sizeof(hin_bp));
	uint32_t k_bv = vtpv_bp_str(&w, "BuildVersion");
	uint32_t v_bv = vtpv_bp_str(&w, "SM8350-VPU20");
	uint32_t root = vtpv_bp_dict(&w, &k_bv, &v_bv, 1u);
	size_t hin_len = vtpv_bp_finish(&w, root);

	uint8_t rep[512];
	struct vtpv_msg_builder mb;
	vtpv_msg_begin(&mb, rep, sizeof(rep), VTPV_MSG_CREATE_DEC, VTPV_FLAG_H2G_REPLY,
	    hdr->guest_uuid, hdr->reply_id);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, err);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_VER, VTPV_PROTOCOL_VERSION);
	vtpv_msg_add_param(&mb, VTPV_PARAM_HIN, VTPV_TYPE_PLS, hin_bp, hin_len);
	if (!mb.overflow) {
		sendH2G(rep, (uint32_t)mb.len);
	}
}

IOReturn
AppleVideoToolboxParavirtualizationUserClient::handleUpdateBuffers(uint64_t req_size, uint64_t out[3])
{
	if (fTask == NULL || fH2GMemDesc == NULL) {
		return kIOReturnNotReady;
	}
	if (req_size < VTPV_G2H_MIN_BYTES) {
		req_size = VTPV_G2H_MIN_BYTES;
	}
	if (req_size > VTPV_G2H_MAX_BYTES) {
		return kIOReturnBadArgument;
	}
	uint32_t aligned_sz = (uint32_t)((req_size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u));

	IOLockLock(fBufLock);
	if (fG2HMem == NULL || fG2HMap == NULL || fG2HSize < aligned_sz) {
		IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, aligned_sz, PAGE_SIZE);
		if (md == NULL) {
			IOLockUnlock(fBufLock);
			return kIOReturnNoMemory;
		}
		IOMemoryMap *map = md->createMappingInTask(fTask, 0, kIOMapAnywhere);
		if (map == NULL) {
			md->release();
			IOLockUnlock(fBufLock);
			return kIOReturnNoMemory;
		}
		OSSafeReleaseNULL(fG2HMap);
		OSSafeReleaseNULL(fG2HMem);
		fG2HMem = md;
		fG2HMap = map;
		fG2HSize = aligned_sz;
	}
	uint64_t g2h_va = fG2HMap->getAddress();
	uint32_t g2h_sz = fG2HSize;
	IOLockUnlock(fBufLock);

	IOLockLock(fQueueLock);
	if (fH2GMap == NULL && fH2GMemDesc != NULL) {
		fH2GMap = fH2GMemDesc->createMappingInTask(fTask, 0, kIOMapAnywhere);
	}
	uint64_t h2g_va = fH2GMap ? fH2GMap->getAddress() : 0;
	IOLockUnlock(fQueueLock);

	if (h2g_va == 0) {
		return kIOReturnNoMemory;
	}

	out[0] = g2h_sz;
	out[1] = g2h_va;
	out[2] = h2g_va;
	return kIOReturnSuccess;
}

IOReturn
AppleVideoToolboxParavirtualizationUserClient::handleSendRawMessage(uint32_t msg_len,
    const uint32_t surface_ids[5], int32_t *status_out)
{
	*status_out = VTPV_ERR_NONE;
	if (msg_len < VTPV_HDR_SIZE || msg_len > VTPV_G2H_MAX_BYTES) {
		*status_out = VTPV_ERR_PARAM;
		return kIOReturnSuccess;
	}

	uint8_t *msg_copy = (uint8_t *)kalloc_data(msg_len, Z_WAITOK);
	if (msg_copy == NULL) {
		*status_out = VTPV_ERR_DECODER_MALFUNCTION;
		return kIOReturnSuccess;
	}

	IOLockLock(fBufLock);
	bool ok = (fG2HMem != NULL && msg_len <= fG2HSize);
	if (ok) {
		memcpy(msg_copy, fG2HMem->getBytesNoCopy(), msg_len);
	}
	IOLockUnlock(fBufLock);

	if (!ok) {
		kfree_data(msg_copy, msg_len);
		*status_out = VTPV_ERR_PARAM;
		return kIOReturnSuccess;
	}

	struct vtpv_hdr hdr;
	if (!vtpv_parse_header(msg_copy, msg_len, &hdr)) {
		kfree_data(msg_copy, msg_len);
		*status_out = VTPV_ERR_PARAM;
		return kIOReturnSuccess;
	}

	/* 1. Guest -> Host reply to our pending H2G RPC ('Dbuf', 'Demt', 'Ddpa', etc.) */
	if ((hdr.flags & VTPV_FLAG_G2H_REPLY) != 0) {
		handleG2HReply(&hdr, msg_copy, msg_len, surface_ids);
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;
	}

	/* 2. Top-level host session messages */
	switch (hdr.msg_type) {
	case VTPV_MSG_DECS:
		handleTopLevelDecs(&hdr);
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_ENCS:
		handleTopLevelEmptyList(&hdr, VTPV_PARAM_ENC);
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_MEPS:
		handleTopLevelEmptyList(&hdr, VTPV_4CC(',','m','e','p'));
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_JCAP:
	case VTPV_MSG_DCAP:
		if (hdr.flags & VTPV_FLAG_G2H_REQ) {
			vtpv_sess_send_err_reply(this, &hdr, VTPV_ERR_UNAVAILABLE);
		}
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_CREATE_DEC:
		handleCreateDecoder(&hdr, msg_copy, msg_len);
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_DESTROY_DEC:
	case VTPV_MSG_DESTROY_UUID:
		destroySessionByUUID(hdr.guest_uuid);
		if (hdr.flags & VTPV_FLAG_G2H_REQ) {
			vtpv_sess_send_err_reply(this, &hdr, VTPV_ERR_NONE);
		}
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	case VTPV_MSG_DESTROY_ALL:
		destroyAllSessions();
		if (hdr.flags & VTPV_FLAG_G2H_REQ) {
			vtpv_sess_send_err_reply(this, &hdr, VTPV_ERR_NONE);
		}
		kfree_data(msg_copy, msg_len);
		return kIOReturnSuccess;

	default:
		break;
	}

	/* 3. Per-decoder-session message: enqueue to session's dedicated worker thread! */
	IOLockLock(fSessLock);
	struct vtpv_decoder_session *s = findSessionLocked(hdr.guest_uuid);
	if (s != NULL) {
		vtpv_sess_enqueue_work(s, msg_copy, msg_len);
	}
	IOLockUnlock(fSessLock);

	if (s == NULL && (hdr.flags & VTPV_FLAG_G2H_REQ) != 0) {
		vtpv_sess_send_err_reply(this, &hdr, VTPV_ERR_UNAVAILABLE);
	}

	kfree_data(msg_copy, msg_len);
	return kIOReturnSuccess;
}

IOReturn
AppleVideoToolboxParavirtualizationUserClient::externalMethod(uint32_t selector,
    IOExternalMethodArguments *args, IOExternalMethodDispatch * __unused dispatch,
    OSObject * __unused target, void * __unused reference)
{
	switch (selector) {
	case 0: /* UpdateBuffersForSize: in[0]=reqSize -> out[0]=bufSize, out[1]=g2hVA, out[2]=h2gQueueVA */
		if (args->scalarInputCount < 1u || args->scalarOutputCount < 3u) {
			return kIOReturnBadArgument;
		}
		args->scalarOutputCount = 3u;
		return handleUpdateBuffers(args->scalarInput[0], args->scalarOutput);

	case 1: /* RegisterGuestUUID (16-byte struct) */
		if (args->structureInput == NULL || args->structureInputSize < 16u) {
			return kIOReturnBadArgument;
		}
		return kIOReturnSuccess;

	case 2: /* DeregisterGuestUUID (16-byte struct) */
		if (args->structureInput == NULL || args->structureInputSize < 16u) {
			return kIOReturnBadArgument;
		}
		destroySessionByUUID((const uint8_t *)args->structureInput);
		return kIOReturnSuccess;

	case 3: { /* SendRawMessageToHost: in[0]=len, in[1..5]=IOSurfaceIDs -> out[0]=OSStatus */
		if (args->scalarInputCount < 6u || args->scalarOutputCount < 1u) {
			return kIOReturnBadArgument;
		}
		uint32_t sids[5];
		for (uint32_t i = 0; i < 5u; i++) {
			sids[i] = (uint32_t)args->scalarInput[1u + i];
		}
		int32_t os_status = VTPV_ERR_NONE;
		IOReturn ret = handleSendRawMessage((uint32_t)args->scalarInput[0], sids, &os_status);
		args->scalarOutput[0] = (uint64_t)(int64_t)os_status;
		args->scalarOutputCount = 1u;
		return ret;
	}

	case 4: /* AckHostToGuestQueueDrained */
		kickH2GIfPending();
		return kIOReturnSuccess;

	default:
		return kIOReturnUnsupported;
	}
}

/* ---- AppleVideoToolboxParavirtualizationDriver IOService -------------------------------- */

bool
AppleVideoToolboxParavirtualizationDriver::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setName("AppleVideoToolboxParavirtualizationDriver");
	setProperty(kIOUserClientClassKey, "AppleVideoToolboxParavirtualizationUserClient");
	registerService();
	return true;
}

IOReturn
AppleVideoToolboxParavirtualizationDriver::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
	AppleVideoToolboxParavirtualizationUserClient *uc =
	    OSTypeAlloc(AppleVideoToolboxParavirtualizationUserClient);
	if (uc == NULL) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type, properties) ||
	    !uc->attach(this) || !uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

IOReturn
AppleVideoToolboxParavirtualizationDriver::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, IOUserClient **handler)
{
	return newUserClient(owningTask, securityID, type, NULL, handler);
}

/* ---- Dynamic publish / unpublish called by drivers/board/video.c ------------------------ */

static AppleVideoToolboxParavirtualizationDriver *gVTParavirtService;

int
board_video_paravirt_publish(void)
{
	if (gVTParavirtService != NULL) {
		return 0;
	}
	IOService *platform = IOService::getPlatform();
	AppleVideoToolboxParavirtualizationDriver *drv =
	    OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
	if (platform == NULL || drv == NULL || !drv->init()) {
		OSSafeReleaseNULL(drv);
		return ENOMEM;
	}
	if (!drv->attach(platform)) {
		drv->release();
		return ENXIO;
	}
	if (!drv->start(platform)) {
		drv->detach(platform);
		drv->release();
		return ENXIO;
	}
	gVTParavirtService = drv;
	vtpv_log("vtpv: AppleVideoToolboxParavirtualizationDriver published (SM8350 VPU 2.0 ready)\n");
	return 0;
}

void
board_video_paravirt_unpublish(void)
{
	if (gVTParavirtService != NULL) {
		gVTParavirtService->terminate(kIOServiceSynchronous);
		OSSafeReleaseNULL(gVTParavirtService);
		vtpv_log("vtpv: AppleVideoToolboxParavirtualizationDriver unpublished\n");
	}
}
