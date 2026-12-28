/* Part of the loader (included by loader.c, not compiled alone): graphical dual-boot menu (HyperOS 4 / iOS 27).
 * Renders smooth TrueType text sprites, 192x192 anti-aliased logos, rounded OLED cards,
 * 10-second auto-boot countdown, Volume+/Volume- selection, Power confirmation,
 * direct PMIC SPMI hardware button polling + UEFI ConIn fallback, and safe LUN 4 GPT
 * Slot-A activation.
 */
/* bootmenu_icons.h is included directly by loader.c ahead of this file. */

#define DARWIN_UFS_BOOT_LBA      2800000ULL       /* safe 4 GiB gap between system27-full.apfs and rawlog */
#define DARWIN_UFS_PAYLOAD_MAX   (128ULL << 20)   /* up to 128 MiB standalone XNUP payload */
#define BOOTMENU_TIMEOUT_SEC     10

static inline uint32_t
bm_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	/* UEFI GOP PixelBlueGreenRedReserved8BitPerColor (0x00RRGGBB) */
	return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline void
bm_blend_px(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	if (SCREEN.base == 0 || x >= SCREEN.width || y >= SCREEN.height || a == 0) {
		return;
	}
	volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride);
	if (a == 255) {
		fb[x] = bm_rgb(r, g, b);
		return;
	}
	uint32_t dst = fb[x];
	uint32_t dr = (dst >> 16) & 0xff, dg = (dst >> 8) & 0xff, db = dst & 0xff;
	uint32_t ia = 255u - a;
	uint32_t or_ = (r * (uint32_t)a + dr * ia) / 255u;
	uint32_t og = (g * (uint32_t)a + dg * ia) / 255u;
	uint32_t ob = (b * (uint32_t)a + db * ia) / 255u;
	fb[x] = bm_rgb((uint8_t)or_, (uint8_t)og, (uint8_t)ob);
}

static void
bm_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t col)
{
	if (SCREEN.base == 0) {
		return;
	}
	for (uint32_t yy = y; yy < y + h && yy < SCREEN.height; yy++) {
		volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)yy * SCREEN.stride);
		for (uint32_t xx = x; xx < x + w && xx < SCREEN.width; xx++) {
			fb[xx] = col;
		}
	}
}

/* Rounded rectangle fill using integer circle distance */
static void
bm_fill_rrect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rad, uint32_t col)
{
	if (SCREEN.base == 0 || w == 0 || h == 0) {
		return;
	}
	if (rad * 2 > w) rad = w / 2;
	if (rad * 2 > h) rad = h / 2;
	uint32_t r2 = rad * rad;

	for (uint32_t dy = 0; dy < h; dy++) {
		uint32_t yy = y + dy;
		if (yy >= SCREEN.height) break;
		uint32_t inset = 0;
		if (dy < rad) {
			uint32_t cy = rad - dy;
			uint32_t dx = 0;
			while (dx < rad && (rad - dx) * (rad - dx) + cy * cy > r2) {
				dx++;
			}
			inset = dx;
		} else if (dy >= h - rad) {
			uint32_t cy = dy - (h - rad) + 1;
			uint32_t dx = 0;
			while (dx < rad && (rad - dx) * (rad - dx) + cy * cy > r2) {
				dx++;
			}
			inset = dx;
		}
		volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)yy * SCREEN.stride);
		uint32_t x0 = x + inset;
		uint32_t x1 = x + w - inset;
		if (x1 > SCREEN.width) x1 = SCREEN.width;
		for (uint32_t xx = x0; xx < x1; xx++) {
			fb[xx] = col;
		}
	}
}

static void
bm_draw_card(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rad, uint32_t fill, uint32_t border, uint32_t bw)
{
	bm_fill_rrect(x, y, w, h, rad, border);
	if (w > 2 * bw && h > 2 * bw) {
		bm_fill_rrect(x + bw, y + bw, w - 2 * bw, h - 2 * bw, rad > bw ? rad - bw : 0, fill);
	}
}

static void
bm_draw_alpha(uint32_t x, uint32_t y, const uint8_t *alpha, uint32_t iw, uint32_t ih, uint8_t r, uint8_t g, uint8_t b)
{
	for (uint32_t iy = 0; iy < ih; iy++) {
		for (uint32_t ix = 0; ix < iw; ix++) {
			uint8_t a = alpha[iy * iw + ix];
			if (a != 0) {
				bm_blend_px(x + ix, y + iy, r, g, b, a);
			}
		}
	}
}

static void
bm_draw_sprite(uint32_t x, uint32_t y, const struct bm_sprite *s, uint8_t r, uint8_t g, uint8_t b)
{
	bm_draw_alpha(x, y, s->alpha, s->w, s->h, r, g, b);
}

static void
bm_draw_sprite_centered(uint32_t y, const struct bm_sprite *s, uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t x = SCREEN.width > s->w ? (SCREEN.width - s->w) / 2 : 0;
	bm_draw_sprite(x, y, s, r, g, b);
}

static void
bm_flush_rows(uint32_t y, uint32_t h)
{
	if (SCREEN.base == 0 || y >= SCREEN.height || h == 0) {
		return;
	}
	if (y + h > SCREEN.height) {
		h = SCREEN.height - y;
	}
	uint64_t start = SCREEN.base + (uint64_t)y * SCREEN.stride;
	clean_dcache(start, start + (uint64_t)h * SCREEN.stride);
}

