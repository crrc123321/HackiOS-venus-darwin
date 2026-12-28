/*
 * Qualcomm Bluetooth on a QUP GENI UART: power, the UART, H4 identification and, a level further, the controller
 * handed to Darwin (board/bt_host.c: bluetoothd's service, nodes, Skywalk channel and kernel control), H4
 * packets either way through the UART. Before it is handed over it is given the firmware bluetooth { } names, the
 * phone's own patch and configuration (board/bt_qca.h); without them it runs what its ROM has.
 * Wiring and resource names come from bluetooth { } and the SoC file. Register layouts and HCI
 * framing: Linux drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c,
 * drivers/pinctrl/qcom/pinctrl-spmi-gpio.c and drivers/bluetooth/btqca.{c,h}.
 * Inspect before powering; refuse a non-UART SE, a busy engine, or an unsupported PMIC arbiter.
 */
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/board/bt.h>
#include <sys/board/input.h>
#include <sys/errno.h>

#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"
#include "log.h"
#include "cmd_db.h"
#include "spmi.h"
#include "bt_hci.h"
#include "bt_qca.h"
#include "qcom_cc.h"

static vm_offset_t se, gcc, tlmm, wrapper, db, rsc_base, enable_read, enable_write;
static bool returning, enable_changed, uart_changed, pins_changed, rcg_changed;
static uint32_t rail[8], rf_clock, saved_rcg[5], saved_pins[5], chip_soc_id;
static uint16_t chip_rom_ver;
static struct darwin_cc gcc_cc = { .name = "gcc" };
static struct darwin_cc_journal gcc_votes;      /* the votes clocks_on() added: dropped at cleanup */
static unsigned rails_added;
static bool rf_added;
#define W (&darwin_board()->bluetooth)
#define DARWIN_TLMM tlmm
#include "tlmm.h"

