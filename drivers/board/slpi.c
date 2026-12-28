/*
 * The sensor DSP (SLPI, Hexagon SSC on platforms such as SM8350 where sensors do not live on the
 * audio DSP): authenticated and started through TrustZone, spoken to over SMP2P, GLINK, QRTR and
 * FastRPC (board/fastrpc.c, board/ssc.c), and cleanly shut down at the end of a run or on panic.
 *
 * Boot-arg sensors=1 with a board slpi-memory { } starts SLPI automatically once ADSP finishes its
 * boot handover (so the shared lcx.lvl/lmx.lvl proxy rail vote is never raced). Boot-arg slpi=0
 * disables SLPI; slpi=1 forces it when adsp=0; slpi_step=N runs steps 1..N synchronously; slpi_wait=S
 * sets the step-7 ready timeout in seconds (default 10); slpi_keep=1 keeps SLPI running after
 * slpi_step=N; slpi_again=1 retries starting an unstopped SLPI; slpi_return=1 returns to the
 * loader when slpi_step=N finishes.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/board/audio.h>
#include <sys/board/qrtr.h>
#include <sys/board/motion.h>
#include "kernel.h"
#include "scm.h"
#include "cache.h"
#include "board.h"
#include "time.h"

extern lck_mtx_t darwin_aop_mailbox_lock;
extern lck_mtx_t darwin_smem_alloc_lock;
extern void loader_log_putc(char c);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t address, vm_size_t size);
extern void loader_return(void);
extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

#define GLINK_INTENT_REUSE      1u
#define VM_WIMG_WCOMB           0x10
#define PAS_SLPI                12u
#define SMEM_US                 0u
#define SMEM_SLPI               3u
#define ITEM_SMP2P_OURS         430u
#define ITEM_SMP2P_THEIRS       481u
#define ITEM_CRASH_REASON       424u
#define ITEM_GLINK_DESCRIPTOR   478u
#define ITEM_GLINK_OUR_QUEUE    479u
#define ITEM_GLINK_THEIR_QUEUE  480u
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 8)
#define DSP_FATAL               (1u << 0 | 1u << 9)
#define STEPS                   9u

static LCK_GRP_DECLARE(slpi_lock_group, "darwin-slpi");
static LCK_MTX_DECLARE(say_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(dsp_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(glink_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(qrtr_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(qrtr_calling, &slpi_lock_group);

static uint32_t last_step, step, slpi_memory, slpi_memory_size;
static bool quiet, keep, leaving, dsp_started, rails_asked, stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;
static char last_write[96] = "nothing written";

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	if (!quiet || aloud) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int tell(const char *format, ...) __printflike(1, 2);

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}
#define printf say

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

static char *
printable(char *to, size_t to_size, const void *from, size_t size)
{
	const uint8_t *in = from;
	size_t n;

	if (to_size == 0) {
		return to;
	}
	for (n = 0; n < size && n < to_size - 1 && in[n] != 0; n++) {
		to[n] = in[n] >= 0x20 && in[n] <= 0x7e ? (char)in[n] : '?';
	}
	to[n] = 0;
	return to;
}

#define DARWIN_MMIO_EXACT
#include "mmio.h"
#include "ipc.h"
#include "ipcc.h"
#include "smem.h"
#include "smp2p.h"
#include "cmd_db.h"
#include "rpmh.h"
#include "mdt.h"
#include "glink_queue.h"
#include "qrtr_frame.h"

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static struct block aoss = { "mailbox", 0, 0x400, 0 };
static struct block ipcc = { "ipcc", 0, 0x1000, 0 };
static struct block smem_lock = { "smem lock", 0, 0x1000, 0 };
static struct block rsc = { "rsc", 0, 0x10000, 0 };

static void
need(struct block *b)
{
	if (b->base == 0 && b->phys != 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* ---- SMEM & SMP2P ---- */

#define SMEM_PHYS       ((unsigned long)darwin_board()->ipc.smem)
#define SMEM_SIZE       (darwin_board()->ipc.smem_size)

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	return darwin_smem_peek(&(struct darwin_smem){ smem, SMEM_SIZE }, offset, to, size);
}

static struct darwin_smem
smem_area(void)
{
	uint8_t first;

	(void)smem_peek(0, &first, sizeof(first));
	return (struct darwin_smem){ smem, SMEM_SIZE };
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	volatile uint32_t *at;

	if (smem == NULL) {
		(void)smem_area();
	}
	if (smem == NULL || (offset & 3) || offset > SMEM_SIZE - 4) {
		return;
	}
	at = (volatile uint32_t *)(uintptr_t)(smem + offset);
	*at = value;
}

static uint32_t
smem_word(uint32_t offset)
{
	uint32_t value = 0;

	return smem_peek(offset, &value, sizeof(value)) ? value : 0;
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct darwin_smem area = smem_area();

	return area.at ? darwin_smem_partition(&area, one, other, cacheline, size) : 0;
}

static uint32_t
smem_item(uint16_t item, uint32_t *size)
{
	struct darwin_smem area = smem_area();

	return area.at ? darwin_smem_item(&area, SMEM_US, SMEM_SLPI, item, size) : 0;
}

/*
 * Cache SMEM offset and clamped size once (SM8350 SMP2P items can be smaller than sizeof(struct smp2p)),
 * preventing repeated SMEM table scans on every link_thread wakeup.
 */
static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at, item_size;
	static bool looked;

	if (!looked) {
		at = smem_item(ITEM_SMP2P_THEIRS, &item_size);
		if (at == 0 || item_size < 20) {
			at = 0;
			item_size = 0;
			return false;
		}
		if (item_size > sizeof(*words)) {
			item_size = (uint32_t)sizeof(*words);
		}
		looked = true;
	}
	bzero(words, sizeof(*words));
	return smem_peek(at, words, item_size) && words->magic == SMP2P_MAGIC;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry >= 0 ? words->entry[entry].value : 0;
}