static void
bm_flush_screen(void)
{
	bm_flush_rows(0, SCREEN.height);
}

/* ---- Direct SM8350 (venus) SPMI PMIC button reader + UEFI ConIn ---- */
#define VENUS_SPMI_CORE      0x0c440000ULL
#define VENUS_SPMI_CNFG      0x0c40a000ULL
#define VENUS_SPMI_OBSERVER  0x0e600000ULL

static int bm_spmi_ready;
static int bm_pon_ch = -1, bm_volup_ch = -1;

static uint32_t
bm_mmio_rd(uint64_t addr)
{
	return *(volatile uint32_t *)(uintptr_t)addr;
}

static void
bm_mmio_wr(uint64_t addr, uint32_t val)
{
	*(volatile uint32_t *)(uintptr_t)addr = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
bm_spmi_init(void)
{
	if (!str_eq(PLAT->name, "venus")) {
		return;
	}
	uint32_t ver = bm_mmio_rd(VENUS_SPMI_CORE);
	if ((ver & 0xf0000000u) != 0x50000000u) {
		return;
	}
	uint32_t nch = bm_mmio_rd(VENUS_SPMI_CORE + 4) & 0x7ffu;
	if (nch > 512) {
		nch = 512;
	}
	/* Match drivers/board/buttons.c: pick first matching channel, overridden only by EE0-owned channel. */
	for (uint32_t ch = 0; ch < nch; ch++) {
		uint32_t w = bm_mmio_rd(VENUS_SPMI_CORE + 0x900 + 4 * ch);
		uint32_t id = (w >> 8) & 0xfffu;
		uint32_t owner = bm_mmio_rd(VENUS_SPMI_CNFG + 0x700 + 4 * ch) & 7u;
		if (id == 0x013u && (bm_pon_ch < 0 || owner == 0)) {
			bm_pon_ch = (int)ch;
		} else if (id == 0x18du && (bm_volup_ch < 0 || owner == 0)) {
			bm_volup_ch = (int)ch;
		}
	}
	bm_spmi_ready = (bm_pon_ch >= 0 || bm_volup_ch >= 0);
}

static int
bm_spmi_read1(int ch, uint8_t reg, uint8_t *out)
{
	if (ch < 0) {
		return 0;
	}
	/* Mask IRQs during the ~15 us SPMI observer read so UEFI ButtonsDxe timer IRQ cannot race on the channel. */
	uint64_t daif;
	__asm__ volatile ("mrs %0, daif\n\tmsr daifset, #2" : "=r" (daif) :: "memory");
	uint64_t base = VENUS_SPMI_OBSERVER + (uint64_t)ch * 0x80ULL;
	uint32_t cmd = (1u << 27) | ((uint32_t)reg << 4);
	bm_mmio_wr(base + 0x00, cmd);
	int ok = 0;
	for (unsigned i = 0; i < 400; i++) {
		uint32_t st = bm_mmio_rd(base + 0x08);
		if (st & 1u) {
			if ((st & 0xeu) == 0) {
				*out = (uint8_t)(bm_mmio_rd(base + 0x18) & 0xffu);
				ok = 1;
			}
			break;
		}
		__asm__ volatile ("yield");
	}
	__asm__ volatile ("msr daif, %0" :: "r" (daif) : "memory");
	return ok;
}

/* Returns bitmask: bit 0 = Power, bit 1 = VolDown, bit 2 = VolUp */
static uint32_t
bm_poll_hw_buttons(void)
{
	uint32_t mask = 0;
	uint8_t v = 0;

	if (!bm_spmi_ready) {
		return 0;
	}
	if (bm_pon_ch >= 0 && bm_spmi_read1(bm_pon_ch, 0x10, &v)) {
		if (v & 0x80u) {
			mask |= 1u;     /* Power (PMK8350 gen3 bit 7) */
		}
		if (v & 0x40u) {
			mask |= 2u;     /* Vol- / RESIN (bit 6) */
		}
	}
	if (bm_volup_ch >= 0 && bm_spmi_read1(bm_volup_ch, 0x10, &v)) {
		if ((v & 1u) == 0) {
			mask |= 4u;     /* Vol+ (PM8350 GPIO6 active-low) */
		}
	}
	return mask;
}

/* ---- Standard IEEE CRC32 for safe GPT Primary + Backup update ---- */
static uint32_t
bm_crc32(const void *data, uint64_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xffffffffu;
	for (uint64_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(crc & 1u)));
		}
	}
	return ~crc;
}

static int
bm_gpt_name_eq(const uint8_t *entry, const char *want)
{
	const uint16_t *u = (const uint16_t *)(entry + 56);
	unsigned i = 0;
	for (; want[i] != 0 && i < 36; i++) {
		if (u[i] != (uint16_t)(unsigned char)want[i]) {
			return 0;
		}
	}
	return i < 36 && u[i] == 0;
}

static int
bm_gpt_name_len(const uint8_t *entry)
{
	const uint16_t *u = (const uint16_t *)(entry + 56);
	int n = 0;
	while (n < 36 && u[n] != 0) {
		n++;
	}
	return n;
}