/* RPMh's shared polling helper must spin, never sleep, when the other cores have been stopped. */
static void
bt_wait_us(uint32_t us)
{
	if (returning) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us bt_wait_us
#include "rpmh.h"
#undef sleep_us

#define SE(r) (se + (r))
#define RCG(r) (gcc + W->clock_source + (r))
#define VOTE (gcc + W->vote_register)
#define START (1u << 27)
#define M_DONE 1u
#define M_ERRORS 0x3300002eu  /* command failure, overrun, illegal command, command abort */
#define M_CANCELLED (1u << 4)
#define M_ABORTED (1u << 5)
#define S_ERRORS 0x3300002eu

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	const char *problem;

	if (!returning) {
		darwin_rpmh_lock();
	}
	problem = darwin_rpmh_send_rsc(rsc_base, darwin_board()->rpmh.tcs_offset, address, data, count);
	if (!returning) {
		darwin_rpmh_unlock();
	}
	if (problem) {
		darwin_say("bt-uart: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
pmic_write(uint8_t reg, uint8_t value)
{
	const char *problem;

	if (!returning) {
		darwin_spmi_lock();
	}
	problem = darwin_spmi_write(enable_write, reg, value);
	if (!returning) {
		darwin_spmi_unlock();
	}
	if (problem) {
		darwin_say("bt-uart: enable GPIO write %#x: %s\n", reg, problem);
	}
	return problem == NULL;
}

/* Every resource is resolved and type-checked before the first regulator vote. */
static bool
resources(void)
{
	const struct cmd_db_header *header = (const struct cmd_db_header *)db;

	if (!darwin_cmd_db_valid(header)) {
		darwin_say("bt-uart: invalid command database\n");
		return false;
	}
	for (unsigned i = 0; i <= W->supply_count; i++) {
		const char *name = i == W->supply_count ? W->rf_clock : W->supplies[i];
		if (!name || !name[0]) {
			continue;
		}
		uint32_t address = darwin_cmd_db_address(header, darwin_board()->rpmh.cmd_db_size, name);

		darwin_say("bt-uart: resource %s at %#x\n", name, address);
		if (!address || ((address >> 16) & 15) != 4) {
			darwin_say("bt-uart: resource is not VRM; stopping\n");
			return false;
		}
		if (i == W->supply_count) {
			rf_clock = address;
		} else {
			rail[i] = address;
		}
	}
	return true;
}

static bool
bt_clock_ready(unsigned idx, uint32_t status)
{
	return !(status & (1u << 31)) || (idx < 2 && (status & (1u << 1)));
}

/* The engine's three clocks running (the halt registers bluetooth { } names: bit 31 is set while a clock is off) */
static bool
engine_clocked(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (!bt_clock_ready(i, rd(gcc + W->clocks[i]))) {
			return false;
		}
	}
	return true;
}

static bool engine_looked_at;

/* The engine's own registers, read only while it is clocked (a read of a block whose clock is off can hang the bus):
 * a UART's, at rest */
static bool
engine_ready(void)
{
	uint32_t revision = rd(SE(0x68));

	engine_looked_at = true;
	darwin_say("bt-uart: GENI_FW_REVISION_RO %#x (protocol %u), QUP HW version %#x\n",
	    revision, (revision >> 8) & 0xff, rd(wrapper + 4));
	if (((revision >> 8) & 0xff) != 2) {
		darwin_say("bt-uart: SE protocol is not UART (2); stopping\n");
		return false;
	}
	if ((rd(SE(0x40)) & 0x1001) || (rd(SE(0x64)) & 1) || (rd(SE(0x800)) & 0xfffffff)) {
		darwin_say("bt-uart: SE busy, TX FIFO not empty or FIFO interface disabled; stopping\n");
		return false;
	}
	return true;
}

static bool
inspect(void)
{
	struct darwin_spmi arb = { 0 };         /* (all of it set by darwin_spmi_map; a compiler that cannot see so is told) */
	bool mapped = darwin_spmi_map(&arb);
	static const uint8_t regs[] = { 0x05, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };

	darwin_say("bt-uart: GCC votes %#x, halt %#x %#x %#x; RCG cmd %#x cfg %#x\n", rd(VOTE),
	    rd(gcc + W->clocks[0]), rd(gcc + W->clocks[1]), rd(gcc + W->clocks[2]), rd(RCG(0)), rd(RCG(4)));
	for (unsigned i = 0; i < 5; i++) {
		unsigned pin = i == 4 ? W->sw_ctrl : W->uart_pins[i];

		saved_pins[i] = rd(GPIO_CFG(pin));
		darwin_say("bt-uart: gpio%u cfg %#x level %u\n", pin, saved_pins[i], gpio_get(pin));
	}
	if (!engine_clocked()) {
		darwin_say("bt-uart: the serial engine's clocks are off: its registers are read once they are on, not before\n");
	} else if (!engine_ready()) {
		return false;
	}
	if (W->enable_ppid != 0) {
		if (!mapped) {
			darwin_say("bt-uart: unsupported SPMI arbiter version %#x; stopping\n", arb.version);
			return false;
		}
		for (unsigned n = 0; n < arb.channels; n++) {
			if (SPMI_ID_OF(darwin_spmi_channel_map(&arb, n)) == W->enable_ppid &&
			    darwin_spmi_channel_owner(&arb, n) == arb.system) {
				enable_read = darwin_spmi_observer(&arb, n);
				enable_write = darwin_spmi_map_write(&arb, n);
				break;
			}
		}
		if (!enable_read || !enable_write) {
			darwin_say("bt-uart: no owned enable GPIO channel for PPID %#x\n", W->enable_ppid);
			return false;
		}
		for (unsigned i = 0; i < sizeof(regs); i++) {
			uint8_t value = 0;
			const char *problem;

			darwin_spmi_lock();
			problem = darwin_spmi_read(enable_read, regs[i], &value, 1);
			darwin_spmi_unlock();
			if (problem) {
				darwin_say("bt-uart: enable GPIO read: %s\n", problem);
				return false;
			}
			darwin_say("bt-uart: enable GPIO reg %#x = %#x\n", regs[i], value);
			/* Linux pinctrl-spmi-gpio: LV/MV GPIO subtypes 0x10..0x13. */
			if (i == 0 && (value < 0x10 || value > 0x13)) {
				darwin_say("bt-uart: enable GPIO is not LV/MV; stopping\n");
				return false;
			}
		}
	} else {
		darwin_say("bt-uart: using TLMM enable GPIO %u (cfg=%#x)\n", W->enable_gpio, rd(GPIO_CFG(W->enable_gpio)));
	}
	return resources();
}

static bool
power_on(void)
{
	for (unsigned i = 0; i < W->supply_count; i++) {
		uint32_t address[] = { rail[i], rail[i] + 4, rail[i] + 8 };
		uint32_t value[] = { W->supply_mv[i], 1, 7 };

		darwin_say("bt-uart: supply %s %u mV on\n", W->supplies[i], W->supply_mv[i]);
		/* Remember even an unacknowledged request: it may have reached the resource. */
		rails_added = i + 1;
		if (!rpmh_write(address, value, (W->supplies[i][0] == 'L' || W->supplies[i][0] == 'l') ? 3 : 2)) {
			return false;
		}
	}
	if (rf_clock != 0) {
		uint32_t address = rf_clock + 4, value = 1;

		rf_added = true;
		darwin_say("bt-uart: RF clock %s on\n", W->rf_clock);
		if (!rpmh_write(&address, &value, 1)) {
			return false;
		}
	}
	/* Controller power/reset timing from the vendor Bluetooth power sequence. */
	sleep_ms(5);
	enable_changed = true;
	darwin_say("bt-uart: BT_EN low for 10 ms\n");
	if (W->enable_ppid != 0) {
		if (!pmic_write(0x44, 0) || !pmic_write(0x40, 1) || !pmic_write(0x46, 0x80)) {
			return false;
		}
		sleep_ms(10);
		if (!pmic_write(0x44, 0x80)) {
			return false;
		}
	} else {
		gpio_configure(W->enable_gpio, 0, PULL_NONE, 2, true);
		gpio_set(W->enable_gpio, false);
		sleep_ms(10);
		gpio_set(W->enable_gpio, true);
	}
	darwin_say("bt-uart: BT_EN high\n");
	pins_changed = true;
	gpio_configure(W->sw_ctrl, 0, PULL_NONE, 2, false);
	for (unsigned i = 0; i < 200 && !gpio_get(W->sw_ctrl); i++) {
		sleep_ms(1);
	}
	darwin_say("bt-uart: sw-ctrl %s after wait (200 ms maximum)\n", gpio_get(W->sw_ctrl) ? "high" : "low");
	sleep_ms(100);
	return true;
}

static bool
wait_clear(vm_offset_t address, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		if (!(rd(address) & mask)) {
			return true;
		}
		bt_wait_us(10);
	}
	return false;
}

static bool
clocks_on(void)
{
	uint32_t mask = 0;

	for (unsigned i = 0; i < 5; i++) {
		mask |= 1u << W->votes[i];
	}
	gcc_cc.base = gcc;
	(void)darwin_cc_votes_on(&gcc_votes, &gcc_cc, W->vote_register, mask, "qup");
	for (unsigned i = 0; i < 3; i++) {
		unsigned t;
		for (t = 0; t < 1000 && !bt_clock_ready(i, rd(gcc + W->clocks[i])); t++) {
			sleep_us(10);
		}
		if (t == 1000) {
			darwin_say("bt-uart: GCC clock %u stays off (%#x)\n", i, rd(gcc + W->clocks[i]));
			return false;
		}
	}
	if (!wait_clear(RCG(0), 1, 500)) {
		darwin_say("bt-uart: RCG already busy\n");
		return false;
	}
	for (unsigned i = 0; i < 5; i++) {
		saved_rcg[i] = rd(RCG(4 * i));
	}
	rcg_changed = true;
	/* 300 MHz * 384/15625 = 7,372,800 Hz, HID=1 (undivided), dual-edge MND. */
	wr(RCG(8), 384);
	wr(RCG(12), (~(15625u - 384)) & 0xffff);
	wr(RCG(16), (~15625u) & 0xffff);
	wr(RCG(4), 1 | (6 << 8) | (2 << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		darwin_say("bt-uart: RCG update timed out\n");
		return false;
	}
	darwin_say("bt-uart: GCC clocks on, SE source 7372800 Hz\n");
	return true;
}

static bool
uart_init(unsigned sampling, bool flow)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;
	unsigned div = 7372800 / (115200 * sampling);

	if (depth < 4 || ((rd(SE(0xe24)) >> 24) & 0x3f) != 32) {
		darwin_say("bt-uart: unsupported TX FIFO geometry %#x\n", rd(SE(0xe24)));
		return false;
	}
	uint32_t rx_depth = (rd(SE(0xe28)) >> 16) & 0x3f;

	if (rx_depth < 4) {
		darwin_say("bt-uart: unsupported RX FIFO geometry\n");
		return false;
	}
	for (unsigned i = 0; i < 4; i++) {
		gpio_configure(W->uart_pins[i], W->uart_function, PULL_NONE, 2, false);
	}
	uart_changed = true;
	wr(SE(0xe18), 0);                 /* GSI events off, FIFO mode */
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x648), 0xffffffff);
	wr(SE(0xc44), 0xffffffff);
	wr(SE(0xd44), 0xffffffff);
	wr(SE(0x20), 1);
	wr(SE(0x28), rd(SE(0x28)) | 0x7f);
	wr(SE(0xe30), rd(SE(0xe30)) | 0xf);
	wr(SE(0x24), 0x7f);
	wr(SE(0x258), rd(SE(0x258)) & ~1u);
	wr(SE(0x810), rx_depth - 3);
	wr(SE(0x814), rx_depth - 2);
	wr(SE(0x80c), 0);                 /* TX watermark */
	wr(SE(0xe1c), 0xf);
	wr(SE(0x614), 0x7fc0007f);
	wr(SE(0x644), 0x7fc0007f);
	wr(SE(0x22c), 0);
	wr(SE(0x25c), flow ? 0 : 2);      /* UART_CTS_MASK clear: hardware flow control; set: CTS ignored */
	wr(SE(0x268), 8);
	wr(SE(0x26c), 0);
	wr(SE(0x280), 0);
	wr(SE(0x28c), 8);
	wr(SE(0x294), 160);
	wr(SE(0x2a4), 0);
	wr(SE(0x2a8), 0);
	wr(SE(0x2ac), 0);
	/* Linux packing (msb_to_lsb=false): start bits 0,8,16,24; direction=0 (LSB first), length=7, stop on entry 3. */
	wr(SE(0x260), 0x0004380e);
	wr(SE(0x264), 0x000c3e0e);
	wr(SE(0x284), 0x0004380e);
	wr(SE(0x288), 0x000c3e0e);
	wr(SE(0x254), 0);
	wr(SE(0x7c), 0);
	wr(SE(0x48), (div << 4) | 1);
	wr(SE(0x4c), (div << 4) | 1);
	wr(SE(0x630), START);             /* UART_START_READ, once for both commands */
	darwin_say("bt-uart: UART 115200 8N1, %s, sampling %u divider %u, RX started\n", flow ? "CTS/RTS" : "no flow control",
	    sampling, div);
	return true;
}

