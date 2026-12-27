// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Host unit tests for drivers/board/video_hfi_gen1.h:
 *   - HFI Gen1 queue table, lockless ring wrap-around & full detection
 *   - System & session packet builders and response/event parsers (SYS_INIT_DONE, IMAGE_VERSION, SEQ_CHANGED)
 *   - SM8350 VPU 2.0 NV12/QC08C/BIN/SCRATCH_1/PERSIST buffer size equations
 *   - Freestanding H.264 Baseline I_PCM test bitstream generator (optionally decoded with FFmpeg libavcodec)
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_LIBAVCODEC
#include <libavcodec/avcodec.h>
#endif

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

	assert(video_hfi_ring_pop(&rings[VIDEO_HFI_Q_MSG], out, sizeof(out)) == 0);

	video_hfi_build_sys_init(&init_pkt);
	video_hfi_build_sys_get_image_version(&ver_pkt);
	video_hfi_build_sys_power_plane_ctrl(&pwr_pkt, true);

	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &init_pkt, sizeof(init_pkt)));
	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &ver_pkt, sizeof(ver_pkt)));
	assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], &pwr_pkt, sizeof(pwr_pkt)));

	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(init_pkt) && memcmp(out, &init_pkt, sizeof(init_pkt)) == 0);
	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(ver_pkt) && memcmp(out, &ver_pkt, sizeof(ver_pkt)) == 0);
	n = video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out));
	assert(n == (int)sizeof(pwr_pkt) && memcmp(out, &pwr_pkt, sizeof(pwr_pkt)) == 0);
	assert(video_hfi_ring_pop(&rings[VIDEO_HFI_Q_CMD], out, sizeof(out)) == 0);
}

static void
test_ring_wraparound_and_full(void)
{
	struct video_hfi_ring rings[VIDEO_HFI_Q_COUNT];
	uint32_t pkt[64];
	uint32_t out[64];

	video_hfi_rings_init(fake_dma, 0x25800000u, rings);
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
	assert(n == (int)sizeof(pkt) && memcmp(out, pkt, sizeof(pkt)) == 0);
	assert(rings[VIDEO_HFI_Q_MSG].qhdr->read_idx == rings[VIDEO_HFI_Q_MSG].qhdr->write_idx);

	rings[VIDEO_HFI_Q_CMD].qhdr->read_idx = 0;
	rings[VIDEO_HFI_Q_CMD].qhdr->write_idx = 0;
	for (unsigned i = 0; i < 255; i++) {
		assert(video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], pkt, sizeof(pkt)));
	}
	assert(!video_hfi_ring_push(&rings[VIDEO_HFI_Q_CMD], pkt, sizeof(pkt)));
}

