/*
 * Shared Qualcomm IPCC doorbell interrupt dispatcher (board/ipcc.h).
 *
 * IPCC keeps a single pending mark per (client, signal) pair, not a counter: once a signal is enabled via IPCC_ENABLE,
 * any ring asserts the shared level-high GIC SPI until IPCC_RECEIVED is drained and each word is written to IPCC_CLEAR.
 * Because marks coalesce, listeners must drain their entire SMEM/GLINK queue whenever woken.
 *
 * Boot-arg:
 *   ipcc_irq=1   attach the shared IPCC GIC SPI (ipc { ipcc-interrupt } + 32) instead of polling IPCC_RECEIVED
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "board.h"
#include "ipc.h"
#include "ipcc.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

#define DARWIN_MMIO_EXACT
#include "mmio.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);

#define CLIENTS                 8               /* maximum simultaneous remoteproc clients */
#define RINGS_AT_ONCE           32              /* cap per-IRQ drain iterations; level line re-fires if more remain */
#define SPI_FIRST               32u             /* GIC INTID offset for SPI 0 */

static LCK_GRP_DECLARE(ipcc_lock_group, "darwin-ipcc");
static LCK_MTX_DECLARE(ipcc_lock, &ipcc_lock_group);
static struct {
	uint32_t client;
	void (*volatile rang)(uint32_t signal); /* NULL: unused slot; loaded atomically from IRQ context */
} listeners[CLIENTS];
static volatile uint32_t handlers;              /* active IRQ invocations (drained on unlisten) */
static vm_offset_t ipcc_at;
static bool taken;
static uint32_t strangers;                      /* doorbells cleared for clients without a registered listener */

static uint32_t
ipcc_intid(void)
{
	return darwin_board()->ipc.ipcc_interrupt + SPI_FIRST;
}

static void
ipcc_interrupt(__unused void *context, __unused uint32_t intid)
{
	__atomic_add_fetch(&handlers, 1, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < RINGS_AT_ONCE; i++) {
		const uint32_t who = rd(ipcc_at + IPCC_RECEIVED);
		void (*rang)(uint32_t signal) = NULL;

		if (who == IPCC_NOBODY) {
			break;
		}
		/* Clear before dispatching so any doorbell arriving concurrently leaves a fresh mark. */
		wr(ipcc_at + IPCC_CLEAR, who);
		for (unsigned c = 0; c < CLIENTS && rang == NULL; c++) {
			if (listeners[c].client == who >> 16) {
				rang = __atomic_load_n(&listeners[c].rang, __ATOMIC_SEQ_CST);
			}
		}
		if (rang != NULL) {
			rang(who & 0xffff);
		} else {
			/* Always clear unregistered marks so the level-high SPI deasserts cleanly. */
			strangers++;
		}
	}
	__atomic_sub_fetch(&handlers, 1, __ATOMIC_SEQ_CST);
}

int
darwin_ipcc_listen(uint32_t client, void (*rang)(uint32_t signal))
{
	uint32_t enabled = 0;
	int slot = -1, error = 0;

	PE_parse_boot_argn("ipcc_irq", &enabled, sizeof(enabled));
	if (darwin_board()->ipc.ipcc == 0 || darwin_board()->ipc.ipcc_interrupt == 0 || enabled == 0) {
		return ENXIO;
	}
	lck_mtx_lock(&ipcc_lock);
	for (int c = 0; c < CLIENTS && error == 0; c++) {
		if (listeners[c].rang == NULL) {
			slot = slot < 0 ? c : slot;
		} else if (listeners[c].client == client) {
			error = EBUSY;
		}
	}
	if (error == 0 && slot < 0) {
		error = ENOSPC;
	}
	if (error == 0 && ipcc_at == 0 && (ipcc_at = ml_io_map(darwin_board()->ipc.ipcc, 0x1000)) == 0) {
		error = EIO;
	}
	if (error == 0) {
		listeners[slot].client = client;
		__atomic_store_n(&listeners[slot].rang, rang, __ATOMIC_SEQ_CST);
		if (!taken) {
			taken = gic_v3_spi_attach(ipcc_intid(), false, ipcc_interrupt, NULL) == KERN_SUCCESS;
			if (taken) {
				darwin_say("ipcc: the processors' rings come by interrupt %u (ipcc_irq=1)\n", ipcc_intid());
			} else {
				listeners[slot].rang = NULL;
				darwin_say("ipcc: THE INTERRUPT %u CANNOT BE TAKEN: the rings are looked for\n", ipcc_intid());
				error = EIO;
			}
		}
	}
	lck_mtx_unlock(&ipcc_lock);
	return error;
}

void
darwin_ipcc_unlisten(uint32_t client)
{
	bool any = false;

	lck_mtx_lock(&ipcc_lock);
	for (unsigned c = 0; c < CLIENTS; c++) {
		if (listeners[c].rang != NULL && listeners[c].client == client) {
			__atomic_store_n(&listeners[c].rang, NULL, __ATOMIC_SEQ_CST);
		}
		any = any || listeners[c].rang != NULL;
	}
	if (taken && !any) {
		darwin_say("ipcc: interrupt %u given back: it came %llu times; %u rings of processors nobody listens for\n",
		    ipcc_intid(), (unsigned long long)gic_v3_spi_count(ipcc_intid()), strangers);
		gic_v3_spi_detach(ipcc_intid());
		taken = false;
	}
	while (__atomic_load_n(&handlers, __ATOMIC_SEQ_CST) != 0) {
		sleep_us(10);
	}
	lck_mtx_unlock(&ipcc_lock);
}
