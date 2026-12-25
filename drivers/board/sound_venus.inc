
extern bool darwin_display_is_on(void) __attribute__((weak));

static bool venus_playback_muted;
static uint32_t venus_playback_secs;
static volatile bool venus_system_running, venus_pcm_running;
static struct darwin_cs35_image venus_system_images[2];

static bool
venus_stream_on(uint16_t port, uint32_t backend_rate)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, port, 0xffff, ADM_TOPOLOGY_NONE, 2, ADM_BITS, backend_rate,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	struct darwin_apr_answer answer;

	if (!command("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		return false;
	}
	mapped = true;
	map_handle = answer.words[0];
	if (!command("a device path to the port", APR_SVC_ADM, port,
	    ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: the device path: REFUSED: %s\n", darwin_apr_status_name(answer.words[0]));
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;
	route.copp[0] = (uint16_t)copp;
	if (!command("the stream, opened for writing: 16-bit linear PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0, NULL)) {
		return false;
	}
	stream_open = true;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0, NULL) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz, left and right", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0, NULL) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL);
}

static bool
venus_stream_off(void)
{
	stream_off();
	return true;
}

struct afe_slot_mapping_v2 {
	uint32_t version;
	uint16_t channels, bits;
	uint32_t align;
	uint16_t offsets[32];
} __attribute__((packed));

static bool
venus_afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + sizeof(struct afe_slot_mapping_v2)];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(p + 1, data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, (uint32_t)(16 + sizeof(*p) + size), 0, NULL);
}

/* Venus DTBO's TERT TDM active states, with mux selectors from SM8350 pinctrl. */
static const struct {
	unsigned gpio, function;
	bool output_high;
} venus_tdm_pins[] = {
	{ 120, 1, true }, { 122, 1, true }, { 121, 1, false }, { 124, 3, false },
};

static volatile uint32_t *
venus_tdm_pin(vm_offset_t tlmm, unsigned index)
{
	return (volatile uint32_t *)(tlmm + 0x1000u * venus_tdm_pins[index].gpio);
}

static bool venus_system_pcm(uint16_t port, uint32_t backend_rate);

