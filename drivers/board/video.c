// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Qualcomm Venus / Iris2 VPU 2.0 video accelerator driver for SM8350 (Xiaomi Mi 11 / venus).
 *
 * Phase 1 (hardware bringup & HFI Gen1 handshake):
 *   1. Read and validate split MDT firmware (vpu20_4v.mdt + vpu20_4v.bNN) from /fw (ramdisk or /darwin/fw).
 *   2. Allocate a contiguous 256 KiB uncached DMA block for HFI queue table + CMD/MSG/DBG rings + SFR,
 *      and map it at IOVA 0x25800000 via a dedicated 4 KiB Stage-1 context bank in apps_smmu (SID 0x2100/0x400).
 *   3. Power up SM8350 video subsystem in strict order:
 *        RPMh (mmcx.lvl) -> GCC video clocks -> VIDEOCC critical clocks + video_pll0 (Lucid 5LPE 720 MHz)
 *        -> mvs0_clk_src RCG -> mvs0c_gdsc + gcc_video_axi0 + mvs0c_clk -> mvs0_gdsc + mvs0_clk -> VPU presets & SPI 174.
 *   4. Authenticate and start firmware via TrustZone PAS ID 9 (SCM_PAS_INIT_IMAGE / MEM_SETUP / AUTH_AND_RESET)
 *      followed by SCM_MP_VIDEO_VAR(0, 0x25800000, 0x01000000, 0x24800000).
 *   5. Boot the VPU Xtensa core, switch mvs0_gdsc to HW_CTL, and perform HFI Gen1 SYS_INIT,
 *      SYS_IMAGE_VERSION query, and SYS_CODEC_POWER_PLANE_CTRL handshake.
 *   6. Cleanly tear down (PAS_SHUTDOWN, SMMU restore, GDSC/clock/PLL undo)
 *      either on darwin_video_stop() (loader return / reboot) or immediately in self-test mode (video=2).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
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
#define VPU_WRAPPER_DBG_BRIDGE_LPI_CTRL (VPU_WRAPPER + 0x54u)
#define VPU_WRAPPER_DBG_BRIDGE_LPI_STAT (VPU_WRAPPER + 0x58u)
#define VPU_WRAPPER_CPU_NOC_LPI_CTRL    (VPU_WRAPPER + 0x5cu)
#define VPU_WRAPPER_CPU_NOC_LPI_STAT    (VPU_WRAPPER + 0x60u)
#define VPU_WRAPPER_CORE_POWER_STATUS   (VPU_WRAPPER + 0x80u)
#define VPU_WRAPPER_CORE_CLK_CONFIG     (VPU_WRAPPER + 0x88u)

#define VPU_WRAPPER_TZ                  0xc0000u
#define VPU_WRAPPER_TZ_CPU_STATUS       (VPU_WRAPPER_TZ + 0x10u)
#define VPU_WRAPPER_TZ_CTL_AXI_CLK_CFG  (VPU_WRAPPER_TZ + 0x14u)
#define VPU_WRAPPER_TZ_QNS4PDXFIFO_RST  (VPU_WRAPPER_TZ + 0x18u)

#define VPU_AON                         0xe0000u
#define VPU_AON_MVP_NOC_LPI_CTRL        (VPU_AON + 0x00u)
#define VPU_AON_MVP_NOC_LPI_STAT        (VPU_AON + 0x04u)

#define VPU_INTR_A2H                    (1u << 2)
#define VPU_INTR_WD                     (1u << 3)
#define VPU_CTRL_ERR_MASK               0xfeu
#define VPU_CTRL_PC_READY               0x100u
#define VPU_CTRL_IDLE_MSG               0x40000000u

/* Non-secure VPU IOVA window (from SM8350 DT non_secure_cb virtual-addr-pool) */
#define VIDEO_IOVA_BASE                 0x25800000u
#define VIDEO_TZ_CP_START               0x00000000u
#define VIDEO_TZ_CP_SIZE                0x25800000u
#define VIDEO_TZ_NONPIXEL_START         0x01000000u
#define VIDEO_TZ_NONPIXEL_SIZE          0x24800000u

