// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Qualcomm Venus / Iris2 VPU 2.0 video accelerator driver for SM8350 (Xiaomi Mi 11 / venus).
 *
 * Phase 1 (hardware bringup & HFI Gen1 system handshake):
 *   1. Read and validate split MDT firmware (vpu20_4v.mdt + vpu20_4v.bNN) from /fw (ramdisk or /darwin/fw).
 *   2. Allocate a contiguous 256 KiB uncached DMA block for HFI queue table + CMD/MSG/DBG rings + SFR
 *      and map a 256 MiB dynamic 4 KiB Stage-1 IOVA arena (0x25a00000..0x359fffff) in apps_smmu (SID 0x2100/0x400).
 *   3. Power up SM8350 video subsystem in strict order:
 *        RPMh (mmcx.lvl) -> GCC video clocks -> VIDEOCC critical clocks + video_pll0 (Lucid 5LPE 720 MHz)
 *        -> mvs0_clk_src RCG -> mvs0c_gdsc + gcc_video_axi0 + mvs0c_clk -> mvs0_gdsc + mvs0_clk -> VPU presets & SPI 174.
 *   4. Authenticate and start firmware via TrustZone PAS ID 9 (SCM_PAS_INIT_IMAGE / MEM_SETUP / AUTH_AND_RESET)
 *      followed by SCM_MP_VIDEO_VAR(0, 0x25800000, 0x01000000, 0x24800000).
 *   5. Boot the VPU Xtensa core, switch mvs0_gdsc to HW_CTL, start the HFI RX dispatcher thread,
 *      and perform HFI Gen1 SYS_INIT, SYS_IMAGE_VERSION query, and SYS_CODEC_POWER_PLANE_CTRL handshake.
 *
 * Phase 2 (HFI Gen1 hardware decode sessions & /dev/darwin-video):
 *   - Supports H.264, HEVC, and VP9 split-mode decoding (internal UBWC DPB on HFI_BUFFER_OUTPUT / stream_id 0,
 *     linear NV12 display frames on HFI_BUFFER_OUTPUT2 / stream_id 1).
 *   - Scatter-gather 4 KiB SMMU IOVA mapping over standard non-contiguous XNU kmem_alloc() pages
 *     (and arbitrary 4 KiB physical page lists for Phase 3 MiniIOSurface zero-copy integration).
 *   - Dynamic Resolution Change (SEQ_CHANGED -> SESSION_CONTINUE), automatic DPB buffer requeue,
 *     B-frame reordering & EOS drain, clean resource/buffer release, /dev/darwin-video ioctl interface,
 *     and built-in bit-exact H.264/HEVC self-test (video=3).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "cache.h"
#include "cmd_db.h"
#include "kernel.h"
#include "log.h"
#include "mdt.h"
#include "mmio.h"
#include "qcom_cc.h"
#include "rpmh.h"
#include "scm.h"
#include "smmu.h"
#include "time.h"
#include "video.h"
#include "video_hfi_gen1.h"

extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

extern lck_mtx_t darwin_smmu_lock;      /* board/soc.c: shared apps_smmu match & context allocator */

#define say darwin_say

/* ---- SM8350 hardware register offsets --------------------------------------------------- */

/* GCC video clocks & reset (base: darwin_board()->clocks.gcc = 0x00100000) */
#define GCC_VIDEO_BCR                   0x28000u
#define GCC_VIDEO_AHB_CBCR              0x28004u        /* critical AHB clock to VIDEOCC */
#define GCC_QMIP_VIDEO_CVP_AHB_CBCR     0x28008u
#define GCC_QMIP_VIDEO_VCODEC_AHB_CBCR  0x2800cu
#define GCC_VIDEO_AXI0_CBCR             0x28010u        /* external clock (BRANCH_HALT_SKIP); bit 2 = ARES */
#define GCC_VIDEO_XO_CBCR               0x28020u        /* critical XO clock to VIDEOCC */

/* VIDEOCC (base: darwin_board()->video.videocc = 0x0abf0000, size 0x10000) */
#define VCC_PLL0                        0x042cu         /* Lucid 5LPE PLL: default 720 MHz */
#define VCC_PLL_MODE                    0x00u           /* [0] OUTCTRL, [2] RESET_N, [23] UPDATE_BYPASS, [31] LOCK_DET */
#define VCC_PLL_L_VAL                   0x04u
#define VCC_PLL_CAL_L_VAL               0x08u
#define VCC_PLL_USER_CTL                0x0cu           /* [0] PLLOUT_MAIN */
#define VCC_PLL_USER_CTL_U              0x10u
#define VCC_PLL_USER_CTL_U1             0x14u
#define VCC_PLL_CONFIG_CTL              0x18u
#define VCC_PLL_CONFIG_CTL_U            0x1cu
#define VCC_PLL_CONFIG_CTL_U1           0x20u
#define VCC_PLL_TEST_CTL                0x24u
#define VCC_PLL_TEST_CTL_U              0x28u
#define VCC_PLL_TEST_CTL_U1             0x2cu
#define VCC_PLL_STATUS                  0x30u
#define VCC_PLL_OPMODE                  0x38u           /* 0 = STANDBY, 1 = RUN */
#define VCC_PLL_ALPHA_VAL               0x40u

#define VCC_MVS0_CLK_SRC                0x0b94u         /* RCG: parent 1 = VIDEO_PLL0_OUT_MAIN */
#define VCC_AHB_CLK_SRC                 0x0bd4u         /* RCG: parent 0 = BI_TCXO_AO */
#define VCC_MVS0C_BCR                   0x0bf4u
#define VCC_MVS0C_GDSCR                 0x0bf8u         /* controller GDSC (iris-ctl) */
#define VCC_MVS0C_CBCR                  0x0c34u         /* bit 2 = MVS0C_CLK_ARES */
#define VCC_MVS0C_DIV2_REG              0x0c54u         /* RO divider */
#define VCC_MVS0_BCR                    0x0d14u
#define VCC_MVS0_GDSCR                  0x0d18u         /* vcodec core GDSC (HW_CTRL_TRIGGER) */
#define VCC_MVS0_CBCR                   0x0d34u         /* voted/HWCG vcodec branch */
#define VCC_MVS0_DIV_REG                0x0d54u         /* RO divider */
#define VCC_AHB_CBCR                    0x0e58u         /* critical VIDEO_CC_AHB_CLK */
#define VCC_XO_CLK_SRC                  0x0eccu         /* RCG: parent 0 = BI_TCXO_AO */
#define VCC_XO_CBCR                     0x0eecu         /* critical VIDEO_CC_XO_CLK */
#define VCC_SLEEP_CBCR                  0x0f10u         /* VIDEO_CC_SLEEP_CLK */

/* VPU 2.0 register offsets (base: darwin_board()->video.vpu = 0x0aa00000, size 0x100000) */
#define VPU_CPU_CS                      0xa0000u
#define VPU_CPU_CS_A2HSOFTINTCLR        (VPU_CPU_CS + 0x01cu)
#define VPU_CPU_CS_CTRL_INIT            (VPU_CPU_CS + 0x048u)
#define VPU_CPU_CS_CTRL_STATUS          (VPU_CPU_CS + 0x04cu)
#define VPU_CPU_CS_QTBL_INFO            (VPU_CPU_CS + 0x050u)
#define VPU_CPU_CS_QTBL_ADDR            (VPU_CPU_CS + 0x054u)
#define VPU_CPU_CS_SCIACMDARG3          (VPU_CPU_CS + 0x058u)
#define VPU_CPU_CS_SFR_ADDR             (VPU_CPU_CS + 0x05cu)
#define VPU_CPU_CS_UC_REGION_ADDR       (VPU_CPU_CS + 0x064u)
#define VPU_CPU_CS_UC_REGION_SIZE       (VPU_CPU_CS + 0x068u)
#define VPU_CPU_CS_H2XSOFTINTEN         (VPU_CPU_CS + 0x148u)
#define VPU_CPU_IC_SOFTINT              (VPU_CPU_CS + 0x150u)
#define VPU_CPU_CS_AHB_BRIDGE_RESET     (VPU_CPU_CS + 0x160u)
#define VPU_CPU_CS_X2RPMH               (VPU_CPU_CS + 0x168u)

#define VPU_WRAPPER                     0xb0000u
#define VPU_WRAPPER_INTR_STATUS         (VPU_WRAPPER + 0x0cu)
#define VPU_WRAPPER_INTR_MASK           (VPU_WRAPPER + 0x10u)
#define VPU_WRAPPER_CORE_POWER_STATUS   (VPU_WRAPPER + 0x80u)
#define VPU_WRAPPER_CORE_CLK_CONFIG     (VPU_WRAPPER + 0x88u)

#define VPU_WRAPPER_TZ                  0xc0000u
#define VPU_WRAPPER_TZ_CPU_STATUS       (VPU_WRAPPER_TZ + 0x10u)

#define VPU_INTR_A2H                    (1u << 2)
#define VPU_INTR_WD                     (1u << 3)
#define VPU_CTRL_ERR_MASK               0xfeu

/* Non-secure VPU IOVA window (SM8350 DT non_secure_cb virtual-addr-pool: [0x25800000, 0xe0000000)) */
#define VIDEO_IOVA_START                 0x25800000u     /* L2[0x12c]: 2 MiB fixed HFI rings region */
#define VIDEO_IOVA_DYN_START             0x25a00000u     /* L2[0x12d..0x1ac]: 256 MiB dynamic 4 KiB arena */
#define VIDEO_IOVA_DYN_L3_COUNT         128u            /* 128 x 2 MiB = 256 MiB */
#define VIDEO_IOVA_TOTAL_L3_COUNT       (1u + VIDEO_IOVA_DYN_L3_COUNT)
#define VIDEO_IOVA_DYN_BYTES            (VIDEO_IOVA_DYN_L3_COUNT * 2u * 1024u * 1024u)
#define VIDEO_IOVA_GRANULE              16384u          /* 16 KiB (= 1 XNU page = 4 SMMU 4 KiB PTEs) */
#define VIDEO_IOVA_DYN_BLOCKS           (VIDEO_IOVA_DYN_BYTES / VIDEO_IOVA_GRANULE) /* 16384 blocks */
#define VIDEO_IOVA_BITMAP_WORDS         (VIDEO_IOVA_DYN_BLOCKS / 64u)               /* 256 words */
#define VIDEO_SMMU_TABLES_BYTES         (((2u + VIDEO_IOVA_TOTAL_L3_COUNT) * 4096u + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u))

#define VIDEO_TZ_CP_START               0x00000000u
#define VIDEO_TZ_CP_SIZE                0x25800000u
#define VIDEO_TZ_NONPIXEL_START         0x01000000u
#define VIDEO_TZ_NONPIXEL_SIZE          0x24800000u

/* SMMU Stage-1 4 KiB descriptor attributes (Normal Non-Cacheable, RW, Outer-Shareable, AF, nG) */
#define VIDEO_SMMU_SCTLR_ON             (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define VIDEO_SMMU_PTE_NC               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

/* RPMh nominal level for the shared SM8350 multimedia rail (mmcx.lvl). */
#define VIDEO_RAIL_LEVEL                256u            /* NOMINAL */
#define VIDEO_MDT_MAX_SEGMENTS          32u
#define VIDEO_MDT_MAX_HEADER            (64u * 1024u)

/* Session limits */
#define VIDEO_MAX_SESSIONS              8u
#define VIDEO_IN_SLOTS                  4u
#define VIDEO_IN_DEFAULT_BYTES          (256u * 1024u)
#define VIDEO_IN_MAX_BYTES              (4u * 1024u * 1024u)
#define VIDEO_MAX_DPB_SLOTS             24u
#define VIDEO_MAX_OUT_SLOTS             24u
#define VIDEO_READY_FIFO_CAP            32u
#define VIDEO_CMD_TIMEOUT_MS            2000u

/* ---- Driver & session state ------------------------------------------------------------- */

static LCK_GRP_DECLARE(video_lck_grp, "darwin-video");
static LCK_MTX_DECLARE(video_lock, &video_lck_grp);
static LCK_MTX_DECLARE(video_tx_lock, &video_lck_grp);
static LCK_MTX_DECLARE(video_sess_lock, &video_lck_grp);
static LCK_MTX_DECLARE(video_dev_lock, &video_lck_grp);

static int32_t video_mode;                      /* video=N: 0 off, 1 up, 2 teardown selftest, 3 decode selftest */
static volatile bool video_stopping;
static bool video_running;
static bool video_ready;
static bool video_irq_attached;
static bool video_pas_active;
static bool video_hwmode_on;
static bool video_pll0_enabled;
static bool video_rails_voted;
static bool video_dev_made;

/* MMIO mappings */
static vm_offset_t vpu_base;
static vm_offset_t videocc_base;
static vm_offset_t gcc_base;
static vm_offset_t rsc_base;
static const struct cmd_db_header *cmd_db_map;

static struct darwin_cc cc_gcc = { .name = "gcc" };
static struct darwin_cc cc_video = { .name = "videocc" };
static struct darwin_cc_journal cc_gcc_journal;
static struct darwin_cc_journal cc_video_journal;

static uint32_t rail_addrs[2];
static unsigned rail_count;

/* apps_smmu state for video non_secure_cb (SID 0x2100 / mask 0x400) + 256 MiB dynamic IOVA pool */
static struct {
	bool        found, on;
	uint32_t    page, pages, match, context;
	uint32_t    old_smr, old_s2cr, old_sctlr, old_cbar, old_cba2r;
	vm_offset_t smmu_base;                  /* full 1 MiB apps_smmu MMIO aperture (16 KiB aligned) */
	vm_offset_t smmu_global, smmu_second, smmu_cb;
	vm_offset_t tables;                     /* L1 + L2 + 129 x L3 (4 KiB each, 33 x 16 KiB pages) */
	uint64_t    iova_bitmap[VIDEO_IOVA_BITMAP_WORDS];
	uint32_t    iova_used_blocks;           /* active 16 KiB blocks in dynamic arena (leak detector) */
} vsmmu;

/* Contiguous uncached DMA block holding queue table + CMD/MSG/DBG rings + SFR */
static vm_offset_t hfi_dma_cached;
static vm_offset_t hfi_dma_wcomb;
static uint64_t    hfi_dma_phys;
static struct video_hfi_ring hfi_rings[VIDEO_HFI_Q_COUNT];

/* IRQ, RX thread & system handshake state */
static volatile uint32_t video_irq_count;
static volatile uint32_t video_irq_seen;
static volatile uint32_t video_wd_count;
static volatile bool video_rx_stop;
static volatile bool video_rx_running;
static volatile bool video_rx_exited;
static int video_sys_event;
static volatile bool video_sys_init_done;
static volatile bool video_sys_init_ok;
static volatile bool video_fw_ver_ok;
static struct video_hfi_sys_caps video_caps;
static char video_fw_version[VIDEO_HFI_FW_VERSION_MAX];
static char video_status_text[160] = "off";

/* Split MDT firmware cache (either zero-copy from ramdisk or heap-read from /darwin/fw) */
struct video_fw_seg {
	uint32_t        rel_offset;
	uint32_t        file_size;
	uint32_t        mem_size;
	uint64_t        alloc_size;
	const uint8_t  *data;
	bool            owned;
};

static struct {
	const uint8_t       *header;
	uint64_t             header_size;
	bool                 header_owned;
	uint32_t             span_size;
	uint32_t             seg_count;
	struct video_fw_seg  segs[VIDEO_MDT_MAX_SEGMENTS];
} vfw;

/* Scatter-gather SMMU-mapped DMA buffer backed by standard XNU kmem_alloc() pages */
struct video_sg_buf {
	vm_offset_t va;
	uint32_t    iova;
	uint32_t    alloc_size;                 /* 16 KiB-aligned kernel & IOVA allocation size */
	uint32_t    req_size;                   /* logical HFI buffer size advertised to VPU */
};

struct video_in_slot {
	struct video_sg_buf buf;
	bool                queued;
};

struct video_dpb_slot {
	struct video_sg_buf buf;
	bool                queued;
};

struct video_out_slot {
	struct video_sg_buf buf;
	bool                queued;
	bool                ready;
	uint64_t            pts;
	uint32_t            filled_len;
	uint32_t            offset;
	uint32_t            frame_width;
	uint32_t            frame_height;
	uint32_t            pic_type;
	uint32_t            flags;
};

struct darwin_video_session {
	lck_mtx_t                   lock;
	bool                        in_use;
	uint32_t                    session_id;
	uint32_t                    codec_api;          /* DARWIN_VIDEO_CODEC_* */
	uint32_t                    codec_hfi;          /* VIDEO_HFI_CODEC_* */
	uint32_t                    width;
	uint32_t                    height;
	uint32_t                    crop_left;
	uint32_t                    crop_top;
	uint32_t                    crop_width;
	uint32_t                    crop_height;
	struct video_vpu2_nv12_geom nv12;               /* linear output layout (NV12 8-bit or P010 10-bit) */
	uint32_t                    qc08c_bytes;        /* internal UBWC DPB size (QC08C 8-bit or TP10_UBWC 10-bit) */
	bool                        is_10bit;           /* true after 10-bit SEQ_CHANGED (TP10_UBWC DPB + linear P010) */

	bool                        hfi_opened;
	bool                        resources_loaded;
	bool                        started;
	bool                        first_drc_done;
	volatile bool               stopping;
	volatile bool               flushing;
	volatile bool               eos_sent;
	volatile bool               eos_reached;
	volatile uint32_t           fatal_err;

	/* Synchronous command completion tracking */
	uint32_t                    cmd_seq;
	uint32_t                    last_cmd_msg;
	uint32_t                    last_cmd_err;
	uint32_t                    flush_seq;
	uint32_t                    flush_err;

	/* Pending Dynamic Resolution Change parsed by RX thread */
	bool                        drc_pending;
	bool                        drc_in_progress;    /* serializes concurrent decode/pop/drain across DRC command sleeps */
	uint32_t                    drc_event_data1;
	struct video_hfi_seq_info   pending_seq;

	/* Internal HFI buffers */
	struct video_sg_buf         persist_buf;
	struct video_sg_buf         bin_buf;
	struct video_sg_buf         scratch1_buf;
	bool                        persist_set;
	bool                        bin_set;
	bool                        scratch1_set;