static int
bm_gpt_has_suffix(const uint8_t *entry, char slot_ch)
{
	const uint16_t *u = (const uint16_t *)(entry + 56);
	int n = bm_gpt_name_len(entry);
	return n >= 3 && u[n - 2] == '_' && u[n - 1] == (uint16_t)(unsigned char)slot_ch;
}

static int
bm_gpt_is_pair(const uint8_t *ea, const uint8_t *eb)
{
	const uint16_t *ua = (const uint16_t *)(ea + 56);
	const uint16_t *ub = (const uint16_t *)(eb + 56);
	int na = bm_gpt_name_len(ea), nb = bm_gpt_name_len(eb);
	if (na < 3 || na != nb) {
		return 0;
	}
	if (ua[na - 2] != '_' || ua[na - 1] != 'a' || ub[nb - 2] != '_' || ub[nb - 1] != 'b') {
		return 0;
	}
	for (int i = 0; i < na - 2; i++) {
		if (ua[i] != ub[i]) {
			return 0;
		}
	}
	return 1;
}

/*
 * Complete, idempotent Qualcomm A/B Slot-A switcher across ALL physical UFS LUNs:
 *   1. Swaps 16-byte PartitionTypeGUID on every (*_a, *_b) pair whenever *_a holds
 *      Qualcomm's INACTIVE_GUID (77036cd4-03d5-42bb-8ed1-37e5a88baa34) and *_b does not.
 *   2. Updates GPT attribute byte 6 (bits 48..55):
 *      - boot_a = 0x77 (prio=3, active=1, tries=6, succ=1), boot_b = 0x32 (prio=2, active=0, tries=6, succ=0)
 *      - other *_a partitions: set ACTIVE bit (0x04); other *_b partitions: clear ACTIVE bit (0x04)
 *   3. Recomputes and writes Primary + Backup GPT headers and entry arrays only on modified LUNs.
 */