/* SMMU Stage-1 4 KiB descriptor attributes (Normal Non-Cacheable, RW, Outer-Shareable, AF, nG) */
#define VIDEO_SMMU_SCTLR_ON             (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define VIDEO_SMMU_PTE_NC               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

/* RPMh nominal level for the dedicated SM8350 multimedia rail (mmcx.lvl). */
#define VIDEO_RAIL_LEVEL                256u            /* NOMINAL */
#define VIDEO_MDT_MAX_SEGMENTS          32u
#define VIDEO_MDT_MAX_HEADER            (64u * 1024u)

/* ---- Driver state ----------------------------------------------------------------------- */

static LCK_GRP_DECLARE(video_lck_grp, "darwin-video");
static LCK_MTX_DECLARE(video_lock, &video_lck_grp);

static int32_t video_mode;                      /* boot-arg video=N: 0 off, 1 up, 2 up + teardown self-test */
static volatile bool video_stopping;
static bool video_running;
static bool video_ready;
static bool video_irq_attached;
static bool video_pas_active;
static bool video_hwmode_on;
static bool video_pll0_enabled;
static bool video_rails_voted;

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

/* RPMh rail addresses saved so teardown can withdraw votes cleanly */
static uint32_t rail_addrs[2];
static unsigned rail_count;

/* apps_smmu state for video non_secure_cb (SID 0x2100 / mask 0x400) */
static struct {
	bool        found, on;
	uint32_t    page, pages, match, context;
	uint32_t    old_smr, old_s2cr, old_sctlr, old_cbar, old_cba2r;
	vm_offset_t smmu_base;                  /* full 1 MiB apps_smmu MMIO aperture (16 KiB aligned) */
	vm_offset_t smmu_global, smmu_second, smmu_cb;
	vm_offset_t tables;                     /* 3 x 4 KiB: L1 root, L2 table, L3 table (covers 2 MiB at 0x25800000) */
} vsmmu;

/* Contiguous uncached DMA block holding queue table + CMD/MSG/DBG rings + SFR */
static vm_offset_t hfi_dma_cached;
static vm_offset_t hfi_dma_wcomb;
static uint64_t    hfi_dma_phys;
static struct video_hfi_ring hfi_rings[VIDEO_HFI_Q_COUNT];

/* IRQ & handshake diagnostics */
static volatile uint32_t video_irq_count;
static volatile uint32_t video_irq_seen;
static volatile uint32_t video_wd_count;
static bool video_sys_init_ok;
static bool video_fw_ver_ok;
static struct video_hfi_sys_caps video_caps;
static char video_fw_version[VIDEO_HFI_FW_VERSION_MAX];
static char video_status_text[160] = "off";

/* Split MDT firmware cache (either zero-copy from ramdisk or heap-read from /darwin/fw) */
struct video_fw_seg {
	uint32_t        rel_offset;             /* offset relative to pil_video_region base */
	uint32_t        file_size;
	uint32_t        mem_size;
	uint64_t        alloc_size;             /* exact allocation size when owned == true */
	const uint8_t  *data;
	bool            owned;
};

static struct {
	const uint8_t       *header;
	uint64_t             header_size;
	bool                 header_owned;
	uint32_t             span_size;         /* 4 KiB aligned total span in pil_video_region */
	uint32_t             seg_count;
	struct video_fw_seg  segs[VIDEO_MDT_MAX_SEGMENTS];
} vfw;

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

	/* First pass: determine address bounds and whether the image is relocatable. */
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

	/* Second pass: validate bounds, non-overlap, and read each non-empty .bNN segment. */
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
		/* Keep shared MMCX powered for active MDSS/display; VPU power is cut via GDSCs & clocks. */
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

/* ---- apps_smmu 4 KiB Stage-1 mapping for video non_secure_cb --------------------------- */