	/* Input, internal DPB (UBWC), and linear NV12 output pools */
	struct video_in_slot        in_slots[VIDEO_IN_SLOTS];
	struct video_dpb_slot       dpb_slots[VIDEO_MAX_DPB_SLOTS];
	uint32_t                    dpb_count;
	struct video_out_slot       out_slots[VIDEO_MAX_OUT_SLOTS];
	uint32_t                    out_count;

	/* FIFO of decoded NV12 output slot indices ready for caller pop */
	uint32_t                    ready_fifo[VIDEO_READY_FIFO_CAP];
	uint32_t                    ready_head;
	uint32_t                    ready_tail;
	uint32_t                    etb_done_count;
	uint32_t                    ftb_done_count;
};

static struct darwin_video_session video_sessions[VIDEO_MAX_SESSIONS];
static uint32_t video_next_session_id = 0x101u;
static struct darwin_video_session *video_dev_session;
static bool video_dev_opened;

/* ---- Forward declarations --------------------------------------------------------------- */

static bool video_hfi_send(const void *pkt, uint32_t size);
static void video_dev_register(void);
static void video_run_decode_selftest(void);

/* ---- Helpers ---------------------------------------------------------------------------- */

static void
video_set_status(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(video_status_text, sizeof(video_status_text), fmt, ap);
	va_end(ap);
}

static bool
poll_reg(vm_offset_t addr, uint32_t mask, uint32_t expect, uint32_t step_us, uint32_t timeout_us, uint32_t *last_out)
{
	uint32_t val = 0;

	for (uint32_t waited = 0;; waited += step_us) {
		val = rd(addr);
		if ((val & mask) == expect) {
			if (last_out != NULL) {
				*last_out = val;
			}
			return true;
		}
		if (waited >= timeout_us) {
			if (last_out != NULL) {
				*last_out = val;
			}
			return false;
		}
		delay_for_interval(step_us, NSEC_PER_USEC);
	}
}

static uint32_t
video_codec_to_hfi(uint32_t codec_api)
{
	switch (codec_api) {
	case DARWIN_VIDEO_CODEC_H264: return VIDEO_HFI_CODEC_H264;
	case DARWIN_VIDEO_CODEC_HEVC: return VIDEO_HFI_CODEC_HEVC;
	case DARWIN_VIDEO_CODEC_VP9:  return VIDEO_HFI_CODEC_VP9;
	default:                      return 0;
	}
}

/* ---- Firmware file reading (ramdisk first, /darwin/<dir>/<name> VFS fallback) ----------- */

static const uint8_t *
video_read_file(const char *dir, const char *name, uint64_t *size_out, bool *owned_out)
{
	const uint8_t *ram;
	char path[160];
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	vfs_context_t ctx;
	uint8_t *buf;
	int resid = 0;

	*size_out = 0;
	*owned_out = false;

	ram = darwin_image_file(dir, name, size_out, NULL);
	if (ram != NULL) {
		return ram;
	}

	if ((size_t)snprintf(path, sizeof(path), "/darwin/%s/%s", dir, name) >= sizeof(path)) {
		return NULL;
	}
	ctx = vfs_context_kernel();
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return NULL;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > 4u * 1024u * 1024u) {
		vnode_put(vp);
		return NULL;
	}
	buf = (uint8_t *)kalloc_data((vm_size_t)va.va_data_size, Z_WAITOK);
	if (buf == NULL) {
		vnode_put(vp);
		return NULL;
	}
	if (vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)va.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) != 0 || resid != 0) {
		kfree_data(buf, (vm_size_t)va.va_data_size);
		vnode_put(vp);
		return NULL;
	}
	vnode_put(vp);
	*size_out = va.va_data_size;
	*owned_out = true;
	return buf;
}

static void
video_fw_release(void)
{
	for (uint32_t i = 0; i < vfw.seg_count; i++) {
		if (vfw.segs[i].owned && vfw.segs[i].data != NULL) {
			void *p = (void *)(uintptr_t)vfw.segs[i].data;
			kfree_data(p, (vm_size_t)vfw.segs[i].alloc_size);
		}
	}
	if (vfw.header_owned && vfw.header != NULL) {
		void *p = (void *)(uintptr_t)vfw.header;
		kfree_data(p, (vm_size_t)vfw.header_size);
	}
	bzero(&vfw, sizeof(vfw));
}

static bool
video_fw_prepare(void)
{
	const struct darwin_board *b = darwin_board();
	char fname[64];
	uint32_t count, hashes = 0;
	uint64_t min_pa = ~0ull, max_end = 0;
	bool reloc = false;

	if (b->video.firmware == NULL || b->video.image == NULL || b->video.memory == 0 || b->video.memory_size == 0) {
		say("video: board.dts lacks video firmware/memory fields\n");
		return false;
	}

	snprintf(fname, sizeof(fname), "%s.mdt", b->video.image);
	vfw.header = video_read_file(b->video.firmware, fname, &vfw.header_size, &vfw.header_owned);
	if (vfw.header == NULL) {
		say("video: firmware header %s/%s not found\n", b->video.firmware, fname);
		return false;
	}

	count = mdt_segment_count(vfw.header, vfw.header_size, VIDEO_MDT_MAX_SEGMENTS, VIDEO_MDT_MAX_HEADER);
	if (count == 0 || !mdt_header_whole(vfw.header, count, vfw.header_size, &hashes)) {
		say("video: %s failed MDT header validation (size %llu, count %u, hashes %u)\n",
		    fname, vfw.header_size, count, hashes);
		goto fail;
	}

	for (uint32_t i = 0; i < count; i++) {
		struct elf_segment seg;
		mdt_segment(vfw.header, i, &seg);
		if (!mdt_loaded(&seg)) {
			continue;
		}
		if (seg.flags & (1u << 27)) {
			reloc = true;
		}
		if ((uint64_t)seg.paddr < min_pa) {
			min_pa = seg.paddr;
		}
		if ((uint64_t)seg.paddr + seg.memory_size > max_end) {
			max_end = (uint64_t)seg.paddr + seg.memory_size;
		}
	}
	if (min_pa == ~0ull || max_end <= min_pa) {
		say("video: %s has no loadable ELF segments\n", fname);
		goto fail;
	}

	uint64_t base_ref = reloc ? min_pa : b->video.memory;
	uint64_t span = ((max_end - base_ref) + 0xfffu) & ~0xfffull;
	if (span == 0 || span > b->video.memory_size) {
		say("video: %s span %#llx exceeds reserved region %#x (reloc=%d, min_pa=%#llx)\n",
		    fname, span, b->video.memory_size, reloc, min_pa);
		goto fail;
	}
	vfw.span_size = (uint32_t)span;

	for (uint32_t i = 0; i < count; i++) {
		struct elf_segment seg;
		mdt_segment(vfw.header, i, &seg);
		if (!mdt_loaded(&seg)) {
			continue;
		}
		if (!mdt_within(&seg, base_ref, b->video.memory_size) || vfw.seg_count >= VIDEO_MDT_MAX_SEGMENTS) {
			say("video: segment %u out of bounds (pa=%#x msz=%#x)\n", i, seg.paddr, seg.memory_size);
			goto fail;
		}
		uint32_t rel_off = (uint32_t)((uint64_t)seg.paddr - base_ref);
		for (uint32_t j = 0; j < vfw.seg_count; j++) {
			if (!mdt_apart(rel_off, seg.memory_size, vfw.segs[j].rel_offset, vfw.segs[j].mem_size)) {
				say("video: segment %u overlaps segment %u\n", i, j);
				goto fail;
			}
		}
		struct video_fw_seg *dst = &vfw.segs[vfw.seg_count++];
		dst->rel_offset = rel_off;
		dst->file_size = seg.file_size;
		dst->mem_size = seg.memory_size;
		if (seg.file_size != 0) {
			uint64_t got = 0;
			snprintf(fname, sizeof(fname), "%s.b%02u", b->video.image, i);
			dst->data = video_read_file(b->video.firmware, fname, &got, &dst->owned);
			dst->alloc_size = got;
			if (dst->data == NULL || got < seg.file_size) {
				say("video: segment file %s/%s missing or short (%llu < %u)\n",
				    b->video.firmware, fname, got, seg.file_size);
				goto fail;
			}
		}
	}

	say("video: %s.mdt verified: %u loadable segments, span %#x / %#x (reloc=%d, hashes=%u)\n",
	    b->video.image, vfw.seg_count, vfw.span_size, b->video.memory_size, reloc, hashes);
	return true;

fail:
	video_fw_release();
	return false;
}

/* ---- RPMh multimedia power rail (mmcx.lvl) ---------------------------------------------- */
/*
 * SM8350 videocc and its mvs0c/mvs0 GDSCs sit on the shared MMCX rail (mmcx.lvl),
 * which ALSO powers MDSS/DISPCC (active OLED display scanout) and CAMCC (camera).
 * Because APPS RSC DRV 2 has no per-driver refcounting, we vote mmcx.lvl up to NOMINAL
 * before touching VIDEOCC, and NEVER drop mmcx.lvl (nor mx.lvl) back to 0 on teardown:
 * collapsing mvs0_gdsc + mvs0c_gdsc + video_pll0 + VIDEOCC/GCC video clocks already cuts
 * all VPU power while keeping the live MDSS display rail intact.
 */

static int
video_rail_level_index(const char *name, uint32_t target_level, uint32_t *addr_out)
{
	const struct darwin_board *b = darwin_board();
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t addr;

	if (cmd_db_map == NULL) {
		cmd_db_map = (const struct cmd_db_header *)ml_io_map_unmappable(b->rpmh.cmd_db, b->rpmh.cmd_db_size,
		    VM_WIMG_WCOMB);
		if (cmd_db_map == NULL) {
			return -1;
		}
	}
	addr = darwin_cmd_db_levels(cmd_db_map, b->rpmh.cmd_db_size, name, levels, 16, &count);
	if (addr == 0 || count == 0) {
		return -1;
	}
	*addr_out = addr;
	for (unsigned i = 0; i < count; i++) {
		if (levels[i] >= target_level) {
			return (int)i;
		}
	}
	return (int)(count - 1u);
}

static bool
video_rails_set(bool on, bool leaving)
{
	const struct darwin_board *b = darwin_board();
	uint32_t vals[2] = { 0, 0 };
	const char *problem;

	if (rsc_base == 0) {
		rsc_base = ml_io_map(b->rpmh.rsc, 0x10000);
		if (rsc_base == 0) {
			say("video: failed to map RPMh RSC %#x\n", b->rpmh.rsc);
			return false;
		}
	}

	if (!on) {
		video_rails_voted = false;
		return true;
	}

	uint32_t addr = 0;
	int idx = video_rail_level_index("mmcx.lvl", VIDEO_RAIL_LEVEL, &addr);
	rail_count = 0;
	if (idx >= 0) {
		rail_addrs[0] = addr;
		vals[0] = (uint32_t)idx;
		rail_count = 1;
		say("video: RPMh mmcx.lvl (%#x) -> corner idx %d\n", addr, idx);
	} else {
		say("video: RPMh mmcx.lvl not found in cmd_db (continuing)\n");
		return true;
	}

	problem = darwin_rpmh_send_shared(rsc_base, b->rpmh.tcs_offset, rail_addrs, vals, rail_count, leaving);
	if (problem != NULL) {
		say("video: RPMh mmcx.lvl vote (on) failed: %s\n", problem);
		return false;
	}
	video_rails_voted = true;
	return true;
}

/* ---- apps_smmu 4 KiB Stage-1 mapping & 256 MiB dynamic IOVA allocator ------------------- */

static inline uint64_t *
video_smmu_l3_table(uint32_t l3_index)
{
	return (uint64_t *)(vsmmu.tables + (2u + l3_index) * 4096u);
}

/* Caller holds darwin_smmu_lock. */
static void
video_smmu_tlb_flush_locked(void)
{
	wr(vsmmu.smmu_cb + SMMU_CB_TLBIASID, vsmmu.context);
	wr(vsmmu.smmu_cb + SMMU_CB_TLBSYNC, 1u);
	(void)poll_reg(vsmmu.smmu_cb + SMMU_CB_TLBSTATUS, 1u, 0u, 10u, 20000u, NULL);
}

/* Caller holds darwin_smmu_lock. Returns starting 16 KiB block index, or ~0u if full. */
static uint32_t
video_iova_alloc_blocks_locked(uint32_t blocks)
{
	uint32_t run = 0, start = 0;

	if (blocks == 0 || blocks > VIDEO_IOVA_DYN_BLOCKS) {
		return ~0u;
	}
	for (uint32_t i = 0; i < VIDEO_IOVA_DYN_BLOCKS; i++) {
		bool busy = ((vsmmu.iova_bitmap[i >> 6] >> (i & 63u)) & 1ull) != 0;
		if (!busy) {
			if (run == 0) {
				start = i;
			}
			run++;
			if (run == blocks) {
				for (uint32_t j = start; j < start + blocks; j++) {
					vsmmu.iova_bitmap[j >> 6] |= (1ull << (j & 63u));
				}
				vsmmu.iova_used_blocks += blocks;
				return start;
			}
		} else {
			run = 0;
		}
	}
	return ~0u;
}

static void
video_iova_free_blocks_locked(uint32_t start, uint32_t blocks)
{
	for (uint32_t j = start; j < start + blocks; j++) {
		vsmmu.iova_bitmap[j >> 6] &= ~(1ull << (j & 63u));
	}
	vsmmu.iova_used_blocks -= blocks;
}

/* Map a scatter-gather array of 4 KiB physical pages into the dynamic VPU IOVA arena (for P3 MiniIOSurface). */
static bool __attribute__((unused))
video_iova_map_phys4k(const uint64_t *phys_4k, uint32_t num_4k_pages, uint32_t *iova_out)
{
	uint32_t blocks = (num_4k_pages + 3u) / 4u;
	uint32_t start_blk;

	if (!vsmmu.on || phys_4k == NULL || num_4k_pages == 0 || iova_out == NULL) {
		return false;
	}
	lck_mtx_lock(&darwin_smmu_lock);
	if (!vsmmu.on) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	start_blk = video_iova_alloc_blocks_locked(blocks);
	if (start_blk == ~0u) {
		lck_mtx_unlock(&darwin_smmu_lock);
		say("video: dynamic IOVA arena exhausted (need %u blocks, used %u/%u)\n",
		    blocks, vsmmu.iova_used_blocks, VIDEO_IOVA_DYN_BLOCKS);
		return false;
	}

	uint32_t base_4k = start_blk * 4u;
	uint32_t first_l3 = 1u + (base_4k / 512u);
	uint32_t last_l3 = 1u + ((base_4k + blocks * 4u - 1u) / 512u);
	for (uint32_t p = 0; p < blocks * 4u; p++) {
		uint32_t idx = base_4k + p;
		uint64_t *l3 = video_smmu_l3_table(1u + (idx / 512u));
		l3[idx % 512u] = (p < num_4k_pages) ? ((phys_4k[p] & ~0xfffull) | VIDEO_SMMU_PTE_NC) : 0ull;
	}
	darwin_cache_clean((uintptr_t)video_smmu_l3_table(first_l3),
	    (uintptr_t)video_smmu_l3_table(last_l3) + 4096u);
	video_smmu_tlb_flush_locked();
	lck_mtx_unlock(&darwin_smmu_lock);

	*iova_out = VIDEO_IOVA_DYN_START + start_blk * VIDEO_IOVA_GRANULE;
	return true;
}

/* Map a wired kernel allocation (16 KiB-aligned size) as contiguous VPU IOVA using 4 KiB PTEs. */
static bool
video_iova_map_kva(vm_offset_t kva, uint32_t size, uint32_t *iova_out)
{
	uint32_t blocks = (size + VIDEO_IOVA_GRANULE - 1u) / VIDEO_IOVA_GRANULE;
	uint32_t start_blk;

	if (!vsmmu.on || kva == 0 || size == 0 || iova_out == NULL) {
		return false;
	}
	lck_mtx_lock(&darwin_smmu_lock);
	if (!vsmmu.on) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	start_blk = video_iova_alloc_blocks_locked(blocks);
	if (start_blk == ~0u) {
		lck_mtx_unlock(&darwin_smmu_lock);
		say("video: dynamic IOVA arena exhausted (need %u blocks, used %u/%u)\n",
		    blocks, vsmmu.iova_used_blocks, VIDEO_IOVA_DYN_BLOCKS);
		return false;
	}

	uint32_t base_4k = start_blk * 4u;
	uint32_t first_l3 = 1u + (base_4k / 512u);
	uint32_t last_l3 = 1u + ((base_4k + blocks * 4u - 1u) / 512u);
	for (uint32_t b = 0; b < blocks; b++) {
		uint64_t pa = kvtophys(kva + (vm_offset_t)b * VIDEO_IOVA_GRANULE);
		if (pa == 0) {
			/* Roll back on impossible physical lookup failure. */
			for (uint32_t r = 0; r < b * 4u; r++) {
				uint32_t idx = base_4k + r;
				video_smmu_l3_table(1u + (idx / 512u))[idx % 512u] = 0ull;
			}
			video_iova_free_blocks_locked(start_blk, blocks);
			lck_mtx_unlock(&darwin_smmu_lock);
			return false;
		}
		for (uint32_t sub = 0; sub < 4u; sub++) {
			uint32_t idx = base_4k + b * 4u + sub;
			video_smmu_l3_table(1u + (idx / 512u))[idx % 512u] =
			    ((pa + (uint64_t)sub * 4096ull) & ~0xfffull) | VIDEO_SMMU_PTE_NC;
		}
	}
	darwin_cache_clean((uintptr_t)video_smmu_l3_table(first_l3),
	    (uintptr_t)video_smmu_l3_table(last_l3) + 4096u);
	video_smmu_tlb_flush_locked();
	lck_mtx_unlock(&darwin_smmu_lock);

	*iova_out = VIDEO_IOVA_DYN_START + start_blk * VIDEO_IOVA_GRANULE;
	return true;
}

