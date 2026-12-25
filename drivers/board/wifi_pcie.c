/*
 * SM8350 / QCA6490 PCIe Wi-Fi host transport (PCIe0 root complex, Apps SMMU
 * stage-1 DMA, BHI/BHIE firmware loading, MHI polling transport, and QRTR
 * bridge into the LinuxKPI ath11k driver).
 *
 * The 75-entry QMP PCIe v3 PHY table matches the SM8350 / venus DT
 * (pcie0 qcom,phy-sequence).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "wifi_pcie.h"
#include "wifi_pcie_mhi.h"

extern void darwin_tl(const char *format, ...) __printflike(1, 2);
extern kern_return_t thread_terminate(thread_t thread);
extern void thread_set_thread_name(thread_t thread, const char *name);
static vm_offset_t gcc, pins, parf, dbi, phy, config, bar;
static bool phy_started, perst_saved, radio_started, link_started, bar_saved;
static unsigned iatu_count;
static uint32_t perst_cfg, perst_io;
static uint32_t radio_cfg, radio_io, clkreq_cfg, clkreq_io, iatu_values[2][7];
static uint32_t bar0_old, bar1_old, endpoint_command_old;
static bool sid_saved, bus_master_was_enabled, msi_saved;
static unsigned msi_offset, msi_data_offset, msi_mask_offset;
static uint32_t msi_old_control, msi_old_low, msi_old_high, msi_old_data, msi_old_mask;
static uint32_t sid_table_old[256], sid_cfg_old;
extern uint64_t kvtophys(vm_offset_t va);
/* These late BSD-init mappings must use kernel_map. The permanent io_submap
 * is only 8 MiB, and concurrent display/GPU/touch leave too little room for
 * WLAN's BAR and SMMU. Register mappings retain the existing kernel lifetime:
 * stop restores/quiesces hardware while they are valid, and this RAM kernel
 * is then discarded. DMA data aliases below still have explicit teardown. */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern lck_mtx_t darwin_smmu_lock;
static void dma_restore(void);
static void driver_quiesce(void);
static bool driver_receive(const uint8_t *, unsigned);
static bool driver_start(void);
static LCK_GRP_DECLARE(wifi_pcie_group, "wifi-pcie");
static LCK_MTX_DECLARE(wifi_pcie_mhi_lock, &wifi_pcie_group);
static LCK_MTX_DECLARE(wifi_pcie_window_lock, &wifi_pcie_group);
static LCK_MTX_DECLARE(wifi_pcie_wait_lock, &wifi_pcie_group);
static LCK_MTX_DECLARE(wifi_pcie_stop_lock, &wifi_pcie_group);
static volatile bool pcie_bringup_runs, pcie_ending;
static bool wifi_pcie_stopped;
struct wifi_pcie_packet { struct wifi_pcie_packet *next; unsigned length; uint8_t data[]; };
static struct {
    volatile bool enabled, wanted, running, failed;
    bool attached, called;
    unsigned queued;
    struct wifi_pcie_packet *first, *last;
} driver_runtime;

/* Qualcomm's hypervisor emulates some SMMU registers. Use simple register
 * operands, as the existing Adreno driver does; never STR WZR or indexed STR. */
static uint32_t __attribute__((noinline)) rd(vm_offset_t base, unsigned offset) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(base + offset) : "memory");
    return value;
}
static void __attribute__((noinline)) wr(vm_offset_t address, uint32_t value) {
    __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static void __attribute__((noinline)) wr16(vm_offset_t address, uint16_t value) {
    __asm__ volatile("strh %w0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static void __attribute__((noinline)) wr64(vm_offset_t address, uint64_t value) {
    __asm__ volatile("str %0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t __attribute__((noinline)) rd64(vm_offset_t address) {
    uint64_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}
static void pause_us(unsigned us) { delay_for_interval(us, NSEC_PER_USEC); }
static bool wait_mask(vm_offset_t base, unsigned offset, uint32_t mask, uint32_t value) {
    for (unsigned i = 0; i < 1000; i++) {
        if ((rd(base, offset) & mask) == value) { return true; }
        pause_us(10);
    }
    darwin_tl("wifi-pcie: wait failed offset %#x mask %#x value %#x actual %#x\n",
        offset, mask, value, rd(base, offset));
    return false;
}
/* Only our masked GCC bits are restored; unrelated USB/display votes survive. */
static struct { unsigned offset; uint32_t mask, value; } saved_gcc[16];
static unsigned saved_count;
static struct { unsigned offset; uint32_t value; } saved_parf[12];
static unsigned parf_count;
static struct { unsigned offset; uint32_t value; bool half; } saved_dbi[8];
static unsigned dbi_count;
static void change_dbi(unsigned offset, uint32_t value, bool half) {
    unsigned i;
    for (i = 0; i < dbi_count; i++) { if (saved_dbi[i].offset == offset) { break; } }
    if (i == dbi_count) {
        if (dbi_count == sizeof(saved_dbi) / sizeof(saved_dbi[0])) { panic("Wi-Fi DBI journal full"); }
        saved_dbi[i].offset = offset; saved_dbi[i].value = rd(dbi, offset); saved_dbi[i].half = half; dbi_count++;
    }
    if (half) { wr16(dbi + offset, value); } else { wr(dbi + offset, value); }
}
static void change_parf(unsigned offset, uint32_t value) {
    unsigned i;
    for (i = 0; i < parf_count; i++) { if (saved_parf[i].offset == offset) { break; } }
    if (i == parf_count) {
        if (parf_count == sizeof(saved_parf) / sizeof(saved_parf[0])) { panic("Wi-Fi PARF journal full"); }
        saved_parf[i].offset = offset; saved_parf[i].value = rd(parf, offset); parf_count++;
    }
    wr(parf + offset, value);
}
static void change_gcc(unsigned offset, uint32_t mask, uint32_t value) {
    unsigned i;
    for (i = 0; i < saved_count; i++) { if (saved_gcc[i].offset == offset) { break; } }
    if (i == saved_count) {
        if (saved_count == sizeof(saved_gcc) / sizeof(saved_gcc[0])) { panic("Wi-Fi register journal full"); }
        saved_gcc[i].offset = offset; saved_gcc[i].mask = 0; saved_gcc[i].value = rd(gcc, offset);
        saved_count++;
    }
    saved_gcc[i].mask |= mask;
    wr(gcc + offset, (rd(gcc, offset) & ~mask) | (value & mask));
}
/* Final, non-sleeping fallback after other CPUs have stopped. Normal return
 * calls darwin_wifi_pcie_stop() while threads can still drain their queues. */
void darwin_wifi_pcie_quiesce(void) {
    if (!bar_saved && !link_started && !radio_started) { return; }
    driver_runtime.wanted = false;
    driver_runtime.enabled = false;
    if (bar_saved && (rd(dbi, 0x80) & (1u << 29))) {
        if (msi_saved) { wr16(config + msi_offset + 2, msi_old_control & ~1u); }
        wr16(config + 4, endpoint_command_old & ~6u);
    }
    if (pins && perst_saved) {
        wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) & ~2u);
    }
    if (pins && radio_started) {
        wr(pins + 64 * 0x1000 + 4, rd(pins, 64 * 0x1000 + 4) & ~2u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    darwin_tl("wifi-pcie: emergency endpoint reset; DMA pages retained; Android reboot required\n");
}
void darwin_wifi_pcie_stop(void) {
    pcie_ending = true;
    for (unsigned ms = 0; pcie_bringup_runs && ms < 40000; ms += 10) {
        pause_us(10000);
    }
    lck_mtx_lock(&wifi_pcie_stop_lock);
    if (wifi_pcie_stopped) {
        lck_mtx_unlock(&wifi_pcie_stop_lock);
        return;
    }
    wifi_pcie_stopped = true;
    driver_quiesce();
    if (!saved_count && !parf_count && !perst_saved) {
        lck_mtx_unlock(&wifi_pcie_stop_lock);
        return;
    }
    if (bar_saved) {
        if (rd(dbi, 0x80) & (1u << 29)) {
            if (msi_saved) {
                wr16(config + msi_offset + 2, msi_old_control & ~1u);
                if (msi_old_control & 0x100) { wr(config + msi_mask_offset, msi_old_mask); }
                wr(config + msi_offset + 4, msi_old_low);
                if (msi_old_control & 0x80) { wr(config + msi_offset + 8, msi_old_high); }
                wr16(config + msi_data_offset, msi_old_data); wr16(config + msi_offset + 2, msi_old_control);
                bool restored = (rd(config, msi_offset) >> 16) == msi_old_control &&
                    rd(config, msi_offset + 4) == msi_old_low && (rd(config, msi_data_offset) & 0xffff) == msi_old_data &&
                    (!(msi_old_control & 0x80) || rd(config, msi_offset + 8) == msi_old_high) &&
                    (!(msi_old_control & 0x100) || rd(config, msi_mask_offset) == msi_old_mask);
                darwin_tl("wifi-pcie: PCI MSI disabled and restored (%s)\n", restored ? "verified" : "failed");
                msi_saved = false;
            }
            wr16(config + 4, endpoint_command_old & ~6u);
            if (bus_master_was_enabled) {
                darwin_tl("wifi-pcie: endpoint bus master clear %s\n", (rd(config, 4) & 4) ? "failed" : "verified");
            }
            wr(config + 0x14, bar1_old); wr(config + 0x10, bar0_old);
            wr16(config + 4, endpoint_command_old);
            darwin_tl("wifi-pcie: endpoint BAR and memory decode restored\n");
        } else { darwin_tl("wifi-pcie: endpoint link lost during cleanup; PERST reset required\n"); }
        bar_saved = false;
    }
    while (iatu_count) {
        unsigned n = --iatu_count;
        vm_offset_t at = dbi + 0x1000 + 0x200 * n;
        wr(at + 4, 0);
        for (unsigned i = 0; i < 7; i++) { if (i != 1) { wr(at + 4 * i, iatu_values[n][i]); } }
        wr(at + 4, iatu_values[n][1]);
    }
    if (link_started) {
        wr(parf + 0x1b0, rd(parf, 0x1b0) & ~(1u << 8));
        wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) & ~2u);
        pause_us(1000);
        link_started = false;
    }
    dma_restore(); /* endpoint is in reset before any translation is removed */
    if (sid_saved) {
        for (unsigned i = 0; i < 256; i++) { wr(parf + 0x2000 + 4 * i, sid_table_old[i]); }
        wr(parf + 0x2c00, sid_cfg_old);
        sid_saved = false;
        darwin_tl("wifi-pcie: BDF/SID table restored after endpoint reset\n");
    }
    while (dbi_count) {
        unsigned i = --dbi_count;
        if (saved_dbi[i].half) { wr16(dbi + saved_dbi[i].offset, saved_dbi[i].value); }
        else { wr(dbi + saved_dbi[i].offset, saved_dbi[i].value); }
    }
    if (radio_started) {
        wr(pins + 64 * 0x1000 + 4, rd(pins, 64 * 0x1000 + 4) & ~2u);
        pause_us(1000);
    }
    if (phy_started) {
        wr(phy + 0x200, 1); /* PCS software reset */
        wr(phy + 0x244, 0); /* PCS stop */
        wr(phy + 0x240, 0); /* vendor PHY power-down */
        change_gcc(0x52008, 1u << 4, 0);
        phy_started = false;
    }
    /* The vendor switches PIPE back to XO before collapsing this domain. */
    if (parf_count) { change_gcc(0x6b054, 3, 2); }
    while (parf_count) {
        unsigned i = --parf_count;
        wr(parf + saved_parf[i].offset, saved_parf[i].value);
    }
    while (saved_count) {
        unsigned i = --saved_count;
        wr(gcc + saved_gcc[i].offset,
            (rd(gcc, saved_gcc[i].offset) & ~saved_gcc[i].mask) |
            (saved_gcc[i].value & saved_gcc[i].mask));
        if (saved_gcc[i].offset == 0x6b05c) {
            wr(gcc + 0x6b058, rd(gcc, 0x6b058) | 1);
            (void)wait_mask(gcc, 0x6b058, 1, 0);
        }
    }
    if (perst_saved) {
        wr(pins + 94 * 0x1000 + 4, perst_io);
        wr(pins + 94 * 0x1000, perst_cfg);
        perst_saved = false;
    }
    if (radio_started) {
        wr(pins + 64 * 0x1000 + 4, radio_io); wr(pins + 64 * 0x1000, radio_cfg);
        wr(pins + 95 * 0x1000 + 4, clkreq_io); wr(pins + 95 * 0x1000, clkreq_cfg);
        radio_started = false;
        darwin_tl("wifi-pcie: WLAN_EN/CLKREQ restored; endpoint held off\n");
    }
    darwin_tl("wifi-pcie: GCC votes restored; RPMh supply votes retained until reboot; %s\n",
        bus_master_was_enabled ? "endpoint DMA stopped before unmap" : "DMA never enabled");
    lck_mtx_unlock(&wifi_pcie_stop_lock);
}

static bool wifi_pcie_board_ready(const struct darwin_board *board) {
    return board != NULL && board->wifi.radio_model == 1 &&
        board->clocks.gcc != 0 && board->pins.tlmm != 0 &&
        board->smmu.apps != 0 && board->smmu.wifi_stream[0] != 0 &&
        board->pcie.parf != 0 && board->pcie.phy != 0 &&
        board->pcie.dbi != 0 && board->pcie.config != 0 && board->pcie.bar != 0;
}
/* SM8350 QMP PCIe v3: board DT revision 21101, not the generic 10100 table.
 * Only non-unique controller initialization constants; no radio calibration. */
static const struct { unsigned offset; uint32_t value; } wifi_pcie_phy[] = {
    {0x0240, 0x03},
    {0x0094, 0x08},
    {0x0154, 0x34},
    {0x016c, 0x08},
    {0x0058, 0x0f},
    {0x00a4, 0x42},
    {0x0110, 0x24},
    {0x011c, 0x03},
    {0x0118, 0xb4},
    {0x010c, 0x02},
    {0x01bc, 0x11},
    {0x00bc, 0x82},
    {0x00d4, 0x03},
    {0x00d0, 0x55},
    {0x00cc, 0x55},
    {0x00b0, 0x1a},
    {0x00ac, 0x0a},
    {0x00c4, 0x68},
    {0x00e0, 0x02},
    {0x00dc, 0xaa},
    {0x00d8, 0xab},
    {0x00b8, 0x34},
    {0x00b4, 0x14},
    {0x0158, 0x01},
    {0x0074, 0x06},
    {0x007c, 0x16},
    {0x0084, 0x36},
    {0x0078, 0x06},
    {0x0080, 0x16},
    {0x0088, 0x36},
    {0x01b0, 0x1e},
    {0x01ac, 0xca},
    {0x01b8, 0x18},
    {0x01b4, 0xa2},
    {0x0050, 0x07},
    {0x0010, 0x01},
    {0x001c, 0x31},
    {0x0020, 0x01},
    {0x0024, 0xde},
    {0x0028, 0x07},
    {0x0030, 0x4c},
    {0x0034, 0x06},
    {0x0ee4, 0x20},
    {0x0e84, 0x75},
    {0x0e90, 0x3f},
    {0x115c, 0x7f},
    {0x1160, 0xff},
    {0x1164, 0xbf},
    {0x1168, 0x3f},
    {0x116c, 0xd8},
    {0x1170, 0xdc},
    {0x1174, 0xdc},
    {0x1178, 0x5c},
    {0x117c, 0x34},
    {0x1180, 0xa6},
    {0x1190, 0x34},
    {0x10d8, 0x07},
    {0x0e3c, 0x1d},
    {0x0e40, 0x0c},
    {0x10dc, 0x00},
    {0x104c, 0x08},
    {0x1050, 0x08},
    {0x1044, 0xf0},
    {0x11a4, 0x38},
    {0x10cc, 0xf0},
    {0x0694, 0x00},
    {0x0654, 0x00},
    {0x06a8, 0x0f},
    {0x0048, 0x90},
    {0x0620, 0xc1},
    {0x0388, 0x77},
    {0x0398, 0x0b},
    {0x02dc, 0x05},
    {0x0200, 0x00},
    {0x0244, 0x03},
};
/* CRC-8, polynomial 0x07, over the requester ID in network byte order. */
static uint8_t requester_hash(uint16_t requester) {
    uint8_t crc = 0;
    for (unsigned byte = 0; byte < 2; byte++) {
        crc ^= (requester >> (byte == 0 ? 8 : 0)) & 255;
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
        }
    }
    return crc;
}
static bool route_endpoint(void) {
    if ((rd(config, 4) | rd(dbi, 4)) & 4) { return false; }
    unsigned hash = requester_hash(0x0100);
    if (!hash) { return false; } /* root BDF zero occupies hash zero */
    sid_cfg_old = rd(parf, 0x2c00);
    for (unsigned i = 0; i < 256; i++) { sid_table_old[i] = rd(parf, 0x2000 + 4 * i); }
    sid_saved = true;
    /* This root was reset and has just one endpoint, still unable to master. */
    for (unsigned i = 0; i < 256; i++) { wr(parf + 0x2000 + 4 * i, 0); }
    wr(parf + 0x2000 + 4 * hash, 0x01000100); /* BDF 01:00.0 -> relative SID 1 */
    wr(parf + 0x2c00, sid_cfg_old & ~1u);
    for (unsigned i = 0; i < 256; i++) {
        if (rd(parf, 0x2000 + 4 * i) != (i == hash ? 0x01000100u : 0)) { return false; }
    }
    if (rd(parf, 0x2c00) & 1) { return false; }
    darwin_tl("wifi-pcie: BDF 0x100 -> SID %#x hash %#x table verified\n",
        darwin_board()->smmu.wifi_stream[0], hash);
    return true;
}