static void
show_crash_reason(void)
{
	char text[81];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	printable(text, sizeof(text), text, sizeof(text));
	if (text[0] != 0) {
		tell("slpi: SLPI LAST WORDS (item %u, %u bytes): \"%s\"\n", ITEM_CRASH_REASON, size, text);
	}
}

/* ---- AOP QMP & IPCC ---- */

static struct {
	uint32_t glink, smp2p;
	bool by_interrupt;              /* true when shared IPCC SPI (ipcc.c) delivers SLPI rings */
	uint32_t seen_glink, seen_smp2p;
} doorbell;

static void slpi_ipcc_rang(uint32_t signal);

static bool
doorbells(void)
{
	bool heard = false;

	if (doorbell.by_interrupt && !leaving) {
		uint32_t g = __atomic_load_n(&doorbell.glink, __ATOMIC_ACQUIRE);
		uint32_t s = __atomic_load_n(&doorbell.smp2p, __ATOMIC_ACQUIRE);

		heard = (g != doorbell.seen_glink || s != doorbell.seen_smp2p);
		doorbell.seen_glink = g;
		doorbell.seen_smp2p = s;
		return heard;
	}
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != IPCC_SLPI) {
			return heard;
		}
		heard = true;
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
	}
	return heard;
}

static uint32_t our_box;

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need(&ipcc);
	if (rd(aoss.base + QMP_MAGIC) != QMP_MAGIC_VALUE || rd(aoss.base + QMP_VERSION) != 1) {
		return false;
	}
	box = rd(aoss.base + QMP_OUR_BOX);
	size = rd(aoss.base + QMP_OUR_BOX_SIZE);
	if (!qmp_box_usable(box, size, aoss.size)) {
		return false;
	}
	our_box = box;
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		return true;
	}
	wr(aoss.base + QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	wr(aoss.base + QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 200)) {
		wr(aoss.base + QMP_OUR_LINK, QMP_DOWN);
		return false;
	}
	wr(aoss.base + QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 200) || !mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 200)) {
		wr(aoss.base + QMP_OUR_CHANNEL, QMP_DOWN);
		wr(aoss.base + QMP_OUR_LINK, QMP_DOWN);
		return false;
	}
	wr(aoss.base + QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	return true;
}

static bool
mailbox_send(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	size_t length = strlen(text);
	bool sent;

	if (length >= QMP_MESSAGE || our_box == 0) {
		return false;
	}
	memcpy(words, text, length);
	if (!leaving) {
		lck_mtx_lock(&darwin_aop_mailbox_lock);
	}
	if (rd(aoss.base + our_box) != 0) {
		if (!leaving) {
			lck_mtx_unlock(&darwin_aop_mailbox_lock);
		}
		return false;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	darwin_barrier();
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	sent = mailbox_wait(our_box, 0, 200);
	if (!sent) {
		wr(aoss.base + our_box, 0);
	}
	if (!leaving) {
		lck_mtx_unlock(&darwin_aop_mailbox_lock);
	}
	return sent;
}

/* ---- RPMh rails (lcx.lvl / lmx.lvl) ---- */

static const struct cmd_db_header *cmd_db;

static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	uint32_t db_phys = darwin_board()->rpmh.cmd_db, db_size = darwin_board()->rpmh.cmd_db_size;
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t at_rpmh;

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(db_phys, db_size, VM_WIMG_WCOMB);
	}
	if (cmd_db == NULL || !darwin_cmd_db_valid(cmd_db)) {
		return -1;
	}
	at_rpmh = darwin_cmd_db_levels(cmd_db, db_size, name, levels, 16, &count);
	if (at_rpmh == 0) {
		return -1;
	}
	*address = at_rpmh;
	if (level == 0) {
		return 0;
	}
	for (unsigned l = 0; l < count; l++) {
		if (levels[l] >= level) {
			return (int)l;
		}
	}
	return -1;
}

static bool
rails(uint32_t level)
{
	static const char *const names[2] = { "lcx.lvl", "lmx.lvl" };
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 };
	const char *problem;

	for (unsigned r = 0; r < 2; r++) {
		int pos = rail_position(names[r], level, &addresses[r]);

		if (pos < 0 || addresses[r] == 0) {
			printf("slpi: %u: no RPMh level %u for %s\n", step, level, names[r]);
			return false;
		}
		values[r] = (uint32_t)pos;
	}
	need(&rsc);
	problem = darwin_rpmh_send_shared(rsc.base, darwin_board()->rpmh.tcs_offset, addresses, values, 2, leaving);
	if (problem != NULL) {
		printf("slpi: %u: RPMh rails(%u) failed: %s\n", step, level, problem);
		return false;
	}
	return true;
}

/* ---- Firmware loader ---- */

#define MAX_SEGMENTS            48
static struct {
	const uint8_t *header;
	uint64_t header_size;
	struct {
		uint32_t at, file_size, memory_size;
		const uint8_t *file;
		uint64_t owned_size;
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

static void
image_forget(void)
{
	if (image.header != NULL) {
		darwin_adsp_fw_free(image.header, image.header_size);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].file != NULL) {
			darwin_adsp_fw_free(image.segment[s].file, image.segment[s].owned_size);
		}
	}
	bzero(&image, sizeof(image));
}

static bool
step_survey(void)
{
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_SLPI, &cacheline, &size);
	struct smp2p words;

	if (partition == 0) {
		tell("slpi: no SMEM partition with SLPI (hosts %u, %u)\n", SMEM_US, SMEM_SLPI);
		return false;
	}
	if (dsp_words(&words)) {
		printf("slpi: %u: stale SLPI item found (state %#x)\n", step, dsp_state(&words));
	}
	return true;
}