static void
video_iova_unmap(uint32_t iova, uint32_t size)
{
	uint32_t blocks = (size + VIDEO_IOVA_GRANULE - 1u) / VIDEO_IOVA_GRANULE;
	uint32_t start_blk;

	if (iova < VIDEO_IOVA_DYN_START || iova >= VIDEO_IOVA_DYN_START + VIDEO_IOVA_DYN_BYTES || blocks == 0) {
		return;
	}
	start_blk = (iova - VIDEO_IOVA_DYN_START) / VIDEO_IOVA_GRANULE;
	if (start_blk + blocks > VIDEO_IOVA_DYN_BLOCKS) {
		return;
	}

	lck_mtx_lock(&darwin_smmu_lock);
	uint32_t base_4k = start_blk * 4u;
	uint32_t first_l3 = 1u + (base_4k / 512u);
	uint32_t last_l3 = 1u + ((base_4k + blocks * 4u - 1u) / 512u);
	for (uint32_t p = 0; p < blocks * 4u; p++) {
		uint32_t idx = base_4k + p;
		video_smmu_l3_table(1u + (idx / 512u))[idx % 512u] = 0ull;
	}
	if (vsmmu.on && vsmmu.smmu_cb != 0) {
		darwin_cache_clean((uintptr_t)video_smmu_l3_table(first_l3),
		    (uintptr_t)video_smmu_l3_table(last_l3) + 4096u);
		video_smmu_tlb_flush_locked();
	}
	video_iova_free_blocks_locked(start_blk, blocks);
	lck_mtx_unlock(&darwin_smmu_lock);
}

/* Allocate a scatter-gather SMMU-mapped DMA buffer backed by non-contiguous XNU pages. */
static bool
video_sg_alloc(struct video_sg_buf *buf, uint32_t req_size)
{
	uint32_t alloc_size;
	vm_offset_t va = 0;

	bzero(buf, sizeof(*buf));
	if (req_size == 0) {
		return false;
	}
	alloc_size = (req_size + (uint32_t)PAGE_SIZE - 1u) & ~((uint32_t)PAGE_SIZE - 1u);
	if (kmem_alloc(kernel_map, &va, alloc_size, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("video: kmem_alloc(%u bytes) failed\n", alloc_size);
		return false;
	}
	/* Flush zeroed pages to RAM so no stale dirty lines can evict over VPU DMA writes. */
	darwin_cache_flush(va, va + alloc_size);

	if (!video_iova_map_kva(va, alloc_size, &buf->iova)) {
		kmem_free(kernel_map, va, alloc_size);
		return false;
	}
	buf->va = va;
	buf->alloc_size = alloc_size;
	buf->req_size = req_size;
	return true;
}

static void
video_sg_free(struct video_sg_buf *buf)
{
	if (buf == NULL || buf->va == 0) {
		return;
	}
	video_iova_unmap(buf->iova, buf->alloc_size);
	kmem_free(kernel_map, buf->va, buf->alloc_size);
	bzero(buf, sizeof(*buf));
}

static bool
video_smmu_setup(void)
{
	const struct darwin_board *b = darwin_board();
	uint16_t sid = b->smmu.video_stream[0];
	uint16_t mask = b->smmu.video_stream[1];
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;
	uint64_t *l1, *l2, *l3_hfi, ttbr0;
	uint32_t sees;
	bool ok = false;

	if (b->smmu.apps == 0 || sid == 0) {
		say("video: soc.dtsi lacks apps_smmu or video-stream\n");
		return false;
	}

	/* Allocate contiguous DMA memory for HFI queue table + 3 rings + SFR (256 KiB). */
	if (hfi_dma_cached == 0) {
		if (kmem_alloc_contig(kernel_map, &hfi_dma_cached, VIDEO_HFI_DMA_TOTAL_BYTES, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			say("video: failed to allocate %u KiB contiguous HFI DMA buffer\n",
			    VIDEO_HFI_DMA_TOTAL_BYTES / 1024u);
			return false;
		}
		darwin_cache_flush(hfi_dma_cached, hfi_dma_cached + VIDEO_HFI_DMA_TOTAL_BYTES);
		hfi_dma_phys = kvtophys(hfi_dma_cached);
		hfi_dma_wcomb = ml_io_map_wcomb(hfi_dma_phys, VIDEO_HFI_DMA_TOTAL_BYTES);
		if (hfi_dma_wcomb == 0) {
			say("video: failed to map HFI DMA buffer write-combine (pa=%#llx)\n", hfi_dma_phys);
			kmem_free(kernel_map, hfi_dma_cached, VIDEO_HFI_DMA_TOTAL_BYTES);
			hfi_dma_cached = 0;
			return false;
		}
	}

	video_hfi_rings_init((volatile uint8_t *)hfi_dma_wcomb, VIDEO_IOVA_START, hfi_rings);

	lck_mtx_lock(&darwin_smmu_lock);

	if (vsmmu.smmu_base == 0) {
		vsmmu.smmu_base = ml_io_map(b->smmu.apps, 0x100000);
		if (vsmmu.smmu_base == 0) {
			say("video: failed to map apps_smmu aperture %#x\n", b->smmu.apps);
			goto out_unlock;
		}
		vsmmu.smmu_global = vsmmu.smmu_base;
	}

	scr0 = rd(vsmmu.smmu_global + SMMU_SCR0);
	idr0 = rd(vsmmu.smmu_global + SMMU_IDR0);
	idr1 = rd(vsmmu.smmu_global + SMMU_IDR1);
	matches = idr0 & 0xffu;
	contexts = idr1 & 0xffu;
	if (scr0 & (1u << 3)) {
		say("video: apps_smmu uses 16-bit EXIDS; unsupported\n");
		goto out_unlock;
	}
	vsmmu.page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	vsmmu.pages = 2u << ((idr1 >> 28) & 7u);
	if (2u * vsmmu.pages * vsmmu.page != 0x100000u) {
		say("video: unexpected apps_smmu geometry (page=%#x pages=%u)\n", vsmmu.page, vsmmu.pages);
		goto out_unlock;
	}
	vsmmu.smmu_second = vsmmu.smmu_base + vsmmu.page;

	vsmmu.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00u; n++) {
		uint32_t smr = rd(vsmmu.smmu_global + SMMU_SMR(n));
		uint32_t s2cr = rd(vsmmu.smmu_global + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fffu;
		uint32_t smask = (smr >> 16) & 0x7fffu;

		if (smr >> 31) {
			used[s2cr & 0xffu] = true;
			if (((stream ^ sid) & ~(smask | mask)) == 0) {
				say("video: apps_smmu SMR[%u] already matches sid %#x (smr=%#x s2cr=%#x)\n",
				    n, sid, smr, s2cr);
				goto out_unlock;
			}
		} else if (vsmmu.match == ~0u) {
			vsmmu.match = n;
			vsmmu.old_smr = smr;
			vsmmu.old_s2cr = s2cr;
		}
	}

	/* Find a free context bank whose SCTLR.M is off (offsets inside the 1 MiB aperture). */
	vsmmu.context = ~0u;
	for (uint32_t cb = 0; cb < contexts; cb++) {
		if (used[cb]) {
			continue;
		}
		vm_offset_t cb_va = vsmmu.smmu_base + (vsmmu.pages + cb) * vsmmu.page;
		uint32_t sctlr = rd(cb_va + SMMU_CB_SCTLR);
		if ((sctlr & 1u) == 0) {
			vsmmu.context = cb;
			vsmmu.smmu_cb = cb_va;
			vsmmu.old_sctlr = sctlr;
			vsmmu.old_cbar = rd(vsmmu.smmu_second + SMMU_CBAR(cb));
			vsmmu.old_cba2r = rd(vsmmu.smmu_second + SMMU_CBA2R(cb));
			break;
		}
	}
	if (vsmmu.match == ~0u || vsmmu.context == ~0u) {
		say("video: no free apps_smmu match (%u) or context (%u)\n", vsmmu.match, vsmmu.context);
		goto out_unlock;
	}

	/*
	 * Pre-allocate L1 + L2 + 129 x L3 (4 KiB tables = 524 KiB, rounded to 33 x 16 KiB pages):
	 *   - L3[0]      covers 0x25800000..0x259fffff (2 MiB fixed HFI queue + ring + SFR window)
	 *   - L3[1..128] covers 0x25a00000..0x359fffff (256 MiB dynamic scatter-gather IOVA arena)
	 */
	if (vsmmu.tables == 0) {
		if (kmem_alloc_contig(kernel_map, &vsmmu.tables, VIDEO_SMMU_TABLES_BYTES, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			say("video: failed to allocate %u KiB apps_smmu page tables\n",
			    VIDEO_SMMU_TABLES_BYTES / 1024u);
			goto out_unlock;
		}
	}
	bzero((void *)vsmmu.tables, VIDEO_SMMU_TABLES_BYTES);
	bzero(vsmmu.iova_bitmap, sizeof(vsmmu.iova_bitmap));
	vsmmu.iova_used_blocks = 0;

	l1 = (uint64_t *)(vsmmu.tables + 0x0000u);
	l2 = (uint64_t *)(vsmmu.tables + 0x1000u);
	l1[(VIDEO_IOVA_START >> 30) & 0x1ffu] = kvtophys((vm_offset_t)l2) | 3ull;

	uint32_t l2_start = (VIDEO_IOVA_START >> 21) & 0x1ffu;
	for (uint32_t k = 0; k < VIDEO_IOVA_TOTAL_L3_COUNT; k++) {
		l2[l2_start + k] = kvtophys((vm_offset_t)video_smmu_l3_table(k)) | 3ull;
	}
	l3_hfi = video_smmu_l3_table(0);
	for (uint32_t pg = 0; pg < VIDEO_HFI_DMA_TOTAL_BYTES / 4096u; pg++) {
		uint32_t idx = ((VIDEO_IOVA_START >> 12) & 0x1ffu) + pg;
		l3_hfi[idx] = (hfi_dma_phys + (uint64_t)pg * 4096ull) | VIDEO_SMMU_PTE_NC;
	}
	darwin_cache_flush(vsmmu.tables, vsmmu.tables + VIDEO_SMMU_TABLES_BYTES);

	ttbr0 = kvtophys(vsmmu.tables) | ((uint64_t)vsmmu.context << 48);
	sees = (1u << 31) | ((uint32_t)mask << 16) | sid;

	wr(vsmmu.smmu_cb + SMMU_CB_SCTLR, 0);
	wr(vsmmu.smmu_second + SMMU_CBA2R(vsmmu.context), SMMU_CBA2R_64_BIT);
	wr(vsmmu.smmu_second + SMMU_CBAR(vsmmu.context), SMMU_CBAR_STAGE_1);
	wr(vsmmu.smmu_cb + SMMU_CB_TCR2, SMMU_TCR2);
	wr(vsmmu.smmu_cb + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(vsmmu.smmu_cb + SMMU_CB_TTBR0, (uint32_t)ttbr0);
	wr(vsmmu.smmu_cb + SMMU_CB_TTBR0 + 4u, (uint32_t)(ttbr0 >> 32));
	wr(vsmmu.smmu_cb + SMMU_CB_TTBR1, 0);
	wr(vsmmu.smmu_cb + SMMU_CB_TTBR1 + 4u, 0);
	wr(vsmmu.smmu_cb + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(vsmmu.smmu_cb + SMMU_CB_MAIR1, 0);
	wr(vsmmu.smmu_cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(vsmmu.smmu_cb + SMMU_CB_TLBIASID, vsmmu.context);
	wr(vsmmu.smmu_cb + SMMU_CB_TLBSYNC, 1u);
	if (!poll_reg(vsmmu.smmu_cb + SMMU_CB_TLBSTATUS, 1u, 0u, 100u, 100000u, NULL)) {
		say("video: apps_smmu CB%u TLBSYNC timed out\n", vsmmu.context);
		goto out_unlock;
	}
	wr(vsmmu.smmu_cb + SMMU_CB_SCTLR, VIDEO_SMMU_SCTLR_ON);
	wr(vsmmu.smmu_global + SMMU_S2CR(vsmmu.match), vsmmu.context);
	wr(vsmmu.smmu_global + SMMU_SMR(vsmmu.match), sees);
	darwin_barrier();

	if (rd(vsmmu.smmu_global + SMMU_SMR(vsmmu.match)) != sees ||
	    (rd(vsmmu.smmu_global + SMMU_S2CR(vsmmu.match)) & 0x300ffu) != vsmmu.context ||
	    !(rd(vsmmu.smmu_cb + SMMU_CB_SCTLR) & 1u)) {
		say("video: apps_smmu register readback mismatch for CB%u SMR[%u]\n", vsmmu.context, vsmmu.match);
		wr(vsmmu.smmu_global + SMMU_SMR(vsmmu.match), vsmmu.old_smr);
		wr(vsmmu.smmu_global + SMMU_S2CR(vsmmu.match), vsmmu.old_s2cr);
		wr(vsmmu.smmu_cb + SMMU_CB_SCTLR, vsmmu.old_sctlr);
		goto out_unlock;
	}

	vsmmu.found = true;
	vsmmu.on = true;
	ok = true;
	say("video: apps_smmu SMR[%u] sid=%#x mask=%#x -> CB%u (HFI %#x, dyn %#x..%#x [%u MiB])\n",
	    vsmmu.match, sid, mask, vsmmu.context, VIDEO_IOVA_START,
	    VIDEO_IOVA_DYN_START, VIDEO_IOVA_DYN_START + VIDEO_IOVA_DYN_BYTES - 1u,
	    VIDEO_IOVA_DYN_BYTES >> 20);

out_unlock:
	lck_mtx_unlock(&darwin_smmu_lock);
	return ok;
}

static bool
video_smmu_check_faults(const char *tag)
{
	uint32_t fsr, sgfsr;

	if (!vsmmu.on || vsmmu.smmu_cb == 0) {
		return true;
	}
	fsr = rd(vsmmu.smmu_cb + SMMU_CB_FSR);
	sgfsr = rd(vsmmu.smmu_global + SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) != 0 || sgfsr != 0) {
		uint64_t far = ((uint64_t)rd(vsmmu.smmu_cb + SMMU_CB_FAR + 4u) << 32) |
		    rd(vsmmu.smmu_cb + SMMU_CB_FAR);
		say("video: SMMU FAULT (%s): CB%u fsr=%#x far=%#llx fsynr0=%#x sgfsr=%#x sgfsynr1=%#x\n",
		    tag, vsmmu.context, fsr, far, rd(vsmmu.smmu_cb + SMMU_CB_FSYNR0),
		    sgfsr, rd(vsmmu.smmu_global + SMMU_SGFSYNR1));
		return false;
	}
	say("video: SMMU clean (%s): CB%u fsr=%#x sgfsr=0 dyn_used=%u\n",
	    tag, vsmmu.context, fsr, vsmmu.iova_used_blocks);
	return true;
}

static void
video_smmu_teardown(bool leaving)
{
	bool locked = !leaving && ml_get_interrupts_enabled();

	if (locked) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	if (vsmmu.on && vsmmu.smmu_global != 0 && vsmmu.smmu_cb != 0) {
		(void)video_smmu_check_faults("teardown");
		wr(vsmmu.smmu_global + SMMU_SMR(vsmmu.match), vsmmu.old_smr);
		wr(vsmmu.smmu_global + SMMU_S2CR(vsmmu.match), vsmmu.old_s2cr);
		wr(vsmmu.smmu_cb + SMMU_CB_SCTLR, 0);
		wr(vsmmu.smmu_cb + SMMU_CB_FSR, SMMU_FSR_ALL);
		wr(vsmmu.smmu_cb + SMMU_CB_TLBIASID, vsmmu.context);
		wr(vsmmu.smmu_cb + SMMU_CB_TLBSYNC, 1u);
		(void)poll_reg(vsmmu.smmu_cb + SMMU_CB_TLBSTATUS, 1u, 0u, 100u, 10000u, NULL);
		wr(vsmmu.smmu_second + SMMU_CBA2R(vsmmu.context), vsmmu.old_cba2r);
		wr(vsmmu.smmu_second + SMMU_CBAR(vsmmu.context), vsmmu.old_cbar);
		wr(vsmmu.smmu_cb + SMMU_CB_SCTLR, vsmmu.old_sctlr);
		darwin_barrier();
		vsmmu.on = false;
		vsmmu.found = false;
		vsmmu.smmu_cb = 0;
	}
	if (locked) {
		lck_mtx_unlock(&darwin_smmu_lock);
	}
}

/* ---- SM8350 videocc Lucid 5LPE PLL0, clocks, and GDSCs ---------------------------------- */

static bool
video_pll0_up(void)
{
	vm_offset_t pll = videocc_base + VCC_PLL0;
	uint32_t mode = rd(pll + VCC_PLL_MODE);

	if ((mode & (1u << 31)) && (mode & 1u)) {
		say("video: video_pll0 already locked (mode=%#x l=%#x)\n", mode, rd(pll + VCC_PLL_L_VAL));
		return true;
	}

	/* SM8350 video_pll0 default config: L=0x25, ALPHA=0x8000 -> 37.5 * 19.2 MHz = 720 MHz */
	wr(pll + VCC_PLL_L_VAL, 0x25u);
	wr(pll + VCC_PLL_ALPHA_VAL, 0x8000u);
	wr(pll + VCC_PLL_CONFIG_CTL, 0x20485699u);
	wr(pll + VCC_PLL_CONFIG_CTL_U, 0x00002261u);
	wr(pll + VCC_PLL_CONFIG_CTL_U1, 0x2a9a699cu);
	wr(pll + VCC_PLL_TEST_CTL, 0x00000000u);
	wr(pll + VCC_PLL_TEST_CTL_U, 0x00000000u);
	wr(pll + VCC_PLL_TEST_CTL_U1, 0x01800000u);
	wr(pll + VCC_PLL_USER_CTL, 0x00000000u);
	wr(pll + VCC_PLL_USER_CTL_U, 0x00000805u);
	wr(pll + VCC_PLL_USER_CTL_U1, 0x00000000u);

	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) | (1u << 23));
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) & ~1u);
	wr(pll + VCC_PLL_OPMODE, 0u);
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) | (1u << 2));
	video_pll0_enabled = true;

	wr(pll + VCC_PLL_OPMODE, 1u);
	if (!poll_reg(pll + VCC_PLL_MODE, 1u << 31, 1u << 31, 10u, 2000u, &mode)) {
		say("video: video_pll0 failed to lock (mode=%#x status=%#x)\n", mode, rd(pll + VCC_PLL_STATUS));
		return false;
	}
	wr(pll + VCC_PLL_USER_CTL, rd(pll + VCC_PLL_USER_CTL) | 1u);
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) | 1u);
	darwin_barrier();
	say("video: video_pll0 locked at 720 MHz (mode=%#x user_ctl=%#x)\n",
	    rd(pll + VCC_PLL_MODE), rd(pll + VCC_PLL_USER_CTL));
	return true;
}