static int
bm_switch_slot_a(void)
{
	static const efi_guid blk_guid = EFI_BLOCK_IO_GUID;
	static const uint8_t qcom_inactive_guid[16] = {
		0xd4, 0x6c, 0x03, 0x77, 0xd5, 0x03, 0xbb, 0x42,
		0x8e, 0xd1, 0x37, 0xe5, 0xa8, 0x8b, 0xaa, 0x34,
	};
	efi_handle *handles = NULL;
	uint64_t count = 0;

	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &blk_guid, NULL, &count, &handles))) {
		return 0;
	}
	uint8_t *buf = NULL;
	if (EFI_ERROR(BS->allocate_pool(EfiLoaderData, 4096 * 8, (void **)&buf))) {
		BS->free_pool(handles);
		return 0;
	}
	int found_boot = 0;
	for (uint64_t i = 0; i < count; i++) {
		efi_block_io *bio = NULL;
		if (EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio)) || bio == NULL ||
		    bio->media == NULL || bio->media->logical || !bio->media->present || bio->media->block_size != 4096) {
			continue;
		}
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, 1, 4096, buf))) {
			continue;
		}
		if (memcmp(buf, "EFI PART", 8) != 0) {
			continue;
		}
		uint32_t hsz = *(uint32_t *)(buf + 12);
		uint32_t saved_hcrc = *(uint32_t *)(buf + 16);
		uint64_t alt_lba = *(uint64_t *)(buf + 32);
		uint64_t part_lba = *(uint64_t *)(buf + 72);
		uint32_t num_parts = *(uint32_t *)(buf + 80);
		uint32_t part_sz = *(uint32_t *)(buf + 84);
		uint32_t saved_pcrc = *(uint32_t *)(buf + 88);
		if (hsz < 92 || hsz > 4096 || part_sz != 128 || num_parts == 0 || num_parts > 224) {
			continue;
		}
		*(uint32_t *)(buf + 16) = 0;
		uint32_t calc_hcrc = bm_crc32(buf, hsz);
		*(uint32_t *)(buf + 16) = saved_hcrc;
		if (calc_hcrc != saved_hcrc) {
			continue;
		}
		uint64_t ent_bytes = (uint64_t)num_parts * part_sz;
		uint64_t ent_blocks = (ent_bytes + 4095) / 4096;
		if (ent_blocks > 7) {
			continue;
		}
		uint8_t *entries = buf + 4096;
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, part_lba, ent_blocks * 4096, entries))) {
			continue;
		}
		if (bm_crc32(entries, ent_bytes) != saved_pcrc) {
			continue;
		}

		int has_boot_a = 0, has_boot_b = 0;
		for (uint32_t p = 0; p < num_parts; p++) {
			uint8_t *e = entries + (uint64_t)p * part_sz;
			if (bm_gpt_name_eq(e, "boot_a")) {
				has_boot_a = 1;
			} else if (bm_gpt_name_eq(e, "boot_b")) {
				has_boot_b = 1;
			}
		}
		if (!has_boot_a || !has_boot_b) {
			continue; /* Only modify LUN 4 (sde), matching official Qualcomm bootctl */
		}
		found_boot = 1;

		int modified = 0;
		for (uint32_t p = 0; p < num_parts; p++) {
			uint8_t *ea = entries + (uint64_t)p * part_sz;
			if (!bm_gpt_has_suffix(ea, 'a')) {
				continue;
			}
			uint8_t *eb = NULL;
			for (uint32_t q = 0; q < num_parts; q++) {
				uint8_t *cand = entries + (uint64_t)q * part_sz;
				if (bm_gpt_is_pair(ea, cand)) {
					eb = cand;
					break;
				}
			}
			if (eb == NULL) {
				continue;
			}
			/* Skip non-A/B backup pairs like bk41_a/bk41_b that do not use QCOM_INACTIVE_GUID */
			int a_inact = (memcmp(ea, qcom_inactive_guid, 16) == 0);
			int b_inact = (memcmp(eb, qcom_inactive_guid, 16) == 0);
			if (!a_inact && !b_inact) {
				continue;
			}
			/* Swap 16-byte TypeGUID back to *_a if *_a is currently INACTIVE */
			if (a_inact && !b_inact) {
				uint8_t tmp[16];
				memcpy(tmp, ea, 16);
				memcpy(ea, eb, 16);
				memcpy(eb, tmp, 16);
				modified = 1;
			}
			/* Match official bootctl: all 24 *_a get prio=3,active=1,tries=6,succ=1 (0x77),
			 * all 24 *_b get prio=2,active=0,tries=6,succ=0 (0x32). */
			uint64_t attr_a = *(uint64_t *)(ea + 48);
			uint64_t want_a = (attr_a & ~(0xffULL << 48)) | (0x77ULL << 48);
			if (attr_a != want_a) {
				*(uint64_t *)(ea + 48) = want_a;
				modified = 1;
			}
			uint64_t attr_b = *(uint64_t *)(eb + 48);
			uint64_t want_b = (attr_b & ~(0xffULL << 48)) | (0x32ULL << 48);
			if (attr_b != want_b) {
				*(uint64_t *)(eb + 48) = want_b;
				modified = 1;
			}
		}
		if (!modified) {
			continue;
		}

		uint32_t new_pcrc = bm_crc32(entries, ent_bytes);
		*(uint32_t *)(buf + 88) = new_pcrc;
		*(uint32_t *)(buf + 16) = 0;
		*(uint32_t *)(buf + 16) = bm_crc32(buf, hsz);

		if (EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, part_lba, ent_blocks * 4096, entries)) ||
		    EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, 1, 4096, buf))) {
			continue;
		}
		if (alt_lba > ent_blocks && alt_lba <= bio->media->last_block) {
			uint64_t b_part_lba = alt_lba - ent_blocks;
			*(uint64_t *)(buf + 24) = alt_lba;
			*(uint64_t *)(buf + 32) = 1;
			*(uint64_t *)(buf + 72) = b_part_lba;
			*(uint32_t *)(buf + 16) = 0;
			*(uint32_t *)(buf + 16) = bm_crc32(buf, hsz);
			(void)bio->write_blocks(bio, bio->media->media_id, b_part_lba, ent_blocks * 4096, entries);
			(void)bio->write_blocks(bio, bio->media->media_id, alt_lba, 4096, buf);
		}
		if (bio->flush_blocks != NULL) {
			(void)bio->flush_blocks(bio);
		}
	}
	BS->free_pool(buf);
	BS->free_pool(handles);

	/* Also switch UFS bBootLunEn -> 1 (Boot LUN A / xbl_a), matching official Qualcomm bootctl. */
	if (found_boot) {
		static const efi_guid card_info_guid = {
			0x85c1f7d2, 0xbce6, 0x4f31, { 0x8f, 0x4d, 0xd3, 0x7e, 0x03, 0xd0, 0x5e, 0xaa }
		};
		static const efi_guid ufs_cfg_guid = {
			0xb81bfab0, 0x0eb3, 0x4cf9, { 0x84, 0x65, 0x7f, 0xa9, 0x86, 0x36, 0x16, 0x64 }
		};
		struct bm_card_info_proto {
			uint64_t revision;
			efi_status (EFIAPI *get_card_info)(void *, void *);
			efi_status (EFIAPI *get_boot_lu)(void *, uint32_t *);
			efi_status (EFIAPI *set_boot_lu)(void *, uint32_t);
		};
		struct bm_ufs_cfg_proto {
			efi_status (EFIAPI *rw_desc)(void *, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t *, uint32_t *);
			efi_status (EFIAPI *rw_flag)(void *, uint8_t, uint8_t, uint8_t *);
			efi_status (EFIAPI *rw_attr)(void *, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t *, uint32_t *);
		};
		struct bm_card_info_proto *ci = NULL;
		if (!EFI_ERROR(BS->locate_protocol(&card_info_guid, NULL, (void **)&ci)) &&
		    ci != NULL && ci->set_boot_lu != NULL) {
			(void)ci->set_boot_lu(ci, 1);
		} else {
			struct bm_ufs_cfg_proto *uc = NULL;
			if (!EFI_ERROR(BS->locate_protocol(&ufs_cfg_guid, NULL, (void **)&uc)) &&
			    uc != NULL && uc->rw_attr != NULL) {
				uint8_t val[4] = { 0, 0, 0, 1 }; /* UFS query attribute value is big-endian u32 */
				uint32_t sz = 4;
				(void)uc->rw_attr(uc, 0 /* Write */, 0x00 /* bBootLunEn */, 0, 0, val, &sz);
			}
		}
	}
	return found_boot;
}