static bool
video_smmu_setup(void)
{
	const struct darwin_board *b = darwin_board();
	uint16_t sid = b->smmu.video_stream[0];
	uint16_t mask = b->smmu.video_stream[1];
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;
	uint64_t *l1, *l2, *l3, ttbr0;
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
		/* Flush cached alias once and never touch hfi_dma_cached again; all runtime I/O uses hfi_dma_wcomb. */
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

	/* Initialize the HFI queue table, three rings, and SFR marker before exposing IOVA to VPU. */
	video_hfi_rings_init((volatile uint8_t *)hfi_dma_wcomb, VIDEO_IOVA_BASE, hfi_rings);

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

	/* Allocate 3 x 4 KiB pages for L1/L2/L3 4 KiB-granule page tables (covers 2 MiB at 0x25800000). */
	if (vsmmu.tables == 0) {
		if (kmem_alloc_contig(kernel_map, &vsmmu.tables, PAGE_SIZE, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			say("video: failed to allocate apps_smmu page tables\n");
			goto out_unlock;
		}
	}
	bzero((void *)vsmmu.tables, 3u * 4096u);
	l1 = (uint64_t *)(vsmmu.tables + 0x0000u);
	l2 = (uint64_t *)(vsmmu.tables + 0x1000u);
	l3 = (uint64_t *)(vsmmu.tables + 0x2000u);

	l1[(VIDEO_IOVA_BASE >> 30) & 0x1ffu] = kvtophys((vm_offset_t)l2) | 3ull;
	l2[(VIDEO_IOVA_BASE >> 21) & 0x1ffu] = kvtophys((vm_offset_t)l3) | 3ull;
	for (uint32_t pg = 0; pg < VIDEO_HFI_DMA_TOTAL_BYTES / 4096u; pg++) {
		uint32_t idx = ((VIDEO_IOVA_BASE >> 12) & 0x1ffu) + pg;
		l3[idx] = (hfi_dma_phys + (uint64_t)pg * 4096ull) | VIDEO_SMMU_PTE_NC;
	}
	darwin_cache_flush(vsmmu.tables, vsmmu.tables + 3u * 4096u);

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
	say("video: apps_smmu SMR[%u] sid=%#x mask=%#x -> CB%u (IOVA %#x..%#x -> PA %#llx)\n",
	    vsmmu.match, sid, mask, vsmmu.context, VIDEO_IOVA_BASE,
	    VIDEO_IOVA_BASE + VIDEO_HFI_DMA_TOTAL_BYTES - 1u, hfi_dma_phys);

out_unlock:
	lck_mtx_unlock(&darwin_smmu_lock);
	return ok;
}

static void
video_smmu_check_faults(const char *tag)
{
	uint32_t fsr, sgfsr;

	if (!vsmmu.on || vsmmu.smmu_cb == 0) {
		return;
	}
	fsr = rd(vsmmu.smmu_cb + SMMU_CB_FSR);
	sgfsr = rd(vsmmu.smmu_global + SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) != 0 || sgfsr != 0) {
		uint64_t far = ((uint64_t)rd(vsmmu.smmu_cb + SMMU_CB_FAR + 4u) << 32) |
		    rd(vsmmu.smmu_cb + SMMU_CB_FAR);
		say("video: SMMU FAULT (%s): CB%u fsr=%#x far=%#llx fsynr0=%#x sgfsr=%#x sgfsynr1=%#x\n",
		    tag, vsmmu.context, fsr, far, rd(vsmmu.smmu_cb + SMMU_CB_FSYNR0),
		    sgfsr, rd(vsmmu.smmu_global + SMMU_SGFSYNR1));
	} else {
		say("video: SMMU clean (%s): CB%u fsr=%#x sgfsr=0\n", tag, vsmmu.context, fsr);
	}
}