static bool
venus_afe_session(const struct darwin_cs35_image *images)
{
	enum { port = 0x9020, group_id = 0x9120, slots = 8, rate = 96000, bits = 24 };
	const struct afe_group_tdm group = {
		.version = 1, .group = group_id,
		.ports = { port, 0x9022, PORT_INVALID, PORT_INVALID, PORT_INVALID,
		           PORT_INVALID, PORT_INVALID, PORT_INVALID },
		.channels = slots, .rate = rate, .bits = SLOT_BITS, .slots = slots, .slot_bits = SLOT_BITS,
		.slot_mask = (1u << slots) - 1,
	};
	const struct afe_tdm tdm = {
		.version = 1, .channels = 2, .rate = rate, .bits = bits, .sync_source = 1,
		.slots = slots, .invert_sync = 1, .data_delay = 1, .slot_bits = SLOT_BITS,
		.slot_mask = (1u << slots) - 1,
	};
	struct afe_slot_mapping_v2 mapping = { .version = 2, .channels = 2, .bits = bits, .offsets = { 0, 4 } };
	struct afe_clock_set clock = { 1, 0x204, rate * slots * SLOT_BITS, CLOCK_INVERT_COUPLE_NO, 0, 1 };
	struct afe_group_enable enable = { group_id, 1 };
	const uint16_t device[2] = { port, 0 };
	bool stopped = false, group_off = false;
	vm_offset_t pin_map;
	uint32_t saved_cfg[sizeof(venus_tdm_pins) / sizeof(venus_tdm_pins[0])];
	uint32_t saved_out[sizeof(venus_tdm_pins) / sizeof(venus_tdm_pins[0])];

	if ((pin_map = ml_io_map_unmappable(tlmm.phys, 0x100000u, VM_WIMG_IO)) == 0) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(venus_tdm_pins) / sizeof(venus_tdm_pins[0]); i++) {
		volatile uint32_t *pin = venus_tdm_pin(pin_map, i);
		saved_cfg[i] = pin[0];
		saved_out[i] = pin[1] & 2;
		if (venus_tdm_pins[i].output_high) {
			pin[1] = 2;
		}
		pin[0] = (3u << 6) | (venus_tdm_pins[i].function << 2) |
		    (venus_tdm_pins[i].output_high ? 1u << 9 : 0);
	}
	for (unsigned i = 2; i < sizeof(mapping.offsets) / sizeof(mapping.offsets[0]); i++) {
		mapping.offsets[i] = PORT_INVALID;
	}

	/* Stock order: clock, group configuration and enable, then port parameters. */
	bool clock_on = afe_service_param("Venus TERT TDM 24.576 MHz clock, on", AFE_MODULE_CLOCK_SET,
	    AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
	bool group_configured = clock_on && afe_service_param("Venus TERT TDM RX group 0x9120, 96 kHz",
	    AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG, &group, sizeof(group));
	bool group_on = group_configured && afe_service_param("Venus TERT TDM group, on", AFE_MODULE_GROUP_DEVICE,
	    AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable, sizeof(enable));
	bool configured = group_on &&
	    venus_afe_port_param("Venus TERT TDM port 0x9020, stereo 24-bit", port, AFE_MODULE_AUDIO_DEV_INTERFACE,
	        AFE_PARAM_ID_TDM_CONFIG, &tdm, sizeof(tdm)) &&
	    venus_afe_port_param("Venus TERT TDM slots 0 and 1 (v2)", port, AFE_MODULE_TDM,
	        AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG, &mapping, sizeof(mapping));
	bool started = configured && command("Venus TERT TDM port, start", APR_SVC_AFE, 0,
	    AFE_PORT_CMD_DEVICE_START, device, sizeof(device), 0, NULL);

	bool amps_open = !stopping && started && darwin_speaker_cs35_digital_open(images);
	bool transferred = started && amps_open && !stopping && venus_system_pcm(port, rate);
	bool amplifiers_closed = darwin_speaker_cs35_digital_close();

	if (group_on) {
		stopped = command("Venus TERT TDM port, stop", APR_SVC_AFE, 0,
		    AFE_PORT_CMD_DEVICE_STOP, device, sizeof(device), 0, NULL);
	}
	if (clock_on) {
		enable.enable = 0;
		group_off = afe_service_param("Venus TERT TDM group, off", AFE_MODULE_GROUP_DEVICE,
		    AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable, sizeof(enable));
	}
	clock.enable = 0;
	bool clock_off = afe_service_param("Venus TERT TDM clock, off", AFE_MODULE_CLOCK_SET,
	    AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
	bool pins_restored = true;
	for (unsigned i = 0; i < sizeof(venus_tdm_pins) / sizeof(venus_tdm_pins[0]); i++) {
		volatile uint32_t *pin = venus_tdm_pin(pin_map, i);
		pin[1] = saved_out[i];
		pin[0] = saved_cfg[i];
		pins_restored &= pin[0] == saved_cfg[i] && (pin[1] & 2) == saved_out[i];
	}
	ml_io_unmap(pin_map, 0x100000u);
	say("venus sound: TDM pin restore %s\n", pins_restored ? "verified" : "failed");
	return transferred && amplifiers_closed && stopped && group_off && clock_off && pins_restored;
}



static const uint32_t venus_dma_offsets[] = {
	SMMU_CB_TCR2, SMMU_CB_TCR, SMMU_CB_TTBR0, SMMU_CB_TTBR0 + 4,
	SMMU_CB_TTBR1, SMMU_CB_TTBR1 + 4, SMMU_CB_MAIR0, SMMU_CB_MAIR1,
};

struct venus_dma_snapshot {
	uint32_t cbar, cba2r, regs[sizeof(venus_dma_offsets) / sizeof(venus_dma_offsets[0])];
};

static struct venus_dma_snapshot venus_dma_saved;

static inline void
venus_dsb_sy(void)
{
#if defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	OSMemoryBarrier();
#endif
}

/* Restore even if space_on() failed after writing the context. */
static bool
venus_dma_restore(const struct venus_dma_snapshot *saved)
{
	bool restored = true;
	uint32_t cbar = SMMU_CBAR(space.context), cba2r = SMMU_CBA2R(space.context);
	uint32_t fsr = rd(apps_smmu_context.base + SMMU_CB_FSR);

	put(&apps_smmu, "smr", SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu, "s2cr", SMMU_S2CR(space.match), space.old_s2cr);
	venus_dsb_sy();
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	if (fsr & SMMU_FSR_ALL) {
		put(&apps_smmu_context, "fsr", SMMU_CB_FSR, fsr & SMMU_FSR_ALL);
	}
	/* Invalidate our ASID while the bank still has its AArch64 format. */
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			restored = false;
			break;
		}
		sleep_ms(1);
	}
	/* Restore the original register interpretation before writing its saved values. */
	put(&apps_smmu_second, "saved cba2r", cba2r, saved->cba2r);
	put(&apps_smmu_second, "saved cbar", cbar, saved->cbar);
	for (unsigned i = 0; i < sizeof(venus_dma_offsets) / sizeof(venus_dma_offsets[0]); i++) {
		put(&apps_smmu_context, "saved context register", venus_dma_offsets[i], saved->regs[i]);
	}
	put(&apps_smmu_context, "saved sctlr", SMMU_CB_SCTLR, space.old_sctlr);
	venus_dsb_sy();
	for (unsigned i = 0; i < sizeof(venus_dma_offsets) / sizeof(venus_dma_offsets[0]); i++) {
		uint32_t value = rd(apps_smmu_context.base + venus_dma_offsets[i]);
		if (value != saved->regs[i]) {
			say("sound: Venus CB%u register %#x restored %#x, expected %#x\n",
			    space.context, venus_dma_offsets[i], value, saved->regs[i]);
			restored = false;
		}
	}
	uint32_t final_cbar = rd(apps_smmu_second.base + cbar);
	/* Firmware may retain its exact stage-1 default on an inactive empty bank. */
	bool cbar_parked = saved->cbar == 0 && final_cbar == SMMU_CBAR_STAGE_1;
	restored &= (final_cbar == saved->cbar || cbar_parked) &&
	    (rd(apps_smmu_context.base + SMMU_CB_FSR) & SMMU_FSR_ALL) == 0 &&
	    rd(apps_smmu_second.base + cba2r) == saved->cba2r &&
	    rd(apps_smmu_context.base + SMMU_CB_SCTLR) == space.old_sctlr &&
	    rd(apps_smmu.base + SMMU_SMR(space.match)) == space.old_smr &&
	    rd(apps_smmu.base + SMMU_S2CR(space.match)) == space.old_s2cr;
	space.on = false;
	say("sound: Venus SID 0x1801, CB%u rollback: %s; CBAR %#x -> %#x; FSR %#x -> %#x\n",
	    space.context, restored ? (cbar_parked ? "verified inactive" : "verified exact") : "mismatch",
	    saved->cbar, final_cbar, fsr, rd(apps_smmu_context.base + SMMU_CB_FSR));
	return restored && !(fsr & SMMU_FSR_ALL);
}