static void
video_pll0_down(void)
{
	vm_offset_t pll;

	if (!video_pll0_enabled || videocc_base == 0) {
		return;
	}
	pll = videocc_base + VCC_PLL0;
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) & ~1u);
	wr(pll + VCC_PLL_USER_CTL, rd(pll + VCC_PLL_USER_CTL) & ~1u);
	wr(pll + VCC_PLL_OPMODE, 0u);
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) & ~(1u << 2));
	darwin_barrier();
	video_pll0_enabled = false;
}

static bool
video_gdsc_on(uint32_t offset, const char *name)
{
	uint32_t val = rd(videocc_base + offset);

	if ((val & CC_GDSC_PWR_ON) && !(val & CC_GDSC_SW_COLLAPSE)) {
		say("video: %s already on (%#x)\n", name, val);
		return true;
	}
	val = (val | CC_GDSC_RETAIN_FF) & ~(CC_GDSC_SW_COLLAPSE | CC_GDSC_HW_CTL);
	wr(videocc_base + offset, val);
	if (!poll_reg(videocc_base + offset, CC_GDSC_PWR_ON, CC_GDSC_PWR_ON, 10u, 5000u, &val)) {
		say("video: %s failed to power on (%#x)\n", name, val);
		return false;
	}
	say("video: %s on (%#x)\n", name, val);
	return true;
}

static void
video_gdsc_off(uint32_t offset, const char *name)
{
	uint32_t val = rd(videocc_base + offset);

	val = (val & ~CC_GDSC_HW_CTL) | CC_GDSC_SW_COLLAPSE;
	wr(videocc_base + offset, val);
	(void)poll_reg(videocc_base + offset, CC_GDSC_PWR_ON, 0u, 10u, 5000u, &val);
	say("video: %s off (%#x)\n", name, val);
}

static void
video_pulse_ares(vm_offset_t base, uint32_t offset, uint32_t delay_us)
{
	uint32_t v = rd(base + offset);

	wr(base + offset, v | (1u << 2));
	darwin_barrier();
	delay_for_interval(delay_us, NSEC_PER_USEC);
	wr(base + offset, v & ~(1u << 2));
	darwin_barrier();
}

/* Volatile aligned helpers for VM_WIMG_WCOMB mappings (avoids dc zva alignment faults). */
static void
video_wcomb_zero(vm_offset_t dst_va, uint32_t bytes)
{
	volatile uint8_t *p = (volatile uint8_t *)dst_va;
	uint32_t i = 0;

	while (i < bytes && (((uintptr_t)(p + i)) & 7u) != 0) {
		p[i++] = 0;
	}
	while (i + 8u <= bytes) {
		*(volatile uint64_t *)(p + i) = 0;
		i += 8u;
	}
	while (i < bytes) {
		p[i++] = 0;
	}
}

static void
video_wcomb_copy(vm_offset_t dst_va, const uint8_t *src, uint32_t bytes)
{
	volatile uint8_t *p = (volatile uint8_t *)dst_va;
	uint32_t i = 0;

	while (i < bytes && (((uintptr_t)(p + i)) & 7u) != 0) {
		p[i] = src[i];
		i++;
	}
	while (i + 8u <= bytes) {
		uint64_t w;
		memcpy(&w, src + i, 8u);
		*(volatile uint64_t *)(p + i) = w;
		i += 8u;
	}
	while (i < bytes) {
		p[i] = src[i];
		i++;
	}
}

static bool
video_power_clocks_on(void)
{
	const struct darwin_board *b = darwin_board();
	struct darwin_cc_rcg rcg_tcxo = { .source = 0, .halves = 0, .m = 0, .n = 0 };
	struct darwin_cc_rcg rcg_mvs0 = { .source = 1, .halves = 0, .m = 0, .n = 0 };
	uint32_t v;

	bzero(&cc_gcc_journal, sizeof(cc_gcc_journal));
	bzero(&cc_video_journal, sizeof(cc_video_journal));
	if (gcc_base == 0) {
		gcc_base = ml_io_map(b->clocks.gcc, 0x100000);
	}
	if (videocc_base == 0) {
		videocc_base = ml_io_map(b->video.videocc, 0x10000);
	}
	if (vpu_base == 0) {
		vpu_base = ml_io_map(b->video.vpu, 0x100000);
	}
	if (gcc_base == 0 || videocc_base == 0 || vpu_base == 0) {
		say("video: failed to map GCC/VIDEOCC/VPU MMIO\n");
		return false;
	}
	cc_gcc.base = gcc_base;
	cc_video.base = videocc_base;

	if (!video_rails_set(true, false)) {
		return false;
	}

	if (!darwin_cc_branch_on(&cc_gcc_journal, &cc_gcc, GCC_VIDEO_AHB_CBCR, "gcc_video_ahb") ||
	    !darwin_cc_branch_on(&cc_gcc_journal, &cc_gcc, GCC_VIDEO_XO_CBCR, "gcc_video_xo")) {
		say("video: GCC video AHB/XO clock enable failed\n");
		return false;
	}

	(void)darwin_cc_rcg_set(&cc_video_journal, &cc_video, VCC_AHB_CLK_SRC, &rcg_tcxo, 0, "video_cc_ahb_src");
	(void)darwin_cc_rcg_set(&cc_video_journal, &cc_video, VCC_XO_CLK_SRC, &rcg_tcxo, 0, "video_cc_xo_src");
	if (!darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_AHB_CBCR, "video_cc_ahb") ||
	    !darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_XO_CBCR, "video_cc_xo")) {
		say("video: VIDEOCC critical AHB/XO clocks failed\n");
		return false;
	}
	(void)darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_SLEEP_CBCR, "video_cc_sleep");

	if (!video_pll0_up()) {
		return false;
	}
	if (!darwin_cc_rcg_set(&cc_video_journal, &cc_video, VCC_MVS0_CLK_SRC, &rcg_mvs0, 0, "video_cc_mvs0_src")) {
		say("video: video_cc_mvs0_clk_src RCG update failed\n");
		return false;
	}
	say("video: videocc dividers: mvs0c_div2=%#x mvs0_div=%#x\n",
	    rd(videocc_base + VCC_MVS0C_DIV2_REG), rd(videocc_base + VCC_MVS0_DIV_REG));

	if (!video_gdsc_on(VCC_MVS0C_GDSCR, "mvs0c_gdsc")) {
		return false;
	}
	if ((rd(gcc_base + GCC_VIDEO_AXI0_CBCR) & CC_CBCR_ENABLE) == 0) {
		video_pulse_ares(gcc_base, GCC_VIDEO_AXI0_CBCR, 400u);
	}
	if ((rd(videocc_base + VCC_MVS0C_CBCR) & CC_CBCR_ENABLE) == 0) {
		video_pulse_ares(videocc_base, VCC_MVS0C_CBCR, 400u);
	}
	v = rd(gcc_base + GCC_VIDEO_AXI0_CBCR);
	wr(gcc_base + GCC_VIDEO_AXI0_CBCR, v | CC_CBCR_ENABLE);
	darwin_barrier();

	if (!darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_MVS0C_CBCR, "video_cc_mvs0c")) {
		say("video: video_cc_mvs0c_clk failed to start (cbcr=%#x)\n", rd(videocc_base + VCC_MVS0C_CBCR));
		return false;
	}

	if (!video_gdsc_on(VCC_MVS0_GDSCR, "mvs0_gdsc")) {
		return false;
	}
	if (!darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_MVS0_CBCR, "video_cc_mvs0")) {
		say("video: video_cc_mvs0_clk failed to start (cbcr=%#x)\n", rd(videocc_base + VCC_MVS0_CBCR));
		return false;
	}

	wr(vpu_base + VPU_WRAPPER_CORE_CLK_CONFIG, 0u);
	v = rd(vpu_base + VPU_WRAPPER_INTR_MASK);
	wr(vpu_base + VPU_WRAPPER_INTR_MASK, v & ~(VPU_INTR_WD | VPU_INTR_A2H));
	darwin_barrier();
	say("video: VPU powered & clocked (core_pwr=%#x intr_mask=%#x)\n",
	    rd(vpu_base + VPU_WRAPPER_CORE_POWER_STATUS), rd(vpu_base + VPU_WRAPPER_INTR_MASK));
	return true;
}

static void
video_pas_shutdown(void)
{
	uint32_t v;

	if (vpu_base != 0 && video_pas_active) {
		v = rd(vpu_base + VPU_WRAPPER_INTR_MASK);
		wr(vpu_base + VPU_WRAPPER_INTR_MASK, v | VPU_INTR_WD | VPU_INTR_A2H);
		darwin_barrier();
	}

	if (video_pas_active) {
		const struct darwin_board *b = darwin_board();
		uint64_t ans = ~0ull;
		int rc = darwin_scm_call(SCM_PAS_SHUTDOWN | SCM_64 | SCM_SIP, SCM_ONE_VALUE,
		    b->video.pas_id, 0, 0, &ans);
		say("video: PAS_SHUTDOWN(%u) -> rc=%d ans=%#llx\n", b->video.pas_id, rc, ans);
		video_pas_active = false;
	}
}

static void
video_power_clocks_off(bool leaving)
{
	if (videocc_base != 0) {
		video_hwmode_on = false;
		(void)darwin_cc_branch_off(&cc_video, VCC_MVS0_CBCR, "video_cc_mvs0");
		video_gdsc_off(VCC_MVS0_GDSCR, "mvs0_gdsc");
		(void)darwin_cc_branch_off(&cc_video, VCC_MVS0C_CBCR, "video_cc_mvs0c");
	}
	if (gcc_base != 0) {
		wr(gcc_base + GCC_VIDEO_AXI0_CBCR, rd(gcc_base + GCC_VIDEO_AXI0_CBCR) & ~CC_CBCR_ENABLE);
		darwin_barrier();
	}
	if (videocc_base != 0) {
		video_gdsc_off(VCC_MVS0C_GDSCR, "mvs0c_gdsc");
		video_pll0_down();
	}
	darwin_cc_undo(&cc_video_journal);
	darwin_cc_undo(&cc_gcc_journal);
	(void)video_rails_set(false, leaving);
}

/* ---- TrustZone PAS 9 firmware load, authenticate, and TZ video var protect -------------- */