/* A privately owned stage-1 address space, with no identity mapping or
 * firmware-owned context. The first probe leaves PCI bus mastering
 * off. IDR0.ATOSNS means standard translation requests are NOT supported;
 * software table validation is kept distinct from a real endpoint DMA test. */
#define WIFI_DMA_IOVA 0xa0004000ull
#define WIFI_DMA_SIZE 0x80000u
#define WIFI_PHYS_MASK 0x0000fffffffff000ull
#define WIFI_FSR_FAULT 0xc00001feu /* excludes read-only translation-format bits [10:9] */
#define WIFI_MHI_IOVA 0xa0200000ull
#define WIFI_MHI_SIZE (8u * 1024 * 1024)
#define WIFI_DATA_IOVA 0xa1000000ull
#define WIFI_DATA_LIMIT 0xb0000000ull
#define WIFI_TABLE_PAGES (7u + 120u)
#define WIFI_TABLE_SIZE (WIFI_TABLE_PAGES * 4096)
static const unsigned dma_cb_offsets[] = {0, 0x10, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x38, 0x3c};
static struct {
    vm_offset_t mmio, cb, tables, data, extra, control;
    unsigned match, context;
    uint32_t smr, s2cr, cbar, cba2r, cb_old[9];
    bool owned, retain_pages;
    unsigned allocation_count;
    uint64_t next_iova;
    struct { vm_offset_t cached, uncached; unsigned size; uint64_t iova; } allocations[32];
} dma_space;