/* ---- Load standalone XNUP payload from UFS darwin partition at DARWIN_UFS_BOOT_LBA ---- */
static uint8_t bm_hdr_blk[4096] __attribute__((aligned(4096)));

static int
bm_load_ios_payload(void)
{
	efi_block_io *bio = partition_named("darwin");
	if (bio == NULL || bio->media == NULL || bio->media->block_size != 4096) {
		print("bootmenu: darwin partition not found\n");
		return 0;
	}
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, DARWIN_UFS_BOOT_LBA, 4096, bm_hdr_blk))) {
		print("bootmenu: failed reading XNUP header from darwin LBA %d\n", DARWIN_UFS_BOOT_LBA);
		return 0;
	}
	struct payload_header *ph = (struct payload_header *)bm_hdr_blk;
	if (ph->magic != PAYLOAD_MAGIC || ph->size == 0 || (uint64_t)ph->size + sizeof(*ph) > DARWIN_UFS_PAYLOAD_MAX) {
		print("bootmenu: no valid XNUP payload at darwin LBA %d (magic=%x size=%x)\n",
		    DARWIN_UFS_BOOT_LBA, (uint64_t)ph->magic, (uint64_t)ph->size);
		return 0;
	}
	uint64_t total = (uint64_t)ph->size + sizeof(*ph);
	uint64_t aligned = (total + 4095ULL) & ~4095ULL;
	uint64_t pages = aligned >> 12;
	uint64_t addr = 0;
	if (EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &addr))) {
		print("bootmenu: allocate_pages(%d) failed\n", pages);
		return 0;
	}
	uint64_t done = 0;
	while (done < aligned) {
		uint64_t chunk = aligned - done;
		if (chunk > (1ULL << 20)) {
			chunk = 1ULL << 20;
		}
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, DARWIN_UFS_BOOT_LBA + (done >> 12),
		    chunk, (void *)(uintptr_t)(addr + done)))) {
			print("bootmenu: UFS read error at offset %x\n", done);
			BS->free_pages(addr, pages);
			return 0;
		}
		done += chunk;
		wdt_pet();
	}
	payload_override_base = addr;
	payload_override_max = aligned;
	return 1;
}

/* Off-screen scratch strip for flicker-free countdown/status updates */
#define BM_STRIP_H 128

static uint32_t *bm_strip_buf;
static uint64_t bm_strip_pages;

static void
bm_strip_init(void)
{
	if (SCREEN.width == 0) {
		return;
	}
	uint64_t bytes = (uint64_t)SCREEN.width * BM_STRIP_H * sizeof(uint32_t);
	uint64_t pages = (bytes + 4095ULL) >> 12;
	uint64_t addr = 0;
	if (!EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &addr))) {
		bm_strip_buf = (uint32_t *)(uintptr_t)addr;
		bm_strip_pages = pages;
	}
}

static void
bm_strip_free(void)
{
	if (bm_strip_buf != NULL && bm_strip_pages != 0) {
		BS->free_pages((uint64_t)(uintptr_t)bm_strip_buf, bm_strip_pages);
		bm_strip_buf = NULL;
		bm_strip_pages = 0;
	}
}

static inline void
bm_strip_blend_px(uint32_t x, uint32_t sy, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	if (x >= SCREEN.width || sy >= BM_STRIP_H || a == 0) {
		return;
	}
	uint32_t *row = bm_strip_buf + (uint64_t)sy * SCREEN.width;
	if (a == 255) {
		row[x] = bm_rgb(r, g, b);
		return;
	}
	uint32_t dst = row[x];
	uint32_t dr = (dst >> 16) & 0xff, dg = (dst >> 8) & 0xff, db = dst & 0xff;
	uint32_t ia = 255u - a;
	row[x] = bm_rgb((uint8_t)((r * (uint32_t)a + dr * ia) / 255u),
	    (uint8_t)((g * (uint32_t)a + dg * ia) / 255u),
	    (uint8_t)((b * (uint32_t)a + db * ia) / 255u));
}

static void
bm_strip_draw_sprite(uint32_t x, uint32_t sy, const struct bm_sprite *s, uint8_t r, uint8_t g, uint8_t b)
{
	for (uint32_t iy = 0; iy < s->h; iy++) {
		for (uint32_t ix = 0; ix < s->w; ix++) {
			uint8_t a = s->alpha[iy * s->w + ix];
			if (a != 0) {
				bm_strip_blend_px(x + ix, sy + iy, r, g, b, a);
			}
		}
	}
}