static bool
venus_dma_prepare(struct venus_dma_snapshot *saved)
{
	if (space_users || !space_find() || space.passed || space.page != 4096 ||
	    space.old_smr != 0 || space.old_s2cr != 0x200ff ||
	    rd(apps_smmu_context.base + SMMU_CB_SCTLR) != space.old_sctlr) {
		say("sound: Venus DMA prepare refused (users=%#x passed=%d page=%u smr=%#x s2cr=%#x)\n",
		    space_users, space.passed ? 1 : 0, space.page, space.old_smr, space.old_s2cr);
		return false;
	}
	uint32_t cb_fsr = rd(apps_smmu_context.base + SMMU_CB_FSR);
	uint32_t sg_fsr = rd(apps_smmu.base + SMMU_SGFSR);
	if (cb_fsr != 0 || sg_fsr != 0) {
		/* Unrelated streams or boot-chain leftovers on shared apps_smmu may leave FSR/SGFSR non-zero
		 * while CB8 itself is inactive (SCTLR=0, SMR=0); space_on() clears CB_FSR before enabling. */
		say("sound: Venus CB%u note: pre-existing cb_fsr=%#x sgfsr=%#x on shared apps_smmu\n",
		    space.context, cb_fsr, sg_fsr);
	}
	saved->cbar = get(&apps_smmu_second, "saved cbar", SMMU_CBAR(space.context));
	saved->cba2r = get(&apps_smmu_second, "saved cba2r", SMMU_CBA2R(space.context));
	for (unsigned i = 0; i < sizeof(venus_dma_offsets) / sizeof(venus_dma_offsets[0]); i++) {
		saved->regs[i] = rd(apps_smmu_context.base + venus_dma_offsets[i]);
	}
	/* A parked bank with a foreign table still belongs to firmware; if space.tables != 0
	 * (mic used this bank earlier) or a prior Darwin boot in the same loader session used it,
	 * space_off() leaves TTBR0 parked with ASID == space.context while SCTLR=0 and SMR=0. */
	uint64_t own_ttbr0 = space.tables != 0 ? (kvtophys(space.tables) | (uint64_t)space.context << 48) : 0;
	uint64_t saved_ttbr0 = (uint64_t)saved->regs[3] << 32 | saved->regs[2];
	bool ttbr0_ok = saved_ttbr0 == 0 ||
	    (own_ttbr0 != 0 ? saved_ttbr0 == own_ttbr0 : (saved_ttbr0 >> 48) == space.context);
	if ((saved->cbar != 0 && saved->cbar != SMMU_CBAR_STAGE_1) ||
	    (saved->cba2r != 0 && saved->cba2r != SMMU_CBA2R_64_BIT) ||
	    !ttbr0_ok || saved->regs[4] || saved->regs[5]) {
		say("sound: Venus CB%u unexpected state (cbar=%#x cba2r=%#x regs=%#x %#x %#x %#x)\n",
		    space.context, saved->cbar, saved->cba2r,
		    saved->regs[2], saved->regs[3], saved->regs[4], saved->regs[5]);
		return false;
	}
	return rd(apps_smmu.base + SMMU_SMR(space.match)) == space.old_smr &&
	       rd(apps_smmu.base + SMMU_S2CR(space.match)) == space.old_s2cr;
}