static void
video_smmu_teardown(bool leaving)
{
	bool locked = !leaving && ml_get_interrupts_enabled();

	if (locked) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	if (vsmmu.on && vsmmu.smmu_global != 0 && vsmmu.smmu_cb != 0) {
		video_smmu_check_faults("teardown");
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

	/* Lucid 5LPE configure: update bypass, outputs off, standby, out of reset. */
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) | (1u << 23));
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) & ~1u);
	wr(pll + VCC_PLL_OPMODE, 0u);
	wr(pll + VCC_PLL_MODE, rd(pll + VCC_PLL_MODE) | (1u << 2));
	video_pll0_enabled = true;

	/* Enable: RUN -> wait LOCK_DET -> enable PLLOUT_MAIN -> OUTCTRL. */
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
	/* Clear HW_CTL so software holds the rail on during firmware boot; keep RETAIN_FF set. */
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

/*
 * Volatile byte/64-bit zero and copy helpers for VM_WIMG_WCOMB (Normal Non-Cacheable / Device)
 * mappings. XNU's bzero() emits `dc zva`, which faults with ESR=0x96000061 (Alignment fault)
 * on non-cacheable memory, and memcpy() may emit unaligned multi-register stores.
 */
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
	struct darwin_cc_rcg rcg_mvs0 = { .source = 1, .halves = 0, .m = 0, .n = 0 }; /* PLL0_OUT_MAIN / 1 = 720 MHz */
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

	/* Step 1: RPMh mmcx.lvl rail must be powered before touching VIDEOCC. */
	if (!video_rails_set(true, false)) {
		return false;
	}

	/* Step 2: Enable GCC AHB / XO clocks so VIDEOCC registers are accessible without SError. */
	if (!darwin_cc_branch_on(&cc_gcc_journal, &cc_gcc, GCC_VIDEO_AHB_CBCR, "gcc_video_ahb") ||
	    !darwin_cc_branch_on(&cc_gcc_journal, &cc_gcc, GCC_VIDEO_XO_CBCR, "gcc_video_xo")) {
		say("video: GCC video AHB/XO clock enable failed\n");
		return false;
	}

	/* Step 3: Enable VIDEOCC critical AHB/XO/SLEEP branches and lock video_pll0 (720 MHz). */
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

	/* Step 4: Controller power domain (mvs0c_gdsc), reset pulse, AXI0 & mvs0c clocks. */
	if (!video_gdsc_on(VCC_MVS0C_GDSCR, "mvs0c_gdsc")) {
		return false;
	}
	/* Pulse bus/core ARES cleanly while branches are off, matching iris_vpu_power_on_controller(). */
	if ((rd(gcc_base + GCC_VIDEO_AXI0_CBCR) & CC_CBCR_ENABLE) == 0) {
		video_pulse_ares(gcc_base, GCC_VIDEO_AXI0_CBCR, 400u);
	}
	if ((rd(videocc_base + VCC_MVS0C_CBCR) & CC_CBCR_ENABLE) == 0) {
		video_pulse_ares(videocc_base, VCC_MVS0C_CBCR, 400u);
	}
	/* gcc_video_axi0_clk is an external clock (BRANCH_HALT_SKIP): set ENABLE without waiting on CLK_OFF. */
	v = rd(gcc_base + GCC_VIDEO_AXI0_CBCR);
	wr(gcc_base + GCC_VIDEO_AXI0_CBCR, v | CC_CBCR_ENABLE);
	darwin_barrier();

	if (!darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_MVS0C_CBCR, "video_cc_mvs0c")) {
		say("video: video_cc_mvs0c_clk failed to start (cbcr=%#x)\n", rd(videocc_base + VCC_MVS0C_CBCR));
		return false;
	}

	/* Step 5: VCODEC core power domain (mvs0_gdsc) and mvs0_clk. */
	if (!video_gdsc_on(VCC_MVS0_GDSCR, "mvs0_gdsc")) {
		return false;
	}
	if (!darwin_cc_branch_on(&cc_video_journal, &cc_video, VCC_MVS0_CBCR, "video_cc_mvs0")) {
		say("video: video_cc_mvs0_clk failed to start (cbcr=%#x)\n", rd(videocc_base + VCC_MVS0_CBCR));
		return false;
	}

	/* Step 6: VPU preset register (CORE_CLK_RUN) and interrupt mask init. */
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

	/* Mask VPU wrapper interrupts before asking TrustZone to shut down the VPU core. */
	if (vpu_base != 0 && video_pas_active) {
		v = rd(vpu_base + VPU_WRAPPER_INTR_MASK);
		wr(vpu_base + VPU_WRAPPER_INTR_MASK, v | VPU_INTR_WD | VPU_INTR_A2H);
		darwin_barrier();
	}

	/*
	 * Call SCM_PAS_SHUTDOWN(9) FIRST while controller clocks and GDSCs are still active
	 * (matching iris_core_deinit): TrustZone itself halts and resets the Xtensa core and
	 * TZ-protected wrapper registers. HLOS must not touch WRAPPER_TZ_CTL_AXI_CLK_CFG on SM8350.
	 */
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
	/*
	 * Strict reverse power-down order (after PAS_SHUTDOWN and SMMU teardown):
	 *   1. Disable mvs0_clk & collapse mvs0_gdsc (clearing HW_CTL and setting SW_COLLAPSE atomically).
	 *   2. Gate mvs0c_clk & gcc_video_axi0_clk, then collapse mvs0c_gdsc.
	 *   3. Power down video_pll0 and undo remaining VIDEOCC clocks/RCGs while GCC_VIDEO_AHB is STILL ON.
	 *   4. Undo GCC_VIDEO_XO and GCC_VIDEO_AHB LAST so no VIDEOCC MMIO ever happens with AHB off.
	 *   5. Release our logical MMCX tracking (leaving the shared display MMCX rail intact).
	 */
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

	/* Step 1: Pass MDT header + hash segment to TrustZone via SCM_PAS_INIT_IMAGE. */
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

	/* Step 2: Tell TrustZone the reserved PIL physical region & span. */
	ans = ~0ull;
	rc = darwin_scm_call(SCM_PAS_MEM_SETUP | SCM_64 | SCM_SIP, SCM_THREE_VALUES,
	    b->video.pas_id, b->video.memory, vfw.span_size, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_PAS_MEM_SETUP(%u, %#llx, %#x) failed (rc=%d ans=%#llx)\n",
		    b->video.pas_id, b->video.memory, vfw.span_size, rc, ans);
		return false;
	}

	/* Step 3: Zero pil_video_region and copy relocated ELF load segments into it (avoid dc zva on WCOMB). */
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

	/* Step 4: Authenticate signatures & release VPU out of TrustZone reset. */
	ans = ~0ull;
	rc = darwin_scm_call(SCM_PAS_AUTH_AND_RESET | SCM_64 | SCM_SIP, SCM_ONE_VALUE,
	    b->video.pas_id, 0, 0, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_PAS_AUTH_AND_RESET(%u) failed (rc=%d ans=%#llx)\n", b->video.pas_id, rc, ans);
		return false;
	}
	video_pas_active = true;
	say("video: SCM_PAS_AUTH_AND_RESET(%u) OK\n", b->video.pas_id);

	/* Step 5: Configure TrustZone secure vs non-secure video IOVA split for VPU 2.0. */
	ans = ~0ull;
	rc = darwin_scm_call4(SCM_MP_VIDEO_VAR | SCM_64 | SCM_SIP, SCM_FOUR_VALUES,
	    VIDEO_TZ_CP_START, VIDEO_TZ_CP_SIZE, VIDEO_TZ_NONPIXEL_START, VIDEO_TZ_NONPIXEL_SIZE, &ans);
	if (rc != 0 || ans != 0) {
		say("video: SCM_MP_VIDEO_VAR failed (rc=%d ans=%#llx)\n", rc, ans);
		return false;
	}
	say("video: SCM_MP_VIDEO_VAR OK (non-secure IOVA >= %#x)\n", VIDEO_IOVA_BASE);
	return true;
}