/*
 * A transmit that went wrong part way (the FIFO stayed full, an error, no done): the engine's command cancelled, or
 * aborted when it will not cancel, and its interrupts taken, so that the next command starts on an engine at rest --
 * not on one still busy with this one, whose words would go out as the rest of it. false.
 */
static bool
transmit_failed(void)
{
	wr(SE(0x604), 1u << 2);                 /* M_GENI_CMD_CTRL: cancel */
	for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_CANCELLED); i++) {
		sleep_us(10);
	}
	if (!(rd(SE(0x610)) & M_CANCELLED)) {
		wr(SE(0x604), 1u << 1);         /* abort */
		for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_ABORTED); i++) {
			sleep_us(10);
		}
	}
	wr(SE(0x618), 0xffffffff);
	return false;
}

static void uart_state(const char *when);

/*
 * Software RX ring buffer drained during TX waits as well as receive_byte(): carry() runs send and receive
 * sequentially on one thread, so without draining RX while waiting on CTS/TX FIFO, the 124-byte hardware RX FIFO
 * fills (asserting RFR high), WCN6750 backs off with CTS high, and both sides deadlock until transmit() fails.
 */
#define RX_BUF_SIZE 8192u
static uint8_t rx_buf[RX_BUF_SIZE];
static unsigned rx_head, rx_tail;

static inline unsigned
rx_buf_count(void)
{
	return (rx_head - rx_tail) & (RX_BUF_SIZE - 1u);
}

static inline void
rx_buf_clear(void)
{
	rx_head = 0;
	rx_tail = 0;
}

static bool
uart_drain_rx(void)
{
	static unsigned said;
	uint32_t irq = rd(SE(0x640));

	if (irq) {
		wr(SE(0x648), irq);
		if (irq & S_ERRORS) {
			darwin_say("bt-uart: RX error %#x\n", irq);
			return false;
		}
	}
	while ((RX_BUF_SIZE - 1u - rx_buf_count()) >= 4) {
		uint32_t status = rd(SE(0x804)), words = status & 0x1ffffff;
		unsigned nbytes = 4;
		uint32_t word;

		if (!words) {
			break;
		}
		if (words == 1 && (status & (1u << 31))) {
			unsigned valid = (status >> 28) & 7;

			if (valid > 4) {
				/* (taken out all the same: left in the FIFO, it would stop every read after it) */
				(void)rd(SE(0x780));
				if (said++ < 4) {
					darwin_say("bt-uart: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n",
					    valid);
				}
				continue;
			}
			nbytes = valid ? valid : 4;
		}
		word = rd(SE(0x780));
		for (unsigned j = 0; j < nbytes; j++) {
			rx_buf[rx_head] = (uint8_t)word;
			rx_head = (rx_head + 1u) & (RX_BUF_SIZE - 1u);
			word >>= 8;
		}
	}
	return true;
}

static void
uart_wake_cts(void)
{
	static unsigned woke_logs;

	if (!uart_changed || rd(SE(0x25c)) != 0 || gpio_get(W->uart_pins[0]) == 0) {
		return;
	}
	/* Controller deasserted CTS (IBS sleep); temporarily mask CTS and send 1-byte IBS_WAKE_IND (0xfd). */
	wr(SE(0x25c), 2);
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), 1);
	wr(SE(0x600), START);
	wr(SE(0x700), 0xfd);
	for (unsigned i = 0; i < 500; i++) {
		uint32_t status = rd(SE(0x610));

		if (status & (M_DONE | M_ERRORS)) {
			wr(SE(0x618), status);
			break;
		}
		(void)uart_drain_rx();
		sleep_us(10);
	}
	wr(SE(0x25c), 0);
	for (unsigned i = 0; i < 1000 && gpio_get(W->uart_pins[0]) != 0; i++) {
		(void)uart_drain_rx();
		sleep_us(100);
	}
	if (woke_logs++ < 5) {
		darwin_say("bt-uart: CTS high before TX, sent IBS WAKE_IND -> CTS %u\n", gpio_get(W->uart_pins[0]));
	}
}

