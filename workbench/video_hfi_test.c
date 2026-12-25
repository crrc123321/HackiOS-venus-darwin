// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Host unit tests for drivers/board/video_hfi_gen1.h (Qualcomm VPU 2.0 HFI Gen1 queue & packet wire logic).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../drivers/board/video_hfi_gen1.h"

static uint8_t fake_dma[VIDEO_HFI_DMA_TOTAL_BYTES];

static void
test_rings_init_and_basic_io(void)
{
	struct video_hfi_ring rings[VIDEO_HFI_Q_COUNT];
	struct video_hfi_sys_init_pkt init_pkt;
	struct video_hfi_sys_get_prop_pkt ver_pkt;
	struct video_hfi_sys_set_u32_prop_pkt pwr_pkt;
	uint8_t out[256];
	int n;

	memset(fake_dma, 0xaa, sizeof(fake_dma));
	video_hfi_rings_init(fake_dma, 0x25800000u, rings);

	const struct video_hfi_qtable *qt = (const struct video_hfi_qtable *)(fake_dma + VIDEO_HFI_OFF_QTBL);
	assert(qt->hdr.version == 0);
	assert(qt->hdr.size == 192u);
	assert(qt->hdr.qhdr0_offset == 24u);
	assert(qt->hdr.qhdr_size == 56u);
	assert(qt->hdr.num_q == 3u);
	assert(qt->hdr.num_active_q == 3u);

	assert(qt->qhdr[0].status == 1u);
	assert(qt->qhdr[0].start_addr == 0x25800000u + VIDEO_HFI_OFF_CMDQ);
	assert(qt->qhdr[0].type == (VIDEO_HFI_QHDR_DEFAULT_TYPE | 0u));
	assert(qt->qhdr[0].q_size == VIDEO_HFI_RING_BYTES / 4u);
	assert(qt->qhdr[0].rx_req == 1u);
	assert(qt->qhdr[1].rx_req == 1u);
	assert(qt->qhdr[2].rx_req == 0u);

	uint32_t sfr_sz = 0;
	memcpy(&sfr_sz, fake_dma + VIDEO_HFI_OFF_SFR, 4u);
	assert(sfr_sz == VIDEO_HFI_SFR_BYTES);

	/* Empty pop returns 0 */
	assert(video_hfi_ring_pop(&rings[VIDEO_HFI_Q_MSG], out, sizeof(out)) == 0);

	/* Push & pop three commands on CMDQ */
	video_hfi_build_sys_init(&init_pkt);
	video_hfi_build_sys_get_image_version(&ver_pkt);
	video_hfi_build_sys_power_plane_ctrl(&pwr_pkt, true);

	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &init_pkt, sizeof(init_pkt)));
	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &ver_pkt, sizeof(ver_pkt)));
	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &pwr_pkt, sizeof(pwr_pkt)));

	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(init_pkt));
	assert(memcmp(out, &init_pkt, sizeof(init_pkt)) == 0);

	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(ver_pkt));
	assert(memcmp(out, &ver_pkt, sizeof(ver_pkt)) == 0);

	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(pwr_pkt));
	assert(memcmp(out, &pwr_pkt, sizeof(pwr_pkt)) == 0);

	assert(video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out)) == 0);
}