static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0, load_base = slpi_memory;
	bool relocatable = false;

	image_forget();
	header = darwin_adsp_fw_file("slpi.mdt", &size);
	if (header == NULL) {
		tell("slpi: no slpi.mdt in /fw (extract slpi.mdt and slpi.b* into firmware/venus/fw/)\n");
		return false;
	}
	image.header = header;
	image.header_size = size;
	count = mdt_segment_count(header, size, MAX_SEGMENTS, PAGE_SIZE);
	if (count == 0) {
		tell("slpi: slpi.mdt is not a valid MDT header (%llu bytes)\n", size);
		goto fail;
	}
	for (uint32_t i = 0; i < count; i++) {
		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		if (segment.flags & (1u << 27)) {
			relocatable = true;
			if (segment.paddr < lowest) {
				lowest = segment.paddr;
			}
		}
	}
	if (relocatable) {
		load_base = lowest;
		lowest = ~0u;
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		if ((relocatable && !(segment.flags & (1u << 27))) || !mdt_within(&segment, load_base, slpi_memory_size)) {
			tell("slpi: segment %u (%#x, %#x) out of range\n", i, segment.paddr, segment.memory_size);
			goto fail;
		}
		for (uint32_t j = 0; j < image.segments; j++) {
			if (!mdt_apart(segment.paddr - load_base, segment.memory_size, image.segment[j].at, image.segment[j].memory_size)) {
				goto fail;
			}
		}
		image.segment[image.segments].at = segment.paddr - load_base;
		image.segment[image.segments].file_size = segment.file_size;
		image.segment[image.segments].memory_size = segment.memory_size;
		if (segment.file_size != 0) {
			uint64_t fsz = 0;

			snprintf(name, sizeof(name), "slpi.b%02u", i);
			image.segment[image.segments].file = darwin_adsp_fw_file(name, &fsz);
			if (image.segment[image.segments].file == NULL || fsz != segment.file_size) {
				if (image.segment[image.segments].file != NULL) {
					darwin_adsp_fw_free(image.segment[image.segments].file, fsz);
				}
				tell("slpi: missing or bad size for /fw/%s\n", name);
				goto fail;
			}
			image.segment[image.segments].owned_size = fsz;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		image.segments++;
	}
	if (image.segments == 0 || lowest != load_base || !mdt_header_whole(header, count, size, &hashes)) {
		goto fail;
	}
	image.size = ((highest + 0xfffu) & ~0xfffu) - load_base;
	printf("slpi: %u: slpi.mdt verified: %u segments, %#x of %#x bytes\n", step, image.segments, image.size, slpi_memory_size);
	return true;
fail:
	image_forget();
	return false;
}

static bool
step_mailbox(void)
{
	bool open;

	lck_mtx_lock(&darwin_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&darwin_aop_mailbox_lock);
	if (!open) {
		tell("slpi: cannot open AOP QMP mailbox\n");
	}
	return open;
}

/* ---- TrustZone PAS, stop, shutdown ---- */

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int result;

	function |= SCM_64 | SCM_SIP;
	snprintf(last_write, sizeof(last_write), "step %u TZ %#llx(%#llx)", step, function, first);
	result = darwin_scm_call(function, arguments, first, second, third, answer);
	if (result == SCM_GAVE_UP) {
		tell("slpi: TZ %s interrupted\n", what);
		return -1;
	}
	return result;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
	}
	if (smp2p_restart_acks && !smp2p_restart_acked && (theirs->flags & SMP2P_RESTART_DONE)) {
		smem_poke(our_item + SMP2P_AT_FLAGS, ours.flags | SMP2P_RESTART_ACK);
		darwin_barrier();
		wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_SMP2P);
		smp2p_restart_acked = true;
	}
}

static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0 || !dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	darwin_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	darwin_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);