static bool
transmit(const uint8_t *bytes, unsigned length)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;  /* (at least four words: uart_init() refused fewer) */

	if (length > 0 && bytes[0] != 0xfd && gpio_get(W->uart_pins[0]) != 0) {
		uart_wake_cts();
	}

	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), length);
	wr(SE(0x600), START);
	/* A word at a time, each once the FIFO has room for it: a packet of Darwin's is longer than the FIFO. */
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (unsigned tries = 0; (rd(SE(0x800)) & 0xfffffff) >= depth; tries++) {
			if (tries >= 20000) {
				darwin_say("bt-uart: TX FIFO stays full\n");
				uart_state("tx fail");
				return transmit_failed();
			}
			(void)uart_drain_rx();
			sleep_us(100);
		}
		wr(SE(0x700), word);
	}
	/* Allow up to 2 s for large firmware segments (QCA6490 CTS flow control), 200 ms for short control/probe packets. */
	uint64_t deadline = now_us() + (length > 16 ? 2000000ULL : 200000ULL);
	for (;;) {
		uint64_t before = now_us();
		uint32_t status = rd(SE(0x610));

		if (status & M_ERRORS) {
			darwin_say("bt-uart: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_DONE) {
			wr(SE(0x618), status);
			return true;
		}
		if (before >= deadline) {
			break;
		}
		(void)uart_drain_rx();
		sleep_us(100);
	}
	darwin_say("bt-uart: TX timed out\n");
	uart_state("tx fail");
	return transmit_failed();
}

static volatile bool bt_rx_kicked;
static uint64_t bt_active_until;
extern bool darwin_display_is_on(void) __attribute__((weak));

static void
controller_kick(void)
{
	__atomic_store_n(&bt_rx_kicked, true, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&bt_rx_kicked);
}

/*
 * A byte from the controller: one the software RX ring buffer still holds whatever the time, else one that comes
 * before DEADLINE. When FIRST_BYTE is true (idle between HCI frames), back off adaptively instead of spinning
 * at 10 kHz and abort immediately if TX kicks us.
 */
static bool
receive_byte_mode(uint8_t *byte, uint64_t deadline, bool first_byte)
{
	uint32_t idle_wait_us = 200;

	for (unsigned tries = 0; tries < 1000000; tries++) {
		if (rx_head != rx_tail) {
			*byte = rx_buf[rx_tail];
			rx_tail = (rx_tail + 1u) & (RX_BUF_SIZE - 1u);
			bt_active_until = now_us() + 100000ull;
			return true;
		}
		/* Upstream a1458884: sample the clock before the hardware look so preemption never drops a just-arrived byte. */
		uint64_t now = now_us();
		bool late = now >= deadline;
		if (!uart_drain_rx()) {
			return false;
		}
		if (rx_head != rx_tail) {
			*byte = rx_buf[rx_tail];
			rx_tail = (rx_tail + 1u) & (RX_BUF_SIZE - 1u);
			bt_active_until = now_us() + 100000ull;
			return true;
		}
		if (first_byte && __atomic_exchange_n(&bt_rx_kicked, false, __ATOMIC_ACQ_REL)) {
			return false;
		}
		if (late) {
			return false;
		}
		if (!first_byte) {
			sleep_us(100);
			continue;
		}
		uint32_t max_us = (darwin_display_is_on != NULL && !darwin_display_is_on()) ? 50000u : 15000u;
		uint32_t wait_us = now < bt_active_until ? 500u : idle_wait_us;
		if (wait_us > max_us) {
			wait_us = max_us;
		}
		if (deadline - now < wait_us) {
			wait_us = (uint32_t)(deadline - now);
		}
		if (wait_us < 100u) {
			wait_us = 100u;
		}
		assert_wait_timeout((event_t)&bt_rx_kicked, THREAD_UNINT, wait_us, NSEC_PER_USEC);
		if (__atomic_load_n(&bt_rx_kicked, __ATOMIC_ACQUIRE) || returning) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
		if (now >= bt_active_until && idle_wait_us < max_us) {
			idle_wait_us = idle_wait_us * 2u;
			if (idle_wait_us > max_us) {
				idle_wait_us = max_us;
			}
		}
	}
	return false;
}

static bool
receive_byte(uint8_t *byte, uint64_t deadline)
{
	return receive_byte_mode(byte, deadline, false);
}

/* What the engine and its lines say, for a log read afterwards. */
static void
uart_state(const char *when)
{
	darwin_say("bt-uart: %s: M_IRQ %#x S_IRQ %#x TX FIFO %#x RX FIFO %#x status %#x; RCG cfg %#x m %#x n %#x d %#x; "
	    "lines CTS %u RFR %u TX %u RX %u\n", when, rd(SE(0x610)), rd(SE(0x640)), rd(SE(0x800)), rd(SE(0x804)),
	    rd(SE(0x40)), rd(RCG(4)), rd(RCG(8)), rd(RCG(12)), rd(RCG(16)), gpio_get(W->uart_pins[0]),
	    gpio_get(W->uart_pins[1]), gpio_get(W->uart_pins[2]), gpio_get(W->uart_pins[3]));
}

/* Stop the read command and empty the receive FIFO, so the next configuration starts clean. */
static void
uart_stop_rx(void)
{
	wr(SE(0x634), 1u << 2);         /* S_CMD_CTRL: cancel */
	bt_wait_us(2000);
	for (unsigned i = 0; i < 64 && (rd(SE(0x804)) & 0x1ffffff); i++) {
		(void)rd(SE(0x780));
	}
	wr(SE(0x648), 0xffffffff);
	rx_buf_clear();
}