/* ---- VPU interrupt handler, firmware boot, and HFI Gen1 handshake ----------------------- */

static void
video_irq_handler(__unused void *context, uint32_t intid)
{
	uint32_t st;

	/* Mask level-triggered SPI first to guarantee we can never storm on an unhandled bit. */
	gic_v3_spi_mask(intid);
	if (vpu_base == 0) {
		return;
	}
	st = rd(vpu_base + VPU_WRAPPER_INTR_STATUS);
	/* Acknowledge Xtensa->host interrupt so A2H line deasserts. */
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
		/* Trim trailing newline for clean kernel logs. */
		while (mlen > 0 && (line[mlen - 1u] == '\n' || line[mlen - 1u] == '\r')) {
			line[--mlen] = '\0';
		}
		if (mlen > 0) {
			say("video: fw-dbg: %s\n", line);
		}
	}
}

static bool
video_boot_xtensa(void)
{
	uint32_t ctrl = 0;

	/* Program UC region, queue table, and SFR IOVAs (Gen1 core_arch = 0). */
	wr(vpu_base + VPU_CPU_CS_UC_REGION_ADDR, VIDEO_IOVA_BASE);
	wr(vpu_base + VPU_CPU_CS_UC_REGION_SIZE, VIDEO_HFI_UC_REGION_SIZE);
	wr(vpu_base + VPU_CPU_CS_QTBL_ADDR, VIDEO_IOVA_BASE);
	wr(vpu_base + VPU_CPU_CS_QTBL_INFO, 1u);
	wr(vpu_base + VPU_CPU_CS_SFR_ADDR, VIDEO_IOVA_BASE + VIDEO_HFI_OFF_SFR);
	darwin_barrier();

	/* Release Xtensa control init and wait for CTRL_STATUS to become non-zero. */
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
		video_smmu_check_faults("xtensa-boot");
		return false;
	}

	wr(vpu_base + VPU_CPU_CS_H2XSOFTINTEN, 1u);
	wr(vpu_base + VPU_CPU_CS_X2RPMH, 0u);

	/* Switch VCODEC bridge & mvs0_gdsc into hardware-controlled power mode (iris_vpu_set_hwmode). */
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
video_hfi_send(const void *pkt, uint32_t size)
{
	if (!video_hfi_ring_push(&hfi_rings[VIDEO_HFI_Q_CMD], pkt, size)) {
		say("video: HFI CMDQ push failed (size=%u)\n", size);
		return false;
	}
	wr(vpu_base + VPU_CPU_IC_SOFTINT, 1u);
	darwin_barrier();
	return true;
}