static bool
dsp_shutdown(const char *why __unused)
{
	uint64_t answer = ~0ull;
	int32_t result;

	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("shutdown", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_SLPI, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("slpi: TZ shutdown failed (%d, %#llx)\n", result, answer);
		return false;
	}
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_SLPI << 16 | IPCC_SMP2P);
	wr(ipcc.base + IPCC_DISABLE, IPCC_SLPI << 16 | IPCC_GLINK);
	if (doorbell.by_interrupt) {
		if (!leaving) {
			darwin_ipcc_unlisten(IPCC_SLPI);
		}
		doorbell.by_interrupt = false;
	}
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: slpi, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	size_t alloc_size;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		if (!dsp_shutdown("stale")) {
			return false;
		}
		if (!stopped_by_its_word && !option("slpi_again")) {
			tell("slpi: left unstopped before; pass slpi_again=1 to force restart\n");
			return false;
		}
	}
	alloc_size = ((size_t)image.header_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	if (kmem_alloc(kernel_map, &page, alloc_size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	darwin_cache_flush(page, page + alloc_size);
	darwin_barrier();
	result = scm("init image", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_SLPI, kvtophys(page), 0, &answer);
	kmem_free(kernel_map, page, alloc_size);
	if (result != 0 || answer != 0) {
		tell("slpi: TZ rejected slpi.mdt (%d, %#llx)\n", result, answer);
		return false;
	}
	result = scm("mem setup", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_SLPI, slpi_memory, image.size, &answer);
	if (result != 0 || answer != 0) {
		tell("slpi: TZ mem_setup failed (%d, %#llx)\n", result, answer);
		return false;
	}
	return true;
}

static bool
step_image(void)
{
	const uint32_t window = 4u << 20;
	uint64_t wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	for (uint32_t offset = 0; offset < image.size; offset += window) {
		uint32_t length = image.size - offset < window ? image.size - offset : window;
		vm_offset_t mapping = ml_io_map_unmappable(slpi_memory + offset, length, VM_WIMG_WCOMB);
		volatile uint8_t *bytes = (volatile uint8_t *)mapping;

		if (mapping == 0) {
			return false;
		}
		for (unsigned s = 0; s < image.segments; s++) {
			uint32_t seg_start = image.segment[s].at;
			uint32_t seg_end = seg_start + image.segment[s].memory_size;
			uint32_t first = seg_start > offset ? seg_start : offset;
			uint32_t end = seg_end < offset + length ? seg_end : offset + length;

			if (first >= end) {
				continue;
			}
			uint32_t i = first;
			const uint8_t *file = image.segment[s].file;
			uint32_t file_size = image.segment[s].file_size;

			while (i < end && ((i - offset) & 7)) {
				uint32_t in_seg = i - seg_start;
				uint8_t val = (file != NULL && in_seg < file_size) ? file[in_seg] : 0;

				bytes[i - offset] = val;
				wrong += bytes[i - offset] != val;
				i++;
			}
			while (i + 8 <= end) {
				uint64_t val = 0;
				uint32_t in_seg = i - seg_start;

				if (file != NULL && in_seg < file_size) {
					uint32_t avail = file_size - in_seg;

					memcpy(&val, file + in_seg, avail < 8 ? avail : 8);
				}
				*(volatile uint64_t *)(mapping + (i - offset)) = val;
				wrong += *(volatile uint64_t *)(mapping + (i - offset)) != val;
				i += 8;
			}
			while (i < end) {
				uint32_t in_seg = i - seg_start;
				uint8_t val = (file != NULL && in_seg < file_size) ? file[in_seg] : 0;

				bytes[i - offset] = val;
				wrong += bytes[i - offset] != val;
				i++;
			}
		}
		darwin_barrier();
		ml_io_unmap(mapping, length);
	}
	image_forget();
	if (wrong != 0) {
		tell("slpi: %llu segment readback errors\n", wrong);
		return false;
	}
	return true;
}

static bool
our_item_make(uint32_t partition)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (sizeof(struct smp2p) + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&darwin_smem_alloc_lock);
	need(&smem_lock);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base, 1u);
		owner = rd(smem_lock.base);
		if (owner == 1u) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != 1u || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == ITEM_SMP2P_OURS ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached || at + need_bytes > header.free_cached) {
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | ITEM_SMP2P_OURS << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - (uint32_t)sizeof(struct smp2p));
	smem_poke(partition + at + 12, 0);
	darwin_barrier();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	darwin_barrier();
	made = true;
out:
	if (owner == 1u) {
		wr(smem_lock.base, 0);
	}
	lck_mtx_unlock(&darwin_smem_alloc_lock);
	return made;
}

static bool
step_our_item(void)
{
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, name[4] = { 0 };
	uint32_t partition = smem_partition(SMEM_US, SMEM_SLPI, &cacheline, &size);
	uint32_t gdesc, gsize = 0;

	if (partition == 0) {
		return false;
	}
	our_item = our_item_find();
	if (our_item == 0) {
		if (!our_item_make(partition)) {
			tell("slpi: cannot allocate SMP2P item %u\n", ITEM_SMP2P_OURS);
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			return false;
		}
	}
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	darwin_barrier();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_SLPI << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t w = 0; w < 4; w++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * w, name[w]);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	darwin_barrier();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	darwin_barrier();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_SMP2P);
	gdesc = smem_item(ITEM_GLINK_DESCRIPTOR, &gsize);
	if (gdesc != 0 && gsize == 32) {
		smem_poke(gdesc + GLINK_OUR_HEAD, 0);
		smem_poke(gdesc + GLINK_THEIR_TAIL, 0);
		darwin_barrier();
	}
	return smem_peek(our_item, &ours, sizeof(ours)) && ours.magic == SMP2P_MAGIC;
}