/* Switch SE UART clock and divider to 3,200,000 bps (51.2 MHz RCG via M=64, N=375). */
static bool
uart_set_baud_3m2(unsigned sampling)
{
	uart_stop_rx();
	if (!wait_clear(RCG(0), 1, 500)) {
		darwin_say("bt-uart: RCG busy at baud switch\n");
		return false;
	}
	wr(RCG(8), 64);
	wr(RCG(12), (~(375u - 64u)) & 0xffff);
	wr(RCG(16), (~375u) & 0xffff);
	wr(RCG(4), 1 | (6 << 8) | (2 << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		darwin_say("bt-uart: RCG update timed out at baud switch\n");
		return false;
	}
	unsigned div = 51200000u / (3200000u * sampling);
	wr(SE(0x7c), 0);
	wr(SE(0x48), (div << 4) | 1);
	wr(SE(0x4c), (div << 4) | 1);
	wr(SE(0x630), START);
	rx_buf_clear();
	return true;
}

static bool receive_byte(uint8_t *byte, uint64_t deadline);

/* The engine's own loopback (TX to RX, RFR to CTS): whether sending and receiving work at all. */
static void
uart_loopback(void)
{
	static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
	uint8_t back[sizeof(probe)];
	uint64_t deadline;
	unsigned got = 0;

	wr(SE(0x22c), 3);
	bt_wait_us(1000);
	if (transmit(probe, sizeof(probe))) {
		deadline = now_us() + 100000;
		while (got < sizeof(probe) && receive_byte(&back[got], deadline)) {
			got++;
		}
	}
	wr(SE(0x22c), 0);
	/* (said, and nothing more: the controller may answer whatever the engine's own loop gave back) */
	darwin_say("bt-uart: loopback: %u of %u bytes back%s\n", got, (unsigned)sizeof(probe),
	    got == sizeof(probe) && !memcmp(back, probe, sizeof(probe)) ? ", the same" : "");
	uart_stop_rx();
	wr(SE(0x630), START);
}

static uint32_t
little32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
version_event(const uint8_t *event, unsigned length)
{
	unsigned offset;

	/* btqca EDL response: command response 0, patch/app version response 0x19/2. */
	if (length >= 5 && event[1] == 0xff && event[3] == 0 && (event[4] == 2 || event[4] == 0x19)) {
		offset = 5;
	} else if (length >= 7 && event[1] == 0x0e && event[4] == 0 && event[5] == 0xfc && event[6] == 0) {
		/* Modern command-complete response: older chips place qca_btsoc_version at +7, while QCA6490+ adds subcmd+len. */
		offset = (length >= 21 && event[7] == 0x19 && event[8] == 0x0c) ? 9 : 7;
	} else {
		return false;
	}
	if (length < offset + 12) {
		darwin_say("bt-uart: version response too short (%u bytes)\n", length);
		return false;
	}
	const uint8_t *p = event + offset;

	chip_rom_ver = (uint16_t)(p[6] | (p[7] << 8));
	chip_soc_id = little32(p + 8);
	darwin_say("bt-uart: product id %#x, patch version %#x, ROM version %#x, SoC id %#x\n",
	    little32(p), p[4] | p[5] << 8, chip_rom_ver, chip_soc_id);
	return true;
}

/* Drain one stray H4 ACL packet (e.g. QCA diagnostic 0x2edc) after reading its 0x02 type byte. */
static bool
drain_acl_packet(uint64_t deadline)
{
	uint8_t hdr[4], dummy;
	unsigned handle, len;

	for (unsigned i = 0; i < 4; i++) {
		if (!receive_byte(&hdr[i], deadline)) {
			return false;
		}
	}
	handle = (unsigned)hdr[0] | ((unsigned)hdr[1] << 8);
	len = (unsigned)hdr[2] | ((unsigned)hdr[3] << 8);
	if (len > 1024) {
		darwin_say("bt-uart: unexpected H4 packet type 0x2 (handle %#x len %u)\n", handle, len);
		return false;
	}
	for (unsigned i = 0; i < len; i++) {
		if (!receive_byte(&dummy, deadline)) {
			return false;
		}
	}
	darwin_say("bt-uart: skipped %u-byte H4 ACL packet (handle %#x) during reset\n", len, handle);
	return true;
}

/* One H4 event from the controller by DEADLINE, into EVENT (258 bytes), logged when SAID: its length; 0 when none
 * came in time; -1 when what came is not an event (or -2 after skipping a stray ACL packet when skip_acl is true). */
static int
receive_event(uint8_t *event, uint64_t deadline, bool said, bool skip_acl)
{
	unsigned length = 3;

	for (unsigned i = 0; i < length; i++) {
		if (!receive_byte(&event[i], deadline)) {
			return 0;
		}
		if (i == 0 && event[0] != 4) {
			if (event[0] == 2 && skip_acl && drain_acl_packet(deadline)) {
				return -2;
			}
			darwin_say("bt-uart: unexpected H4 packet type %#x\n", event[0]);
			return -1;
		}
		if (i == 2) {
			length += event[2];
		}
	}
	/* Log bounded chunks so neither log's line buffer can truncate an event. */
	for (unsigned i = 0; said && i < length; i += 16) {
		char line[16 * 3 + 1];
		unsigned at = 0;

		for (unsigned j = i; j < length && j < i + 16; j++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", event[j]);
		}
		darwin_say("bt-uart: H4 event +%u: %s\n", i, line);
	}
	return (int)length;
}

static bool
wait_event(bool version, bool skip_acl)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 500000;
	static const uint8_t reset[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };

	/* A peer flooding unrelated events cannot extend the deadline or the event budget. */
	for (unsigned n = 0; n < 32; n++) {
		int length = receive_event(event, deadline, true, skip_acl);

		if (length == -2) {
			continue;
		}
		if (length < 0) {
			return false;
		}
		if (length == 0) {
			break;
		}
		if (version ? version_event(event, (unsigned)length) : ((unsigned)length == sizeof(reset) && !memcmp(event, reset, sizeof(reset)))) {
			return true;
		}
	}
	darwin_say("bt-uart: %s response timed out (500 ms/event budget)\n", version ? "getver" : "reset");
	return false;
}

/* ---- the firmware: the patch to the controller's ROM and its configuration (board/bt_qca.h) ------------------- */

extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);     /* board/image.c */

/* The controller's answer to segment NUMBER: true when it took it. Other events before it are passed over (at most
 * 16, within 2 s: a segment of the patch is written into the controller's RAM before it answers). */