static void
bm_strip_fill_rrect(uint32_t x, uint32_t sy, uint32_t w, uint32_t h, uint32_t rad, uint32_t col)
{
	if (w == 0 || h == 0) {
		return;
	}
	if (rad * 2 > w) rad = w / 2;
	if (rad * 2 > h) rad = h / 2;
	uint32_t r2 = rad * rad;
	for (uint32_t dy = 0; dy < h; dy++) {
		uint32_t yy = sy + dy;
		if (yy >= BM_STRIP_H) break;
		uint32_t inset = 0;
		if (dy < rad) {
			uint32_t cy = rad - dy, dx = 0;
			while (dx < rad && (rad - dx) * (rad - dx) + cy * cy > r2) dx++;
			inset = dx;
		} else if (dy >= h - rad) {
			uint32_t cy = dy - (h - rad) + 1, dx = 0;
			while (dx < rad && (rad - dx) * (rad - dx) + cy * cy > r2) dx++;
			inset = dx;
		}
		uint32_t *row = bm_strip_buf + (uint64_t)yy * SCREEN.width;
		uint32_t x0 = x + inset, x1 = x + w - inset;
		if (x1 > SCREEN.width) x1 = SCREEN.width;
		for (uint32_t xx = x0; xx < x1; xx++) {
			row[xx] = col;
		}
	}
}

static void
bm_strip_blit(uint32_t screen_y, uint32_t h)
{
	if (SCREEN.base == 0 || bm_strip_buf == NULL) {
		return;
	}
	if (h > BM_STRIP_H) h = BM_STRIP_H;
	uint32_t row_bytes = SCREEN.width * sizeof(uint32_t);
	for (uint32_t sy = 0; sy < h && screen_y + sy < SCREEN.height; sy++) {
		uint8_t *dst = (uint8_t *)(uintptr_t)(SCREEN.base + (uint64_t)(screen_y + sy) * SCREEN.stride);
		const uint8_t *src = (const uint8_t *)(bm_strip_buf + (uint64_t)sy * SCREEN.width);
		memcpy(dst, src, row_bytes);
	}
	bm_flush_rows(screen_y, h);
}

static void
bm_render_status(const struct bm_sprite *spr, uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t cy = SCREEN.height * 74 / 100;
	uint32_t strip_y = cy >= 16 ? cy - 16 : 0;
	uint32_t x = SCREEN.width > spr->w ? (SCREEN.width - spr->w) / 2 : 0;

	if (bm_strip_buf != NULL) {
		memset(bm_strip_buf, 0, (uint64_t)SCREEN.width * BM_STRIP_H * sizeof(uint32_t));
		bm_strip_draw_sprite(x, cy - strip_y, spr, r, g, b);
		bm_strip_blit(strip_y, BM_STRIP_H);
	} else {
		bm_fill_rect(0, strip_y, SCREEN.width, BM_STRIP_H, bm_rgb(0, 0, 0));
		bm_draw_sprite(x, cy, spr, r, g, b);
		bm_flush_rows(strip_y, BM_STRIP_H);
	}
}

static void
bm_render_cards(int sel)
{
	uint32_t W = SCREEN.width, H = SCREEN.height;
	uint32_t card_w = W > 260 ? W - 260 : W - 40;
	uint32_t card_x = (W - card_w) / 2;
	uint32_t card_h = 460;
	uint32_t gap = 96;
	uint32_t y0 = H * 22 / 100;
	uint32_t y1 = y0 + card_h + gap;

	/* Card 0: HyperOS 4 (opaque rounded rect overwrites prior selection without clearing full screen) */
	uint32_t c0_fill = (sel == 0) ? bm_rgb(15, 25, 45) : bm_rgb(13, 15, 20);
	uint32_t c0_bdr  = (sel == 0) ? bm_rgb(45, 115, 255) : bm_rgb(38, 42, 52);
	bm_draw_card(card_x, y0, card_w, card_h, 42, c0_fill, c0_bdr, sel == 0 ? 7 : 3);
	bm_draw_alpha(card_x + 84, y0 + (card_h - BOOTMENU_ICON_H) / 2,
	    bootmenu_icon_hyperos, BOOTMENU_ICON_W, BOOTMENU_ICON_H, 45, 115, 255);
	bm_draw_sprite(card_x + 340, y0 + 148, &bm_spr_hyperos,
	    sel == 0 ? 255 : 160, sel == 0 ? 255 : 165, sel == 0 ? 255 : 175);
	bm_draw_sprite(card_x + 344, y0 + 252, &bm_spr_hyperos_sub,
	    sel == 0 ? 130 : 90, sel == 0 ? 180 : 95, sel == 0 ? 255 : 108);

	/* Card 1: iOS 27 */
	uint32_t c1_fill = (sel == 1) ? bm_rgb(24, 27, 34) : bm_rgb(13, 15, 20);
	uint32_t c1_bdr  = (sel == 1) ? bm_rgb(245, 245, 252) : bm_rgb(38, 42, 52);
	bm_draw_card(card_x, y1, card_w, card_h, 42, c1_fill, c1_bdr, sel == 1 ? 7 : 3);
	bm_draw_alpha(card_x + 84, y1 + (card_h - BOOTMENU_ICON_H) / 2,
	    bootmenu_icon_apple, BOOTMENU_ICON_W, BOOTMENU_ICON_H, 250, 250, 255);
	bm_draw_sprite(card_x + 340, y1 + 148, &bm_spr_ios,
	    sel == 1 ? 255 : 160, sel == 1 ? 255 : 165, sel == 1 ? 255 : 175);
	bm_draw_sprite(card_x + 344, y1 + 252, &bm_spr_ios_sub,
	    sel == 1 ? 195 : 90, sel == 1 ? 200 : 95, sel == 1 ? 212 : 108);

	bm_flush_rows(y0, (y1 + card_h) - y0);
}