static bool
venus_dma_restore_saved(void)
{
	return venus_dma_restore(&venus_dma_saved);
}

static bool
venus_dma_acquire(void)
{
	lck_mtx_lock(&darwin_smmu_lock);
	if (!venus_dma_prepare(&venus_dma_saved)) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	venus_dma_rollback_fn = venus_dma_restore_saved;
	bool got = shared_get(0);
	bool available = got &&
	    (rd(apps_smmu_second.base + SMMU_CBA2R(space.context)) & 1) &&
	    (rd(apps_smmu_second.base + SMMU_CBAR(space.context)) & 0x30000) == 0x10000 &&
	    (rd(apps_smmu_context.base + SMMU_CB_TTBR0 + 4) & 0x00ffffff) ==
	    ((uint32_t)((kvtophys(space.tables) | (uint64_t)space.context << 48) >> 32) & 0x00ffffff);
	if (!available) {
		if (got) {
			shared_put(0);
		} else {
			if (space.tables != 0) {
				venus_dma_restore(&venus_dma_saved);
				space.found = false;
			}
			venus_dma_rollback_fn = NULL;
		}
	}
	lck_mtx_unlock(&darwin_smmu_lock);
	return available;
}

/* Restore Venus SMMU only once the last shared audio/mic user releases CB8. */
static bool
venus_dma_release(void)
{
	lck_mtx_lock(&darwin_smmu_lock);
	shared_put(0);
	uint32_t remaining = space_users;
	bool restored = remaining != 0 || venus_dma_last_restored;
	lck_mtx_unlock(&darwin_smmu_lock);
	if (remaining != 0) {
		say("sound: Venus SID 0x1801, CB%u rollback deferred while space_users=%#x\n",
		    space.context, remaining);
	}
	return restored;
}

/* Drain completions on the PCM owner, including while the independent
 * amplifier worker finishes a bounded shutdown. */
static bool
venus_system_refill(uint32_t *pending, uint32_t *submitted, uint32_t *done,
    uint64_t *progress, uint32_t *startup_underflows)
{
	uint32_t back = returned & *pending;
	if (!back) return true;
	OSBitAndAtomic(~back, &returned);
	*pending &= ~back;
	*progress = now_us();
	if (*done == 0) *startup_underflows = underflows;
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!(back & (1u << p))) continue;
		(*done)++;
		period_fill_darwin(p);
		if (!period_write(p)) return false;
		*pending |= 1u << p;
		(*submitted)++;
	}
	return true;
}