static bool
wait_segment(uint32_t number)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 2000000;

	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, false, false), answer;

		if (length <= 0) {
			break;
		}
		if ((answer = bt_qca_segment_answer(event, (unsigned)length)) != 0) {
			if (answer < 0) {
				darwin_say("bt-uart: segment %u refused (status %#x)\n", number, event[1] == 0xff ? event[5] : event[6]);
			}
			return answer > 0;
		}
	}
	darwin_say("bt-uart: segment %u: no answer within 2 s\n", number);
	return false;
}

/* Read the board's DT Bluetooth address (MSB-first) from /chosen/mac-address-bluetooth0. */
static bool
dt_bt_address(uint8_t address[6])
{
	DTEntry chosen;
	const void *value;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) != kSuccess ||
	    size < 6 || value == NULL) {
		return false;
	}
	memcpy(address, value, 6);
	return (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0;
}

/* Set BD_ADDR (tag 2), keep 115200 baud (tag 17), and disable IBS (tag 27 bit 0) in NVM TLV. */
static void
nvm_disable_ibs(uint8_t *p, uint32_t size)
{
	uint8_t addr[6];
	bool has_addr;

	if (size < 4) {
		return;
	}
	if (p[0] == 4) {
		for (uint32_t off = 4; off + 4 <= size;) {
			uint32_t child = ((uint32_t)p[off + 1] | ((uint32_t)p[off + 2] << 8) |
			    ((uint32_t)p[off + 3] << 16)) + 4u;
			if (child < 4 || child > size - off) {
				break;
			}
			if (p[off] == 2) {
				nvm_disable_ibs(p + off, child);
			}
			off += child;
		}
		return;
	}
	if (p[0] != 2) {
		return;
	}
	has_addr = dt_bt_address(addr);
	for (uint32_t off = 4; off + 12 <= size;) {
		uint16_t tag = (uint16_t)(p[off] | (p[off + 1] << 8));
		uint16_t len = (uint16_t)(p[off + 2] | (p[off + 3] << 8));
		if (len > size - off - 12u) {
			break;
		}
		if (tag == 2 && len == 6 && has_addr) {
			for (unsigned i = 0; i < 6; i++) {
				p[off + 12 + i] = addr[5 - i];
			}
			darwin_say("bt-uart: NVM BD_ADDR set to %02x:%02x:%02x:%02x:%02x:%02x (tag 2)\n",
			    addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
		}
		if (tag == 17 && len >= 3) {
			p[off + 12] &= (uint8_t)~0x80u;
			p[off + 13] = 0x11;
			darwin_say("bt-uart: NVM UART set to 3200000 (tag 17)\n");
		}
		if (tag == 27 && len >= 1) {
			p[off + 12] = 0;
			if (len >= 2) {
				p[off + 13] = 0;
			}
			darwin_say("bt-uart: NVM IBS disabled (tag 27)\n");
		}
		off += 12u + len;
	}
}

/* The file NAME of the board's firmware directory sent to the controller, in segments: true when all were taken */
static bool
download(const char *name)
{
	const char *directory = W->firmware != NULL ? W->firmware : "fw";
	uint64_t size = 0;
	const uint8_t *data = darwin_image_file(directory, name, &size, NULL);
	static uint8_t command[BT_QCA_COMMAND_MOST];
	static uint8_t nvm_copy[16384];
	struct bt_qca_file f;
	uint32_t count;

	if (data == NULL) {
		darwin_say("bt-uart: no /%s/%s in the RAM disks: the controller's firmware is taken from the phone's own "
		    "vendor/firmware (bluetooth { } names it)\n", directory, name);
		return false;
	}
	f = bt_qca_identify(data, size > 0xffffffffu ? 0 : (uint32_t)size);
	if (f.kind == BT_QCA_NOT_ONE) {
		darwin_say("bt-uart: /%s/%s (%llu bytes) is neither a TLV file nor an ELF one\n", directory, name, (unsigned long long)size);
		return false;
	}
	if (f.kind == BT_QCA_NVM && size <= sizeof(nvm_copy)) {
		memcpy(nvm_copy, data, (size_t)size);
		nvm_disable_ibs(nvm_copy, (uint32_t)size);
		data = nvm_copy;
	}
	count = bt_qca_segments((uint32_t)size);
	darwin_say("bt-uart: sending /%s/%s: %s, %llu bytes in %u segments (download mode %u, product %#x, ROM build %#x, "
	    "patch %#x)\n", directory, name, f.kind == BT_QCA_PATCH ? "a TLV patch" : f.kind == BT_QCA_NVM ? "a TLV configuration" :
	    "an ELF patch", (unsigned long long)size, count, f.mode, f.product, f.rom_build, f.patch_version);
	for (uint32_t i = 0; i < count; i++) {
		unsigned n = bt_qca_segment(command, sizeof(command), data, (uint32_t)size, i);

		if (n == 0 || !transmit(command, n)) {
			darwin_say("bt-uart: segment %u of /%s/%s not sent\n", i, directory, name);
			return false;
		}
		if (bt_qca_answered(f.mode, (uint32_t)size, i) && !wait_segment(i)) {
			return false;
		}
	}
	darwin_say("bt-uart: /%s/%s taken\n", directory, name);
	return true;
}

/* The patch, then the configuration, then HCI_Reset, after which the controller runs what it was given */
static bool
firmware(void)
{
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
	const char *rampatch = W->rampatch;
	const char *nvm = W->nvm;

	if (chip_soc_id == 0x400c0110u && chip_rom_ver == 0x0100u && rampatch != NULL &&
	    strcmp(rampatch, "hpbtfw21.tlv") == 0) {
		rampatch = "hpbtfw10.tlv";
		if (nvm != NULL && strcmp(nvm, "hpnv21.bin") == 0) {
			nvm = "hpnv10.bin";
		}
		darwin_say("bt-uart: SoC %#x ROM %#x uses %s / %s\n", chip_soc_id, chip_rom_ver, rampatch,
		    nvm != NULL ? nvm : "(none)");
	}
	if (!download(rampatch) || (nvm != NULL && !download(nvm))) {
		return false;
	}
	darwin_say("bt-uart: sending HCI_Reset after the firmware\n");
	return transmit(reset, sizeof(reset)) && wait_event(false, true);
}

/* Shared rollback: locks and sleeping are bypassed only at loader return. */
static void
bt_cleanup(void)
{
	if (enable_changed) {
		if (W->enable_ppid != 0) {
			(void)pmic_write(0x44, 0);
		} else {
			gpio_set(W->enable_gpio, false);
		}
		enable_changed = false;
		darwin_say("bt-uart: BT_EN low at quiesce\n");
	}
	if (uart_changed) {
		wr(SE(0x604), 2);            /* abort M and S commands; bounded acknowledgement wait */
		wr(SE(0x634), 2);
		if (!wait_clear(SE(0x40), 0x1001, 1000)) {
			darwin_say("bt-uart: UART abort timed out at cleanup\n");
		}
		wr(SE(0x614), 0);
		wr(SE(0x644), 0);
		wr(SE(0xe1c), 0);
		wr(SE(0x48), 0);
		wr(SE(0x4c), 0);
		uart_changed = false;
	}
	if (rcg_changed) {
		for (unsigned i = 1; i < 5; i++) {
			wr(RCG(4 * i), saved_rcg[i]);
		}
		wr(RCG(0), saved_rcg[0] | 1);
		if (!wait_clear(RCG(0), 1, 500)) {
			darwin_say("bt-uart: RCG restore timed out at cleanup\n");
		}
		rcg_changed = false;
	}
	if (pins_changed) {
		for (unsigned i = 0; i < 5; i++) {
			wr(GPIO_CFG(i == 4 ? W->sw_ctrl : W->uart_pins[i]), saved_pins[i]);
		}
		pins_changed = false;
	}
	if (gcc_votes.count != 0) {
		darwin_say("bt-uart: dropping GCC votes %#x\n", gcc_votes.entry[0].bit);
		(void)darwin_cc_undo(&gcc_votes);
	}
	if (rf_added) {
		uint32_t address = rf_clock + 4, zero = 0;

		darwin_say("bt-uart: RF clock vote off\n");
		(void)rpmh_write(&address, &zero, 1);
		rf_added = false;
	}
	while (rails_added) {
		uint32_t address = rail[--rails_added] + 4, zero = 0;

		darwin_say("bt-uart: supply %s enable vote off\n", W->supplies[rails_added]);
		(void)rpmh_write(&address, &zero, 1);
	}
}

/* ---- bt=2: the controller, once it has answered, Darwin's (board/bt_host.c carries the packets) ------------- */

/*
 * Once a packet has gone out in part, the controller takes what comes next for the rest of it: its framing is lost, and
 * nothing more is sent to it (Bluetooth stops until a restart) rather than commands it would read wrong.
 */
static bool tx_lost;

static int
controller_send(const uint8_t *h4, unsigned length)
{
	if (tx_lost) {
		return EIO;
	}
	if (!transmit(h4, length)) {
		tx_lost = true;
		darwin_say("bt-uart: a packet of %u bytes went out in part, or not at all: the controller is out of step with "
		    "what would follow, and is sent nothing more\n", length);
		return EIO;
	}
	return 0;
}

/*
 * Out of step with the controller: what is left of the FIFO's word and what comes until the line has been quiet for
 * 5 ms is thrown away, so that the next byte read is, as like as not, the start of a packet -- for 50 ms at most: a
 * controller that does not pause (a scan's reports back to back) would otherwise keep bluetoothd's packets waiting for
 * seconds, and the next look tries again. -1.
 */
static int
out_of_step(void)
{
	unsigned dropped = rx_buf_count();
	uint64_t until = now_us() + 50000;
	uint8_t byte;

	rx_buf_clear();
	while (dropped < 65536 && now_us() < until && receive_byte(&byte, now_us() + 5000 < until ? now_us() + 5000 : until)) {
		dropped++;
	}
	darwin_say("bt-uart: %u more bytes thrown away to be in step again\n", dropped);
	return -1;
}

/* A whole H4 packet from the controller: its type within WAIT_MS, the rest within 200 ms of it; -1: out of step */
static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline = now_us() + wait_ms * 1000ull;
	unsigned have = 0, length = 0, header;

	if (room < 5) {
		return 0;
	}
	for (;;) {
		if (!receive_byte_mode(&h4[0], deadline, true)) {
			return 0;
		}
		if (h4[0] == 0xfc || h4[0] == 0xfe) {
			/* QCA IBS: WAKE_ACK / SLEEP_IND (1 byte) */
			continue;
		}
		if (h4[0] == 0xfd) {
			/* QCA IBS: WAKE_IND -> acknowledge with WAKE_ACK (0xfc) */
			if (!tx_lost) {
				static const uint8_t wake_ack = 0xfc;
				(void)transmit(&wake_ack, 1);
			}
			continue;
		}
		break;
	}
	have = 1;
	/* (what a controller sends: ACL 2, SCO 3, an event 4, ISO 5; its header has the length) */
	header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
	if (header == 0) {
		darwin_say("bt-uart: a byte %#x from the controller where a packet was to begin: out of step\n", h4[0]);
		return out_of_step();
	}
	deadline = now_us() + 200000;
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			darwin_say("bt-uart: a packet of %u bytes from the controller, room for %u: out of step\n", length, room);
			return out_of_step();
		}
		if (!receive_byte(&h4[have], deadline)) {
			darwin_say("bt-uart: a packet from the controller cut short after %u bytes\n", have);
			return out_of_step();
		}
		have++;
	}
	return (int)have;
}