static bool
video_pas_load_and_auth(void)
{
	const struct darwin_board *b = darwin_board();
	vm_offset_t hdr_page = 0;
	vm_size_t hdr_alloc;
	vm_offset_t pil_va;
	uint64_t ans = ~0ull;
	int rc;

	hdr_alloc = ((vm_size_t)vfw.header_size + PAGE_SIZE - 1u) & ~(vm_size_t)(PAGE_SIZE - 1u);
	if (kmem_alloc(kernel_map, &hdr_page, hdr_alloc, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("video: failed to allocate MDT header page\n");
		return false;
	}
	memcpy((void *)hdr_page, vfw.header, (size_t)vfw.header_size);
	darwin_cache_flush(hdr_page, hdr_page + hdr_alloc);
	rc = darwin_scm_call(SCM_PAS_INIT_IMAGE | SCM_64 | SCM_SIP, SCM_VALUE_AND_BUFFER,
	    b->video.pas_id, kvtophys(hdr_page), 0, &ans);
	kmem_free(kernel_map, hdr_page, hdr_alloc);
	if (rc != 0 || ans != 0) {
		say("video: SCM_PAS_INIT_IMAGE(%u) failed (rc=%d ans=%#llx)\n", b->video.pas_id, rc, ans);
		return false;
	}
	say("video: SCM_PAS_INIT_IMAGE(%u) accepted\n", b->video.pas_id);

	ans = ~0ull;
	rc = darwin_scm_call(SCM_PAS_MEM_SETUP | SCM_64 | SCM_SIP, SCM_THREE_VALUES,
	    b->video.pas_id, b->video.memory, vfw.span_size, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_PAS_MEM_SETUP(%u, %#llx, %#x) failed (rc=%d ans=%#llx)\n",
		    b->video.pas_id, b->video.memory, vfw.span_size, rc, ans);
		return false;
	}

	pil_va = ml_io_map_unmappable(b->video.memory, b->video.memory_size, VM_WIMG_WCOMB);
	if (pil_va == 0) {
		say("video: failed to map pil_video_region %#llx (%#x)\n", b->video.memory, b->video.memory_size);
		return false;
	}
	video_wcomb_zero(pil_va, b->video.memory_size);
	for (uint32_t i = 0; i < vfw.seg_count; i++) {
		const struct video_fw_seg *s = &vfw.segs[i];
		if (s->file_size != 0 && s->data != NULL) {
			video_wcomb_copy(pil_va + s->rel_offset, s->data, s->file_size);
		}
	}
	darwin_barrier();
	ml_io_unmap(pil_va, b->video.memory_size);

	ans = ~0ull;
	rc = darwin_scm_call(SCM_PAS_AUTH_AND_RESET | SCM_64 | SCM_SIP, SCM_ONE_VALUE,
	    b->video.pas_id, 0, 0, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_PAS_AUTH_AND_RESET(%u) failed (rc=%d ans=%#llx)\n", b->video.pas_id, rc, ans);
		return false;
	}
	video_pas_active = true;
	say("video: SCM_PAS_AUTH_AND_RESET(%u) OK\n", b->video.pas_id);

	ans = ~0ull;
	rc = darwin_scm_call4(SCM_MP_VIDEO_VAR | SCM_64 | SCM_SIP, SCM_FOUR_VALUES,
	    VIDEO_TZ_CP_START, VIDEO_TZ_CP_SIZE, VIDEO_TZ_NONPIXEL_START, VIDEO_TZ_NONPIXEL_SIZE, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_MP_VIDEO_VAR failed (rc=%d ans=%#llx)\n", rc, ans);
		return false;
	}
	say("video: SCM_MP_VIDEO_VAR OK (non-secure IOVA >= %#x)\n", VIDEO_IOVA_START);
	return true;
}

/* ---- VPU interrupt handler, SFR/debug drain, and persistent HFI RX dispatcher ----------- */

static void
video_irq_handler(__unused void *context, uint32_t intid)
{
	uint32_t st;

	gic_v3_spi_mask(intid);
	if (vpu_base == 0) {
		return;
	}
	st = rd(vpu_base + VPU_WRAPPER_INTR_STATUS);
	wr(vpu_base + VPU_CPU_CS_A2HSOFTINTCLR, 1u);
	darwin_barrier();

	video_irq_count++;
	video_irq_seen |= st;
	if (st & VPU_INTR_WD) {
		video_wd_count++;
	}
	thread_wakeup((event_t)&video_irq_count);
}

static void
video_dump_sfr(void)
{
	char msg[256];
	const volatile uint8_t *sfr;
	uint32_t i;

	if (hfi_dma_wcomb == 0) {
		return;
	}
	sfr = (const volatile uint8_t *)(hfi_dma_wcomb + VIDEO_HFI_OFF_SFR + 4u);
	for (i = 0; i < sizeof(msg) - 1u; i++) {
		uint8_t c = sfr[i];
		if (c == 0) {
			break;
		}
		msg[i] = (c >= 0x20u && c <= 0x7eu) ? (char)c : ' ';
	}
	msg[i] = '\0';
	if (i > 0) {
		say("video: SFR: %s\n", msg);
	}
}

static void
video_drain_debug_queue(void)
{
	static uint8_t dbg_pkt[VIDEO_HFI_MAX_PKT_BYTES];
	int n;

	for (unsigned iter = 0; iter < 32; iter++) {
		n = video_hfi_ring_pop(&hfi_rings[VIDEO_HFI_Q_DBG], dbg_pkt, sizeof(dbg_pkt));
		if (n <= 0) {
			break;
		}
		struct video_hfi_pkt_hdr hdr;
		memcpy(&hdr, dbg_pkt, sizeof(hdr));
		if (hdr.pkt_type == VIDEO_HFI_MSG_SYS_COV || (uint32_t)n <= sizeof(struct video_hfi_msg_debug_hdr)) {
			continue;
		}
		uint32_t mlen = (uint32_t)n - (uint32_t)sizeof(struct video_hfi_msg_debug_hdr);
		char line[192];
		if (mlen > sizeof(line) - 1u) {
			mlen = sizeof(line) - 1u;
		}
		memcpy(line, dbg_pkt + sizeof(struct video_hfi_msg_debug_hdr), mlen);
		line[mlen] = '\0';
		while (mlen > 0 && (line[mlen - 1u] == '\n' || line[mlen - 1u] == '\r')) {
			line[--mlen] = '\0';
		}
		if (mlen > 0) {
			say("video: fw-dbg: %s\n", line);
		}
	}
}

static bool
video_hfi_send(const void *pkt, uint32_t size)
{
	bool ok;

	lck_mtx_lock(&video_tx_lock);
	ok = video_hfi_ring_push(&hfi_rings[VIDEO_HFI_Q_CMD], pkt, size);
	if (ok && vpu_base != 0) {
		wr(vpu_base + VPU_CPU_IC_SOFTINT, 1u);
		darwin_barrier();
	}
	lck_mtx_unlock(&video_tx_lock);
	if (!ok) {
		say("video: HFI CMDQ push failed (size=%u)\n", size);
	}
	return ok;
}

static struct darwin_video_session *
video_find_session_locked(uint32_t session_id)
{
	for (uint32_t i = 0; i < VIDEO_MAX_SESSIONS; i++) {
		if (video_sessions[i].in_use && video_sessions[i].session_id == session_id) {
			return &video_sessions[i];
		}
	}
	return NULL;
}

static void
video_dispatch_session_msg(struct darwin_video_session *s, const uint8_t *pkt, uint32_t len, uint32_t pkt_type)
{
	lck_mtx_lock(&s->lock);

	if (pkt_type == VIDEO_HFI_MSG_EVENT_NOTIFY && len >= sizeof(struct video_hfi_msg_event_hdr)) {
		struct video_hfi_msg_event_hdr ev;
		memcpy(&ev, pkt, sizeof(ev));
		if (ev.event_id == VIDEO_HFI_EVENT_SESSION_SEQ_CHANGED) {
			struct video_hfi_seq_info si;
			if (video_hfi_parse_seq_changed(pkt, len, &si)) {
				s->pending_seq = si;
				s->drc_event_data1 = ev.event_data1;
				s->drc_pending = true;
				say("video: sess %#x SEQ_CHANGED: %ux%u (crop %u,%u %ux%u) dpb_min=%u bit_depth=%#x data1=%#x\n",
				    s->session_id, si.width, si.height, si.crop_left, si.crop_top,
				    si.crop_width, si.crop_height, si.fw_min_count, si.bit_depth, ev.event_data1);
			} else {
				say("video: sess %#x malformed SEQ_CHANGED (len=%u data2=%u)\n",
				    s->session_id, len, ev.event_data2);
				s->fatal_err = 0xdead0001u;
			}
		} else if (ev.event_id == VIDEO_HFI_EVENT_SESSION_ERROR) {
			say("video: sess %#x SESSION_ERROR data1=%#x data2=%#x\n",
			    s->session_id, ev.event_data1, ev.event_data2);
			if (ev.event_data1 != VIDEO_HFI_ERR_UNSUPPORTED_SETTING) {
				s->fatal_err = ev.event_data1 ? ev.event_data1 : 0xdead0002u;
			}
		} else {
			say("video: sess %#x EVENT id=%#x data1=%#x data2=%#x\n",
			    s->session_id, ev.event_id, ev.event_data1, ev.event_data2);
		}
		thread_wakeup((event_t)s);
	} else if (pkt_type == VIDEO_HFI_MSG_SESSION_EMPTY_BUFFER && len >= sizeof(struct video_hfi_msg_etb_done)) {
		struct video_hfi_msg_etb_done etb;
		memcpy(&etb, pkt, sizeof(etb));
		if (etb.shdr.error_type == VIDEO_HFI_ERR_UNSUPPORTED_STREAM) {
			say("video: sess %#x ETB unsupported stream\n", s->session_id);
			s->fatal_err = etb.shdr.error_type;
		}
		if (etb.packet_buffer != VIDEO_HFI_DRAIN_DUMMY_ADDR && etb.input_tag < VIDEO_IN_SLOTS) {
			s->in_slots[etb.input_tag].queued = false;
			s->etb_done_count++;
		}
		thread_wakeup((event_t)s);
	} else if (pkt_type == VIDEO_HFI_MSG_SESSION_FILL_BUFFER && len >= sizeof(struct video_hfi_msg_ftb_uncomp_done)) {
		struct video_hfi_msg_ftb_uncomp_done ftb;
		memcpy(&ftb, pkt, sizeof(ftb));
		if (ftb.stream_id == 0u) {
			/* Internal UBWC DPB buffer: immediately recycle back to VPU while active. */
			if (ftb.output_tag < s->dpb_count) {
				struct video_dpb_slot *ds = &s->dpb_slots[ftb.output_tag];
				ds->queued = false;
				if (!s->stopping && !s->flushing && !s->drc_pending && !s->drc_in_progress && s->fatal_err == 0 &&
				    ds->buf.iova != 0) {
					struct video_hfi_session_ftb_pkt rq;
					video_hfi_build_session_ftb(&rq, s->session_id, 0u,
					    ds->buf.iova, ds->buf.req_size, ftb.output_tag);
					if (video_hfi_send(&rq, sizeof(rq))) {
						ds->queued = true;
					}
				}
			}
		} else {
			/* Linear NV12 output buffer (stream_id == 1 / HFI_BUFFER_OUTPUT2). */
			if ((ftb.flags & VIDEO_HFI_BUF_FLAG_EOS) && ftb.filled_len == 0) {
				s->eos_reached = true;
			}
			if (ftb.output_tag < s->out_count) {
				struct video_out_slot *os = &s->out_slots[ftb.output_tag];
				os->queued = false;
				if (ftb.filled_len > 0 && ftb.error_type == VIDEO_HFI_ERR_NONE) {
					os->ready = true;
					os->pts = ((uint64_t)ftb.time_stamp_hi << 32) | ftb.time_stamp_lo;
					os->filled_len = ftb.filled_len;
					os->offset = ftb.offset;
					os->frame_width = ftb.frame_width ? ftb.frame_width : s->width;
					os->frame_height = ftb.frame_height ? ftb.frame_height : s->height;
					os->pic_type = ftb.picture_type;
					os->flags = ftb.flags;
					uint32_t next_tail = (s->ready_tail + 1u) % VIDEO_READY_FIFO_CAP;
					if (next_tail != s->ready_head) {
						s->ready_fifo[s->ready_tail] = ftb.output_tag;
						s->ready_tail = next_tail;
					}
					s->ftb_done_count++;
					if (ftb.flags & VIDEO_HFI_BUF_FLAG_EOS) {
						s->eos_reached = true;
					}
				} else {
					if (ftb.error_type != VIDEO_HFI_ERR_NONE) {
						say("video: sess %#x FTB(out) err=%#x flags=%#x len=%u\n",
						    s->session_id, ftb.error_type, ftb.flags, ftb.filled_len);
					}
					if (!s->stopping && !s->flushing && !s->drc_pending && !s->drc_in_progress &&
					    !s->eos_reached && s->fatal_err == 0 && os->buf.iova != 0) {
						struct video_hfi_session_ftb_pkt rq;
						video_hfi_build_session_ftb(&rq, s->session_id, 1u,
						    os->buf.iova, os->buf.req_size, ftb.output_tag);
						if (video_hfi_send(&rq, sizeof(rq))) {
							os->queued = true;
						}
					}
				}
			}
		}
		thread_wakeup((event_t)s);
	} else if (pkt_type == VIDEO_HFI_MSG_SESSION_FLUSH && len >= sizeof(struct video_hfi_msg_session_flush_done)) {
		struct video_hfi_msg_session_flush_done fl;
		memcpy(&fl, pkt, sizeof(fl));
		s->flush_err = fl.shdr.error_type;
		s->flush_seq++;
		thread_wakeup((event_t)s);
	} else if (len >= sizeof(struct video_hfi_msg_session_hdr)) {
		struct video_hfi_msg_session_hdr sh;
		memcpy(&sh, pkt, sizeof(sh));
		s->last_cmd_msg = pkt_type;
		s->last_cmd_err = sh.error_type;
		s->cmd_seq++;
		if (sh.error_type != VIDEO_HFI_ERR_NONE) {
			say("video: sess %#x msg %#x returned err=%#x\n",
			    s->session_id, pkt_type, sh.error_type);
		}
		thread_wakeup((event_t)s);
	}

	lck_mtx_unlock(&s->lock);
}

static void
video_process_msg(const uint8_t *pkt, uint32_t len)
{
	struct video_hfi_pkt_hdr hdr;

	if (len < sizeof(hdr)) {
		return;
	}
	memcpy(&hdr, pkt, sizeof(hdr));

	if (hdr.pkt_type == VIDEO_HFI_MSG_SYS_INIT) {
		if (video_hfi_parse_sys_init_done(pkt, len, &video_caps)) {
			video_sys_init_ok = (video_caps.error_type == VIDEO_HFI_ERR_NONE);
			say("video: HFI_MSG_SYS_INIT_DONE: err=%#x props=%u dec=%#x(%s%s%s%s) enc=%#x\n",
			    video_caps.error_type, video_caps.num_properties,
			    video_caps.dec_codecs,
			    (video_caps.dec_codecs & VIDEO_HFI_CODEC_H264) ? "H264 " : "",
			    (video_caps.dec_codecs & VIDEO_HFI_CODEC_HEVC) ? "HEVC " : "",
			    (video_caps.dec_codecs & VIDEO_HFI_CODEC_VP9)  ? "VP9 "  : "",
			    (video_caps.dec_codecs & VIDEO_HFI_CODEC_VP8)  ? "VP8"   : "",
			    video_caps.enc_codecs);
		} else {
			say("video: malformed HFI_MSG_SYS_INIT_DONE (len=%u)\n", len);
		}
		video_sys_init_done = true;
		thread_wakeup((event_t)&video_sys_event);
		return;
	}

	if (hdr.pkt_type == VIDEO_HFI_MSG_SYS_PROPERTY_INFO) {
		if (video_hfi_parse_image_version(pkt, len, video_fw_version, sizeof(video_fw_version))) {
			video_fw_ver_ok = true;
			say("video: HFI_PROPERTY_SYS_IMAGE_VERSION: %s\n", video_fw_version);
		}
		thread_wakeup((event_t)&video_sys_event);
		return;
	}

	if (hdr.pkt_type == VIDEO_HFI_MSG_EVENT_NOTIFY && len >= sizeof(struct video_hfi_msg_event_hdr)) {
		struct video_hfi_msg_event_hdr ev;
		memcpy(&ev, pkt, sizeof(ev));
		if (ev.event_id == VIDEO_HFI_EVENT_SYS_ERROR) {
			say("video: HFI_EVENT_SYS_ERROR sess=%#x data1=%#x data2=%#x\n",
			    ev.session_id, ev.event_data1, ev.event_data2);
			video_dump_sfr();
			lck_mtx_lock(&video_sess_lock);
			for (uint32_t i = 0; i < VIDEO_MAX_SESSIONS; i++) {
				if (video_sessions[i].in_use) {
					video_sessions[i].fatal_err = 0xdeadffffu;
					thread_wakeup((event_t)&video_sessions[i]);
				}
			}
			lck_mtx_unlock(&video_sess_lock);
			return;
		}
	}

	if (len >= sizeof(struct video_hfi_session_hdr)) {
		struct video_hfi_session_hdr sh;
		memcpy(&sh, pkt, sizeof(sh));
		lck_mtx_lock(&video_sess_lock);
		struct darwin_video_session *s = video_find_session_locked(sh.session_id);
		if (s != NULL) {
			video_dispatch_session_msg(s, pkt, len, hdr.pkt_type);
		} else {
			say("video: orphan HFI msg %#x for unknown session %#x (len=%u)\n",
			    hdr.pkt_type, sh.session_id, len);
		}
		lck_mtx_unlock(&video_sess_lock);
	}
}

static void
video_rx_thread(void *arg __unused, wait_result_t wr __unused)
{
	static uint8_t rx_pkt[VIDEO_HFI_MAX_PKT_BYTES];

	thread_set_thread_name(current_thread(), "darwin-video-rx");
	video_rx_running = true;

	while (!video_rx_stop && !video_stopping) {
		int n;
		bool got_any = false;

		while ((n = video_hfi_ring_pop(&hfi_rings[VIDEO_HFI_Q_MSG], rx_pkt, sizeof(rx_pkt))) > 0) {
			video_process_msg(rx_pkt, (uint32_t)n);
			got_any = true;
		}
		video_drain_debug_queue();

		if (video_wd_count != 0) {
			say("video: VPU watchdog interrupt fired (wd=%u)\n", video_wd_count);
			video_dump_sfr();
			(void)video_smmu_check_faults("watchdog");
			break;
		}

		if (!got_any) {
			/*
			 * Pure interrupt-driven idle sleep (0 Hz timer wakeups when VPU is idle):
			 * arm the wait queue BEFORE unmasking GIC SPI 174 and re-check video_irq_count
			 * so an interrupt arriving right on unmask can never cause a lost wakeup.
			 */
			uint32_t seen_irqs = video_irq_count;
			assert_wait((event_t)&video_irq_count, THREAD_UNINT);
			if (video_irq_attached && !video_rx_stop) {
				gic_v3_spi_unmask(32u + darwin_board()->video.irq);
			}
			darwin_barrier();
			if (video_irq_count != seen_irqs || video_wd_count != 0 || video_rx_stop || video_stopping) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			thread_block(THREAD_CONTINUE_NULL);
		}
	}

	video_rx_running = false;
	video_rx_exited = true;
	thread_wakeup((event_t)&video_rx_exited);
}

static bool
video_rx_start(void)
{
	thread_t th = THREAD_NULL;

	video_rx_stop = false;
	video_rx_exited = false;
	if (kernel_thread_start(video_rx_thread, NULL, &th) != KERN_SUCCESS) {
		say("video: failed to start HFI RX thread\n");
		return false;
	}
	thread_deallocate(th);
	return true;
}

static void
video_rx_shutdown(void)
{
	if (!video_rx_running && video_rx_exited) {
		return;
	}
	video_rx_stop = true;
	thread_wakeup((event_t)&video_irq_count);
	for (unsigned i = 0; i < 100 && !video_rx_exited; i++) {
		delay_for_interval(5u, NSEC_PER_MSEC);
		thread_wakeup((event_t)&video_irq_count);
	}
}

static bool
video_boot_xtensa(void)
{
	uint32_t ctrl = 0;

	wr(vpu_base + VPU_CPU_CS_UC_REGION_ADDR, VIDEO_IOVA_START);
	wr(vpu_base + VPU_CPU_CS_UC_REGION_SIZE, VIDEO_HFI_UC_REGION_SIZE);
	wr(vpu_base + VPU_CPU_CS_QTBL_ADDR, VIDEO_IOVA_START);
	wr(vpu_base + VPU_CPU_CS_QTBL_INFO, 1u);
	wr(vpu_base + VPU_CPU_CS_SFR_ADDR, VIDEO_IOVA_START + VIDEO_HFI_OFF_SFR);
	darwin_barrier();

	wr(vpu_base + VPU_CPU_CS_CTRL_INIT, 1u);
	wr(vpu_base + VPU_CPU_CS_SCIACMDARG3, 1u);
	darwin_barrier();

	for (unsigned tries = 0; tries < 2000; tries++) {
		ctrl = rd(vpu_base + VPU_CPU_CS_CTRL_STATUS);
		if (ctrl != 0) {
			break;
		}
		delay_for_interval(50u, NSEC_PER_USEC);
	}
	if (ctrl == 0 || (ctrl & VPU_CTRL_ERR_MASK) == 0x4u) {
		say("video: Xtensa boot failed (CTRL_STATUS=%#x, TZ_CPU_STATUS=%#x)\n",
		    ctrl, rd(vpu_base + VPU_WRAPPER_TZ_CPU_STATUS));
		video_dump_sfr();
		(void)video_smmu_check_faults("xtensa-boot");
		return false;
	}

	wr(vpu_base + VPU_CPU_CS_H2XSOFTINTEN, 1u);
	wr(vpu_base + VPU_CPU_CS_X2RPMH, 0u);

	wr(vpu_base + VPU_CPU_CS_AHB_BRIDGE_RESET, 3u);
	wr(vpu_base + VPU_CPU_CS_AHB_BRIDGE_RESET, 2u);
	wr(vpu_base + VPU_CPU_CS_AHB_BRIDGE_RESET, 0u);
	wr(videocc_base + VCC_MVS0_GDSCR, rd(videocc_base + VCC_MVS0_GDSCR) | CC_GDSC_HW_CTL);
	darwin_barrier();
	video_hwmode_on = true;

	say("video: Xtensa core booted (CTRL_STATUS=%#x, TZ_CPU=%#x, mvs0_gdsc=%#x)\n",
	    ctrl, rd(vpu_base + VPU_WRAPPER_TZ_CPU_STATUS), rd(videocc_base + VCC_MVS0_GDSCR));
	return true;
}

static bool
video_hfi_handshake(void)
{
	struct video_hfi_sys_init_pkt init_pkt;
	struct video_hfi_sys_get_prop_pkt ver_pkt;
	struct video_hfi_sys_set_u32_prop_pkt pwr_pkt;
	uint64_t deadline;

	video_sys_init_done = false;
	video_sys_init_ok = false;
	video_fw_ver_ok = false;
	video_fw_version[0] = '\0';

	video_hfi_build_sys_init(&init_pkt);
	if (!video_hfi_send(&init_pkt, sizeof(init_pkt))) {
		return false;
	}
	video_hfi_build_sys_get_image_version(&ver_pkt);
	if (!video_hfi_send(&ver_pkt, sizeof(ver_pkt))) {
		return false;
	}
	video_hfi_build_sys_power_plane_ctrl(&pwr_pkt, true);
	if (!video_hfi_send(&pwr_pkt, sizeof(pwr_pkt))) {
		return false;
	}

	clock_interval_to_deadline(2000u, NSEC_PER_MSEC, &deadline);
	while (!(video_sys_init_done && video_fw_ver_ok) && !video_stopping && video_wd_count == 0) {
		if (mach_absolute_time() >= deadline) {
			break;
		}
		uint64_t nap;
		clock_interval_to_deadline(20u, NSEC_PER_MSEC, &nap);
		assert_wait_deadline((event_t)&video_sys_event, THREAD_UNINT, nap);
		thread_block(THREAD_CONTINUE_NULL);
	}

	if (!video_sys_init_ok) {
		say("video: HFI SYS_INIT timed out or failed (irqs=%u seen=%#x wd=%u ctrl=%#x)\n",
		    video_irq_count, video_irq_seen, video_wd_count,
		    rd(vpu_base + VPU_CPU_CS_CTRL_STATUS));
		video_dump_sfr();
		(void)video_smmu_check_faults("hfi-timeout");
		return false;
	}

	say("video: Phase 1 HFI Gen1 handshake PASSED (irqs=%u, fw_ver=%s)\n",
	    video_irq_count, video_fw_ver_ok ? video_fw_version : "<none>");
	return true;
}

/* ---- Phase 2: HFI Gen1 hardware decode session engine ----------------------------------- */

/* Wait for s->cmd_seq to advance past old_seq (s->lock MUST be held on entry and exit). */
static int
video_sess_wait_cmd_locked(struct darwin_video_session *s, uint32_t old_seq, uint32_t expect_msg, uint32_t timeout_ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	while (s->cmd_seq == old_seq && s->fatal_err == 0 && !video_stopping) {
		if (mach_absolute_time() >= deadline) {
			say("video: sess %#x cmd wait %#x timed out (%u ms)\n", s->session_id, expect_msg, timeout_ms);
			return ETIMEDOUT;
		}
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
	}
	if (s->fatal_err != 0) {
		return EIO;
	}
	if (s->cmd_seq == old_seq) {
		return ECANCELED;
	}
	if (s->last_cmd_msg != expect_msg || s->last_cmd_err != VIDEO_HFI_ERR_NONE) {
		say("video: sess %#x expected msg %#x, got %#x err=%#x\n",
		    s->session_id, expect_msg, s->last_cmd_msg, s->last_cmd_err);
		return EIO;
	}
	return 0;
}

static int
video_sess_wait_flush_locked(struct darwin_video_session *s, uint32_t old_fseq, uint32_t timeout_ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	while (s->flush_seq == old_fseq && s->fatal_err == 0 && !video_stopping) {
		if (mach_absolute_time() >= deadline) {
			say("video: sess %#x FLUSH timed out\n", s->session_id);
			return ETIMEDOUT;
		}
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
	}
	if (s->fatal_err != 0 || s->flush_err != VIDEO_HFI_ERR_NONE) {
		return EIO;
	}
	return 0;
}

static inline uint32_t
video_sess_default_dpb_count(uint32_t width, uint32_t height)
{
	/* 20 covers worst-case H.264/HEVC DPB up to 1080p; cap 4K initial hint at 10 to bound COMV memory. */
	return ((uint64_t)width * (uint64_t)height > 1920ull * 1088ull) ? 10u : 20u;
}

/* Send split-mode decoder properties (UBWC DPB on OUTPUT + linear NV12 on OUTPUT2). */
static bool
video_sess_send_config_props(struct darwin_video_session *s, bool include_input)
{
	struct video_hfi_session_set_u32_pkt u32p;
	struct video_hfi_session_set_uncomp_fmt_pkt fmtp;
	struct video_hfi_session_set_constraints_pkt conp;
	struct video_hfi_session_set_buf_count_pkt cntp;
	struct video_hfi_session_set_multistream_pkt msp;
	struct video_hfi_session_set_framesize_pkt fsp;
	struct video_hfi_session_set_buf_size_pkt szp;
	uint32_t def_dpb = video_sess_default_dpb_count(s->width, s->height);
	uint32_t dpb_cnt = s->dpb_count ? s->dpb_count : def_dpb;
	uint32_t out_cnt = s->out_count ? s->out_count : def_dpb;
	uint32_t al_w = video_align_up(s->width, 128u);
	uint32_t al_h = video_align_up(s->height, 32u);

	if (include_input) {
		video_hfi_build_session_set_u32(&u32p, s->session_id,
		    VIDEO_HFI_PROP_PARAM_WORK_ROUTE, VIDEO_HFI_SM8350_VPP_PIPES);
		if (!video_hfi_send(&u32p, sizeof(u32p))) return false;

		video_hfi_build_session_set_u32(&u32p, s->session_id,
		    VIDEO_HFI_PROP_PARAM_WORK_MODE, VIDEO_HFI_WORK_MODE_STAGE_2);
		if (!video_hfi_send(&u32p, sizeof(u32p))) return false;

		video_hfi_build_session_set_u32(&u32p, s->session_id,
		    VIDEO_HFI_PROP_CONFIG_VIDEOCORES_USAGE, VIDEO_HFI_CORE_ID_1);
		if (!video_hfi_send(&u32p, sizeof(u32p))) return false;
	}

	/* Split-mode color formats: 8-bit NV12_UBWC+NV12 or 10-bit TP10_UBWC+P010. */
	uint32_t dpb_fmt = s->is_10bit ? VIDEO_HFI_FMT_YUV420_TP10_UBWC : VIDEO_HFI_FMT_NV12_UBWC;
	uint32_t opb_fmt = s->is_10bit ? VIDEO_HFI_FMT_P010 : VIDEO_HFI_FMT_NV12;
	video_hfi_build_session_set_uncomp_fmt(&fmtp, s->session_id, VIDEO_HFI_BUF_OUTPUT, dpb_fmt);
	if (!video_hfi_send(&fmtp, sizeof(fmtp))) return false;
	video_hfi_build_session_set_uncomp_fmt(&fmtp, s->session_id, VIDEO_HFI_BUF_OUTPUT2, opb_fmt);
	if (!video_hfi_send(&fmtp, sizeof(fmtp))) return false;

	if (s->is_10bit) {
		video_hfi_build_session_set_p010_constraints(&conp, s->session_id);
	} else {
		video_hfi_build_session_set_nv12_constraints(&conp, s->session_id);
	}
	if (!video_hfi_send(&conp, sizeof(conp))) return false;

	video_hfi_build_session_set_buf_count(&cntp, s->session_id, VIDEO_HFI_BUF_INPUT, 32u, 32u);
	if (!video_hfi_send(&cntp, sizeof(cntp))) return false;
	video_hfi_build_session_set_buf_count(&cntp, s->session_id, VIDEO_HFI_BUF_OUTPUT, dpb_cnt, dpb_cnt);
	if (!video_hfi_send(&cntp, sizeof(cntp))) return false;
	video_hfi_build_session_set_buf_count(&cntp, s->session_id, VIDEO_HFI_BUF_OUTPUT2,
	    video_u32_max(dpb_cnt, out_cnt), dpb_cnt);
	if (!video_hfi_send(&cntp, sizeof(cntp))) return false;

	/* Split mode multistream: disable primary OUTPUT delivery, enable secondary OUTPUT2 (linear NV12) */
	video_hfi_build_session_set_multistream(&msp, s->session_id, VIDEO_HFI_BUF_OUTPUT, false);
	if (!video_hfi_send(&msp, sizeof(msp))) return false;
	video_hfi_build_session_set_multistream(&msp, s->session_id, VIDEO_HFI_BUF_OUTPUT2, true);
	if (!video_hfi_send(&msp, sizeof(msp))) return false;

	if (include_input) {
		video_hfi_build_session_set_framesize(&fsp, s->session_id, VIDEO_HFI_BUF_INPUT, s->width, s->height);
		if (!video_hfi_send(&fsp, sizeof(fsp))) return false;
	}
	video_hfi_build_session_set_framesize(&fsp, s->session_id, VIDEO_HFI_BUF_OUTPUT2, al_w, al_h);
	if (!video_hfi_send(&fsp, sizeof(fsp))) return false;

	video_hfi_build_session_set_buf_size(&szp, s->session_id, VIDEO_HFI_BUF_OUTPUT, s->qc08c_bytes);
	if (!video_hfi_send(&szp, sizeof(szp))) return false;
	video_hfi_build_session_set_buf_size(&szp, s->session_id, VIDEO_HFI_BUF_OUTPUT2, s->nv12.total_bytes);
	if (!video_hfi_send(&szp, sizeof(szp))) return false;

	return true;
}

static int
video_sess_release_internal_locked(struct darwin_video_session *s, struct video_sg_buf *buf,
    bool *is_set, uint32_t buf_type)
{
	int rc = 0;

	if (*is_set && buf->iova != 0) {
		struct video_hfi_session_rel_buf1_pkt rp;
		uint32_t seq = s->cmd_seq;
		video_hfi_build_session_rel_buf1(&rp, s->session_id, buf_type, buf->req_size, buf->iova, true);
		if (video_hfi_send(&rp, sizeof(rp))) {
			rc = video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SESSION_RELEASE_BUFFERS, VIDEO_CMD_TIMEOUT_MS);
		}
		*is_set = false;
	}
	video_sg_free(buf);
	return rc;
}

static bool
video_sess_ensure_internal_locked(struct darwin_video_session *s, bool force_rebind)
{
	struct video_hfi_session_set_buf1_pkt sp;
	uint32_t persist_sz = video_vpu2_persist_size(s->codec_hfi);
	uint32_t bin_sz = video_vpu2_bin_size(s->codec_hfi, s->width, s->height, VIDEO_HFI_SM8350_VPP_PIPES);
	uint32_t def_dpb = video_sess_default_dpb_count(s->width, s->height);
	uint32_t comv_cnt = (s->dpb_count ? s->dpb_count : def_dpb) + 4u;
	uint32_t scr1_sz = video_vpu2_scratch1_size(s->codec_hfi, s->width, s->height,
	    comv_cnt, VIDEO_HFI_SM8350_VPP_PIPES);

	if (!s->persist_set && persist_sz > 0) {
		if (!video_sg_alloc(&s->persist_buf, persist_sz)) {
			return false;
		}
		video_hfi_build_session_set_buf1(&sp, s->session_id, VIDEO_HFI_BUF_INTERNAL_PERSIST_1,
		    s->persist_buf.req_size, s->persist_buf.iova);
		if (!video_hfi_send(&sp, sizeof(sp))) {
			video_sg_free(&s->persist_buf);
			return false;
		}
		s->persist_set = true;
	}

	if (s->bin_set && (force_rebind || s->bin_buf.req_size < bin_sz)) {
		(void)video_sess_release_internal_locked(s, &s->bin_buf, &s->bin_set, VIDEO_HFI_BUF_INTERNAL_SCRATCH);
	}
	if (!s->bin_set && bin_sz > 0) {
		if (!video_sg_alloc(&s->bin_buf, bin_sz)) {
			return false;
		}
		video_hfi_build_session_set_buf1(&sp, s->session_id, VIDEO_HFI_BUF_INTERNAL_SCRATCH,
		    s->bin_buf.req_size, s->bin_buf.iova);
		if (!video_hfi_send(&sp, sizeof(sp))) {
			video_sg_free(&s->bin_buf);
			return false;
		}
		s->bin_set = true;
	}

	if (s->scratch1_set && (force_rebind || s->scratch1_buf.req_size < scr1_sz)) {
		(void)video_sess_release_internal_locked(s, &s->scratch1_buf, &s->scratch1_set,
		    VIDEO_HFI_BUF_INTERNAL_SCRATCH_1);
	}
	if (!s->scratch1_set && scr1_sz > 0) {
		if (!video_sg_alloc(&s->scratch1_buf, scr1_sz)) {
			return false;
		}
		video_hfi_build_session_set_buf1(&sp, s->session_id, VIDEO_HFI_BUF_INTERNAL_SCRATCH_1,
		    s->scratch1_buf.req_size, s->scratch1_buf.iova);
		if (!video_hfi_send(&sp, sizeof(sp))) {
			video_sg_free(&s->scratch1_buf);
			return false;
		}
		s->scratch1_set = true;
	}

	return true;
}

static void
video_sess_free_output_pools_locked(struct darwin_video_session *s)
{
	for (uint32_t i = 0; i < VIDEO_MAX_DPB_SLOTS; i++) {
		video_sg_free(&s->dpb_slots[i].buf);
		s->dpb_slots[i].queued = false;
	}
	s->dpb_count = 0;
	for (uint32_t i = 0; i < VIDEO_MAX_OUT_SLOTS; i++) {
		video_sg_free(&s->out_slots[i].buf);
		s->out_slots[i].queued = false;
		s->out_slots[i].ready = false;
	}
	s->out_count = 0;
	s->ready_head = 0;
	s->ready_tail = 0;
}

/*
 * Handle HFI_EVENT_SESSION_SEQUENCE_CHANGED (both initial port settings change and mid-stream DRC).
 * Must be called with s->lock held; never called from video_rx_thread.
 */
static int
video_sess_handle_drc_locked(struct darwin_video_session *s)
{
	struct video_hfi_seq_info si;
	struct video_hfi_session_cmd_pkt cont_pkt;
	struct video_hfi_session_ftb_pkt ftb_pkt;
	uint32_t want_dpb, want_out, ev_data1;
	int rc = 0;

	/*
	 * Serialize concurrent decode/pop/drain threads: DRC sleeps inside flush and
	 * RELEASE_BUFFERS (dropping s->lock), so a second thread must wait until the
	 * first finishes reconfiguring internal + DPB/OUT pools rather than running a
	 * duplicate DRC that overwrites live IOVAs under VPU DMA.
	 */
	while (s->drc_in_progress && !s->stopping && !video_stopping && s->fatal_err == 0) {
		uint64_t dl;
		clock_interval_to_deadline(50u, NSEC_PER_MSEC, &dl);
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, dl);
	}
	if (!s->drc_pending || s->stopping || video_stopping || s->fatal_err != 0) {
		return s->fatal_err ? EIO : 0;
	}

	/* Claim this DRC atomically before any sleeping HFI command releases s->lock. */
	si = s->pending_seq;
	ev_data1 = s->drc_event_data1;
	s->drc_pending = false;
	s->drc_in_progress = true;

	uint32_t luma_bd = si.bit_depth & 0xffffu;
	uint32_t chroma_bd = (si.bit_depth >> 16) & 0xffffu;
	bool want_10bit = false;
	if (luma_bd == VIDEO_HFI_BITDEPTH_8 && chroma_bd == VIDEO_HFI_BITDEPTH_8) {
		want_10bit = false;
	} else if (luma_bd == VIDEO_HFI_BITDEPTH_10 &&
	    (chroma_bd == VIDEO_HFI_BITDEPTH_10 || chroma_bd == VIDEO_HFI_BITDEPTH_8)) {
		want_10bit = true;
	} else {
		say("video: sess %#x unsupported bit_depth=%#x (luma=%u chroma=%u)\n",
		    s->session_id, si.bit_depth, luma_bd, chroma_bd);
		s->fatal_err = 0xdead0010u;
		rc = ENOTSUP;
		goto out;
	}

	/* On a mid-stream resolution/bitdepth change (after initial DRC), flush output buffers first. */
	if (s->first_drc_done) {
		struct video_hfi_session_flush_pkt fp;
		uint32_t fseq = s->flush_seq;
		s->flushing = true;
		video_hfi_build_session_flush(&fp, s->session_id, VIDEO_HFI_FLUSH_OUTPUT);
		if (video_hfi_send(&fp, sizeof(fp))) {
			(void)video_sess_wait_flush_locked(s, fseq, VIDEO_CMD_TIMEOUT_MS);
		}
		s->flushing = false;
		video_sess_free_output_pools_locked(s);
	}

	s->is_10bit = want_10bit;
	s->width = si.width;
	s->height = si.height;
	s->crop_left = si.crop_left;
	s->crop_top = si.crop_top;
	s->crop_width = si.crop_width ? si.crop_width : si.width;
	s->crop_height = si.crop_height ? si.crop_height : si.height;
	if (s->is_10bit) {
		video_vpu2_p010_layout(s->width, s->height, &s->nv12);
		s->qc08c_bytes = video_vpu2_tp10_ubwc_size(s->width, s->height);
	} else {
		video_vpu2_nv12_layout(s->width, s->height, &s->nv12);
		s->qc08c_bytes = video_vpu2_qc08c_size(s->width, s->height);
	}

	want_dpb = video_u32_max(si.fw_min_count, 6u);
	if (want_dpb > VIDEO_MAX_DPB_SLOTS) {
		want_dpb = VIDEO_MAX_DPB_SLOTS;
	}
	want_out = video_u32_max(want_dpb + 2u, 6u);
	if (want_out > VIDEO_MAX_OUT_SLOTS) {
		want_out = VIDEO_MAX_OUT_SLOTS;
	}
	s->dpb_count = want_dpb;
	s->out_count = want_out;

	bool insufficient = (ev_data1 == VIDEO_HFI_EVENT_SEQ_INSUFFICIENT);
	if (!video_sess_send_config_props(s, insufficient)) {
		s->fatal_err = 0xdead0011u;
		rc = EIO;
		goto out;
	}
	if (!video_sess_ensure_internal_locked(s, insufficient)) {
		s->fatal_err = 0xdead0012u;
		rc = ENOMEM;
		goto out;
	}

	/* Re-assert STAGE_2 work mode and 4 VPP pipes before SESSION_CONTINUE (matches VPU 2.0 DRC order). */
	{
		struct video_hfi_session_set_u32_pkt u32p;
		video_hfi_build_session_set_u32(&u32p, s->session_id,
		    VIDEO_HFI_PROP_PARAM_WORK_MODE, VIDEO_HFI_WORK_MODE_STAGE_2);
		if (!video_hfi_send(&u32p, sizeof(u32p))) {
			s->fatal_err = 0xdead0012u;
			rc = EIO;
			goto out;
		}
		video_hfi_build_session_set_u32(&u32p, s->session_id,
		    VIDEO_HFI_PROP_PARAM_WORK_ROUTE, VIDEO_HFI_SM8350_VPP_PIPES);
		if (!video_hfi_send(&u32p, sizeof(u32p))) {
			s->fatal_err = 0xdead0012u;
			rc = EIO;
			goto out;
		}
	}

	for (uint32_t i = 0; i < s->dpb_count; i++) {
		if (!video_sg_alloc(&s->dpb_slots[i].buf, s->qc08c_bytes)) {
			s->dpb_count = i;
			s->fatal_err = 0xdead0013u;
			rc = ENOMEM;
			goto out;
		}
	}
	for (uint32_t i = 0; i < s->out_count; i++) {
		if (!video_sg_alloc(&s->out_slots[i].buf, s->nv12.total_bytes)) {
			s->out_count = i;
			s->fatal_err = 0xdead0014u;
			rc = ENOMEM;
			goto out;
		}
	}

	/*
	 * Send HFI_CMD_SESSION_CONTINUE FIRST so firmware exits the port-settings-changed
	 * pause state, then queue DPB (stream_id 0) and linear OUTPUT2 (stream_id 1) buffers.
	 */
	s->first_drc_done = true;

	video_hfi_build_session_cmd(&cont_pkt, s->session_id, VIDEO_HFI_CMD_SESSION_CONTINUE);
	if (!video_hfi_send(&cont_pkt, sizeof(cont_pkt))) {
		s->fatal_err = 0xdead0017u;
		rc = EIO;
		goto out;
	}

	for (uint32_t i = 0; i < s->dpb_count; i++) {
		video_hfi_build_session_ftb(&ftb_pkt, s->session_id, 0u,
		    s->dpb_slots[i].buf.iova, s->dpb_slots[i].buf.req_size, i);
		if (!video_hfi_send(&ftb_pkt, sizeof(ftb_pkt))) {
			s->fatal_err = 0xdead0015u;
			rc = EIO;
			goto out;
		}
		s->dpb_slots[i].queued = true;
	}
	for (uint32_t i = 0; i < s->out_count; i++) {
		video_hfi_build_session_ftb(&ftb_pkt, s->session_id, 1u,
		    s->out_slots[i].buf.iova, s->out_slots[i].buf.req_size, i);
		if (!video_hfi_send(&ftb_pkt, sizeof(ftb_pkt))) {
			s->fatal_err = 0xdead0016u;
			rc = EIO;
			goto out;
		}
		s->out_slots[i].queued = true;
	}

	say("video: sess %#x DRC ready: %ux%u %s(stride=%u scan=%u sz=%u) CONTINUE -> DPB=%ux%u OUT=%u\n",
	    s->session_id, s->width, s->height, s->is_10bit ? "P010" : "NV12",
	    s->nv12.y_stride, s->nv12.y_scanlines,
	    s->nv12.total_bytes, s->dpb_count, s->qc08c_bytes, s->out_count);

out:
	s->drc_in_progress = false;
	thread_wakeup((event_t)s);
	return rc;
}

bool
darwin_video_is_ready(void)
{
	return video_ready && !video_stopping;
}

void
darwin_video_get_info(struct darwin_video_info *out)
{
	if (out == NULL) {
		return;
	}
	bzero(out, sizeof(*out));
	out->ready = darwin_video_is_ready() ? 1u : 0u;
	out->dec_codecs = video_caps.dec_codecs;
	out->enc_codecs = video_caps.enc_codecs;
	out->max_sessions = VIDEO_MAX_SESSIONS;
	strlcpy(out->fw_version, video_fw_version, sizeof(out->fw_version));
}

struct darwin_video_session *
darwin_video_session_open(uint32_t codec, uint32_t width, uint32_t height)
{
	struct darwin_video_session *s = NULL;
	struct video_hfi_session_open_pkt op;
	struct video_hfi_session_cmd_pkt cp;
	uint32_t codec_hfi = video_codec_to_hfi(codec);
	uint32_t seq;

	if (!darwin_video_is_ready() || codec_hfi == 0) {
		return NULL;
	}
	if ((video_caps.dec_codecs & codec_hfi) == 0) {
		say("video: codec %u (hfi %#x) not supported by firmware (dec=%#x)\n",
		    codec, codec_hfi, video_caps.dec_codecs);
		return NULL;
	}
	if (width < 128u) width = 320u;
	if (height < 128u) height = 240u;
	if (width > 8192u || height > 8192u) {
		return NULL;
	}

	lck_mtx_lock(&video_sess_lock);
	for (uint32_t i = 0; i < VIDEO_MAX_SESSIONS; i++) {
		if (!video_sessions[i].in_use) {
			s = &video_sessions[i];
			bzero(s, sizeof(*s));
			lck_mtx_init(&s->lock, &video_lck_grp, LCK_ATTR_NULL);
			s->in_use = true;
			s->session_id = video_next_session_id++;
			if (video_next_session_id > 0xffffu) {
				video_next_session_id = 0x101u;
			}
			s->codec_api = codec;
			s->codec_hfi = codec_hfi;
			s->width = width;
			s->height = height;
			s->crop_width = width;
			s->crop_height = height;
			video_vpu2_nv12_layout(width, height, &s->nv12);
			s->qc08c_bytes = video_vpu2_qc08c_size(width, height);
			break;
		}
	}
	lck_mtx_unlock(&video_sess_lock);
	if (s == NULL) {
		say("video: all %u decode session slots busy\n", VIDEO_MAX_SESSIONS);
		return NULL;
	}

	lck_mtx_lock(&s->lock);

	/* 1. HFI_CMD_SYS_SESSION_INIT */
	seq = s->cmd_seq;
	video_hfi_build_session_open(&op, s->session_id, s->codec_hfi);
	if (!video_hfi_send(&op, sizeof(op)) ||
	    video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SYS_SESSION_INIT, VIDEO_CMD_TIMEOUT_MS) != 0) {
		lck_mtx_unlock(&s->lock);
		darwin_video_session_close(s);
		return NULL;
	}
	s->hfi_opened = true;

	/* 2. Pre-stream split-mode decoder properties + internal PERSIST/BIN/SCRATCH_1 buffers */
	if (!video_sess_send_config_props(s, true) || !video_sess_ensure_internal_locked(s, false)) {
		lck_mtx_unlock(&s->lock);
		darwin_video_session_close(s);
		return NULL;
	}

	/* 3. Allocate initial compressed input buffer slots (256 KiB each, grown on demand) */
	for (uint32_t i = 0; i < VIDEO_IN_SLOTS; i++) {
		if (!video_sg_alloc(&s->in_slots[i].buf, VIDEO_IN_DEFAULT_BYTES)) {
			lck_mtx_unlock(&s->lock);
			darwin_video_session_close(s);
			return NULL;
		}
	}

	/* 4. LOAD_RESOURCES -> START */
	seq = s->cmd_seq;
	video_hfi_build_session_cmd(&cp, s->session_id, VIDEO_HFI_CMD_SESSION_LOAD_RESOURCES);
	if (!video_hfi_send(&cp, sizeof(cp)) ||
	    video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SESSION_LOAD_RESOURCES, VIDEO_CMD_TIMEOUT_MS) != 0) {
		lck_mtx_unlock(&s->lock);
		darwin_video_session_close(s);
		return NULL;
	}
	s->resources_loaded = true;

	seq = s->cmd_seq;
	video_hfi_build_session_cmd(&cp, s->session_id, VIDEO_HFI_CMD_SESSION_START);
	if (!video_hfi_send(&cp, sizeof(cp)) ||
	    video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SESSION_START, VIDEO_CMD_TIMEOUT_MS) != 0) {
		lck_mtx_unlock(&s->lock);
		darwin_video_session_close(s);
		return NULL;
	}
	s->started = true;

	lck_mtx_unlock(&s->lock);
	return s;
}