static void
test_parsers_and_session_builders(void)
{
	uint32_t init_msg[] = {
		11u * 4u,
		VIDEO_HFI_MSG_SYS_INIT,
		VIDEO_HFI_ERR_NONE,
		3u,
		VIDEO_HFI_PROP_PARAM_CODEC_SUPPORTED,
		VIDEO_HFI_CODEC_H264 | VIDEO_HFI_CODEC_MPEG1 | VIDEO_HFI_CODEC_MPEG2 |
		    VIDEO_HFI_CODEC_VP8 | VIDEO_HFI_CODEC_HEVC | VIDEO_HFI_CODEC_VP9,
		VIDEO_HFI_CODEC_H264 | VIDEO_HFI_CODEC_VP8 | VIDEO_HFI_CODEC_HEVC | VIDEO_HFI_CODEC_HEIC,
		0x1010u,
		0u,
		VIDEO_HFI_PROP_PARAM_MAX_SESSIONS,
		16u,
	};
	struct video_hfi_sys_caps caps;
	assert(video_hfi_parse_sys_init_done((const uint8_t *)init_msg, sizeof(init_msg), &caps));
	assert(caps.error_type == VIDEO_HFI_ERR_NONE);
	assert(caps.have_codecs && caps.dec_codecs == 0x701au && caps.enc_codecs == 0xb002u);
	assert(caps.have_max_sessions && caps.max_sessions == 16u);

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

	/* Synthetic HFI_EVENT_SESSION_SEQUENCE_CHANGED with size, dpb_counts, and crop */
	uint8_t seq_buf[256];
	uint32_t pos = sizeof(struct video_hfi_msg_event_hdr);
	uint32_t ptype;

	ptype = VIDEO_HFI_PROP_PARAM_FRAME_SIZE;
	memcpy(seq_buf + pos, &ptype, 4u); pos += 4u;
	struct video_hfi_framesize fs = { .buffer_type = VIDEO_HFI_BUF_OUTPUT2, .width = 1920u, .height = 1080u };
	memcpy(seq_buf + pos, &fs, sizeof(fs)); pos += sizeof(fs);

	ptype = VIDEO_HFI_PROP_PARAM_VDEC_DPB_COUNTS;
	memcpy(seq_buf + pos, &ptype, 4u); pos += 4u;
	struct video_hfi_dpb_counts dpb = { .max_dpb_count = 8u, .max_ref_frames = 4u, .fw_min_count = 7u };
	memcpy(seq_buf + pos, &dpb, sizeof(dpb)); pos += sizeof(dpb);

	ptype = VIDEO_HFI_INDEX_EXTRADATA_INPUT_CROP;
	memcpy(seq_buf + pos, &ptype, 4u); pos += 4u;
	struct video_hfi_extradata_crop cr = { .size = sizeof(cr), .left = 0, .top = 0, .width = 1920u, .height = 1080u };
	memcpy(seq_buf + pos, &cr, sizeof(cr)); pos += sizeof(cr);

	struct video_hfi_msg_event_hdr eh = {
		.hdr = { .size = pos, .pkt_type = VIDEO_HFI_MSG_EVENT_NOTIFY },
		.session_id = 0x101u,
		.event_id = VIDEO_HFI_EVENT_SESSION_SEQ_CHANGED,
		.event_data1 = VIDEO_HFI_EVENT_SEQ_INSUFFICIENT,
		.event_data2 = 3u,
	};
	memcpy(seq_buf, &eh, sizeof(eh));

	struct video_hfi_seq_info si;
	assert(video_hfi_parse_seq_changed(seq_buf, pos, &si));
	assert(si.have_size && si.width == 1920u && si.height == 1080u);
	assert(si.fw_min_count == 7u);
	assert(si.have_crop && si.crop_width == 1920u && si.crop_height == 1080u);

	/* Sanity check session packet builders */
	struct video_hfi_session_open_pkt op;
	video_hfi_build_session_open(&op, 1u, VIDEO_HFI_CODEC_H264);
	assert(op.shdr.hdr.size == 20u && op.shdr.hdr.pkt_type == VIDEO_HFI_CMD_SYS_SESSION_INIT);
	assert(op.session_domain == VIDEO_HFI_SESSION_TYPE_DEC && op.session_codec == VIDEO_HFI_CODEC_H264);

	struct video_hfi_session_etb_pkt etb;
	video_hfi_build_session_etb(&etb, 1u, 0x25a00000u, 65536u, 1234u, 7u, 0x0000000100000002ull, 0u);
	assert(etb.shdr.hdr.size == 60u && etb.time_stamp_hi == 1u && etb.time_stamp_lo == 2u);
	assert(etb.packet_buffer == 0x25a00000u && etb.filled_len == 1234u && etb.input_tag == 7u);

	struct video_hfi_session_ftb_pkt ftb;
	video_hfi_build_session_ftb(&ftb, 1u, 1u, 0x25b00000u, 1048576u, 3u);
	assert(ftb.shdr.hdr.size == 44u && ftb.stream_id == 1u && ftb.output_tag == 3u);
}

static void
test_vpu2_buffer_sizes(void)
{
	struct video_vpu2_nv12_geom g;

	/* 256x128: y_stride=256, y_scan=128, uv_stride=256, uv_scan=64 -> 49152 (exact 4 KiB multiple) */
	video_vpu2_nv12_layout(256u, 128u, &g);
	assert(g.y_stride == 256u && g.y_scanlines == 128u && g.uv_stride == 256u && g.uv_scanlines == 64u);
	assert(g.total_bytes == 49152u);

	/* 1920x1080: y_stride=1920, y_scan=1088, uv_scan=544 -> 3133440 -> aligned 4K = 3133440 */
	video_vpu2_nv12_layout(1920u, 1080u, &g);
	assert(g.y_stride == 1920u && g.y_scanlines == 1088u && g.uv_scanlines == 544u);
	assert(g.total_bytes == 3133440u);

	uint32_t qc08 = video_vpu2_qc08c_size(1920u, 1080u);
	assert(qc08 > g.total_bytes && (qc08 & 0xfffu) == 0);

	/* H.264 & HEVC internal buffer formulas */
	assert(video_vpu2_persist_size(VIDEO_HFI_CODEC_H264) >= 400000u);
	assert(video_vpu2_persist_size(VIDEO_HFI_CODEC_HEVC) >= 350000u);
	assert(video_vpu2_bin_size(VIDEO_HFI_CODEC_H264, 1920u, 1080u, 4u) >= 8u * 1024u * 1024u);
	assert(video_vpu2_bin_size(VIDEO_HFI_CODEC_HEVC, 1920u, 1080u, 4u) >= 8u * 1024u * 1024u);
	assert(video_vpu2_scratch1_size(VIDEO_HFI_CODEC_H264, 1920u, 1080u, 16u, 4u) >= 4u * 1024u * 1024u);
	assert(video_vpu2_scratch1_size(VIDEO_HFI_CODEC_HEVC, 1920u, 1080u, 16u, 4u) >= 4u * 1024u * 1024u);

	/* 10-bit P010 & TP10 UBWC DPB geometry checks (1280x720 and 1920x1080) */
	struct video_vpu2_nv12_geom p10;
	video_vpu2_p010_layout(1280u, 720u, &p10);
	assert(p10.y_stride == 2560u && p10.y_scanlines == 736u);
	assert(p10.uv_stride == 2560u && p10.uv_scanlines == 368u);
	assert(p10.total_bytes == video_align_up(2560u * (736u + 368u), 4096u));
	uint32_t tp10_720 = video_vpu2_tp10_ubwc_size(1280u, 720u);
	uint32_t tp10_1080 = video_vpu2_tp10_ubwc_size(1920u, 1080u);
	assert(tp10_720 > video_vpu2_qc08c_size(1280u, 720u));
	assert(tp10_1080 > video_vpu2_qc08c_size(1920u, 1080u));
	struct video_hfi_session_set_constraints_pkt p10c;
	video_hfi_build_session_set_p010_constraints(&p10c, 0x101u);
	assert(p10c.info.plane[0].stride_multiples == 256u && p10c.info.plane[1].stride_multiples == 256u);
}