static void dma_flush(vm_offset_t start, unsigned size) {
    for (vm_offset_t line = start; line < start + size; line += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static bool dma_tlb_sync(void) {
    wr(dma_space.cb + 0x610, dma_space.context);
    wr(dma_space.cb + 0x7f0, 0);
    return wait_mask(dma_space.cb, 0x7f4, 1, 0);
}
static void dma_restore(void) {
    if (dma_space.retain_pages) { return; }
    if (dma_space.owned) {
        lck_mtx_lock(&darwin_smmu_lock);
        /* Keep the stream faulting while its context is dismantled. */
        wr(dma_space.mmio + 0xc00 + 4 * dma_space.match, 2u << 16);
        wr(dma_space.cb, 0);
        if (!dma_tlb_sync()) {
            dma_space.retain_pages = true;
            lck_mtx_unlock(&darwin_smmu_lock);
            darwin_tl("wifi-pcie: DMA cleanup failed; tables retained with endpoint reset\n");
            return;
        }
        if (rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) { wr(dma_space.cb + 0x58, rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT); }
        for (unsigned i = 1; i < 9; i++) { wr(dma_space.cb + dma_cb_offsets[i], dma_space.cb_old[i]); }
        wr(dma_space.mmio + 0x1000 + 4 * dma_space.context, dma_space.cbar);
        wr(dma_space.mmio + 0x1800 + 4 * dma_space.context, dma_space.cba2r);
        wr(dma_space.cb, dma_space.cb_old[0]);
        wr(dma_space.mmio + 0x800 + 4 * dma_space.match, dma_space.smr);
        wr(dma_space.mmio + 0xc00 + 4 * dma_space.match, dma_space.s2cr);
        uint32_t cbar_after = rd(dma_space.mmio, 0x1000 + 4 * dma_space.context);
        bool cbar_ok = cbar_after == dma_space.cbar;
        /* The hypervisor refuses a return to the unused stage-2 reset type.
         * Linux teardown also leaves CBAR: with no stream, SCTLR.M=0 and the
         * old TTBRs restored, this inactive stage-1 type owns no memory. */
        if (!cbar_ok && dma_space.cbar == 0 && cbar_after == 0x1f300 &&
            !(rd(dma_space.cb, 0) & 1) && !(dma_space.smr & (1u << 31))) {
            cbar_ok = true;
            darwin_tl("wifi-pcie: inactive CBAR stage-1 type retained until reboot; stream invalid and context disabled\n");
        }
        bool restored = cbar_ok && rd(dma_space.mmio, 0x800 + 4 * dma_space.match) == dma_space.smr &&
            rd(dma_space.mmio, 0xc00 + 4 * dma_space.match) == dma_space.s2cr &&
            rd(dma_space.mmio, 0x1800 + 4 * dma_space.context) == dma_space.cba2r;
        for (unsigned i = 0; i < 9; i++) {
            uint32_t actual = rd(dma_space.cb, dma_cb_offsets[i]);
            if (actual != dma_space.cb_old[i]) {
                darwin_tl("wifi-pcie: restore CB offset %#x expected %#x actual %#x\n", dma_cb_offsets[i], dma_space.cb_old[i], actual);
                restored = false;
            }
        }
        if (!restored) {
            darwin_tl("wifi-pcie: restore globals SMR %#x/%#x S2CR %#x/%#x CBAR %#x/%#x CBA2R %#x/%#x (actual/old)\n",
                rd(dma_space.mmio, 0x800 + 4 * dma_space.match), dma_space.smr,
                rd(dma_space.mmio, 0xc00 + 4 * dma_space.match), dma_space.s2cr,
                rd(dma_space.mmio, 0x1000 + 4 * dma_space.context), dma_space.cbar,
                rd(dma_space.mmio, 0x1800 + 4 * dma_space.context), dma_space.cba2r);
        }
        dma_space.owned = false;
        lck_mtx_unlock(&darwin_smmu_lock);
        darwin_tl("wifi-pcie: DMA context/stream release %s\n", restored ? "verified" : "failed");
        if (!restored) { dma_space.retain_pages = true; return; }
    }
    if (dma_space.control) { ml_io_unmap(dma_space.control, PAGE_SIZE); dma_space.control = 0; }
    while (dma_space.allocation_count) {
        unsigned n = --dma_space.allocation_count;
        if (dma_space.allocations[n].uncached) { ml_io_unmap(dma_space.allocations[n].uncached, dma_space.allocations[n].size); }
        kmem_free(kernel_map, dma_space.allocations[n].cached, dma_space.allocations[n].size);
    }
    if (dma_space.extra) { kmem_free(kernel_map, dma_space.extra, round_page(WIFI_MHI_SIZE)); dma_space.extra = 0; }
    if (dma_space.tables) { kmem_free(kernel_map, dma_space.tables, round_page(WIFI_TABLE_SIZE)); dma_space.tables = 0; }
    if (dma_space.data) { kmem_free(kernel_map, dma_space.data, round_page(WIFI_DMA_SIZE)); dma_space.data = 0; }
}
static bool dma_walk(uint64_t address, uint64_t *physical) {
    if (address >> 39) { return false; }
    uint64_t *l1 = (void *)dma_space.tables, *l2 = (void *)(dma_space.tables + 4096), *l3 = NULL;
    if ((l1[(address >> 30) & 511] & (WIFI_PHYS_MASK | 3)) != (kvtophys((vm_offset_t)l2) | 3)) { return false; }
    uint64_t entry = l2[(address >> 21) & 511] & (WIFI_PHYS_MASK | 3);
    for (unsigned page = 2; page < WIFI_TABLE_PAGES; page++) {
        vm_offset_t candidate = dma_space.tables + page * 4096;
        if (entry == (kvtophys(candidate) | 3)) { l3 = (void *)candidate; break; }
    }
    if (!l3) { return false; }
    uint64_t pte = l3[(address >> 12) & 511];
    if ((pte & 3) != 3) { return false; }
    *physical = (pte & WIFI_PHYS_MASK) | (address & 4095);
    return true;
}
/* Only allocated pages are published, separated by a native-page guard. The
 * mapping stays owned until endpoint reset; a failure never frees live DMA. */
static bool dma_allocate(unsigned requested, bool coherent, vm_offset_t *memory, uint64_t *address) {
    if (!dma_space.owned || !requested || requested > 64u * 1024 * 1024 ||
        dma_space.allocation_count == 32) { return false; }
    unsigned size = round_page(requested);
    uint64_t iova = dma_space.next_iova ? dma_space.next_iova : WIFI_DATA_IOVA;
    if (iova > WIFI_DATA_LIMIT - size - PAGE_SIZE) { return false; }
    vm_offset_t cached = 0, uncached = 0;
    kern_return_t result = coherent ?
        kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) :
        kmem_alloc(kernel_map, &cached, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
    if (result != KERN_SUCCESS) { return false; }
    unsigned allocation = dma_space.allocation_count++;
    dma_space.allocations[allocation].cached = cached;
    dma_space.allocations[allocation].size = size;
    dma_space.allocations[allocation].iova = iova;
    dma_space.next_iova = iova + size + PAGE_SIZE;
    dma_flush(cached, size);
    if (coherent) {
        uncached = ml_io_map_unmappable(kvtophys(cached), size, VM_WIMG_WCOMB);
        if (!uncached) { return false; }
        dma_space.allocations[allocation].uncached = uncached;
    }
    uint64_t *l2 = (void *)(dma_space.tables + 4096);
    lck_mtx_lock(&darwin_smmu_lock);
    bool ok = true;
    for (unsigned offset = 0; offset < size; offset += 4096) {
        uint64_t at = iova + offset, physical = kvtophys(cached + offset);
        unsigned page = 7 + ((at - WIFI_DATA_IOVA) >> 21);
        uint64_t *leaf = (void *)(dma_space.tables + page * 4096);
        unsigned index = (at >> 21) & 511;
        uint64_t expected = kvtophys((vm_offset_t)leaf) | 3;
        if (page >= WIFI_TABLE_PAGES || !physical || physical >> 36 || physical & 4095 ||
            (coherent && physical != kvtophys(cached) + offset) ||
            (l2[index] && l2[index] != expected) || leaf[(at >> 12) & 511]) { ok = false; break; }
        l2[index] = expected;
        leaf[(at >> 12) & 511] = physical | 3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) |
            (1ull << 11) | (1ull << 53) | (1ull << 54);
    }
    dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
    if (ok) { ok = dma_tlb_sync(); }
    lck_mtx_unlock(&darwin_smmu_lock);
    for (unsigned offset = 0; ok && offset < size; offset += 4096) {
        uint64_t physical = 0;
        ok = dma_walk(iova + offset, &physical) && physical == kvtophys(cached + offset);
    }
    uint64_t unused = 0;
    if (!ok || dma_walk(iova - 4096, &unused) || dma_walk(iova + size, &unused)) { return false; }
    *memory = coherent ? uncached : cached; *address = iova;
    darwin_tl("wifi-pcie: DMA alloc %u size %u (%u pages)\n", allocation, size, size / 4096);
    return true;
}
static bool dma_prepare(const struct darwin_board *board) {
    const uint32_t wifi_sid = board->smmu.wifi_stream[0];
    if ((rd(config, 4) | rd(dbi, 4)) & 4) { return false; }
    dma_space.mmio = ml_io_map_unmappable(board->smmu.apps, 0x100000, VM_WIMG_IO);
    if (!dma_space.mmio) { return false; }
    uint32_t scr = rd(dma_space.mmio, 0), id0 = rd(dma_space.mmio, 0x20), id1 = rd(dma_space.mmio, 0x24);
    unsigned matches = id0 & 255, contexts = id1 & 255, s2contexts = (id1 >> 16) & 255;
    if ((scr & 9) || !(scr & (1u << 10)) || !(id0 & (1u << 30)) ||
        (id1 & 0xf0000000u) != 0x60000000u || matches > 255 || !matches || contexts > 128 || !contexts ||
        rd(dma_space.mmio, 0x48)) { return false; }
    if (PAGE_SIZE != 16384 ||
        kmem_alloc(kernel_map, &dma_space.tables, round_page(WIFI_TABLE_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
        kmem_alloc(kernel_map, &dma_space.data, round_page(WIFI_DMA_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
        kmem_alloc(kernel_map, &dma_space.extra, round_page(WIFI_MHI_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) { return false; }
    uint64_t *l1 = (void *)dma_space.tables, *l2 = (void *)(dma_space.tables + 4096), *l3 = (void *)(dma_space.tables + 8192);
    l1[(WIFI_DMA_IOVA >> 30) & 511] = kvtophys((vm_offset_t)l2) | 3;
    l2[(WIFI_DMA_IOVA >> 21) & 511] = kvtophys((vm_offset_t)l3) | 3;
    for (unsigned offset = 0; offset < WIFI_DMA_SIZE; offset += 4096) {
        uint64_t physical = kvtophys(dma_space.data + offset);
        if (!physical || physical >> 36 || physical & 4095) { return false; }
        l3[((WIFI_DMA_IOVA + offset) >> 12) & 511] = physical |
            3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11) | (1ull << 53) | (1ull << 54);
    }
    for (unsigned n = 0; n < 4; n++) {
        uint64_t *leaf = (void *)(dma_space.tables + (3 + n) * 4096);
        l2[((WIFI_MHI_IOVA >> 21) & 511) + n] = kvtophys((vm_offset_t)leaf) | 3;
        for (unsigned page = 0; page < 512; page++) {
            unsigned offset = n * 0x200000 + page * 4096;
            uint64_t physical = kvtophys(dma_space.extra + offset);
            if (!physical || physical >> 36 || physical & 4095) { return false; }
            leaf[page] = physical | 3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) |
                (1ull << 11) | (1ull << 53) | (1ull << 54);
        }
    }
    /* Only the first native 16K page holds shared contexts/rings. After
     * this flush use its uncached alias exclusively until endpoint reset. */
    dma_flush(dma_space.extra, WIFI_MHI_SIZE);
    dma_space.control = ml_io_map_unmappable(kvtophys(dma_space.extra), PAGE_SIZE, VM_WIMG_WCOMB);
    if (!dma_space.control) { return false; }
    for (unsigned offset = 0; offset < WIFI_MHI_SIZE; offset += 4096) {
        uint64_t physical = 0;
        if (!dma_walk(WIFI_MHI_IOVA + offset, &physical) || physical != kvtophys(dma_space.extra + offset)) { return false; }
    }
    uint64_t unused = 0;
    if (dma_walk(WIFI_MHI_IOVA - 4096, &unused) || dma_walk(WIFI_MHI_IOVA + WIFI_MHI_SIZE, &unused)) { return false; }
    dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
    dma_flush(dma_space.data, WIFI_DMA_SIZE);
    lck_mtx_lock(&darwin_smmu_lock);
    bool used[128] = {false}, collision = false;
    dma_space.match = matches; dma_space.context = contexts;
    for (unsigned i = 0; i < matches; i++) {
        uint32_t smr = rd(dma_space.mmio, 0x800 + 4 * i), s2cr = rd(dma_space.mmio, 0xc00 + 4 * i);
        if (!(smr & (1u << 31))) { if (dma_space.match == matches) { dma_space.match = i; } continue; }
        if (((smr ^ wifi_sid) & ~((smr >> 16) & 0x7fff) & 0x7fff) == 0) { collision = true; }
        if (((s2cr >> 16) & 3) == 0 && (s2cr & 255) < 128) { used[s2cr & 255] = true; }
    }
    for (unsigned i = s2contexts; i < contexts; i++) {
        vm_offset_t cb = dma_space.mmio + 0x80000 + 4096 * i;
        if (!used[i] && !(rd(cb, 0) & 1) && !(rd(cb, 0x58) & WIFI_FSR_FAULT)) { dma_space.context = i; dma_space.cb = cb; break; }
    }
    if (collision || dma_space.match == matches || dma_space.context == contexts) {
        lck_mtx_unlock(&darwin_smmu_lock); return false;
    }
    unsigned match = dma_space.match, context = dma_space.context;
    dma_space.smr = rd(dma_space.mmio, 0x800 + 4 * match); dma_space.s2cr = rd(dma_space.mmio, 0xc00 + 4 * match);
    dma_space.cbar = rd(dma_space.mmio, 0x1000 + 4 * context); dma_space.cba2r = rd(dma_space.mmio, 0x1800 + 4 * context);
    for (unsigned i = 0; i < 9; i++) { dma_space.cb_old[i] = rd(dma_space.cb, dma_cb_offsets[i]); }
    dma_space.owned = true; /* journal is complete before the first write */
    wr(dma_space.cb, 0);
    wr(dma_space.mmio + 0x1800 + 4 * context, 1);
    wr(dma_space.mmio + 0x1000 + 4 * context, (1u << 16) | (3u << 8) | (15u << 12));
    wr(dma_space.cb + 0x10, 1u | (1u << 4) | (7u << 15));
    wr(dma_space.cb + 0x30, 25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    uint64_t root = kvtophys(dma_space.tables) | ((uint64_t)context << 48);
    wr(dma_space.cb + 0x20, root); wr(dma_space.cb + 0x24, root >> 32);
    wr(dma_space.cb + 0x28, 0); wr(dma_space.cb + 0x2c, 0);
    wr(dma_space.cb + 0x38, 0xf404ff44); wr(dma_space.cb + 0x3c, 0);
    uint32_t smr_val = 0x80000000u | wifi_sid;
    bool ok = dma_tlb_sync();
    if (ok) {
        wr(dma_space.cb, 0x1127);
        wr(dma_space.mmio + 0xc00 + 4 * match, context);
        wr(dma_space.mmio + 0x800 + 4 * match, smr_val);
        ok = rd(dma_space.mmio, 0x800 + 4 * match) == smr_val &&
            (rd(dma_space.mmio, 0xc00 + 4 * match) & 0x300ff) == context &&
            (rd(dma_space.cb, 0) & 1) && rd(dma_space.cb, 0x20) == (uint32_t)root &&
            rd(dma_space.cb, 0x24) == (uint32_t)(root >> 32);
    }
    lck_mtx_unlock(&darwin_smmu_lock);
    if (!ok) {
        darwin_tl("wifi-pcie: SMMU config failed match %u cb %u sid %#x\n", match, context, wifi_sid);
        return false;
    }
    for (unsigned offset = 0; offset < WIFI_DMA_SIZE; offset += 4096) {
        uint64_t translated = 0;
        if (!dma_walk(WIFI_DMA_IOVA + offset, &translated) || translated != kvtophys(dma_space.data + offset)) {
            darwin_tl("wifi-pcie: table page %u failed\n", offset / 4096);
            return false;
        }
    }
    uint64_t before = 0, after = 0;
    if (dma_walk(WIFI_DMA_IOVA - 4096, &before) || dma_walk(WIFI_DMA_IOVA + WIFI_DMA_SIZE, &after)) { return false; }
    if ((rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) || rd(dma_space.mmio, 0x48)) { return false; }
    darwin_tl("wifi-pcie: SMMU match %u context %u SID %#x ready\n", match, context, wifi_sid);
    return true;
}
static bool bhi_request(uint64_t address, unsigned size) {
    if (!dma_space.owned || rd(bar, 0x224) != 0x400c0110 || rd(bar, 0x28) != 0x100 ||
        rd(bar, 0x128) != 0 || (rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) || rd(dma_space.mmio, 0x48)) { return false; }
    bus_master_was_enabled = true;
    change_dbi(4, rd(dbi, 4) | 6, true);
    wr16(config + 4, (rd(config, 4) & 0xffff) | 6);
    if (!(rd(config, 4) & 4) || !(rd(dbi, 4) & 4)) { return false; }
    wr(bar + 0x12c, 0);
    wr(bar + 0x10c, address >> 32); wr(bar + 0x108, address); wr(bar + 0x110, size);
    wr(bar + 0x118, 1);
    return true;
}
static uint32_t wifi_crc32(const uint8_t *data, unsigned count) {
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < count; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++) { crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1))); }
    }
    return ~crc;
}
extern const uint8_t *darwin_image_file(const char *, const char *, uint64_t *, int *);
static bool firmware_bhi_load(void) {
    uint64_t size = 0;
    const uint8_t *firmware = darwin_image_file("fw", "amss.bin", &size, NULL);
    if (!firmware || size != 5236304 || memcmp(firmware, "\177ELF", 4) ||
        wifi_crc32(firmware, WIFI_DMA_SIZE) != 0xb163aa48u) {
        darwin_tl("wifi-pcie: fw/amss.bin missing or BHI prefix checksum mismatch\n");
        return false;
    }
    memcpy((void *)dma_space.data, firmware, WIFI_DMA_SIZE);
    if (wifi_crc32((const uint8_t *)dma_space.data, WIFI_DMA_SIZE) != 0xb163aa48u) { return false; }
    dma_flush(dma_space.data, WIFI_DMA_SIZE);
    if (!bhi_request(WIFI_DMA_IOVA, WIFI_DMA_SIZE)) { return false; }
    uint32_t status = 0, ee = 0, fsr = 0, global = 0;
    bool ready = false;
    for (unsigned i = 0; i < 1000; i++) {
        status = rd(bar, 0x12c); ee = rd(bar, 0x128);
        fsr = rd(dma_space.cb, 0x58); global = rd(dma_space.mmio, 0x48);
        if ((fsr & WIFI_FSR_FAULT) || global || (status >> 30) == 3) { break; }
        if ((status >> 30) == 2 && ee == 1) { ready = true; break; }
        pause_us(10000);
    }
    if (!ready) {
        darwin_tl("wifi-pcie: BHI failed status %#x EE %u MHI %#x FSR %#x global %#x error %#x\n",
            status, ee, rd(bar, 0x48), fsr, global, rd(bar, 0x130));
        return false;
    }
    darwin_tl("wifi-pcie: BHI transfer complete (EE=SBL)\n");
    return true;
}
/* Polling first: PCI MSI targets an owned mailbox, without a CPU IRQ handler.
 * Device-written ring pointers and
 * records live in the uncached control alias; MMIO doors use high-then-low. */
static struct {
    unsigned channel_db, event_db, consumed[3], returned[3], events, m0_events, ee_events;
    bool m0_seen, mission_seen;
} mhi;
static const unsigned mhi_ring_offset[3] = {0x3000, 0x2000, 0x3200};
static const unsigned mhi_ring_count[3] = {32, 256, 32};
static void mhi_write_address(unsigned offset, uint64_t value) {
    wr(bar + offset + 4, value >> 32); wr(bar + offset, value);
}
static bool mhi_dma_ok(void) {
    uint32_t fsr = rd(dma_space.cb, 0x58), global = rd(dma_space.mmio, 0x48);
    if (!(fsr & WIFI_FSR_FAULT) && !global) { return true; }
    darwin_tl("wifi-pcie: MHI DMA fault FSR %#x FAR %#llx global %#x\n", fsr, rd64(dma_space.cb + 0x60), global);
    return false;
}
#define MHI_IPCR_MTU 32768u
#define MHI_IPCR_RX 0x600000u
#define MHI_IPCR_TX 0x700000u
#define QRTR_CONTROL_PORT 0xfffffffeu
struct wifi_pcie_qrtr_header { uint32_t version, type, source_node, source_port, confirm, size, dest_node, dest_port; };
struct wifi_pcie_qrtr_control { uint32_t command, words[4]; };
static struct {
    unsigned command_next, command_code, tx_write, tx_read, rx_write, rx_read;
    unsigned tx_packets, tx_completed, rx_packets, hellos, services;
    uint64_t pending_command;
    uint32_t service_node, service_port, service_instance;
    bool channels, hello_sent;
    uint8_t announcement[128];
    unsigned announcement_length;
} ipcr;
static bool ipcr_transfer_event(unsigned channel, unsigned code, uint64_t pointer, unsigned length);
static void mhi_context_address(vm_offset_t context, unsigned offset, uint64_t address) {
    wr(context + offset, address); wr(context + offset + 4, address >> 32);
}
static bool ipcr_send(const void *packet, unsigned length) {
    unsigned next = wifi_pcie_mhi_next(ipcr.tx_write, 32);
    if (!ipcr.channels || !length || length > MHI_IPCR_MTU || next == ipcr.tx_read) { return false; }
    unsigned index = ipcr.tx_write;
    vm_offset_t buffer = dma_space.extra + MHI_IPCR_TX + index * MHI_IPCR_MTU;
    memcpy((void *)buffer, packet, length); dma_flush(buffer, length);
    volatile struct wifi_pcie_mhi_element *tre = (void *)(dma_space.control + 0x3600 + index * 16);
    tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_TX + index * MHI_IPCR_MTU;
    tre->word0 = length; tre->word1 = (2u << 16) | (1u << 9);
    __asm__ volatile("dsb sy" ::: "memory");
    ipcr.tx_write = next; ipcr.tx_packets++;
    uint64_t write = WIFI_MHI_IOVA + 0x3600 + next * 16;
    mhi_context_address(dma_space.control + 20 * 44, 36, write);
    mhi_write_address(mhi.channel_db + 20 * 8, write);
    return true;
}
static bool ipcr_qrtr_send(uint32_t type, uint32_t source_port, uint32_t node, uint32_t port,
    const void *payload, unsigned size) {
    uint8_t packet[256] = {0};
    if (!size || size > sizeof(packet) - sizeof(struct wifi_pcie_qrtr_header)) { return false; }
    struct wifi_pcie_qrtr_header header = {1, type, 1, source_port, 0, size, node, port};
    memcpy(packet, &header, sizeof(header)); memcpy(packet + sizeof(header), payload, size);
    return ipcr_send(packet, sizeof(header) + ((size + 3) & ~3u));
}
static bool ipcr_receive(const uint8_t *data, unsigned size) {
    if (driver_runtime.enabled) { ipcr.rx_packets++; return driver_receive(data, size); }
    struct wifi_pcie_qrtr_header header = {0};
    unsigned offset;
    if (size >= sizeof(header) && data[0] == 1) {
        memcpy(&header, data, sizeof(header)); offset = sizeof(header);
    } else if (size >= 16 && data[0] == 3) {
        header.type = data[1]; header.confirm = data[2] & 1;
        memcpy(&header.size, data + 4, 4);
        header.source_node = data[8] | (data[9] << 8); header.source_port = data[10] | (data[11] << 8);
        header.dest_node = data[12] | (data[13] << 8); header.dest_port = data[14] | (data[15] << 8);
        if (header.source_port == 0xfffe) { header.source_port = QRTR_CONTROL_PORT; }
        if (header.dest_port == 0xfffe) { header.dest_port = QRTR_CONTROL_PORT; }
        offset = 16 + data[3];
    } else { darwin_tl("wifi-pcie: IPCR packet has unsupported QRTR version/length\n"); return false; }
    if (offset > size || !header.size || header.size > size - offset) { return false; }
    ipcr.rx_packets++;
    if (header.confirm) {
        struct wifi_pcie_qrtr_control resume = {7, {header.dest_node, header.dest_port, 0, 0}};
        if (!ipcr_qrtr_send(7, header.dest_port, header.source_node, header.source_port, &resume, sizeof(resume))) { return false; }
    }
    if (header.dest_port == QRTR_CONTROL_PORT && header.size >= 4) {
        struct wifi_pcie_qrtr_control control = {0};
        memcpy(&control, data + offset, header.size < sizeof(control) ? header.size : sizeof(control));
        if (control.command == 2) {
            ipcr.hellos++;
            if (!ipcr.hello_sent) {
                struct wifi_pcie_qrtr_control hello = {2, {0}};
                if (!ipcr_qrtr_send(2, QRTR_CONTROL_PORT, header.source_node, QRTR_CONTROL_PORT, &hello, sizeof(hello))) { return false; }
                ipcr.hello_sent = true;
            }
        } else if (control.command == 4 && header.size >= sizeof(control)) {
            ipcr.services++;
            if (control.words[0] == 0x45 && (control.words[1] & 255) == 1) {
                ipcr.service_node = control.words[2]; ipcr.service_port = control.words[3];
                ipcr.service_instance = control.words[1] >> 8;
                if (size <= sizeof(ipcr.announcement)) {
                    memcpy(ipcr.announcement, data, size); ipcr.announcement_length = size;
                }
            }
        }
    }
    return true;
}
static bool ipcr_transfer_event(unsigned channel, unsigned code, uint64_t pointer, unsigned length) {
    if (!ipcr.channels || (channel != 20 && channel != 21)) { return false; }
    unsigned ring_offset = channel == 20 ? 0x3600 : 0x3800;
    uint64_t base = WIFI_MHI_IOVA + ring_offset;
    if (code == 6) {
        unsigned index = channel == 20 ? ipcr.tx_write : ipcr.rx_write;
        mhi_write_address(mhi.channel_db + channel * 8, base + index * 16);
        return true;
    }
    if ((code != 2 && code != 4) || !wifi_pcie_mhi_pointer_valid(pointer, base, 32)) {
        darwin_tl("wifi-pcie: IPCR transfer rejected channel %u code %u length %u\n", channel, code, length);
        return false;
    }
    unsigned index = (unsigned)((pointer - base) / 16);
    if (channel == 20) {
        unsigned outstanding = (ipcr.tx_write - ipcr.tx_read) & 31;
        unsigned done = ((index - ipcr.tx_read) & 31) + 1;
        if (!outstanding || done > outstanding) { return false; }
        ipcr.tx_read = wifi_pcie_mhi_next(index, 32); ipcr.tx_completed += done;
        return true;
    }
    if (index != ipcr.rx_read || !length || length > MHI_IPCR_MTU) { return false; }
    vm_offset_t buffer = dma_space.extra + MHI_IPCR_RX + index * MHI_IPCR_MTU;
    /* RX buffers are never written by the CPU after initial zero/flush. */
    dma_flush(buffer, MHI_IPCR_MTU);
    bool ok = ipcr_receive((const uint8_t *)buffer, length);
    dma_flush(buffer, MHI_IPCR_MTU);
    if (!ok) { return false; }
    ipcr.rx_read = wifi_pcie_mhi_next(ipcr.rx_read, 32);
    ipcr.rx_write = wifi_pcie_mhi_next(ipcr.rx_write, 32);
    uint64_t write = base + ipcr.rx_write * 16;
    mhi_context_address(dma_space.control + 21 * 44, 36, write);
    mhi_write_address(mhi.channel_db + 21 * 8, write);
    return true;
}

static bool mhi_events(void) {

    if (!mhi_dma_ok()) { return false; }
    for (unsigned n = 0; n < 3; n++) {
        uint64_t base = WIFI_MHI_IOVA + mhi_ring_offset[n];
        unsigned budget = mhi_ring_count[n];
        bool recycled = false;
        while (budget--) {
            __asm__ volatile("dmb oshld" ::: "memory");
            vm_offset_t context = dma_space.control + 0x800 + n * 44;
            uint64_t pointer = ((uint64_t)rd(context, 32) << 32) | rd(context, 28);
            if (!wifi_pcie_mhi_pointer_valid(pointer, base, mhi_ring_count[n])) {
                darwin_tl("wifi-pcie: MHI event ring %u invalid read pointer %#llx\n", n, pointer);
                return false;
            }
            if (pointer == base + mhi.consumed[n] * 16) { break; }
            volatile struct wifi_pcie_mhi_element *event = (void *)(dma_space.control +
                mhi_ring_offset[n] + mhi.consumed[n] * 16);
            uint32_t word0 = event->word0, word1 = event->word1;
            unsigned type = (word1 >> 16) & 255, value = word0 >> 24;
            mhi.events++;
            if (type == 0x20) {
                if (value == 2) { mhi.m0_seen = true; mhi.m0_events++; }
                else if (value == 0xff) { return false; }
            } else if (type == 0x40) {
                mhi.ee_events++;
                if (value == 2 || value == 4) { mhi.mission_seen = true; }
                if (value == 3) { return false; } /* crash-dump environment */
            } else if (type == 0x21) {
                if (!ipcr.pending_command || event->pointer != ipcr.pending_command || value != 1) {
                    darwin_tl("wifi-pcie: IPCR command completion mismatch code %u\n", value);
                    return false;
                }
                ipcr.command_code = value;
            } else if (type == 0x22) {
                if (!ipcr_transfer_event(word1 >> 24, value, event->pointer, word0 & 0xffff)) { return false; }
            } else if (type != 0x50) {
                darwin_tl("wifi-pcie: unsupported MHI event type %#x\n", type);
                return false;
            }
            mhi.consumed[n] = wifi_pcie_mhi_next(mhi.consumed[n], mhi_ring_count[n]);
            mhi.returned[n] = wifi_pcie_mhi_next(mhi.returned[n], mhi_ring_count[n]);
            wr(context + 36, (uint32_t)(base + mhi.returned[n] * 16));
            wr(context + 40, 0);
            recycled = true;
        }
        if (recycled) {
            __asm__ volatile("dsb sy" ::: "memory");
            mhi_write_address(mhi.event_db + n * 8, base + mhi.returned[n] * 16);
        }
    }
    return mhi_dma_ok();
}
/* Give MHI's interrupt writes a valid owned destination even while polling.
 * This is a DMA mailbox, not a GIC interrupt: SMMU protects it like the rings. */
static bool mhi_msi_prepare(void) {
    unsigned next = rd(config, 0x34) & 255;
    for (unsigned count = 0; count < 32 && next; count++) {
        if (next < 0x40 || next > 0xe8 || (next & 3)) { return false; }
        uint32_t cap = rd(config, next);
        if ((cap & 255) != 5) { next = (cap >> 8) & 255; continue; }
        uint32_t control = cap >> 16;
        if ((control & 1) || ((control >> 1) & 7) < 2) { return false; }
        msi_offset = next; msi_old_control = control;
        msi_data_offset = next + ((control & 0x80) ? 12 : 8);
        msi_mask_offset = msi_data_offset + 4;
        msi_old_low = rd(config, next + 4); msi_old_high = (control & 0x80) ? rd(config, next + 8) : 0;
        msi_old_data = rd(config, msi_data_offset) & 0xffff;
        if (control & 0x100) { msi_old_mask = rd(config, msi_mask_offset); }
        msi_saved = true;
        wr(dma_space.control + 0x1800, 0xfeed0000);
        wr(config + next + 4, (uint32_t)(WIFI_MHI_IOVA + 0x1800));
        if (control & 0x80) { wr(config + next + 8, 0); }
        wr16(config + msi_data_offset, 0x100);
        if (control & 0x100) { wr(config + msi_mask_offset, msi_old_mask & ~15u); }
        wr16(config + next + 2, (control & ~0x70u) | 0x21u); /* four messages */
        bool ok = ((rd(config, next) >> 16) & 0x71) == 0x21 &&
            rd(config, next + 4) == WIFI_MHI_IOVA + 0x1800 &&
            (!(control & 0x80) || !rd(config, next + 8));
        if (!ok) { darwin_tl("wifi-pcie: PCI MSI mailbox configuration failed\n"); }
        return ok;
    }
    return false;
}

static bool mhi_ready(void) {
    if (!dma_space.control || (rd(bar, 0x38) & 2) || !(rd(bar, 0x48) & 1) ||
        rd(bar, 0x128) != 1) { return false; }
    if (!mhi_msi_prepare()) { return false; }
    mhi.channel_db = rd(bar, 0x18); mhi.event_db = rd(bar, 0x20);
    if (mhi.channel_db < 0x100 || mhi.channel_db > 0x1ff000 || (mhi.channel_db & 7) ||
        mhi.event_db < 0x100 || mhi.event_db > 0x1ff000 || (mhi.event_db & 7)) { return false; }
    volatile struct wifi_pcie_mhi_context *channels = (void *)dma_space.control;
    volatile struct wifi_pcie_mhi_context *events = (void *)(dma_space.control + 0x800);
    volatile struct wifi_pcie_mhi_context *command = (void *)(dma_space.control + 0xc00);
    /* IPCR is channel pair 20/21; channels stay disabled until START. */
    channels[20].type = 1; channels[20].index = 1;
    channels[21].type = 2; channels[21].index = 1;
    for (unsigned i = 0; i < 3; i++) {
        uint64_t base = WIFI_MHI_IOVA + mhi_ring_offset[i];
        events[i].type = 1;
        events[i].index = i == 2 ? 0 : i + 1;
        events[i].base = base; events[i].length = mhi_ring_count[i] * 16;
        events[i].read = base; events[i].write = base + (mhi_ring_count[i] - 1) * 16;
        mhi.returned[i] = mhi_ring_count[i] - 1;
    }
    command->base = WIFI_MHI_IOVA + 0x3400; command->length = 32 * 16;
    command->read = command->write = command->base;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned n = 0; n < 3; n++) {
        vm_offset_t context = dma_space.control + 0x800 + n * 44;
        if (rd(context, 12) != WIFI_MHI_IOVA + mhi_ring_offset[n] || rd(context, 16) != 0 ||
            rd(context, 28) != WIFI_MHI_IOVA + mhi_ring_offset[n] || rd(context, 32) != 0) {
            darwin_tl("wifi-pcie: MHI context readback failed\n");
            return false;
        }
    }
    mhi_write_address(mhi.channel_db + 127 * 8, 0);
    mhi_write_address(0x58, WIFI_MHI_IOVA);
    mhi_write_address(0x60, WIFI_MHI_IOVA + 0x800);
    mhi_write_address(0x68, WIFI_MHI_IOVA + 0xc00);
    wr(bar + 0x10, (rd(bar, 0x10) & 0xffff) | (3u << 16));
    /* Advertise MHI window; SMMU still maps only our bounded allocations. */
    mhi_write_address(0x80, 0xa0000000ull);
    mhi_write_address(0x88, 0xb0000000ull);
    mhi_write_address(0x98, 0xa0000000ull);
    mhi_write_address(0xa0, 0xb0000000ull);
    if (rd(bar, 0x58) != WIFI_MHI_IOVA || rd(bar, 0x60) != WIFI_MHI_IOVA + 0x800 ||
        ((rd(bar, 0x10) >> 16) & 0xffff) != 3) { return false; }
    for (unsigned i = 0; i < 3; i++) { mhi_write_address(mhi.event_db + i * 8, events[i].write); }
    wr(bar + 0x38, 2u << 8);
    mhi_write_address(mhi.channel_db + 127 * 8, 1); /* keep firmware awake */
    bool ready = false;
    for (unsigned i = 0; i < 5000; i++) {
        if (!mhi_events()) { break; }
        uint32_t status = rd(bar, 0x48);
        if ((status & 4) || ((status >> 8) & 255) == 0xff) { break; }
        if (((status >> 8) & 255) == 2 && mhi.m0_seen) { ready = true; break; }
        pause_us(1000);
    }
    if (!ready || !mhi_dma_ok()) {
        darwin_tl("wifi-pcie: MHI M0 failed status %#x EE %u events %u FSR %#x global %#x\n",
            rd(bar, 0x48), rd(bar, 0x128), mhi.events, rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
        return false;
    }
    darwin_tl("wifi-pcie: MHI M0 ready (events %u)\n", mhi.events);
    return true;
}
static bool mhi_full_firmware(void) {
    uint64_t size = 0;
    const uint8_t *image = darwin_image_file("fw", "amss.bin", &size, NULL);
    if (!image || size != 5236304 || wifi_crc32(image, size) != 0xb4376a2au) { return false; }
    unsigned bhie = rd(bar, 0x2c);
    if (bhie < 0x100 || bhie > 0x1fff00 || bhie & 3) { return false; }
    vm_offset_t copy = dma_space.extra + 0x20000;
    memcpy((void *)copy, image, size);
    if (wifi_crc32((const uint8_t *)copy, size) != 0xb4376a2au) { return false; }
    dma_flush(copy, size);
    volatile struct wifi_pcie_bhie_vector *vectors = (void *)(dma_space.control + 0x1000);
    unsigned count = 0;
    for (unsigned offset = 0; offset < size; offset += WIFI_DMA_SIZE) {
        vectors[count].address = WIFI_MHI_IOVA + 0x20000 + offset;
        vectors[count].length = size - offset < WIFI_DMA_SIZE ? size - offset : WIFI_DMA_SIZE;
        count++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    mhi_write_address(bhie + 0x2c, WIFI_MHI_IOVA + 0x1000);
    wr(bar + bhie + 0x34, count * sizeof(*vectors));
    wr(bar + bhie + 0x3c, (rd(bar, bhie + 0x3c) & 0xc0000000u) | 2);
    bool complete = false;
    for (unsigned i = 0; i < 15000; i++) {
        if (!mhi_events()) { break; }
        uint32_t status = rd(bar, bhie + 0x44), ee = rd(bar, 0x128), state = rd(bar, 0x48);
        if ((status >> 30) == 3 || ee == 3 || (state & 4)) { break; }
        if ((status >> 30) == 2 && (ee == 2 || ee == 4) && mhi.mission_seen) { complete = true; break; }
        pause_us(1000);
    }
    if (!complete || !mhi_dma_ok()) {
        darwin_tl("wifi-pcie: BHIE failed status %#x EE %u MHI %#x FSR %#x global %#x\n",
            rd(bar, bhie + 0x44), rd(bar, 0x128), rd(bar, 0x48), rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
        return false;
    }
    darwin_tl("wifi-pcie: BHIE complete (%u bytes, mission mode)\n", (unsigned)size);
    return true;
}
static bool ipcr_start_command(unsigned channel) {
    unsigned index = ipcr.command_next;
    uint64_t address = WIFI_MHI_IOVA + 0x3400 + index * 16;
    volatile struct wifi_pcie_mhi_element *command = (void *)(dma_space.control + 0x3400 + index * 16);
    command->pointer = 0; command->word0 = 0; command->word1 = (channel << 24) | (0x12u << 16);
    ipcr.pending_command = address; ipcr.command_code = 0;
    ipcr.command_next = wifi_pcie_mhi_next(index, 32);
    uint64_t write = WIFI_MHI_IOVA + 0x3400 + ipcr.command_next * 16;
    mhi_context_address(dma_space.control + 0xc00, 36, write);
    __asm__ volatile("dsb sy" ::: "memory");
    mhi_write_address(0x70, write);
    for (unsigned i = 0; i < 3000 && !ipcr.command_code; i++) {
        if (!mhi_events()) { return false; }
        pause_us(1000);
    }
    ipcr.pending_command = 0;
    return ipcr.command_code == 1;
}
static bool ipcr_start(void) {
    if (!mhi.mission_seen || (rd(bar, 0x128) != 2 && rd(bar, 0x128) != 4)) { return false; }
    for (unsigned channel = 20; channel <= 21; channel++) {
        vm_offset_t context = dma_space.control + channel * 44;
        uint64_t base = WIFI_MHI_IOVA + (channel == 20 ? 0x3600 : 0x3800);
        wr(context, 1u | (2u << 8)); wr(context + 4, channel == 20 ? 1 : 2); wr(context + 8, 1);
        mhi_context_address(context, 12, base); mhi_context_address(context, 20, 32 * 16);
        mhi_context_address(context, 28, base); mhi_context_address(context, 36, base);
    }
    for (unsigned i = 0; i < 32; i++) {
        volatile struct wifi_pcie_mhi_element *tre = (void *)(dma_space.control + 0x3800 + i * 16);
        tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_RX + i * MHI_IPCR_MTU;
        tre->word0 = MHI_IPCR_MTU; tre->word1 = (2u << 16) | (1u << 9);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    ipcr.channels = true;
    if (!ipcr_start_command(20) || !ipcr_start_command(21)) { return false; }
    ipcr.rx_write = 31;
    mhi_context_address(dma_space.control + 21 * 44, 36, WIFI_MHI_IOVA + 0x3800 + 31 * 16);
    mhi_write_address(mhi.channel_db + 21 * 8, WIFI_MHI_IOVA + 0x3800 + 31 * 16);
    struct wifi_pcie_qrtr_control hello = {2, {0}};
    if (!ipcr_qrtr_send(2, QRTR_CONTROL_PORT, 0xffffffffu, QRTR_CONTROL_PORT, &hello, sizeof(hello))) { return false; }
    bool ready = false;
    for (unsigned i = 0; i < 5000; i++) {
        if (!mhi_events()) { return false; }
        if (ipcr.service_port && ipcr.tx_completed && ipcr.rx_packets) { ready = true; break; }
        pause_us(1000);
    }
    if (!ready || !mhi_dma_ok()) {
        darwin_tl("wifi-pcie: IPCR discovery failed tx %u/%u rx %u services %u\n",
            ipcr.tx_packets, ipcr.tx_completed, ipcr.rx_packets, ipcr.services);
        return false;
    }
    darwin_tl("wifi-pcie: IPCR 20/21 active, WLFW service instance %u ready\n", ipcr.service_instance);
    return true;
}

bool darwin_wifi_pcie_ready(void) {
    return driver_runtime.enabled && !driver_runtime.failed;
}
uint32_t darwin_wifi_pcie_option(const char *name) {
    uint32_t value = 0;

    if (strcmp(name, "wifi_ending") == 0) {
        return pcie_ending ? 1 : 0;
    }
    if (strcmp(name, "wifi_quiet") == 0) {
        if (PE_parse_boot_argn("wifi_loud", &value, sizeof(value)) && value != 0) {
            return 0;
        }
        return 1;
    }
    if (PE_parse_boot_argn(name, &value, sizeof(value))) {
        return value;
    }
    if (driver_runtime.enabled) {
        if (strcmp(name, "wifi_lx") == 0) { return 2; }
        if (strcmp(name, "wifi_irq") == 0) { return 0; }
        if (strcmp(name, "wifi_ba") == 0) { return 1; }
        if (strcmp(name, "wifi_wide") == 0) { return 1; }
        if (strcmp(name, "wifi_station") == 0) {
            uint32_t join = 0;
            PE_parse_boot_argn("wifi_join", &join, sizeof(join));
            return join ? 0 : 1;
        }
    }
    return 0;
}
void *darwin_wifi_pcie_driver_memory(unsigned long size, unsigned long long *iova) {
    vm_offset_t memory = 0;
    uint64_t address = 0;

    if (!driver_runtime.enabled || driver_runtime.failed || size > 64u * 1024 * 1024 ||
        !dma_allocate((unsigned)size, true, &memory, &address)) {
        return NULL;
    }
    *iova = address;
    return (void *)memory;
}
const uint8_t *darwin_wifi_pcie_driver_file(const char *name, uint64_t *size) {
    static const char fw_prefix[] = "ath11k/QCA6490/hw1.0/";
    const struct darwin_board *board = darwin_board();
    const char *file, *mapped = NULL;
    const uint8_t *data;

    if (!driver_runtime.enabled || strncmp(name, fw_prefix, sizeof(fw_prefix) - 1) != 0) {
        return NULL;
    }
    file = name + sizeof(fw_prefix) - 1;
    if (strcmp(file, "board.bin") == 0) {
        mapped = (board != NULL && board->wifi.board_data[0] != 0) ? board->wifi.board_data : "bdwlan.elf";
    } else if (strcmp(file, "regdb.bin") == 0) {
        mapped = (board != NULL && board->wifi.regdb[0] != 0) ? board->wifi.regdb : "regdb.bin";
    } else if (strcmp(file, "m3.bin") == 0) {
        mapped = "m3.bin";
    } else {
        return NULL;
    }
    data = darwin_image_file("fw", mapped, size, NULL);
    if (!data || !*size || *size > 1024 * 1024) {
        return NULL;
    }
    darwin_tl("wifi-pcie: ath11k firmware file %s (%s) bytes %u\n", file, mapped, (unsigned)*size);
    return data;
}
void *darwin_wifi_pcie_driver_bar(void) {
    return driver_runtime.enabled ? (void *)bar : NULL;
}
static bool driver_window(uint32_t offset, unsigned *windowed) {
    if (!driver_runtime.enabled || driver_runtime.failed || !bar || (offset & 3) || offset >= 0x2000000) {
        return false;
    }
    if (offset < 0x80000) { *windowed = offset; return true; }
    uint32_t value = 0x40000000u | ((offset >> 19) & 0x3f);
    if (rd(bar, 0x310c) != value) {
        wr(bar + 0x310c, value);
        if (rd(bar, 0x310c) != value) { driver_runtime.failed = true; return false; }
    }
    *windowed = 0x80000 + (offset & 0x7ffff);
    return true;
}
uint32_t darwin_wifi_pcie_register_read(uint32_t offset) {
    unsigned at;
    uint32_t value = 0;

    lck_mtx_lock(&wifi_pcie_window_lock);
    if (driver_window(offset, &at)) { value = rd(bar, at); }
    lck_mtx_unlock(&wifi_pcie_window_lock);
    return value;
}
void darwin_wifi_pcie_register_write(uint32_t offset, uint32_t value) {
    unsigned at;

    lck_mtx_lock(&wifi_pcie_window_lock);
    if (driver_window(offset, &at)) { wr(bar + at, value); }
    lck_mtx_unlock(&wifi_pcie_window_lock);
}
static bool driver_receive(const uint8_t *data, unsigned length) {
    if (!length || length > 8192 + 32 || driver_runtime.queued >= 32) { return false; }
    struct wifi_pcie_packet *packet = kalloc_data(sizeof(*packet) + length, Z_WAITOK | Z_ZERO);
    if (!packet) { return false; }
    packet->length = length;
    memcpy(packet->data, data, length);
    if (driver_runtime.last) { driver_runtime.last->next = packet; }
    else { driver_runtime.first = packet; }
    driver_runtime.last = packet;
    driver_runtime.queued++;
    return true;
}
static volatile uint64_t driver_active_until;
static volatile uint32_t driver_wakes;

static int driver_send(const void *packet, unsigned length) {
    lck_mtx_lock(&wifi_pcie_mhi_lock);
    int error = !driver_runtime.enabled || driver_runtime.failed ? ENXIO : ipcr_send(packet, length) ? 0 : ENOBUFS;
    lck_mtx_unlock(&wifi_pcie_mhi_lock);
    if (error == 0) {
        uint64_t span;
        nanoseconds_to_absolutetime(200000000ull, &span);
        __atomic_store_n(&driver_active_until, mach_absolute_time() + span, __ATOMIC_RELEASE);
        lck_mtx_lock(&wifi_pcie_wait_lock);
        __atomic_add_fetch(&driver_wakes, 1u, __ATOMIC_SEQ_CST);
        thread_wakeup((event_t)&driver_runtime.wanted);
        lck_mtx_unlock(&wifi_pcie_wait_lock);
    }
    return error;
}
static void driver_wait_us(uint32_t us, uint32_t seen_wakes) {
    uint64_t deadline;

    lck_mtx_lock(&wifi_pcie_wait_lock);
    if (driver_runtime.wanted && __atomic_load_n(&driver_wakes, __ATOMIC_ACQUIRE) == seen_wakes) {
        nanoseconds_to_absolutetime((uint64_t)us * 1000ull, &deadline);
        deadline += mach_absolute_time();
        lck_mtx_sleep_deadline(&wifi_pcie_wait_lock, LCK_SLEEP_DEFAULT, (event_t)&driver_runtime.wanted, THREAD_UNINT, deadline);
    }
    lck_mtx_unlock(&wifi_pcie_wait_lock);
}
static void driver_wait(void) {
    uint64_t deadline;

    lck_mtx_lock(&wifi_pcie_wait_lock);
    nanoseconds_to_absolutetime(1000000ull, &deadline);
    deadline += mach_absolute_time();
    lck_mtx_sleep_deadline(&wifi_pcie_wait_lock, LCK_SLEEP_DEFAULT, (event_t)&driver_runtime.wanted, THREAD_UNINT, deadline);
    lck_mtx_unlock(&wifi_pcie_wait_lock);
}
static void driver_worker(void *unused __unused, wait_result_t wr __unused) {
    extern bool darwin_display_is_on(void) __attribute__((weak));
    uint32_t idle_us = 1000;
    uint64_t active_span;

    nanoseconds_to_absolutetime(200000000ull, &active_span);
    __atomic_store_n(&driver_active_until, mach_absolute_time() + active_span, __ATOMIC_RELEASE);
    darwin_wifi_pcie_qrtr_deliver(ipcr.announcement, ipcr.announcement_length);
    while (driver_runtime.wanted) {
        uint32_t seen_wakes = __atomic_load_n(&driver_wakes, __ATOMIC_ACQUIRE);
        bool busy = false;

        lck_mtx_lock(&wifi_pcie_mhi_lock);
        uint32_t ev_before = mhi.events;
        bool ok = mhi_events();
        if (mhi.events != ev_before) { busy = true; }
        lck_mtx_unlock(&wifi_pcie_mhi_lock);
        if (!ok) { driver_runtime.failed = true; break; }
        while (driver_runtime.first) {
            busy = true;
            struct wifi_pcie_packet *packet = driver_runtime.first;
            driver_runtime.first = packet->next;
            if (!driver_runtime.first) { driver_runtime.last = NULL; }
            driver_runtime.queued--;
            darwin_wifi_pcie_qrtr_deliver(packet->data, packet->length);
            kfree_data(packet, sizeof(*packet) + packet->length);
        }
        darwin_wifi_pcie_qrtr_poll();
        /* Back off MHI polling from 20 ms (screen-on) to 100 ms (screen-off) so idle dark sleep stays deep. */
        uint32_t max_idle_us = (darwin_display_is_on != NULL && !darwin_display_is_on()) ? 100000u : 20000u;
        if (busy) {
            __atomic_store_n(&driver_active_until, mach_absolute_time() + active_span, __ATOMIC_RELEASE);
            idle_us = 1000;
        } else if (mach_absolute_time() >= __atomic_load_n(&driver_active_until, __ATOMIC_ACQUIRE)) {
            if (idle_us > max_idle_us) {
                idle_us = max_idle_us;
            } else if (idle_us < max_idle_us) {
                idle_us = idle_us * 2 > max_idle_us ? max_idle_us : idle_us * 2;
            }
        } else {
            idle_us = 1000;
        }
        driver_wait_us(idle_us, seen_wakes);
        if (__atomic_load_n(&driver_wakes, __ATOMIC_ACQUIRE) != seen_wakes) {
            idle_us = 1000;
        }
    }
    driver_runtime.running = false;
    thread_terminate(current_thread());
}
static void driver_quiesce(void) {
    if (driver_runtime.called) {
        darwin_lx_stop();
        driver_runtime.called = false;
    }
    driver_runtime.wanted = false;
    lck_mtx_lock(&wifi_pcie_wait_lock);
    thread_wakeup((event_t)&driver_runtime.wanted);
    lck_mtx_unlock(&wifi_pcie_wait_lock);
    for (unsigned n = 0; driver_runtime.running && n < 2000; n++) { driver_wait(); }
    lck_mtx_lock(&wifi_pcie_mhi_lock);
    driver_runtime.enabled = false;
    lck_mtx_unlock(&wifi_pcie_mhi_lock);
    if (driver_runtime.running) {
        dma_space.retain_pages = true;
        darwin_tl("wifi-pcie: driver worker stop timed out; DMA pages retained\n");
        return;
    }
    if (driver_runtime.attached) {
        darwin_wifi_pcie_qrtr_detach();
        driver_runtime.attached = false;
    }
    while (driver_runtime.first) {
        struct wifi_pcie_packet *packet = driver_runtime.first;
        driver_runtime.first = packet->next;
        kfree_data(packet, sizeof(*packet) + packet->length);
    }
    driver_runtime.last = NULL;
    driver_runtime.queued = 0;
}
static bool driver_start(void) {
    thread_t thread;

    if (!ipcr.announcement_length || !darwin_wifi_pcie_qrtr_attach(driver_send)) { return false; }
    driver_runtime.attached = driver_runtime.enabled = driver_runtime.wanted = driver_runtime.running = true;
    if (kernel_thread_start(driver_worker, NULL, &thread) != KERN_SUCCESS) {
        driver_runtime.running = false;
        darwin_wifi_pcie_qrtr_detach();
        driver_runtime.attached = false;
        return false;
    }
    thread_set_thread_name(thread, "wifi-pcie-mhi");
    thread_deallocate(thread);
    driver_runtime.called = true;
    int result = darwin_lx_start();
    bool ok = result == 0 && !driver_runtime.failed && mhi_dma_ok();
    darwin_tl("wifi-pcie: ath11k startup %s (rc=%d failed=%u FSR=%#x global=%#x)\n",
        ok ? "ready" : "failed", result, driver_runtime.failed,
        rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    return ok;
}
static bool pcie_bringup(const struct darwin_board *board) {
    const uint32_t config_phys = board->pcie.config;
    const uint32_t bar_phys = board->pcie.bar;
    const uint32_t bar_mem_window = ((bar_phys + 0x1fffffu) & 0xfff00000u) | ((bar_phys >> 16) & 0xfff0u);

    gcc = ml_io_map_unmappable(board->clocks.gcc, 0x100000, VM_WIMG_IO);
    pins = ml_io_map_unmappable(board->pins.tlmm, 0x100000, VM_WIMG_IO);
    if (!gcc || !pins) { return false; }
    if (!(rd(gcc, 0x6b024) & (1u << 31))) {
        darwin_tl("wifi-pcie: root already clocked; refusing bring-up\n");
        return false;
    }
    if (!darwin_wifi_pcie_radio_supply_on("ldob6", 1200) || !darwin_wifi_pcie_radio_supply_on("ldob5", 880)) { return false; }
    change_gcc(0x52128, 1, 0);
    if (!wait_mask(gcc, 0x6b004, 1u << 31, 1u << 31)) { return false; }
    change_gcc(0x6b004, 1u << 11, 1u << 11);
    change_gcc(0x6b054, 3, 0);
    change_gcc(0x6b05c, 0x371f, 1);
    wr(gcc + 0x6b058, rd(gcc, 0x6b058) | 1);
    if (!wait_mask(gcc, 0x6b058, 1, 0)) { return false; }
    change_gcc(0x52000, (1u << 11) | (1u << 12) | (1u << 18) | (1u << 19) | (1u << 22),
        (1u << 11) | (1u << 12) | (1u << 18) | (1u << 19) | (1u << 22));
    change_gcc(0x8c004, 1, 1);
    change_gcc(0x52008, 0x2f, 0x2f);
    if (!wait_mask(gcc, 0x6b024, 1u << 31, 0) || !wait_mask(gcc, 0x6b014, 1u << 31, 0) ||
        !wait_mask(gcc, 0x6b028, 1u << 31, 0) || !wait_mask(gcc, 0x6b038, 1u << 31, 0)) { return false; }
    perst_cfg = rd(pins, 94 * 0x1000); perst_io = rd(pins, 94 * 0x1000 + 4);
    perst_saved = true;
    wr(pins + 94 * 0x1000 + 4, perst_io & ~2u);
    wr(pins + 94 * 0x1000, (perst_cfg & ~0x3fcu) | (1u << 9));
    pause_us(1000);
    change_gcc(0x6b000, 1, 1); pause_us(1000); change_gcc(0x6b000, 1, 0);
    change_gcc(0x6c01c, 1, 1); pause_us(1000); change_gcc(0x6c01c, 1, 0);
    parf = ml_io_map_unmappable(board->pcie.parf, 0x3000, VM_WIMG_IO);
    dbi = ml_io_map_unmappable(board->pcie.dbi, 0x2000, VM_WIMG_IO);
    if (!parf || !dbi) { return false; }
    change_parf(0x1000, 4);
    change_parf(0x40, rd(parf, 0x40) & ~1u);
    change_parf(0x350, 0);
    change_parf(0, 0x365e);
    change_parf(0x174, rd(parf, 0x174) | (1u << 4));
    change_parf(0x358, 0x4000000);
    change_parf(0x1a8, rd(parf, 0x1a8) | (1u << 31));
    phy = ml_io_map_unmappable(board->pcie.phy, 0x2000, VM_WIMG_IO);
    if (!phy) { return false; }
    phy_started = true;
    for (unsigned i = 0; i < sizeof(wifi_pcie_phy) / sizeof(wifi_pcie_phy[0]); i++) {
        wr(phy + wifi_pcie_phy[i].offset, wifi_pcie_phy[i].value);
    }
    pause_us(1000);
    change_gcc(0x52008, 1u << 4, 1u << 4);
    if (!wait_mask(phy, 0x214, 1u << 6, 0)) { return false; }
    uint32_t id = rd(dbi, 0);
    if (id != 0x010c17cb) {
        darwin_tl("wifi-pcie: unexpected root complex id %#x\n", id);
        return false;
    }
    if ((rd(pins, 64 * 0x1000 + 4) | rd(pins, 65 * 0x1000 + 4)) & 1) {
        darwin_tl("wifi-pcie: radio already enabled; refusing bring-up\n");
        return false;
    }
    if (!darwin_wifi_pcie_radio_supply_on("smpb10", 1800) || !darwin_wifi_pcie_radio_supply_on("ldoe7", 2800) ||
        !darwin_wifi_pcie_radio_supply_on("smpe2", 1012) || !darwin_wifi_pcie_radio_supply_on("smpb11", 1012) ||
        !darwin_wifi_pcie_radio_supply_on("smpc1", 1952) || !darwin_wifi_pcie_radio_supply_on("smpb12", 1360)) { return false; }
    radio_cfg = rd(pins, 64 * 0x1000); radio_io = rd(pins, 64 * 0x1000 + 4);
    clkreq_cfg = rd(pins, 95 * 0x1000); clkreq_io = rd(pins, 95 * 0x1000 + 4);
    radio_started = true;
    wr(pins + 95 * 0x1000, (clkreq_cfg & ~0x3ffu) | 7);
    pause_us(100000);
    wr(pins + 64 * 0x1000 + 4, radio_io | 2);
    wr(pins + 64 * 0x1000, (radio_cfg & ~0x3ffu) | 0x303);
    pause_us(1000);
    if (!(rd(pins, 64 * 0x1000 + 4) & 1)) { return false; }
    change_dbi(0xa0, (rd(dbi, 0xa0) & ~0xfu) | 1, true);
    change_dbi(0x80, rd(dbi, 0x80) & ~3u, true);
    pause_us(10000);
    wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) | 2);
    pause_us(1000);
    link_started = true;
    change_parf(0x1b0, rd(parf, 0x1b0) | (1u << 8));
    bool linked = false;
    for (unsigned i = 0; i < 100; i++) {
        if ((rd(dbi, 0xf28) & (1u << 10)) && (rd(dbi, 0x80) & (1u << 29))) { linked = true; break; }
        pause_us(5000);
    }
    if (!linked) {
        darwin_tl("wifi-pcie: link timeout ELBI %#x status %#x LTSSM %#x\n",
            rd(dbi, 0xf28), rd(dbi, 0x80), rd(parf, 0x1b0));
        return false;
    }
    config = ml_io_map_unmappable(config_phys, 0x1000, VM_WIMG_IO);
    if (!config || (rd(dbi, 0x1004) & (1u << 31))) { return false; }
    change_dbi(0x18, (rd(dbi, 0x18) & 0xff000000u) | 0x010100, false);
    for (unsigned i = 0; i < 7; i++) { iatu_values[0][i] = rd(dbi, 0x1000 + 4 * i); }
    iatu_count = 1;
    wr(dbi + 0x1004, 0);
    wr(dbi + 0x1000, 4);
    wr(dbi + 0x1008, config_phys); wr(dbi + 0x100c, 0);
    wr(dbi + 0x1010, config_phys + 0xfffu); wr(dbi + 0x1014, 0x01000000); wr(dbi + 0x1018, 0);
    wr(dbi + 0x1004, 1u << 31);
    if (!wait_mask(dbi, 0x1004, 1u << 31, 1u << 31)) { return false; }
    pause_us(1000);
    uint32_t endpoint = rd(config, 0), command = rd(config, 4);
    if (endpoint != 0x110317cb || (command & 4)) {
        darwin_tl("wifi-pcie: unexpected endpoint id %#x command %#x\n", endpoint, command);
        return false;
    }
    if (rd(dbi, 0x1204) & (1u << 31)) { return false; }
    bar = ml_io_map_unmappable(bar_phys, 0x200000, VM_WIMG_IO);
    if (!bar) { return false; }
    bar0_old = rd(config, 0x10); bar1_old = rd(config, 0x14); endpoint_command_old = command & 0xffff;
    if ((bar0_old & 7) != 4) {
        darwin_tl("wifi-pcie: unexpected BAR type %#x\n", bar0_old & 15);
        return false;
    }
    bar_saved = true;
    wr(config + 0x10, bar_phys | (bar0_old & 15)); wr(config + 0x14, 0);
    change_dbi(0x20, bar_mem_window, false);
    change_dbi(4, (rd(dbi, 4) & ~4u) | 2, true);
    for (unsigned i = 0; i < 7; i++) { iatu_values[1][i] = rd(dbi, 0x1200 + 4 * i); }
    iatu_count = 2;
    wr(dbi + 0x1204, 0); wr(dbi + 0x1200, 0);
    wr(dbi + 0x1208, bar_phys); wr(dbi + 0x120c, 0); wr(dbi + 0x1210, bar_phys + 0x1fffffu);
    wr(dbi + 0x1214, bar_phys); wr(dbi + 0x1218, 0); wr(dbi + 0x1204, 1u << 31);
    if (!wait_mask(dbi, 0x1204, 1u << 31, 1u << 31)) { return false; }
    wr16(config + 4, (endpoint_command_old & ~4u) | 2);
    pause_us(1000);
    if (rd(config, 4) & 4) { return false; }
    uint32_t hw = rd(bar, 0x224), length = rd(bar, 0), bhi = rd(bar, 0x28);
    if (hw == 0 || hw == ~0u || !length || length == ~0u || !bhi || bhi > 0x1fff80 || (bhi & 3)) { return false; }
    if (rd(bar, bhi + 0x28) > 6) { return false; }
    darwin_tl("wifi-pcie: PCIe link up, QCA6490 TCSR %#x BAR mapped at %#x\n", hw, bar_phys);
    return route_endpoint() && dma_prepare(board) && firmware_bhi_load() &&
        mhi_ready() && mhi_full_firmware() && ipcr_start() && driver_start();
}
static void pcie_bringup_thread(void *param, wait_result_t wr __unused) {
    const struct darwin_board *board = param;
    bool ok = !pcie_ending && pcie_bringup(board);
    darwin_tl("wifi-pcie: bring-up %s\n", ok ? "complete" : "failed");
    pcie_bringup_runs = false;
    if (!ok || pcie_ending) {
        darwin_wifi_pcie_stop();
    }
    thread_terminate(current_thread());
}
void darwin_wifi_pcie_init(void) {
    const struct darwin_board *board = darwin_board();
    unsigned on = 0;

    if (!wifi_pcie_board_ready(board)) {
        darwin_tl("wifi-pcie: disabled: board lacks PCIe Wi-Fi layout in soc.dtsi\n");
        return;
    }
    if (!PE_parse_boot_argn("wifi", &on, sizeof(on)) || on != 1) {
        return;
    }
    uint64_t sz = 0;
    if (darwin_image_file("fw", "amss.bin", &sz, NULL) == NULL) {
        darwin_tl("wifi-pcie: wifi=1, but fw/amss.bin is missing from the small image\n");
        return;
    }
    pcie_bringup_runs = true;
    wifi_pcie_stopped = false;
    darwin_lx_net_early();
    thread_t thread;
    if (kernel_thread_start(pcie_bringup_thread, (void *)(uintptr_t)board, &thread) != KERN_SUCCESS) {
        pcie_bringup_runs = false;
        darwin_tl("wifi-pcie: failed to start bring-up thread\n");
        return;
    }
    thread_set_thread_name(thread, "wifi-pcie");
    thread_deallocate(thread);
    darwin_tl("wifi-pcie: QCA6490 PCIe Wi-Fi bringing up beside system start\n");
}