int
darwin_video_session_decode(struct darwin_video_session *s, const uint8_t *data, uint32_t len,
    uint64_t pts, uint32_t flags)
{
	struct video_hfi_session_etb_pkt etb;
	uint64_t deadline;
	uint32_t slot = ~0u;
	int rc = 0;

	if (s == NULL || data == NULL || len == 0 || len > VIDEO_IN_MAX_BYTES) {
		return EINVAL;
	}

	lck_mtx_lock(&s->lock);
	if (!s->started || s->stopping || s->fatal_err != 0) {
		lck_mtx_unlock(&s->lock);
		return EIO;
	}

	clock_interval_to_deadline(VIDEO_CMD_TIMEOUT_MS, NSEC_PER_MSEC, &deadline);
	for (;;) {
		if (s->drc_pending || s->drc_in_progress) {
			rc = video_sess_handle_drc_locked(s);
			if (rc != 0) {
				lck_mtx_unlock(&s->lock);
				return rc;
			}
		}
		for (uint32_t i = 0; i < VIDEO_IN_SLOTS; i++) {
			if (!s->in_slots[i].queued) {
				slot = i;
				break;
			}
		}
		if (slot != ~0u || s->fatal_err != 0 || s->stopping || video_stopping) {
			break;
		}
		if (mach_absolute_time() >= deadline) {
			lck_mtx_unlock(&s->lock);
			return ETIMEDOUT;
		}
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
	}

	if (slot == ~0u || s->fatal_err != 0 || s->stopping) {
		lck_mtx_unlock(&s->lock);
		return EIO;
	}

	/* Grow input slot dynamically if AU exceeds current slot size (e.g. large 4K IDR). */
	if (s->in_slots[slot].buf.alloc_size < len) {
		video_sg_free(&s->in_slots[slot].buf);
		if (!video_sg_alloc(&s->in_slots[slot].buf, len)) {
			lck_mtx_unlock(&s->lock);
			return ENOMEM;
		}
	}

	memcpy((void *)s->in_slots[slot].buf.va, data, len);
	darwin_cache_clean(s->in_slots[slot].buf.va,
	    s->in_slots[slot].buf.va + video_align_up(len, DARWIN_CACHE_LINE));

	video_hfi_build_session_etb(&etb, s->session_id, s->in_slots[slot].buf.iova,
	    s->in_slots[slot].buf.alloc_size, len, slot, pts, flags);
	if (!video_hfi_send(&etb, sizeof(etb))) {
		lck_mtx_unlock(&s->lock);
		return EIO;
	}
	s->in_slots[slot].queued = true;
	lck_mtx_unlock(&s->lock);
	return 0;
}