static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, wait_seconds = 10;
	int32_t result;
	bool have, handed_over = false;

	PE_parse_boot_argn("slpi_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_SLPI; i++) {
		wr(ipcc.base + IPCC_CLEAR, rang);
	}
	bzero(&doorbell, sizeof(doorbell));
	doorbell.by_interrupt = darwin_ipcc_listen(IPCC_SLPI, slpi_ipcc_rang) == 0;
	wr(ipcc.base + IPCC_ENABLE, IPCC_SLPI << 16 | IPCC_SMP2P);
	wr(ipcc.base + IPCC_ENABLE, IPCC_SLPI << 16 | IPCC_GLINK);
	lck_mtx_lock(&dsp_lock);
	if (!rails(384)) {
		lck_mtx_unlock(&dsp_lock);
		if (doorbell.by_interrupt) {
			darwin_ipcc_unlisten(IPCC_SLPI);
			doorbell.by_interrupt = false;
		}
		return false;
	}
	rails_asked = true;
	if (!mailbox_send("{class: image, res: load_state, name: slpi, val: on}")) {
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		if (doorbell.by_interrupt) {
			darwin_ipcc_unlisten(IPCC_SLPI);
			doorbell.by_interrupt = false;
		}
		tell("slpi: AOP rejected load_state on\n");
		return false;
	}
	result = scm("auth and reset", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_SLPI, 0, 0, &answer);
	started = now_us();
	if (result != 0 || answer != 0) {
		mailbox_send("{class: image, res: load_state, name: slpi, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		if (doorbell.by_interrupt) {
			darwin_ipcc_unlisten(IPCC_SLPI);
			doorbell.by_interrupt = false;
		}
		tell("slpi: TZ auth_and_reset failed (%d, %#llx)\n", result, answer);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			last = words;
			have = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 2000000ull;
				tell("slpi: UP after %llu.%03llu ms (state %#x)\n", (now - started) / 1000, (now - started) % 1000, state);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if (state & DSP_FATAL) {
				tell("slpi: DSP reported FATAL (%#x)\n", state);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	if ((state & DSP_FATAL) || ready_at == 0) {
		if (ready_at == 0) {
			tell("slpi: timed out waiting for SLPI up\n");
			show_crash_reason();
		}
		return false;
	}
	return true;
}

/* ---- GLINK + QRTR + FastRPC channel ---- */

enum { CHANNEL_QRTR, CHANNEL_FASTRPC, CHANNELS };

struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

struct glink_channel {
	const char *name;
	uint32_t ours, theirs, openings, our_intent_count;
	struct { uint32_t size, count; } intents[3];
	bool asked, acknowledged, open, request_answered, request_granted;
	struct { uint32_t id, size; bool there, in_use; } their_intents[64];
	struct { uint32_t size, fill; uint8_t *data; bool dropping; } our_intents[24];
	struct glink_packet *first, *last;
};

static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size, features;
	bool up, broken, given_up, agreed;
	struct glink_channel channel[CHANNELS];
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CHANNEL_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 2, .intents = { { 0x40, 16 }, { 0x200, 2 }, { 0, 0 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static uint32_t
glink_waiting(void)
{
	uint32_t u = glink_queue_unread(smem_word(glink.descriptor + GLINK_THEIR_HEAD),
	    smem_word(glink.descriptor + GLINK_THEIR_TAIL), glink.theirs_size);

	darwin_barrier();
	return u;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	glink_queue_peek(smem + glink.theirs, glink.theirs_size, smem_word(glink.descriptor + GLINK_THEIR_TAIL), offset, to, count);
}

static void
glink_advance(uint32_t count)
{
	darwin_barrier();
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
	    glink_queue_after(smem_word(glink.descriptor + GLINK_THEIR_TAIL), count, glink.theirs_size));
}

static uint32_t
glink_room(void)
{
	return glink_queue_room(smem_word(glink.descriptor + GLINK_OUR_HEAD), smem_word(glink.descriptor + GLINK_OUR_TAIL),
	    glink.ours_size);
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	(void)glink_queue_put(queue, glink.ours_size, head, first, first_length, second, second_length);
	darwin_barrier();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, glink_queue_after(head, padded, glink.ours_size));
	darwin_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_GLINK);
	return true;
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };

	(void)glink_put(&message, sizeof(message), more, more_length);
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data != NULL && channel->our_intents[i].size != size) {
		kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
		channel->our_intents[i].data = NULL;
	}
	if (channel->our_intents[i].data == NULL) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length, piece = 0;
		uint64_t whole;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			piece = words[0];
		}
		whole = glink_message_length(&message, piece);
		length = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
		if (whole > glink.theirs_size - 8) {
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0) {
					channel = &glink.channel[c];
				}
			}
			if (channel == NULL) {
				break;
			}
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t sz = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, sz, name, (sz + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				int place = -1;

				glink_peek(words, 8 + 8 * i, 8);
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (channel->their_intents[n].there && channel->their_intents[n].id == words[1]) {
						place = (int)n;
						break;
					}
					if (!channel->their_intents[n].there && place < 0) {
						place = (int)n;
					}
				}
				if (place >= 0) {
					channel->their_intents[place].there = true;
					channel->their_intents[place].in_use = false;
					channel->their_intents[place].size = words[0];
					channel->their_intents[place].id = words[1];
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, glink_offer(channel, message.param2), NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				channel->request_answered = true;
				channel->request_granted = message.param2 != 0;
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count) {
				glink_advance(length);
				break;
			}
			if (channel->our_intents[intent].dropping || words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				channel->our_intents[intent].dropping = words[1] != 0;
				channel->our_intents[intent].fill = 0;
				glink_advance(length);
				if (words[1] == 0) {
					glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
				}
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			wr(ipcc.base + IPCC_SEND, IPCC_SLPI << 16 | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				if (channel->asked) {
					glink_say(GLINK_CLOSE, channel->ours, 0, NULL, 0);
				}
				channel->open = false;
				channel->theirs = 0;
				channel->asked = channel->acknowledged = false;
				bzero(channel->their_intents, sizeof(channel->their_intents));
				channel->our_intent_count = 0;
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				channel->openings++;
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

static void link_wake(void);

static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	int found = -1;
	bool asked = false, fits;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken || glink.given_up) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	link_wake();
	return 0;
}

/* ---- QRTR over IPCRTR ---- */

#define DARWIN_QRTR_MAX         8192
#define QRTR_FIRST_PORT         0x4000u

struct darwin_qrtr_port {
	uint32_t number;
	darwin_qrtr_receive_t receive;
	darwin_qrtr_server_t server;
	void *context;
	struct {
		uint32_t service, instance;
		bool asked, fresh;
	} lookups[4];
};

static struct darwin_qrtr_port qrtr_ports[8];
static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_peer, qrtr_hello_answered, qrtr_next_port = QRTR_FIRST_PORT;
static thread_t link_thread_is;
static volatile bool link_wanted, link_runs;
static volatile uint64_t link_active_until;
static volatile uint32_t link_wakes;

static void
link_wake(void)
{
	__atomic_store_n(&link_active_until, now_us() + 200000ull, __ATOMIC_RELEASE);
	__atomic_add_fetch(&link_wakes, 1u, __ATOMIC_SEQ_CST);
	thread_wakeup((event_t)&link_wanted);
}