static void
test_ring_wraparound_and_full(void)
{
	struct video_hfi_ring rings[VIDEO_HFI_Q_COUNT];
	uint32_t pkt[64]; /* 256 bytes */
	uint32_t out[64];

	video_hfi_rings_init(fake_dma, 0x25800000u, rings);

	/* Advance indices near end of 64 KiB ring (65536 - 100 = 65436 -> 16359 dwords) */
	rings[VIDEO_HFI_Q_MSG].qhdr->read_idx = (VIDEO_HFI_RING_BYTES - 100u) / 4u;
	rings[VIDEO_HFI_Q_MSG].qhdr->write_idx = (VIDEO_HFI_RING_BYTES - 100u) / 4u;

	pkt[0] = sizeof(pkt);
	pkt[1] = VIDEO_HFI_MSG_SYS_INIT;
	for (uint32_t i = 2; i < 64; i++) {
		pkt[i] = 0x1000u + i;
	}

	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_MSG], pkt, sizeof(pkt)));
	assert(rings[VIDEO_HFI_Q_MSG].qhdr->write_idx == (sizeof(pkt) - 100u) / 4u);

	int n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_MSG], out, sizeof(out));
	assert(n == (int)sizeof(pkt));
	assert(memcmp(out, pkt, sizeof(pkt)) == 0);
	assert(rings[VIDEO_HFI_Q_MSG].qhdr->read_idx == rings[VIDEO_HFI_Q_MSG].qhdr->write_idx);

	/* Fill ring until full (255 x 256B = 65280B fits, 256th would collide with read_idx) */
	rings[VIDEO_HFI_Q_CMD].qhdr->read_idx = 0;
	rings[VIDEO_HFI_Q_CMD].qhdr->write_idx = 0;
	for (unsigned i = 0; i < 255; i++) {
		assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], pkt, sizeof(pkt)));
	}
	assert(!video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], pkt, sizeof(pkt)));
}

static void
test_parsers(void)
{
	/* SYS_INIT_DONE with codecs, a false 0x1010/0 dimension word, and real max_sessions=16 */
	uint32_t init_msg[] = {
		11u * 4u,
		VIDEO_HFI_MSG_SYS_INIT,
		VIDEO_HFI_ERR_NONE,
		3u,
		VIDEO_HFI_PROP_PARAM_CODEC_SUPPORTED,
		VIDEO_HFI_CODEC_H264 | VIDEO_HFI_CODEC_MPEG1 | VIDEO_HFI_CODEC_MPEG2 |
		    VIDEO_HFI_CODEC_VP8 | VIDEO_HFI_CODEC_HEVC | VIDEO_HFI_CODEC_VP9,
		VIDEO_HFI_CODEC_H264 | VIDEO_HFI_CODEC_VP8 | VIDEO_HFI_CODEC_HEVC | VIDEO_HFI_CODEC_HEIC,
		0x1010u, /* 4112-px capability value followed by 0 step: must not shadow MAX_SESSIONS */
		0u,
		VIDEO_HFI_PROP_PARAM_MAX_SESSIONS,
		16u,
	};
	struct video_hfi_sys_caps caps;
	assert(video_hfi_parse_sys_init_done((const uint8_t *)init_msg, sizeof(init_msg), &caps));
	assert(caps.error_type == VIDEO_HFI_ERR_NONE);
	assert(caps.have_codecs);
	assert(caps.dec_codecs == 0x701au);
	assert(caps.enc_codecs == 0xb002u);
	assert(caps.have_max_sessions && caps.max_sessions == 16u);

	/* IMAGE_VERSION with embedded NULs */
	uint8_t ver_msg[sizeof(struct video_hfi_msg_sys_prop_hdr) + 128u];
	memset(ver_msg, 0, sizeof(ver_msg));
	struct video_hfi_msg_sys_prop_hdr vh = {
		.hdr = { .size = sizeof(ver_msg), .pkt_type = VIDEO_HFI_MSG_SYS_PROPERTY_INFO },
		.num_properties = 1u,
		.property = VIDEO_HFI_PROP_SYS_IMAGE_VERSION,
	};
	memcpy(ver_msg, &vh, sizeof(vh));
	memcpy(ver_msg + sizeof(vh), "vfw-vpu.2.0\0LA.UM.9.14\0release", 31u);

	char ver_str[128];
	assert(video_hfi_parse_image_version(ver_msg, sizeof(ver_msg), ver_str, sizeof(ver_str)));
	assert(strcmp(ver_str, "vfw-vpu.2.0 LA.UM.9.14 release") == 0);
}

int
main(void)
{
	test_rings_init_and_basic_io();
	test_ring_wraparound_and_full();
	test_parsers();
	printf("video_hfi_test: all tests passed\n");
	return 0;
}