int
darwin_video_session_drain(struct darwin_video_session *s)
{
	struct video_hfi_session_etb_pkt dp;
	uint64_t deadline;

	if (s == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(&s->lock);
	if (!s->started || s->stopping || s->fatal_err != 0) {
		lck_mtx_unlock(&s->lock);
		return EIO;
	}

	/*
	 * Wait briefly for initial SEQ_CHANGED (FIRST_IPSC) before queuing EOS drain so
	 * output/DPB pools and SESSION_CONTINUE are active before firmware sees EOS.
	 * Keep the wait bounded to 300 ms (real SEQ_CHANGED arrives in ~3-5 ms) so a
	 * VideoToolbox 'dfin' drain never exceeds Guest's 1.1 s reply timeout.
	 */
	if (!s->first_drc_done) {
		clock_interval_to_deadline(300u, NSEC_PER_MSEC, &deadline);
		while (!s->drc_pending && !s->drc_in_progress && !s->first_drc_done &&
		    s->fatal_err == 0 && !s->stopping && !video_stopping) {
			if (mach_absolute_time() >= deadline) {
				break;
			}
			lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
		}
	}
	if (s->drc_pending || s->drc_in_progress) {
		int rc = video_sess_handle_drc_locked(s);
		if (rc != 0) {
			lck_mtx_unlock(&s->lock);
			return rc;
		}
	}
	if (!s->eos_sent) {
		video_hfi_build_session_drain(&dp, s->session_id);
		if (!video_hfi_send(&dp, sizeof(dp))) {
			lck_mtx_unlock(&s->lock);
			return EIO;
		}
		s->eos_sent = true;
	}
	lck_mtx_unlock(&s->lock);
	return 0;
}

/*
 * Zero-intermediate-buffer pop: invokes cb(nv12_va, avail_len, &info, ctx) while holding
 * the VPU output slot (without holding s->lock so cb may safely perform Guest IPC and
 * MiniIOSurface copies), then recycles the output slot back to VPU hardware.
 * Returns:
 *   1  : decoded frame delivered to cb
 *   0  : EOS reached (no more frames)
 *  <0  : negative errno (-ETIMEDOUT, -EIO, -EINVAL)
 */
int
darwin_video_session_pop_frame_cb(struct darwin_video_session *s, uint32_t timeout_ms,
    darwin_video_frame_cb_t cb, void *ctx)
{
	uint64_t deadline;

	if (s == NULL) {
		return -EINVAL;
	}

	lck_mtx_lock(&s->lock);
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);

	for (;;) {
		if (s->drc_pending || s->drc_in_progress) {
			int drc_rc = video_sess_handle_drc_locked(s);
			if (drc_rc != 0) {
				lck_mtx_unlock(&s->lock);
				return -drc_rc;
			}
		}
		if (s->ready_head != s->ready_tail) {
			uint32_t tag = s->ready_fifo[s->ready_head];
			s->ready_head = (s->ready_head + 1u) % VIDEO_READY_FIFO_CAP;
			struct video_out_slot *os = &s->out_slots[tag];
			struct darwin_video_frame_info info;

			bzero(&info, sizeof(info));
			darwin_cache_invalidate(os->buf.va, os->buf.va + os->buf.alloc_size);

			info.width = s->width;
			info.height = s->height;
			info.y_stride = s->nv12.y_stride;
			info.y_scanlines = s->nv12.y_scanlines;
			info.uv_stride = s->nv12.uv_stride;
			info.uv_scanlines = s->nv12.uv_scanlines;
			info.crop_left = s->crop_left;
			info.crop_top = s->crop_top;
			info.crop_width = s->crop_width;
			info.crop_height = s->crop_height;
			info.filled_len = os->filled_len;
			info.pic_type = os->pic_type;
			info.flags = os->flags | (s->is_10bit ? DARWIN_VIDEO_FLAG_P010 : 0u);
			info.pts = os->pts;

			const uint8_t *nv12_ptr = NULL;
			uint32_t avail = 0;
			if (os->offset < os->buf.alloc_size) {
				nv12_ptr = (const uint8_t *)(os->buf.va + os->offset);
				avail = os->buf.alloc_size - os->offset;
			}

			/* Unlock s->lock while cb copies into MiniIOSurface / runs Guest IPC. */
			lck_mtx_unlock(&s->lock);
			if (cb != NULL && nv12_ptr != NULL) {
				cb(nv12_ptr, avail, &info, ctx);
			}
			lck_mtx_lock(&s->lock);

			os->ready = false;
			if (!s->stopping && !s->flushing && !s->eos_reached && s->fatal_err == 0 && os->buf.iova != 0) {
				struct video_hfi_session_ftb_pkt rq;
				darwin_cache_flush(os->buf.va, os->buf.va + os->buf.alloc_size);
				video_hfi_build_session_ftb(&rq, s->session_id, 1u,
				    os->buf.iova, os->buf.req_size, tag);
				if (video_hfi_send(&rq, sizeof(rq))) {
					os->queued = true;
				}
			}
			lck_mtx_unlock(&s->lock);
			return 1;
		}
		if (s->eos_reached) {
			lck_mtx_unlock(&s->lock);
			return 0;
		}
		if (s->fatal_err != 0 || s->stopping || video_stopping) {
			lck_mtx_unlock(&s->lock);
			return -EIO;
		}
		if (timeout_ms == 0 || mach_absolute_time() >= deadline) {
			lck_mtx_unlock(&s->lock);
			return -ETIMEDOUT;
		}
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
	}
}

void
darwin_video_session_abort(struct darwin_video_session *s)
{
	if (s == NULL) {
		return;
	}
	lck_mtx_lock(&s->lock);
	s->stopping = true;
	thread_wakeup((event_t)s);
	lck_mtx_unlock(&s->lock);
}

/*
 * Dequeue one decoded linear NV12 frame into dst_nv12 (if non-NULL).
 * Returns:
 *   1  : decoded frame copied & metadata written to info_out
 *   0  : EOS reached (no more frames)
 *  <0  : negative errno (-ETIMEDOUT, -EIO, -EINVAL)
 */
int
darwin_video_session_pop_frame(struct darwin_video_session *s, uint8_t *dst_nv12, uint32_t dst_cap,
    struct darwin_video_frame_info *info_out, uint32_t timeout_ms)
{
	uint64_t deadline;

	if (s == NULL || info_out == NULL) {
		return -EINVAL;
	}
	bzero(info_out, sizeof(*info_out));

	lck_mtx_lock(&s->lock);
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);

	for (;;) {
		if (s->drc_pending || s->drc_in_progress) {
			int drc_rc = video_sess_handle_drc_locked(s);
			if (drc_rc != 0) {
				lck_mtx_unlock(&s->lock);
				return -drc_rc;
			}
		}
		if (s->ready_head != s->ready_tail) {
			uint32_t tag = s->ready_fifo[s->ready_head];
			s->ready_head = (s->ready_head + 1u) % VIDEO_READY_FIFO_CAP;
			struct video_out_slot *os = &s->out_slots[tag];

			darwin_cache_invalidate(os->buf.va, os->buf.va + os->buf.alloc_size);

			info_out->width = s->width;
			info_out->height = s->height;
			info_out->y_stride = s->nv12.y_stride;
			info_out->y_scanlines = s->nv12.y_scanlines;
			info_out->uv_stride = s->nv12.uv_stride;
			info_out->uv_scanlines = s->nv12.uv_scanlines;
			info_out->crop_left = s->crop_left;
			info_out->crop_top = s->crop_top;
			info_out->crop_width = s->crop_width;
			info_out->crop_height = s->crop_height;
			info_out->filled_len = os->filled_len;
			info_out->pic_type = os->pic_type;
			info_out->flags = os->flags | (s->is_10bit ? DARWIN_VIDEO_FLAG_P010 : 0u);
			info_out->pts = os->pts;

			if (dst_nv12 != NULL && dst_cap > 0 && os->offset < os->buf.alloc_size) {
				uint32_t avail = os->buf.alloc_size - os->offset;
				uint32_t copy_n = video_u32_min(os->filled_len, video_u32_min(dst_cap, avail));
				memcpy(dst_nv12, (const void *)(os->buf.va + os->offset), copy_n);
			}
			os->ready = false;

			/* Re-queue output slot back to VPU immediately for continuous decoding. */
			if (!s->stopping && !s->flushing && !s->eos_reached && s->fatal_err == 0 && os->buf.iova != 0) {
				struct video_hfi_session_ftb_pkt rq;
				darwin_cache_flush(os->buf.va, os->buf.va + os->buf.alloc_size);
				video_hfi_build_session_ftb(&rq, s->session_id, 1u,
				    os->buf.iova, os->buf.req_size, tag);
				if (video_hfi_send(&rq, sizeof(rq))) {
					os->queued = true;
				}
			}
			lck_mtx_unlock(&s->lock);
			return 1;
		}
		if (s->eos_reached) {
			info_out->flags = DARWIN_VIDEO_FLAG_EOS;
			lck_mtx_unlock(&s->lock);
			return 0;
		}
		if (s->fatal_err != 0 || s->stopping || video_stopping) {
			lck_mtx_unlock(&s->lock);
			return -EIO;
		}
		if (timeout_ms == 0 || mach_absolute_time() >= deadline) {
			if (timeout_ms > 0) {
				say("video: sess %#x pop_frame timeout: etb=%u ftb=%u drc=%d first_drc=%d eos=%d fatal=%#x irqs=%u\n",
				    s->session_id, s->etb_done_count, s->ftb_done_count,
				    s->drc_pending, s->first_drc_done, s->eos_reached, s->fatal_err, video_irq_count);
			}
			lck_mtx_unlock(&s->lock);
			return -ETIMEDOUT;
		}
		lck_mtx_sleep_deadline(&s->lock, LCK_SLEEP_DEFAULT, (event_t)s, THREAD_UNINT, deadline);
	}
}