/* Shared IPCC SPI callback (IRQ context): record SLPI doorbell and wake link_thread immediately. */
static void
slpi_ipcc_rang(uint32_t signal)
{
	if (signal == IPCC_GLINK) {
		__atomic_add_fetch(&doorbell.glink, 1u, __ATOMIC_SEQ_CST);
	} else if (signal == IPCC_SMP2P) {
		__atomic_add_fetch(&doorbell.smp2p, 1u, __ATOMIC_SEQ_CST);
	}
	if (!leaving) {
		__atomic_add_fetch(&link_wakes, 1u, __ATOMIC_SEQ_CST);
		thread_wakeup((event_t)&link_wanted);
	}
}

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	if (length == 0 || length > DARWIN_QRTR_MAX) {
		return EMSGSIZE;
	}
	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = QRTR_US;
	packet->from_port = from_port;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	return error;
}

static void
qrtr_tell(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, bool arrived)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			darwin_qrtr_server_t server = NULL;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number != 0 && qrtr_ports[p].lookups[l].asked && !qrtr_ports[p].lookups[l].fresh &&
			    qrtr_ports[p].lookups[l].service == service &&
			    (qrtr_ports[p].lookups[l].instance == 0 || qrtr_ports[p].lookups[l].instance == instance)) {
				server = qrtr_ports[p].server;
			}
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			if (server != NULL) {
				server(context, arrived, service, instance & 0xff, instance >> 8, node, port);
			}
		}
	}
}

static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	darwin_qrtr_receive_t receive = NULL;
	void *context = NULL;
	uint32_t at;

	if (qrtr_frame(data, length, &header, &at) != QRTR_FRAME_OK) {
		return;
	}
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;
	}
	if (header.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		if (control.command == QRTR_HELLO) {
			uint32_t opening;

			lck_mtx_lock(&glink_lock);
			opening = glink.channel[CHANNEL_QRTR].openings;
			lck_mtx_unlock(&glink_lock);
			if (opening != qrtr_hello_answered) {
				struct qrtr_control hello = { .command = QRTR_HELLO };

				qrtr_hello_answered = opening;
				qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header.from_node, QRTR_CONTROL, &hello, sizeof(hello));
			}
		} else if (control.command == QRTR_NEW_SERVER) {
			int found = -1;

			lck_mtx_lock(&qrtr_lock);
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
				if (qrtr_servers[i].there && qrtr_servers[i].node == control.words[2] && qrtr_servers[i].port == control.words[3]) {
					found = (int)i;
					break;
				}
				if (!qrtr_servers[i].there && found < 0) {
					found = (int)i;
				}
			}
			if (found >= 0) {
				qrtr_servers[found].there = true;
				qrtr_servers[found].service = control.words[0];
				qrtr_servers[found].instance = control.words[1];
				qrtr_servers[found].node = control.words[2];
				qrtr_servers[found].port = control.words[3];
			}
			lck_mtx_unlock(&qrtr_lock);
			printf("slpi: qrtr: service %u (%#x) v%u inst %u at node %u port %u\n", control.words[0], control.words[0],
			    control.words[1] & 0xff, control.words[1] >> 8, control.words[2], control.words[3]);
			qrtr_tell(control.words[0], control.words[1], control.words[2], control.words[3], true);
		} else if (control.command == QRTR_DEL_SERVER || control.command == QRTR_BYE) {
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
				bool gone;

				lck_mtx_lock(&qrtr_lock);
				gone = qrtr_servers[i].there && (control.command == QRTR_BYE ? qrtr_servers[i].node == header.from_node :
				    qrtr_servers[i].node == control.words[2] && qrtr_servers[i].port == control.words[3]);
				qrtr_servers[i].there = qrtr_servers[i].there && !gone;
				lck_mtx_unlock(&qrtr_lock);
				if (gone) {
					qrtr_tell(qrtr_servers[i].service, qrtr_servers[i].instance, qrtr_servers[i].node,
					    qrtr_servers[i].port, false);
				}
			}
		}
		return;
	}
	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		if (qrtr_ports[p].number == header.to_port && header.type == QRTR_DATA) {
			receive = qrtr_ports[p].receive;
			context = qrtr_ports[p].context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	if (receive != NULL) {
		receive(context, header.from_node, header.from_port, data + at, header.size);
	}
}

static void
qrtr_fresh(void)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			darwin_qrtr_server_t server;
			uint32_t service, instance;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number == 0 || !qrtr_ports[p].lookups[l].fresh) {
				lck_mtx_unlock(&qrtr_lock);
				continue;
			}
			qrtr_ports[p].lookups[l].fresh = false;
			server = qrtr_ports[p].server;
			service = qrtr_ports[p].lookups[l].service;
			instance = qrtr_ports[p].lookups[l].instance;
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && server != NULL; i++) {
				if (qrtr_servers[i].there && qrtr_servers[i].service == service &&
				    (instance == 0 || qrtr_servers[i].instance == instance)) {
					server(context, true, qrtr_servers[i].service, qrtr_servers[i].instance & 0xff,
					    qrtr_servers[i].instance >> 8, qrtr_servers[i].node, qrtr_servers[i].port);
				}
			}
		}
	}
}