static void
video_process_msg(const uint8_t *pkt, uint32_t len)
{
	struct video_hfi_pkt_hdr hdr;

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
			if (video_caps.have_max_sessions) {
				say("video: HFI max_sessions=%u\n", video_caps.max_sessions);
			}
		} else {
			say("video: malformed HFI_MSG_SYS_INIT_DONE (len=%u)\n", len);
		}
	} else if (hdr.pkt_type == VIDEO_HFI_MSG_SYS_PROPERTY_INFO) {
		if (video_hfi_parse_image_version(pkt, len, video_fw_version, sizeof(video_fw_version))) {
			video_fw_ver_ok = true;
			say("video: HFI_PROPERTY_SYS_IMAGE_VERSION: %s\n", video_fw_version);
		} else {
			say("video: HFI_MSG_SYS_PROPERTY_INFO (len=%u)\n", len);
		}
	} else if (hdr.pkt_type == VIDEO_HFI_MSG_EVENT_NOTIFY && len >= sizeof(struct video_hfi_msg_event_hdr)) {
		struct video_hfi_msg_event_hdr ev;
		memcpy(&ev, pkt, sizeof(ev));
		say("video: HFI_MSG_EVENT_NOTIFY: sess=%#x event=%#x data1=%#x data2=%#x\n",
		    ev.session_id, ev.event_id, ev.event_data1, ev.event_data2);
	} else {
		say("video: HFI_MSG pkt_type=%#x size=%u\n", hdr.pkt_type, hdr.size);
	}
}