/* System PCM; stereo stock output control runs on its own I2C worker. */
static bool
venus_system_pcm(uint16_t port, uint32_t backend_rate)
{
	bool completed = false, closed = false, worker_started = false;
	uint32_t output_extra = 0;
	uint32_t pending = 0, submitted = 0, done = 0, generation = 0, startup_underflows = 0;
	uint32_t ceiling = 24;
	uint64_t began, progress;

	if (!venus_dma_acquire()) return false;
	venus_physical_route = true;
	PE_parse_boot_argn("venus_output_below", &ceiling, sizeof(ceiling));
	venus_output_ceiling = ceiling > 816 ? 816 : ceiling;
	venus_guard_below = DARWIN_GUARD_SILENT;
	darwin_guard_configure(true, 0);
	say("sound: Venus physical sample guard enabled, unity gain, minimum extra attenuation %u eighth-dB\n",
	    venus_output_ceiling);
	venus_pcm_running = true;
	ring_head = ring_tail = 0;
	fed_frames = silent_frames = darwin_frames = 0;
	venus_nonzero_frames = venus_muted_frames = 0;
	venus_darwin_underflows = venus_ring_hold = venus_ring_empty = venus_amp_hold = 0;
	venus_ring_primed = false;
	last_sound_us = 0;
	venus_playback_muted = true;
	returned = written_done = write_errors = underflows = 0;
	darwin_adsp_apr_events(events);
	if (!venus_stream_on(port, backend_rate)) goto out;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill_darwin(p);
		if (!period_write(p)) goto out;
		pending |= 1u << p;
		submitted++;
	}
	if (!darwin_speaker_cs35_digital_safe()) goto out;
	if (!darwin_speaker_cs35_output_start()) goto out;
	darwin_speaker_cs35_output_request(true, 0, true);
	worker_started = true;
	darwin_audio_set_sink("Venus stock protected output", darwin_sink);
	say("sound: Venus stock PCM sink ready, asynchronous amplifier owner\n");
	began = progress = now_us();
	bool stream_paused = false, post_resume_startup = false;
	__atomic_store_n(&venus_stream_paused, false, __ATOMIC_RELEASE);
	while (!stopping && (!venus_playback_secs || now_us() - began < (uint64_t)venus_playback_secs * 1000000u)) {
		uint64_t now = now_us();
		uint32_t extra, next_generation;
		bool muted, alive;

		if (darwin_audio_volume(&extra, &muted, &next_generation) && next_generation != generation) {
			generation = next_generation;
			venus_playback_muted = muted;
			output_extra = extra;
			say("sound: Venus stock volume request generation %u, muted=%u, attenuation=%u eighth-dB\n",
			    generation, muted, extra);
		}
		/* A writer on another CPU may publish a timestamp newer than this loop's snapshot. */
		uint64_t sounded = __atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE);
		bool display_on = darwin_display_is_on == NULL || darwin_display_is_on();
		uint64_t quiet_limit = display_on ? QUIET_BEFORE_OFF_US : QUIET_SCREEN_OFF_US;
		/* Keep amps powered cleanly (muted) through the boot chime window so charging chime fires with haptic. */
		bool boot_warm = display_on && (now - began < 35000000u) && (sounded == 0 || now - sounded < quiet_limit);
		bool want_active = boot_warm || (!venus_playback_muted && sounded != 0 &&
		    (sounded > now || now - sounded < quiet_limit));
		if (!darwin_speaker_cs35_output_status(&alive) || !alive) goto out;
		darwin_speaker_cs35_output_request(want_active, output_extra, venus_playback_muted);

		bool settled_silent = !want_active && !darwin_speaker_cs35_output_audible() && !boot_warm &&
		    (sounded == 0 || (now > sounded && now - sounded >= quiet_limit + 1000000ull));
		if (settled_silent) {
			if (!stream_paused) {
				/* Pause ASM/ADM silent PCM while keeping 24.576 MHz TDM BCLK intact for CS35L41. */
				venus_stream_off();
				pending = 0;
				returned = 0;
				stream_paused = true;
				__atomic_store_n(&venus_stream_paused, true, __ATOMIC_RELEASE);
				say("sound: Venus system PCM paused while silent\n");
			}
			uint64_t seen_sound = sounded;
			assert_wait_timeout((event_t)&last_sound_us, THREAD_UNINT, 2000, NSEC_PER_MSEC);
			if (stopping || __atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE) != seen_sound) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			progress = now_us();
			continue;
		}
		if (stream_paused) {
			__atomic_store_n(&venus_stream_paused, false, __ATOMIC_RELEASE);
			returned = 0;
			pending = 0;
			if (!venus_stream_on(port, backend_rate)) goto out;
			for (unsigned p = 0; p < PERIODS; p++) {
				period_fill_darwin(p);
				if (!period_write(p)) goto out;
				pending |= 1u << p;
				submitted++;
			}
			startup_underflows = underflows;
			/*
			 * Invariant: ADSP ASM commonly emits one initial underflow right after venus_stream_on()
			 * resumes from silent pause. Absorb underflows until the first resumed buffer completes,
			 * otherwise the check below would permanently tear down the Venus PCM sink (no sound!).
			 */
			post_resume_startup = true;
			progress = now_us();
			stream_paused = false;
			say("sound: Venus system PCM resumed\n");
		}
		uint32_t done_before = done;
		if (!venus_system_refill(&pending, &submitted, &done, &progress, &startup_underflows)) goto out;
		if (post_resume_startup && done != done_before) {
			startup_underflows = underflows;
			post_resume_startup = false;
		}
		if (write_errors || (done != 0 && !post_resume_startup && underflows > startup_underflows) ||
		    now_us() - progress > 1000000u) {
			say("sound: Venus system PCM lost progress, writes=%u underflows=%u/%u\n", write_errors, startup_underflows, underflows);
			goto out;
		}
		assert_wait_timeout((event_t)&returned, THREAD_UNINT, 20, NSEC_PER_MSEC);
		if (stopping || (returned & pending) != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	completed = true;
out:
	__atomic_store_n(&venus_stream_paused, false, __ATOMIC_RELEASE);
	/* Detach under audio_lock before the ring or DMA ownership is released. */
	darwin_audio_set_sink("nothing", NULL);
	bool paused;
	if (worker_started) {
		darwin_speaker_cs35_output_stop();
		uint64_t stop_began = now_us();
		for (;;) {
			bool alive;
			bool good = darwin_speaker_cs35_output_status(&alive);
			if (!alive) {
				paused = good;
				break;
			}
			if (now_us() - stop_began > 3000000u) {
				say("sound: Venus amplifier worker did not release I2C within 3 s; quiescing\n");
				darwin_speaker_quiesce();
				paused = false;
				break;
			}
			if (!venus_system_refill(&pending, &submitted, &done, &progress, &startup_underflows))
				darwin_speaker_cs35_digital_cancel();
			sleep_ms(1);
		}
	} else {
		paused = darwin_speaker_cs35_digital_running(false);
	}
	closed = venus_stream_off();
	darwin_adsp_apr_events(NULL);
	bool restored = venus_dma_release();
	venus_pcm_running = false;
	venus_guard_below = DARWIN_GUARD_SILENT;
	venus_physical_route = false;
	say("sound: Venus system PCM: submitted %u, completed %u, source frames %llu, fed %llu, silence %llu, "
	    "write errors %u, underflows startup/steady %u/%u\n", submitted, done, darwin_frames, fed_frames, silent_frames,
	    write_errors, startup_underflows, underflows - startup_underflows);
	say("sound: Venus system samples: nonzero frames %llu, muted source frames %llu, darwin ring underflows %u\n",
	    venus_nonzero_frames, venus_muted_frames, venus_darwin_underflows);
	guard_say(" at Venus physical session end", false);
	say("sound: Venus system teardown: PAUSE %s, APR close %s, DMA restore %s\n",
	    paused ? "verified" : "failed", closed ? "verified" : "failed", restored ? "verified" : "failed");
	return completed && paused && closed && restored && !write_errors;
}

static void
venus_system_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool ready = venus_afe_session(venus_system_images);
	say("sound: Venus system session %s\n", ready ? "passed" : "failed");
	venus_system_running = false;
	thread_terminate(current_thread());
}