static struct darwin_qrtr_port *
qrtr_open(darwin_qrtr_receive_t receive, darwin_qrtr_server_t server, void *context)
{
	struct darwin_qrtr_port *port = NULL;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]) && port == NULL; p++) {
		if (qrtr_ports[p].number == 0) {
			port = &qrtr_ports[p];
			bzero(port, sizeof(*port));
			port->number = qrtr_next_port++;
			port->receive = receive;
			port->server = server;
			port->context = context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	return port;
}

static int
qrtr_send(struct darwin_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > DARWIN_QRTR_MAX) {
		return EINVAL;
	}
	return qrtr_out_packet(QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

static int
qrtr_lookup(struct darwin_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	int error = ENOSPC;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned l = 0; l < 4 && error != 0 && port != NULL && port->number != 0; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].service = service;
			port->lookups[l].instance = instance != 0 ? (version & 0xff) | instance << 8 : 0;
			port->lookups[l].asked = true;
			port->lookups[l].fresh = true;
			error = 0;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	if (error == 0) {
		link_wake();
	}
	return error;
}

static void
qrtr_close(struct darwin_qrtr_port *port)
{
	struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, port ? port->number : 0 } };
	bool outside = current_thread() != link_thread_is;

	if (port == NULL || port->number == 0) {
		return;
	}
	if (outside) {
		lck_mtx_lock(&qrtr_calling);
	}
	lck_mtx_lock(&qrtr_lock);
	port->number = 0;
	lck_mtx_unlock(&qrtr_lock);
	if (outside) {
		lck_mtx_unlock(&qrtr_calling);
	}
	if (qrtr_peer != 0 && glink.channel[CHANNEL_QRTR].open) {
		qrtr_out_packet(QRTR_DEL_CLIENT, gone.words[1], qrtr_peer, QRTR_CONTROL, &gone, sizeof(gone));
	}
}

static const struct darwin_qrtr_ops slpi_qrtr_ops = {
	.open = qrtr_open, .send = qrtr_send, .lookup = qrtr_lookup, .close = qrtr_close
};

static bool
slpi_fastrpc_open(void)
{
	return glink.up && glink.channel[CHANNEL_FASTRPC].open;
}

static int
slpi_fastrpc_send(const void *message, uint32_t length)
{
	if (!slpi_fastrpc_open()) {
		return ENXIO;
	}
	return glink_send(&glink.channel[CHANNEL_FASTRPC], message, length);
}

static const struct darwin_fastrpc_ops slpi_fastrpc_ops = {
	.open = slpi_fastrpc_open,
	.send = slpi_fastrpc_send,
};

extern bool darwin_display_is_on(void) __attribute__((weak));

static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct glink_packet *packet;
	struct smp2p words, last = { 0 };
	bool gave_up = false;
	uint32_t idle_us = 1000;
	uint64_t last_smp2p_us = 0;
	uint32_t seen_smp2p = __atomic_load_n(&doorbell.smp2p, __ATOMIC_ACQUIRE);

	link_thread_is = current_thread();
	__atomic_store_n(&link_active_until, now_us() + 200000ull, __ATOMIC_RELEASE);
	while (link_wanted) {
		bool busy = false;
		uint32_t seen_wake = __atomic_load_n(&link_wakes, __ATOMIC_ACQUIRE);

		if (doorbells()) {
			busy = true;
		}
		/* Only inspect SMEM SMP2P on an SMP2P doorbell or a 2 s safety heartbeat to keep slpi-link quiet. */
		uint64_t loop_now = now_us();
		uint32_t cur_smp2p = __atomic_load_n(&doorbell.smp2p, __ATOMIC_ACQUIRE);
		if (cur_smp2p != seen_smp2p || loop_now - last_smp2p_us >= 2000000ull) {
			seen_smp2p = cur_smp2p;
			last_smp2p_us = loop_now;
			if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
				busy = true;
				last = words;
				dsp_listen(&words);
				if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
					gave_up = true;
					lck_mtx_lock(&glink_lock);
					glink.given_up = true;
					lck_mtx_unlock(&glink_lock);
					tell("slpi: link: SLPI SAYS IT HAS GIVEN UP (%#x)\n", dsp_state(&words));
					show_crash_reason();
				}
			}
		}
		for (;;) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			busy = true;
			if (from == CHANNEL_QRTR) {
				lck_mtx_lock(&qrtr_calling);
				qrtr_input(packet->data, packet->length);
				lck_mtx_unlock(&qrtr_calling);
			} else if (from == CHANNEL_FASTRPC) {
				darwin_fastrpc_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		lck_mtx_lock(&qrtr_calling);
		qrtr_fresh();
		lck_mtx_unlock(&qrtr_calling);
		if (doorbell.by_interrupt) {
			/*
			 * Shared IPCC SPI delivers every SLPI GLINK/SMP2P doorbell immediately via slpi_ipcc_rang();
			 * sleep with a slow safety heartbeat instead of polling IPCC_RECEIVED or spinning 200 ms.
			 */
			idle_us = (darwin_display_is_on != NULL && !darwin_display_is_on()) ? 500000u : 200000u;
		} else if (busy) {
			__atomic_store_n(&link_active_until, now_us() + 200000ull, __ATOMIC_RELEASE);
			idle_us = 1000;
		} else if (now_us() >= __atomic_load_n(&link_active_until, __ATOMIC_ACQUIRE)) {
			/* Stretch idle poll backoff from 50 ms (screen-on) to 100 ms (screen-off) for deep CPU sleep. */
			uint32_t max_idle_us = (darwin_display_is_on != NULL && !darwin_display_is_on()) ? 100000u : 50000u;
			idle_us = idle_us < max_idle_us ? idle_us * 2 : max_idle_us;
			if (idle_us > max_idle_us) {
				idle_us = max_idle_us;
			}
		} else {
			idle_us = 1000;
		}
		assert_wait_timeout((event_t)&link_wanted, THREAD_UNINT, idle_us, NSEC_PER_USEC);
		if (!link_wanted || __atomic_load_n(&link_wakes, __ATOMIC_ACQUIRE) != seen_wake) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			idle_us = 1000;
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	if (link_runs) {
		link_wanted = false;
		link_wake();
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	lck_mtx_lock(&qrtr_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	lck_mtx_unlock(&qrtr_lock);
	qrtr_peer = 0;
}

static bool
step_queues(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink_queues_usable(glink.ours_size, glink.theirs_size);
}

static bool
step_link(void)
{
	uint64_t began = now_us();
	thread_t thread;

	lck_mtx_lock(&glink_lock);
	glink.up = true;
	glink.broken = false;
	glink.given_up = false;
	glink.agreed = false;
	glink.features = GLINK_INTENT_REUSE;
	for (unsigned c = 0; c < CHANNELS; c++) {
		glink.channel[c].theirs = 0;
		glink.channel[c].asked = glink.channel[c].acknowledged = glink.channel[c].open = false;
		glink.channel[c].openings = glink.channel[c].our_intent_count = 0;
		bzero(glink.channel[c].their_intents, sizeof(glink.channel[c].their_intents));
	}
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = true;
	link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		return false;
	}
	thread_set_thread_name(thread, "slpi-link");
	thread_deallocate(thread);
	while (now_us() - began < 5000000ull && (!glink.agreed || !glink.channel[CHANNEL_QRTR].open || !glink.channel[CHANNEL_FASTRPC].open)) {
		sleep_ms(10);
	}
	if (!glink.channel[CHANNEL_QRTR].open) {
		tell("slpi: GLINK IPCRTR did not open (agreed=%d frpc=%d)\n", glink.agreed, glink.channel[CHANNEL_FASTRPC].open);
		return false;
	}
	tell("slpi: GLINK linked (IPCRTR=%d, fastrpc=%d)\n", glink.channel[CHANNEL_QRTR].open, glink.channel[CHANNEL_FASTRPC].open);
	return true;
}

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
};

