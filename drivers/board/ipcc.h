/*
 * The block through which the SoC's processors ring each other (Linux: drivers/mailbox/qcom-ipcc.c), by its interrupt:
 * whoever talks to one of them is told when it rings, instead of polling a thousand times a second. One shared GIC SPI
 * serves all clients, so the line and IPCC_RECEIVED dispatch live here. The registers are in board/ipc.h.
 *
 * Active when the SoC file declares ipc { ipcc-interrupt } and boot-arg ipcc_irq=1 is set; otherwise darwin_ipcc_listen()
 * returns ENXIO and each driver polls IPCC_RECEIVED itself.
 */
#ifndef DARWIN_IPCC_H
#define DARWIN_IPCC_H

#include <stdbool.h>
#include <stdint.h>

/*
 * RANG is invoked from the IPCC interrupt handler for each doorbell raised by CLIENT, with its signal number.
 * The ring has already been cleared in IPCC_CLEAR; RANG should only bump counters and wake a thread.
 * Returns 0 on success, ENXIO if ipcc_irq is disabled or no interrupt is configured, EBUSY if CLIENT already has
 * a listener, ENOSPC if all listener slots are full, or EIO if MMIO mapping or SPI attach failed.
 */
extern int darwin_ipcc_listen(uint32_t client, void (*rang)(uint32_t signal));
/* Stop receiving callbacks for CLIENT; returns only after any in-flight handler exits. Detaches the SPI on the last client. */
extern void darwin_ipcc_unlisten(uint32_t client);

#endif /* DARWIN_IPCC_H */