void
darwin_video_session_close(struct darwin_video_session *s)
{
	struct video_hfi_session_cmd_pkt cp;
	struct video_hfi_session_flush_pkt fp;
	uint32_t seq;

	if (s == NULL) {
		return;
	}
	lck_mtx_lock(&s->lock);
	s->stopping = true;

	if (s->started && s->fatal_err == 0 && !video_stopping && video_rx_running) {
		s->flushing = true;
		seq = s->flush_seq;
		video_hfi_build_session_flush(&fp, s->session_id, VIDEO_HFI_FLUSH_ALL);
		if (video_hfi_send(&fp, sizeof(fp))) {
			(void)video_sess_wait_flush_locked(s, seq, VIDEO_CMD_TIMEOUT_MS);
		}
		s->flushing = false;

		seq = s->cmd_seq;
		video_hfi_build_session_cmd(&cp, s->session_id, VIDEO_HFI_CMD_SESSION_STOP);
		if (video_hfi_send(&cp, sizeof(cp))) {
			(void)video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SESSION_STOP, VIDEO_CMD_TIMEOUT_MS);
		}
	}
	s->started = false;

	if (s->fatal_err == 0 && !video_stopping && video_rx_running) {
		(void)video_sess_release_internal_locked(s, &s->bin_buf, &s->bin_set, VIDEO_HFI_BUF_INTERNAL_SCRATCH);
		(void)video_sess_release_internal_locked(s, &s->scratch1_buf, &s->scratch1_set,
		    VIDEO_HFI_BUF_INTERNAL_SCRATCH_1);
		(void)video_sess_release_internal_locked(s, &s->persist_buf, &s->persist_set,
		    VIDEO_HFI_BUF_INTERNAL_PERSIST_1);
	} else {
		video_sg_free(&s->bin_buf);
		video_sg_free(&s->scratch1_buf);
		video_sg_free(&s->persist_buf);
		s->bin_set = s->scratch1_set = s->persist_set = false;
	}

	if (s->resources_loaded && s->fatal_err == 0 && !video_stopping && video_rx_running) {
		seq = s->cmd_seq;
		video_hfi_build_session_cmd(&cp, s->session_id, VIDEO_HFI_CMD_SESSION_RELEASE_RESOURCES);
		if (video_hfi_send(&cp, sizeof(cp))) {
			(void)video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SESSION_RELEASE_RESOURCES, VIDEO_CMD_TIMEOUT_MS);
		}
	}
	s->resources_loaded = false;

	if (s->hfi_opened && s->fatal_err == 0 && !video_stopping && video_rx_running) {
		seq = s->cmd_seq;
		video_hfi_build_session_cmd(&cp, s->session_id, VIDEO_HFI_CMD_SYS_SESSION_END);
		if (video_hfi_send(&cp, sizeof(cp))) {
			(void)video_sess_wait_cmd_locked(s, seq, VIDEO_HFI_MSG_SYS_SESSION_END, VIDEO_CMD_TIMEOUT_MS);
		}
	}
	s->hfi_opened = false;

	for (uint32_t i = 0; i < VIDEO_IN_SLOTS; i++) {
		video_sg_free(&s->in_slots[i].buf);
		s->in_slots[i].queued = false;
	}
	video_sess_free_output_pools_locked(s);

	lck_mtx_unlock(&s->lock);

	lck_mtx_lock(&video_sess_lock);
	s->in_use = false;
	lck_mtx_destroy(&s->lock, &video_lck_grp);
	lck_mtx_unlock(&video_sess_lock);
}

/* ---- /dev/darwin-video character device (for Phase 2 CLI tools) ------------------------- */

static int
video_dev_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	if (!darwin_video_is_ready()) {
		return ENXIO;
	}
	lck_mtx_lock(&video_lock);
	if (video_dev_opened) {
		lck_mtx_unlock(&video_lock);
		return EBUSY;
	}
	video_dev_opened = true;
	lck_mtx_unlock(&video_lock);
	return 0;
}

static int
video_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	struct darwin_video_session *s;

	lck_mtx_lock(&video_dev_lock);
	s = video_dev_session;
	video_dev_session = NULL;
	lck_mtx_unlock(&video_dev_lock);

	lck_mtx_lock(&video_lock);
	video_dev_opened = false;
	lck_mtx_unlock(&video_lock);

	if (s != NULL) {
		darwin_video_session_close(s);
	}
	return 0;
}

static int
video_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	int err = 0;

	if (cmd == DARWIN_VIDEO_IOC_INFO) {
		darwin_video_get_info((struct darwin_video_info *)(void *)data);
		return 0;
	}

	lck_mtx_lock(&video_dev_lock);
	switch (cmd) {
	case DARWIN_VIDEO_IOC_OPEN: {
		struct darwin_video_open_req *req = (struct darwin_video_open_req *)(void *)data;
		if (video_dev_session != NULL) {
			darwin_video_session_close(video_dev_session);
			video_dev_session = NULL;
		}
		video_dev_session = darwin_video_session_open(req->codec, req->width, req->height);
		err = (video_dev_session != NULL) ? 0 : EIO;
		break;
	}

	case DARWIN_VIDEO_IOC_DECODE: {
		struct darwin_video_decode_req *req = (struct darwin_video_decode_req *)(void *)data;
		if (video_dev_session == NULL) {
			err = ENXIO;
			break;
		}
		if (req->data_len == 0 || req->data_len > VIDEO_IN_MAX_BYTES || req->data_ptr == 0) {
			err = EINVAL;
			break;
		}
		uint8_t *kbuf = (uint8_t *)kalloc_data(req->data_len, Z_WAITOK);
		if (kbuf == NULL) {
			err = ENOMEM;
			break;
		}
		err = copyin((user_addr_t)req->data_ptr, kbuf, req->data_len);
		if (err == 0) {
			err = darwin_video_session_decode(video_dev_session, kbuf, req->data_len, req->pts, req->flags);
		}
		kfree_data(kbuf, req->data_len);
		break;
	}

	case DARWIN_VIDEO_IOC_DRAIN:
		if (video_dev_session == NULL) {
			err = ENXIO;
			break;
		}
		err = darwin_video_session_drain(video_dev_session);
		break;

	case DARWIN_VIDEO_IOC_GET_FRAME: {
		struct darwin_video_frame_req *req = (struct darwin_video_frame_req *)(void *)data;
		uint8_t *kbuf = NULL;
		uint32_t kcap = 0;

		if (video_dev_session == NULL) {
			err = ENXIO;
			break;
		}
		if (req->dst_ptr != 0 && req->dst_cap > 0) {
			kcap = video_u32_min(req->dst_cap, 32u * 1024u * 1024u);
			kbuf = (uint8_t *)kalloc_data(kcap, Z_WAITOK);
			if (kbuf == NULL) {
				err = ENOMEM;
				break;
			}
		}
		int rc = darwin_video_session_pop_frame(video_dev_session, kbuf, kcap, &req->info, req->timeout_ms);
		if (rc == 1 && kbuf != NULL) {
			uint32_t copy_n = video_u32_min(req->info.filled_len, kcap);
			err = copyout(kbuf, (user_addr_t)req->dst_ptr, copy_n);
		} else if (rc < 0) {
			err = -rc;
		}
		if (kbuf != NULL) {
			kfree_data(kbuf, kcap);
		}
		break;
	}

	case DARWIN_VIDEO_IOC_CLOSE:
		if (video_dev_session != NULL) {
			darwin_video_session_close(video_dev_session);
			video_dev_session = NULL;
		}
		break;

	default:
		err = ENOTTY;
		break;
	}
	lck_mtx_unlock(&video_dev_lock);
	return err;
}

static const struct cdevsw video_cdevsw = {
	.d_open = video_dev_open, .d_close = video_dev_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = video_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
video_dev_register(void)
{
	if (video_dev_made) {
		return;
	}
	int major = cdevsw_add(-1, &video_cdevsw);
	if (major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-video") != NULL) {
		video_dev_made = true;
		say("video: /dev/darwin-video ready (major %d)\n", major);
	}
}

/* ---- Phase 2 built-in hardware decode self-test (video=3) ------------------------------- */

static void
video_run_decode_selftest(void)
{
	const uint32_t w = 256u, h = 128u;
	struct video_vpu2_nv12_geom g;
	uint8_t *bs = NULL, *nv12 = NULL;
	uint32_t bs_cap = 96u * 1024u;
	bool passed = true;

	video_vpu2_nv12_layout(w, h, &g);
	bs = (uint8_t *)kalloc_data(bs_cap, Z_WAITOK);
	nv12 = (uint8_t *)kalloc_data(g.total_bytes, Z_WAITOK);
	if (bs == NULL || nv12 == NULL) {
		say("video: selftest alloc failed\n");
		goto out;
	}

	say("video: Phase 2 decode self-test starting (H.264 I_PCM %ux%u bit-exact + 10x session stress)\n", w, h);

	/* Test 1: 2-frame H.264 Baseline I_PCM bit-exact hardware decode verification */
	struct darwin_video_session *s = darwin_video_session_open(DARWIN_VIDEO_CODEC_H264, w, h);
	if (s == NULL) {
		say("video: selftest[H264-IPCM]: open FAILED\n");
		passed = false;
		goto out;
	}

	for (uint32_t fi = 0; fi < 2u; fi++) {
		uint32_t len = video_h264_build_ipcm_frame(bs, bs_cap, w, h, fi);
		int rc = darwin_video_session_decode(s, bs, len, (uint64_t)(fi + 1u) * 1000ull, 0u);
		if (rc != 0) {
			say("video: selftest[H264-IPCM]: decode frame %u FAILED (rc=%d)\n", fi, rc);
			passed = false;
			break;
		}
	}
	if (passed && darwin_video_session_drain(s) != 0) {
		say("video: selftest[H264-IPCM]: drain FAILED\n");
		passed = false;
	}

	uint32_t got_frames = 0;
	while (passed) {
		struct darwin_video_frame_info info;
		int rc = darwin_video_session_pop_frame(s, nv12, g.total_bytes, &info, 2000u);
		if (rc == 0) {
			break;
		}
		if (rc < 0) {
			say("video: selftest[H264-IPCM]: pop_frame FAILED (rc=%d, got=%u)\n", rc, got_frames);
			passed = false;
			break;
		}
		uint32_t bad = video_h264_verify_ipcm_nv12(nv12, w, h,
		    info.y_stride, info.y_scanlines, info.uv_stride, got_frames);
		say("video: selftest[H264-IPCM]: frame[%u] %ux%u stride=%u/%u pts=%llu filled=%u mismatches=%u\n",
		    got_frames, info.width, info.height, info.y_stride, info.y_scanlines,
		    info.pts, info.filled_len, bad);
		if (bad != 0 || info.width != w || info.height != h) {
			passed = false;
		}
		got_frames++;
	}
	darwin_video_session_close(s);

	if (!passed || got_frames != 2u || vsmmu.iova_used_blocks != 0) {
		say("video: selftest[H264-IPCM]: FAILED (passed=%d frames=%u dyn_used=%u)\n",
		    passed, got_frames, vsmmu.iova_used_blocks);
		passed = false;
	} else {
		say("video: selftest[H264-IPCM]: BIT-EXACT PASSED (2/2 frames, 0 pixel mismatches, 0 IOVA leaks)\n");
	}

	/* Test 2: 10x consecutive open -> decode -> drain -> close stress loop (0 SMMU faults, 0 IOVA leaks) */
	if (passed) {
		uint32_t len0 = video_h264_build_ipcm_frame(bs, bs_cap, w, h, 0u);
		uint32_t stress_ok = 0;
		for (uint32_t iter = 0; iter < 10u; iter++) {
			struct darwin_video_session *ts = darwin_video_session_open(DARWIN_VIDEO_CODEC_H264, w, h);
			if (ts == NULL) {
				say("video: selftest[stress]: iter %u open FAILED\n", iter);
				passed = false;
				break;
			}
			struct darwin_video_frame_info info;
			int rc = darwin_video_session_decode(ts, bs, len0, (uint64_t)(iter + 1u) * 1000ull, 0u);
			if (rc == 0) rc = darwin_video_session_drain(ts);
			if (rc == 0) {
				int prc = darwin_video_session_pop_frame(ts, nv12, g.total_bytes, &info, 2000u);
				if (prc == 1 && video_h264_verify_ipcm_nv12(nv12, w, h,
				    info.y_stride, info.y_scanlines, info.uv_stride, 0u) == 0) {
					(void)darwin_video_session_pop_frame(ts, NULL, 0u, &info, 1000u);
					stress_ok++;
				} else {
					say("video: selftest[stress]: iter %u decode/verify FAILED (prc=%d)\n", iter, prc);
					passed = false;
				}
			} else {
				passed = false;
			}
			darwin_video_session_close(ts);
			if (!passed) {
				break;
			}
		}

		bool smmu_ok = video_smmu_check_faults("selftest-p2");
		if (passed && stress_ok == 10u && smmu_ok && vsmmu.iova_used_blocks == 0) {
			say("video: Phase 2 decode self-test PASSED (10/10 stress sessions, 0 SMMU faults, 0 IOVA leaks)\n");
			video_set_status("p2-pass:%s", video_fw_ver_ok ? video_fw_version : "ok");
		} else {
			say("video: Phase 2 decode self-test FAILED (stress=%u/10 smmu_ok=%d dyn_used=%u)\n",
			    stress_ok, smmu_ok, vsmmu.iova_used_blocks);
			video_set_status("p2-fail");
		}
	} else {
		video_set_status("p2-fail");
	}

out:
	if (nv12 != NULL) kfree_data(nv12, g.total_bytes);
	if (bs != NULL) kfree_data(bs, bs_cap);
}

/* ---- Bringup & teardown orchestration --------------------------------------------------- */

static void
video_close_all_sessions(void)
{
	for (uint32_t i = 0; i < VIDEO_MAX_SESSIONS; i++) {
		if (video_sessions[i].in_use) {
			darwin_video_session_close(&video_sessions[i]);
		}
	}
}

static void
video_teardown_locked(bool leaving)
{
	const struct darwin_board *b = darwin_board();

	video_ready = false;
	if (!leaving) {
		board_video_paravirt_unpublish();
		video_close_all_sessions();
	}
	video_rx_shutdown();
	if (video_irq_attached && b != NULL && b->video.irq != 0) {
		gic_v3_spi_mask(32u + b->video.irq);
		gic_v3_spi_detach(32u + b->video.irq);
		video_irq_attached = false;
	}
	video_pas_shutdown();
	video_smmu_teardown(leaving);
	video_power_clocks_off(leaving);
	if (!leaving) {
		video_fw_release();
	}
	video_running = false;
}

static bool
video_bringup_locked(void)
{
	const struct darwin_board *b = darwin_board();
	uint32_t intid;

	video_set_status("starting");
	if (!video_fw_prepare()) {
		video_set_status("fail:fw");
		return false;
	}
	if (!video_smmu_setup()) {
		video_set_status("fail:smmu");
		goto fail;
	}
	if (!video_power_clocks_on()) {
		video_set_status("fail:clocks");
		goto fail;
	}

	video_irq_count = 0;
	video_irq_seen = 0;
	video_wd_count = 0;
	intid = 32u + b->video.irq;
	if (gic_v3_spi_attach(intid, false, video_irq_handler, NULL) != KERN_SUCCESS) {
		say("video: failed to attach GIC SPI %u (INTID %u)\n", b->video.irq, intid);
		video_set_status("fail:irq");
		goto fail;
	}
	video_irq_attached = true;

	if (!video_pas_load_and_auth()) {
		video_set_status("fail:pas");
		goto fail;
	}
	if (!video_boot_xtensa()) {
		video_set_status("fail:boot");
		goto fail;
	}
	if (!video_rx_start()) {
		video_set_status("fail:rx");
		goto fail;
	}
	if (!video_hfi_handshake()) {
		video_set_status("fail:hfi");
		goto fail;
	}

	(void)video_smmu_check_faults("ready");
	video_ready = true;
	video_running = true;
	video_dev_register();
	(void)board_video_paravirt_publish();
	video_set_status("ready:%s", video_fw_ver_ok ? video_fw_version : "ok");
	return true;

fail:
	video_teardown_locked(false);
	return false;
}

static void
video_worker(void *arg __unused, wait_result_t wr __unused)
{
	/* Give early boot / ramdisk / ADSP a brief head start before claiming SMMU & RPMh. */
	delay_for_interval(1500u, NSEC_PER_MSEC);

	lck_mtx_lock(&video_lock);
	if (video_stopping) {
		lck_mtx_unlock(&video_lock);
		return;
	}

	bool ok = video_bringup_locked();
	if (ok && video_mode == 2) {
		say("video: self-test mode (video=2): tearing down cleanly...\n");
		video_teardown_locked(false);
		video_set_status("selftest-pass:%s", video_fw_ver_ok ? video_fw_version : "ok");
		say("video: self-test teardown PASSED (clean PAS_SHUTDOWN + clocks + SMMU)\n");
	}
	lck_mtx_unlock(&video_lock);

	/* Run Phase 2 decode self-test without holding video_lock so /dev/darwin-video & stop stay responsive. */
	if (ok && video_mode == 3 && !video_stopping) {
		video_run_decode_selftest();
	}
}

/* ---- Sysctl status & driver entry points ------------------------------------------------ */

SYSCTL_NODE(_hw, OID_AUTO, video, CTLFLAG_RD | CTLFLAG_LOCKED, 0, "Qualcomm Venus VPU 2.0");

static int
sysctl_video_string SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	const char *s = (arg2 == 0) ? video_status_text : video_fw_version;
	return SYSCTL_OUT(req, s, strlen(s) + 1u);
}

SYSCTL_PROC(_hw_video, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_video_string, "A", "");
SYSCTL_PROC(_hw_video, OID_AUTO, fw_version, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 1, sysctl_video_string, "A", "");

/*
 * Boot-arg video=N: Qualcomm Venus / Iris2 VPU 2.0 video accelerator (board feature "video-vpu2").
 *   video=1 : bring up VPU 2.0, register /dev/darwin-video, stay ready for hardware decode sessions
 *   video=2 : bring up VPU 2.0 + immediate clean teardown self-test
 *   video=3 : bring up VPU 2.0 + run Phase 2 H.264/HEVC NV12 decode & 10x session stress self-test
 */
void
darwin_video_init(void)
{
	thread_t th = THREAD_NULL;

	if (!PE_parse_boot_argn("video", &video_mode, sizeof(video_mode)) || video_mode <= 0) {
		return;
	}
	if (!darwin_board_has(DARWIN_HAS_VIDEO_VPU2)) {
		if (video_mode > 1) {
			say("video: video=%d, but board lacks feature \"video-vpu2\"\n", video_mode);
		}
		return;
	}
	say("video: starting SM8350 VPU 2.0 bringup (video=%d, vpu=%#x, videocc=%#x, spi=%u, pas=%u)\n",
	    video_mode, darwin_board()->video.vpu, darwin_board()->video.videocc,
	    darwin_board()->video.irq, darwin_board()->video.pas_id);

	if (kernel_thread_start(video_worker, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		say("video: failed to start bringup thread\n");
	}
}

void
darwin_video_stop(void)
{
	/*
	 * loader_stop_subsystems() calls us while all cores and interrupts are still running
	 * (dpu_flip, camera, ddr are still active), so only skip locks if interrupts are off.
	 */
	bool leaving = !ml_get_interrupts_enabled();

	video_stopping = true;
	thread_wakeup((event_t)&video_irq_count);
	thread_wakeup((event_t)&video_sys_event);
	for (uint32_t i = 0; i < VIDEO_MAX_SESSIONS; i++) {
		if (video_sessions[i].in_use) {
			video_sessions[i].stopping = true;
			thread_wakeup((event_t)&video_sessions[i]);
		}
	}

	if (!leaving) {
		lck_mtx_lock(&video_lock);
	}
	if (video_running || video_pas_active || vsmmu.on || video_rails_voted) {
		say("video: stopping VPU 2.0 cleanly for exit\n");
		video_teardown_locked(leaving);
	}
	if (!leaving) {
		lck_mtx_unlock(&video_lock);
	}
}