static const struct board_bt_controller qualcomm_uart = {
	.name = "the Qualcomm controller on the UART",
	.send = controller_send,
	.receive = controller_receive,
	.kick = controller_kick,
};

void
darwin_bt_uart_quiesce(void)
{
	returning = true;
	controller_kick();
	bt_cleanup();
	returning = false;
}

static void
bt_thread(__unused void *arg, __unused wait_result_t result)
{
	const struct darwin_board *b = darwin_board();
	int mode = 0, fw = 1;
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
	static const uint8_t getver[] = { 1, 0, 0xfc, 1, 0x19 };

	PE_parse_boot_argn("bt", &mode, sizeof(mode));
	/* bt_fw=0: at bt=2, the controller handed over as its ROM runs, without the firmware bluetooth { } names */
	PE_parse_boot_argn("bt_fw", &fw, sizeof(fw));
	se = ml_io_map(W->serial_engine, 0x4000);
	wrapper = ml_io_map(W->wrapper, 0x1000);
	gcc = ml_io_map(b->clocks.gcc, 0x60000);
	tlmm = ml_io_map(b->pins.tlmm, TLMM_SIZE);
	db = ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	rsc_base = ml_io_map(b->rpmh.rsc, 0x10000);
	if (!se || !wrapper || !gcc || !tlmm || !db || !rsc_base) {
		darwin_say("bt-uart: mapping failed\n");
		goto done;
	}
	if (!inspect() || mode == -1) {
		goto done;
	}
	if (!power_on() || !clocks_on() || (!engine_looked_at && !engine_ready())) {
		goto failed;
	}
	/* The engine's oversampling (16 from QUP 2.5, 32 before) and the controller's CTS are what the first
	 * answer depends on; each way is tried in turn, the engine's own loopback first. */
	{
		static const struct { unsigned sampling; bool flow; } ways[] = { { 16, true }, { 16, false }, { 32, true }, { 32, false } };
		const bool is_venus = strcmp(darwin_board()->name, "venus") == 0;
		bool answered = false;

		darwin_say("bt-uart: QUP HW version %#x\n", rd(wrapper + 4));
		for (unsigned w = 0; w < sizeof(ways) / sizeof(ways[0]) && !answered; w++) {
			if (w > 0) {
				uart_stop_rx();
			}
			if (!uart_init(ways[w].sampling, ways[w].flow)) {
				goto failed;
			}
			uart_state("after setup");
			/* On venus (QCA6490), skip initial loopback on w==0 to avoid confusing the controller before first HCI_Reset. */
			if (w > 0 || !is_venus) {
				uart_loopback();
			}
			darwin_say("bt-uart: sending HCI_Reset\n");
			answered = transmit(reset, sizeof(reset)) && wait_event(false, false);
			uart_state(answered ? "answered" : "no answer");
		}
		if (!answered) {
			goto failed;
		}
	}
	darwin_say("bt-uart: sending Qualcomm EDL_PATCH_GETVER\n");
	if (!transmit(getver, sizeof(getver)) || !wait_event(true, false)) {
		goto failed;
	}
	if (mode == 2 && W->rampatch != NULL && fw) {
		/* On venus (QCA6490), wait for Wi-Fi calibration and switch UART to 3.2 Mbps before downloading BT firmware. */
		if (strcmp(darwin_board()->name, "venus") == 0) {
			static const uint8_t setbaud[] = { 0x01, 0x48, 0xfc, 0x01, 0x11 };
			int wifi = 0;

			PE_parse_boot_argn("wifi", &wifi, sizeof(wifi));
			if (wifi != 0) {
				darwin_say("bt-uart: waiting 3 s for QCA6490 Wi-Fi calibration before BT firmware\n");
				sleep_us(3000000);
			}
			darwin_say("bt-uart: switching to 3200000 bps (EDL_SET_BAUDRATE)\n");
			wr(SE(0x2ac), (1u << 31) | (1u << 1));
			if (!transmit(setbaud, sizeof(setbaud))) {
				wr(SE(0x2ac), 0);
				darwin_say("bt-uart: failed to send EDL_SET_BAUDRATE\n");
				goto failed;
			}
			sleep_us(10000);
			if (!uart_set_baud_3m2(16)) {
				wr(SE(0x2ac), 0);
				goto failed;
			}
			wr(SE(0x2ac), 0);
			if (!transmit(getver, sizeof(getver)) || !wait_event(true, false)) {
				darwin_say("bt-uart: EDL_PATCH_GETVER at 3200000 bps failed\n");
				goto failed;
			}
			darwin_say("bt-uart: switched to 3200000 bps, EDL_PATCH_GETVER ok\n");
		}
		if (!firmware()) {
			darwin_say("bt-uart: the firmware was not taken\n");
			goto failed;
		}
		darwin_say("bt-uart: identification complete; the firmware taken\n");
	} else {
		darwin_say("bt-uart: identification complete; no firmware downloaded%s\n", mode != 2 ? "" : W->rampatch == NULL ?
		    " (bluetooth { } names none: the controller runs its ROM)" : " (bt_fw=0)");
	}
	if (mode == 2) {
		int error = board_bt_start(&qualcomm_uart);

		if (error != 0) {
			darwin_say("bt-uart: not handed to Darwin (%d)\n", error);
			goto failed;
		}
		board_bt_set_state(2);
		darwin_say("bt-uart: the controller is Darwin's from here on\n");
	} else {
		board_bt_set_state(mode == 1 ? 3 : 0);
	}
	goto done;
 failed:
	darwin_say("bt-uart: bring-up stopped; powering down\n");
	bt_cleanup();
	board_bt_set_state(-1);
 done:
	if (board_bt_get_state() == 1) {
		board_bt_set_state(mode == -1 ? 0 : -1);
	}
	darwin_say("bt-uart: done\n");
	thread_terminate(current_thread());
}

void
darwin_bt_uart_init(void)
{
	int mode = 0;
	thread_t thread;

	/* boot-arg bt=-1: read and log only; bt=1: power, UART and HCI identification; bt=2: then the controller
	 * Darwin's (bluetoothd's); bt=0/absent: off. */
	if (!PE_parse_boot_argn("bt", &mode, sizeof(mode)) || (mode != -1 && mode != 1 && mode != 2)) {
		return;
	}
	if (!darwin_board_has(DARWIN_HAS_BLUETOOTH_WCN_UART)) {
		darwin_say("bt-uart: board.dts lists no \"bluetooth-wcn-uart\" feature\n");
		return;
	}
	const struct darwin_board *b = darwin_board();

	if (!W->serial_engine || !W->wrapper || !W->supply_count || W->supply_count > 8 ||
	    !b->clocks.gcc || !b->pins.tlmm || !b->rpmh.rsc || !b->rpmh.cmd_db || !b->spmi.channels) {
		darwin_say("bt-uart: incomplete bluetooth { }, clocks { }, pins { }, rpmh { } or spmi { }\n");
		return;
	}
	board_bt_set_state(1);
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "bt-uart");
		thread_deallocate(thread);
	} else {
		board_bt_set_state(-1);
	}
}