static void
bm_render_countdown(int countdown, int timer_active)
{
	uint32_t W = SCREEN.width, H = SCREEN.height;
	uint32_t card_w = W > 260 ? W - 260 : W - 40;
	uint32_t cy = H * 74 / 100;
	uint32_t strip_y = cy >= 16 ? cy - 16 : 0;
	uint32_t rel_y = cy - strip_y;

	if (bm_strip_buf != NULL) {
		memset(bm_strip_buf, 0, (uint64_t)W * BM_STRIP_H * sizeof(uint32_t));
		if (timer_active) {
			int sec = countdown < 0 ? 0 : countdown;
			uint32_t d1w = sec >= 10 ? bm_spr_digits[sec / 10]->w : 0;
			uint32_t d2w = bm_spr_digits[sec % 10]->w;
			uint32_t total_w = bm_spr_auto_pre.w + d1w + d2w + bm_spr_auto_suf.w;
			uint32_t cx = W > total_w ? (W - total_w) / 2 : 20;
			bm_strip_draw_sprite(cx, rel_y, &bm_spr_auto_pre, 145, 185, 255);
			cx += bm_spr_auto_pre.w;
			if (sec >= 10) {
				bm_strip_draw_sprite(cx, rel_y + 1, bm_spr_digits[sec / 10], 220, 235, 255);
				cx += d1w;
			}
			bm_strip_draw_sprite(cx, rel_y + 1, bm_spr_digits[sec % 10], 220, 235, 255);
			cx += d2w;
			bm_strip_draw_sprite(cx, rel_y + 7, &bm_spr_auto_suf, 145, 185, 255);

			uint32_t bar_w = card_w * 72 / 100;
			uint32_t bar_x = (W - bar_w) / 2;
			uint32_t bar_y = rel_y + 72;
			bm_strip_fill_rrect(bar_x, bar_y, bar_w, 12, 6, bm_rgb(28, 34, 48));
			uint32_t fill_w = (bar_w * (uint32_t)sec) / BOOTMENU_TIMEOUT_SEC;
			if (fill_w >= 12) {
				bm_strip_fill_rrect(bar_x, bar_y, fill_w, 12, 6, bm_rgb(45, 115, 255));
			}
		} else {
			uint32_t x = W > bm_spr_press_pwr.w ? (W - bm_spr_press_pwr.w) / 2 : 0;
			bm_strip_draw_sprite(x, rel_y, &bm_spr_press_pwr, 180, 185, 198);
		}
		bm_strip_blit(strip_y, BM_STRIP_H);
		return;
	}

	/* Fallback if strip allocation failed: clear only the narrow countdown band */
	bm_fill_rect(0, strip_y, W, BM_STRIP_H, bm_rgb(0, 0, 0));
	if (timer_active) {
		int sec = countdown < 0 ? 0 : countdown;
		uint32_t d1w = sec >= 10 ? bm_spr_digits[sec / 10]->w : 0;
		uint32_t d2w = bm_spr_digits[sec % 10]->w;
		uint32_t total_w = bm_spr_auto_pre.w + d1w + d2w + bm_spr_auto_suf.w;
		uint32_t cx = W > total_w ? (W - total_w) / 2 : 20;
		bm_draw_sprite(cx, cy, &bm_spr_auto_pre, 145, 185, 255);
		cx += bm_spr_auto_pre.w;
		if (sec >= 10) {
			bm_draw_sprite(cx, cy + 1, bm_spr_digits[sec / 10], 220, 235, 255);
			cx += d1w;
		}
		bm_draw_sprite(cx, cy + 1, bm_spr_digits[sec % 10], 220, 235, 255);
		cx += d2w;
		bm_draw_sprite(cx, cy + 7, &bm_spr_auto_suf, 145, 185, 255);

		uint32_t bar_w = card_w * 72 / 100;
		uint32_t bar_x = (W - bar_w) / 2;
		uint32_t bar_y = cy + 72;
		bm_fill_rrect(bar_x, bar_y, bar_w, 12, 6, bm_rgb(28, 34, 48));
		uint32_t fill_w = (bar_w * (uint32_t)sec) / BOOTMENU_TIMEOUT_SEC;
		if (fill_w >= 12) {
			bm_fill_rrect(bar_x, bar_y, fill_w, 12, 6, bm_rgb(45, 115, 255));
		}
	} else {
		bm_draw_sprite_centered(cy, &bm_spr_press_pwr, 180, 185, 198);
	}
	bm_flush_rows(strip_y, BM_STRIP_H);
}

static void
bm_render(int sel, int countdown, int timer_active)
{
	uint32_t W = SCREEN.width, H = SCREEN.height;

	/* Pure OLED black background (drawn once on menu entry) */
	bm_fill_rect(0, 0, W, H, bm_rgb(0, 0, 0));

	/* Smooth TrueType header */
	bm_draw_sprite_centered(H * 12 / 100, &bm_spr_header, 165, 175, 195);

	/* Cards + countdown + legend */
	bm_render_cards(sel);
	bm_render_countdown(countdown, timer_active);
	bm_draw_sprite_centered(H * 86 / 100, &bm_spr_legend, 118, 124, 138);

	bm_flush_screen();
}