static void
test_h264_ipcm_generator(void)
{
	const uint32_t w = 256u, h = 128u;
	uint8_t *bs = (uint8_t *)malloc(128u * 1024u);
	assert(bs != NULL);

	for (uint32_t fi = 0; fi < 2u; fi++) {
		uint32_t len = video_h264_build_ipcm_frame(bs, 128u * 1024u, w, h, fi);
		assert(len > 49152u && len < 65536u);
		/* Verify Annex-B start code & SPS/PPS/IDR headers */
		assert(bs[0] == 0 && bs[1] == 0 && bs[2] == 0 && bs[3] == 1 && bs[4] == 0x67u);

#ifdef HAVE_LIBAVCODEC
		const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
		assert(codec != NULL);
		AVCodecContext *ctx = avcodec_alloc_context3(codec);
		assert(ctx != NULL && avcodec_open2(ctx, codec, NULL) == 0);
		AVPacket *pkt = av_packet_alloc();
		AVFrame *frm = av_frame_alloc();
		assert(pkt != NULL && frm != NULL);

		pkt->data = bs;
		pkt->size = (int)len;
		assert(avcodec_send_packet(ctx, pkt) == 0);
		assert(avcodec_send_packet(ctx, NULL) == 0);
		int rc = avcodec_receive_frame(ctx, frm);
		assert(rc == 0);
		assert(frm->width == (int)w && frm->height == (int)h);
		assert(frm->format == AV_PIX_FMT_YUV420P);

		/* Convert FFmpeg YUV420P into Qualcomm-aligned NV12 and run bit-exact verifier */
		struct video_vpu2_nv12_geom g;
		video_vpu2_nv12_layout(w, h, &g);
		uint8_t *nv12 = (uint8_t *)calloc(1, g.total_bytes);
		assert(nv12 != NULL);
		for (uint32_t y = 0; y < h; y++) {
			memcpy(nv12 + y * g.y_stride, frm->data[0] + y * frm->linesize[0], w);
		}
		for (uint32_t y = 0; y < h / 2u; y++) {
			uint8_t *dst_uv = nv12 + g.y_bytes + y * g.uv_stride;
			for (uint32_t x = 0; x < w / 2u; x++) {
				dst_uv[2u * x]      = frm->data[1][y * frm->linesize[1] + x];
				dst_uv[2u * x + 1u] = frm->data[2][y * frm->linesize[2] + x];
			}
		}
		uint32_t bad = video_h264_verify_ipcm_nv12(nv12, w, h, g.y_stride, g.y_scanlines, g.uv_stride, fi);
		assert(bad == 0);
		free(nv12);
		av_frame_free(&frm);
		av_packet_free(&pkt);
		avcodec_free_context(&ctx);
#endif
	}
	free(bs);
}

int
main(void)
{
	test_rings_init_and_basic_io();
	test_ring_wraparound_and_full();
	test_parsers_and_session_builders();
	test_vpu2_buffer_sizes();
	test_h264_ipcm_generator();
#ifdef HAVE_LIBAVCODEC
	printf("video_hfi_test: all tests + FFmpeg libavcodec H.264 I_PCM bit-exact decode PASSED\n");
#else
	printf("video_hfi_test: all tests passed\n");
#endif
	return 0;
}