static bool
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			tell("slpi: step %u failed (%s)\n", step, last_write);
			break;
		}
		done = step;
	}
	step = done;
	if (dsp_started && (done != last_step || !keep)) {
		dsp_shutdown("steps over");
		return false;
	}
	return done == STEPS && dsp_started;
}

static void
slpi_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();

	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	if (run_steps()) {
		tell("slpi: THE SENSOR DSP IS UP AND LINKED in %llu ms; starting FastRPC and SSC\n", (now_us() - began) / 1000);
		darwin_fastrpc_up(&slpi_fastrpc_ops);
		darwin_ssc_dsp_up(&slpi_qrtr_ops);
	}
	thread_terminate(current_thread());
}

static bool
slpi_prepare(void)
{
	const struct darwin_board *board = darwin_board();

	if (board == NULL || !darwin_board_has(DARWIN_HAS_ADSP) || board->adsp.slpi_memory == 0 ||
	    board->adsp.slpi_memory_size == 0 || board->rpmh.cmd_db == 0 || board->rpmh.rsc == 0 ||
	    board->ipc.aoss == 0 || board->ipc.ipcc == 0 || board->ipc.smem == 0 || board->ipc.smem_lock == 0) {
		return false;
	}
	rsc.phys = board->rpmh.rsc;
	aoss.phys = board->ipc.aoss;
	ipcc.phys = board->ipc.ipcc;
	smem_lock.phys = board->ipc.smem_lock;
	slpi_memory = board->adsp.slpi_memory;
	slpi_memory_size = board->adsp.slpi_memory_size;
	return true;
}

void
darwin_slpi_dsp_up(void)
{
	uint32_t sensors_on = 0, slpi_on = 1;
	thread_t thread;

	if (!slpi_prepare()) {
		return;
	}
	PE_parse_boot_argn("sensors", &sensors_on, sizeof(sensors_on));
	PE_parse_boot_argn("slpi", &slpi_on, sizeof(slpi_on));
	if (sensors_on == 0 || slpi_on == 0 || dsp_started) {
		return;
	}
	last_step = STEPS;
	keep = true;
	quiet = true;
	if (kernel_thread_start(slpi_thread, NULL, &thread) != KERN_SUCCESS) {
		return;
	}
	thread_set_thread_name(thread, "slpi-main");
	thread_deallocate(thread);
	tell("slpi: bringing up sensor DSP (SLPI)\n");
}

void
darwin_slpi_init(void)
{
	uint32_t slpi_on = 0, adsp_on = 0, sensors_on = 0;
	thread_t thread;

	if (!slpi_prepare()) {
		return;
	}
	PE_parse_boot_argn("slpi_step", &last_step, sizeof(last_step));
	PE_parse_boot_argn("slpi", &slpi_on, sizeof(slpi_on));
	PE_parse_boot_argn("adsp", &adsp_on, sizeof(adsp_on));
	PE_parse_boot_argn("sensors", &sensors_on, sizeof(sensors_on));
	if (last_step != 0) {
		if (last_step > STEPS) {
			last_step = STEPS;
		}
		keep = option("slpi_keep");
		(void)run_steps();
		if (option("slpi_return")) {
			loader_return();
		}
		return;
	}
	/* Normal boot with adsp=1 launches SLPI from adsp's whole_thread after ADSP hands over rails. */
	if (adsp_on == 1 || slpi_on != 1 || sensors_on == 0) {
		return;
	}
	last_step = STEPS;
	keep = true;
	quiet = true;
	if (kernel_thread_start(slpi_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "slpi-main");
		thread_deallocate(thread);
	}
}

void
darwin_slpi_stop(void)
{
	darwin_ssc_dsp_down();
	darwin_fastrpc_dsp_down();
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		bool down = dsp_shutdown("run ending");

		tell("slpi: SLPI is off (%s, TZ %s)\n", stopped_by_its_word ? "stopped" : "unacked", down ? "shutdown" : "FAILED");
	}
	lck_mtx_unlock(&dsp_lock);
}

void
darwin_slpi_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	dsp_shutdown("panic");
}