static bool
video_hfi_handshake(void)
{
	static uint8_t rx_pkt[VIDEO_HFI_MAX_PKT_BYTES];
	struct video_hfi_sys_init_pkt init_pkt;
	struct video_hfi_sys_get_prop_pkt ver_pkt;
	struct video_hfi_sys_set_u32_prop_pkt pwr_pkt;
	uint64_t deadline;

	video_sys_init_ok = false;
	video_fw_ver_ok = false;
	video_fw_version[0] = '\0';

	/* 1. Send HFI_CMD_SYS_INIT + HFI_CMD_SYS_GET_PROPERTY(IMAGE_VERSION) + POWER_PLANE_CTRL. */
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

	/* 2. Wait up to 2000 ms for both SYS_INIT_DONE and IMAGE_VERSION responses. */
	clock_interval_to_deadline(2000u, NSEC_PER_MSEC, &deadline);
	while (!(video_sys_init_ok && video_fw_ver_ok) && !video_stopping) {
		int n;
		bool got_any = false;

		while ((n = video_hfi_ring_pop(&hfi_rings[VIDEO_HFI_Q_MSG], rx_pkt, sizeof(rx_pkt))) > 0) {
			video_process_msg(rx_pkt, (uint32_t)n);
			got_any = true;
		}
		video_drain_debug_queue();
		if (video_sys_init_ok && video_fw_ver_ok) {
			break;
		}
		if (mach_absolute_time() >= deadline || video_wd_count != 0) {
			break;
		}
		if (!got_any) {
			uint64_t nap;
			if (video_irq_attached) {
				gic_v3_spi_unmask(32u + darwin_board()->video.irq);
			}
			clock_interval_to_deadline(20u, NSEC_PER_MSEC, &nap);
			assert_wait_deadline((event_t)&video_irq_count, THREAD_UNINT, nap);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}

	video_drain_debug_queue();
	if (!video_sys_init_ok) {
		say("video: HFI SYS_INIT timed out or failed (irqs=%u seen=%#x wd=%u ctrl=%#x msg_r=%u msg_w=%u cmd_r=%u cmd_w=%u)\n",
		    video_irq_count, video_irq_seen, video_wd_count,
		    rd(vpu_base + VPU_CPU_CS_CTRL_STATUS),
		    hfi_rings[VIDEO_HFI_Q_MSG].qhdr->read_idx, hfi_rings[VIDEO_HFI_Q_MSG].qhdr->write_idx,
		    hfi_rings[VIDEO_HFI_Q_CMD].qhdr->read_idx, hfi_rings[VIDEO_HFI_Q_CMD].qhdr->write_idx);
		video_dump_sfr();
		video_smmu_check_faults("hfi-timeout");
		return false;
	}

	say("video: Phase 1 HFI Gen1 handshake PASSED (irqs=%u, fw_ver=%s)\n",
	    video_irq_count, video_fw_ver_ok ? video_fw_version : "<none>");
	return true;
}

/* ---- Bringup & teardown orchestration --------------------------------------------------- */

static void
video_teardown_locked(bool leaving)
{
	const struct darwin_board *b = darwin_board();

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
	video_ready = false;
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
	if (!video_hfi_handshake()) {
		video_set_status("fail:hfi");
		goto fail;
	}

	video_smmu_check_faults("ready");
	video_ready = true;
	video_running = true;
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
 * video=1 powers clocks/SMMU, authenticates vpu20_4v via PAS 9, and runs the HFI Gen1 SYS_INIT handshake;
 * video=2 additionally runs an immediate clean teardown self-test.
 */
void
darwin_video_init(void)
{
	thread_t th = THREAD_NULL;

	if (!PE_parse_boot_argn("video", &video_mode, sizeof(video_mode)) || video_mode <= 0) {
		return;
	}
	if (!darwin_board_has(DARWIN_HAS_VIDEO_VPU2)) {
		say("video: video=%d, but board lacks feature \"video-vpu2\"\n", video_mode);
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