/*
 * Run the dual-boot menu. Returns:
 *   0 = boot iOS 27 (payload loaded into payload_override_base)
 *   1 = fall back to USB recovery mode
 * (Selecting HyperOS 4 switches Slot A and cold-reboots directly without returning.)
 */
static int
bootmenu_run(void)
{
	bm_spmi_init();

	/* Check if Volume Up is held right at boot (3 consecutive samples) -> enter USB debug mode */
	uint32_t init_hw = bm_poll_hw_buttons();
	if ((init_hw & 4u) && (bm_poll_hw_buttons() & 4u) && (bm_poll_hw_buttons() & 4u)) {
		bm_fill_rect(0, 0, SCREEN.width, SCREEN.height, bm_rgb(0, 0, 0));
		bm_render_status(&bm_spr_usb, 255, 210, 80);
		BS->stall(600000);
		return 1;
	}

	/* Drain any stale ConIn keys */
	if (ST->con_in != NULL && ST->con_in->read_key_stroke != NULL) {
		efi_input_key k;
		while (!EFI_ERROR(ST->con_in->read_key_stroke(ST->con_in, &k))) {
		}
	}

	int sel = 0;            /* 0 = HyperOS 4 (default), 1 = iOS 27 */
	int timer_active = 1;
	int last_sec = BOOTMENU_TIMEOUT_SEC;
	uint64_t t0 = READ_SYSREG(CNTVCT_EL0);
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0);
	if (freq == 0) {
		freq = 19200000ULL;
	}

	bm_strip_init();
	bm_render(sel, last_sec, timer_active);

	/* 3-sample (60 ms) hardware debounce; prevents transient SPMI/arbiter glitches */
	uint32_t stable_hw = init_hw;
	uint32_t cand_hw = init_hw;
	int cand_cnt = 0;

	for (;;) {
		wdt_pet();

		int toggle = 0, confirm = 0;

		/* 1. Direct hardware buttons via SPMI (debounced rising edge) */
		if (bm_spmi_ready) {
			uint32_t raw_hw = bm_poll_hw_buttons();
			if (raw_hw == cand_hw) {
				if (cand_cnt < 3) {
					cand_cnt++;
				}
			} else {
				cand_hw = raw_hw;
				cand_cnt = 1;
			}
			if (cand_cnt >= 3 && cand_hw != stable_hw) {
				uint32_t rising = cand_hw & ~stable_hw;
				stable_hw = cand_hw;
				if (rising & (2u | 4u)) {
					toggle = 1;
				}
				if (rising & 1u) {
					confirm = 1;
				}
			}
		}

		/* 2. UEFI SimpleTextInput: drain when SPMI is active to prevent double-triggers; act only as fallback */
		if (ST->con_in != NULL && ST->con_in->read_key_stroke != NULL) {
			efi_input_key k;
			while (!EFI_ERROR(ST->con_in->read_key_stroke(ST->con_in, &k))) {
				if (!bm_spmi_ready) {
					if (k.scan_code == 1 || k.scan_code == 2) {
						toggle = 1;
					} else if (k.unicode_char == '\r' || k.unicode_char == '\n' || k.unicode_char == ' ') {
						confirm = 1;
					}
				}
			}
		}

		if (toggle) {
			sel ^= 1;
			timer_active = 0;
			bm_render_cards(sel);
			bm_render_countdown(0, 0);
		}

		if (timer_active) {
			uint64_t elapsed = (READ_SYSREG(CNTVCT_EL0) - t0) / freq;
			int rem = BOOTMENU_TIMEOUT_SEC - (int)elapsed;
			if (rem <= 0) {
				sel = 0;
				confirm = 1;
			} else if (rem != last_sec) {
				last_sec = rem;
				bm_render_countdown(last_sec, 1);
			}
		}

		if (confirm) {
			if (sel == 0) {
				bm_render_status(&bm_spr_sw_a, 80, 155, 255);
				if (!bm_switch_slot_a()) {
					bm_render_status(&bm_spr_err_slot, 255, 90, 90);
					bm_strip_free();
					BS->stall(2000000);
					return 1;
				}
				bm_strip_free();
				BS->stall(150000);
				ST->rt->reset_system(0 /* EfiResetCold */, 0, 0, NULL);
				for (;;) {
					BS->stall(100000);
				}
			} else {
				bm_render_status(&bm_spr_load_ios, 240, 242, 248);
				if (bm_load_ios_payload()) {
					bm_strip_free();
					bm_fill_rect(0, 0, SCREEN.width, SCREEN.height, bm_rgb(0, 0, 0));
					bm_draw_alpha((SCREEN.width - BOOTMENU_ICON_W) / 2,
					    (SCREEN.height - BOOTMENU_ICON_H) / 2,
					    bootmenu_icon_apple, BOOTMENU_ICON_W, BOOTMENU_ICON_H, 255, 255, 255);
					bm_flush_screen();
					screen_quiet = 1;
					return 0;
				}
				bm_render_status(&bm_spr_err_ios, 255, 90, 90);
				bm_strip_free();
				BS->stall(2000000);
				return 1;
			}
		}

		BS->stall(20000);
	}
}
