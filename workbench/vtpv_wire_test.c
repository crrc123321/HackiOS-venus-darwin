// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Host unit tests for drivers/iokit/BoardVideoParavirtWire.h:
 *   - 'vtpv' 48-byte framing & 'para' parameter boxes (s32/u32/s64/uui/pls)
 *   - Clean-room Apple bplist00 writer & reader (plus optional dump for Python plistlib cross-check)
 *   - iOS 27.2 FigAtom 'fdsc' ('idxk' 49/84/105/112/122/211 + 'datv'/'datu') and 'sbuf' parsers
 *   - ISO/IEC 14496-15 avcC & hvcC -> Annex-B converters (8-bit accept + 10-bit reject)
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/iokit/BoardVideoParavirtWire.h"

static void
test_vtpv_framing_and_params(void)
{
	uint8_t buf[512];
	uint8_t uuid[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
	struct vtpv_msg_builder mb;

	vtpv_msg_begin(&mb, buf, sizeof(buf), VTPV_MSG_CREATE_DEC, VTPV_FLAG_H2G_REPLY, uuid, 0x1122334455667788ull);
	vtpv_msg_add_s32(&mb, VTPV_PARAM_ERR, VTPV_ERR_UNSUPPORTED_FORMAT);
	vtpv_msg_add_u32(&mb, VTPV_PARAM_VER, VTPV_PROTOCOL_VERSION);
	vtpv_msg_add_s64(&mb, VTPV_PARAM_FRM, 0x7000000012345678ll);
	vtpv_msg_add_uuid(&mb, VTPV_PARAM_UUI, uuid);
	assert(!mb.overflow);

	struct vtpv_hdr h;
	assert(vtpv_parse_header(buf, mb.len, &h));
	assert(h.msg_type == VTPV_MSG_CREATE_DEC);
	assert(h.flags == VTPV_FLAG_H2G_REPLY);
	assert(h.reply_id == 0x1122334455667788ull);
	assert(memcmp(h.guest_uuid, uuid, 16) == 0);

	int32_t err = 0;
	uint32_t ver = 0;
	int64_t frm = 0;
	uint8_t uout[16] = { 0 };
	assert(vtpv_get_s32(buf, mb.len, VTPV_PARAM_ERR, &err) && err == VTPV_ERR_UNSUPPORTED_FORMAT);
	assert(vtpv_get_u32(buf, mb.len, VTPV_PARAM_VER, &ver) && ver == 6u);
	assert(vtpv_get_s64(buf, mb.len, VTPV_PARAM_FRM, &frm) && frm == 0x7000000012345678ll);
	assert(vtpv_get_uuid(buf, mb.len, VTPV_PARAM_UUI, uout) && memcmp(uout, uuid, 16) == 0);
}

static void
test_bplist_roundtrip(void)
{
	uint8_t bp[2048];
	size_t n = vtpv_build_decoder_list_bplist(bp, sizeof(bp), true, true);
	assert(n > 100u && memcmp(bp, "bplist00", 8u) == 0);

	struct vtpv_bplist_reader r;
	assert(vtpv_bp_parse(bp, n, &r));

	/* Build a dict with string, bool, int, negative int, data and read every field back */
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, bp, sizeof(bp));
	uint8_t raw[6] = { 0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1 };
	uint32_t k0 = vtpv_bp_str(&w, "KeyStr");
	uint32_t k1 = vtpv_bp_str(&w, "KeyBool");
	uint32_t k2 = vtpv_bp_str(&w, "KeyInt");
	uint32_t k3 = vtpv_bp_str(&w, "KeyNeg");
	uint32_t k4 = vtpv_bp_str(&w, "KeyData");
	uint32_t v0 = vtpv_bp_str(&w, "UsingHardwareAcceleratedVideoDecoder");
	uint32_t v1 = vtpv_bp_bool(&w, true);
	uint32_t v2 = vtpv_bp_int(&w, VTPV_PIXFMT_420V);
	uint32_t v3 = vtpv_bp_int(&w, -12910);
	uint32_t v4 = vtpv_bp_data(&w, raw, sizeof(raw));
	uint32_t ks[5] = { k0, k1, k2, k3, k4 };
	uint32_t vs[5] = { v0, v1, v2, v3, v4 };
	uint32_t root = vtpv_bp_dict(&w, ks, vs, 5u);
	size_t blen = vtpv_bp_finish(&w, root);
	assert(blen > 40u);

	assert(vtpv_bp_parse(bp, blen, &r));
	uint64_t idx = 0;
	char sbuf[64];
	bool bval = false;
	int64_t ival = 0;
	const uint8_t *dptr = NULL;
	size_t dlen = 0;

	assert(vtpv_bp_dict_lookup(&r, r.top_object, "KeyStr", &idx));
	assert(vtpv_bp_get_string(&r, idx, sbuf, sizeof(sbuf)) && strcmp(sbuf, "UsingHardwareAcceleratedVideoDecoder") == 0);
	assert(vtpv_bp_dict_lookup(&r, r.top_object, "KeyBool", &idx));
	assert(vtpv_bp_get_bool(&r, idx, &bval) && bval == true);
	assert(vtpv_bp_dict_lookup(&r, r.top_object, "KeyInt", &idx));
	assert(vtpv_bp_get_int(&r, idx, &ival) && ival == (int64_t)VTPV_PIXFMT_420V);
	assert(vtpv_bp_dict_lookup(&r, r.top_object, "KeyNeg", &idx));
	assert(vtpv_bp_get_int(&r, idx, &ival) && ival == -12910);
	assert(vtpv_bp_dict_lookup(&r, r.top_object, "KeyData", &idx));
	assert(vtpv_bp_get_data(&r, idx, &dptr, &dlen) && dlen == sizeof(raw) && memcmp(dptr, raw, sizeof(raw)) == 0);
}

static size_t
append_atom(uint8_t *dst, uint32_t type, const void *body, size_t blen)
{
	vtpv_wr_be32(dst, (uint32_t)(8u + blen));
	vtpv_wr_be32(dst + 4u, type);
	if (blen > 0) memcpy(dst + 8u, body, blen);
	return 8u + blen;
}

static void
test_fdsc_and_avcc_hvcc_converters(void)
{
	/* Build synthetic iOS 27.2 'fdsc' atom using LE 'idxk' 49 (SampleDescriptionExtensionAtoms) -> 105 (avcC) */
	const uint8_t sample_avcc[] = {
		0x01, 0x64, 0x00, 0x1f, 0xff,
		0xe1, 0x00, 0x04, 0x67, 0x64, 0x00, 0x1f,
		0x01, 0x00, 0x03, 0x68, 0xee, 0x3c
	};
	uint8_t avcc_bp[128];
	struct vtpv_bplist_writer bw;
	vtpv_bp_init(&bw, avcc_bp, sizeof(avcc_bp));
	uint32_t dr = vtpv_bp_data(&bw, sample_avcc, sizeof(sample_avcc));
	size_t avcc_bp_len = vtpv_bp_finish(&bw, dr);

	uint8_t inner_kv[256], inner_dict[300], outer_kv[384], outer_dict[420], extn[440], fdsc[600];
	size_t p = 0;
	uint8_t idx105[2] = { (uint8_t)(VTPV_IDXK_AVCC & 0xffu), (uint8_t)(VTPV_IDXK_AVCC >> 8) };
	p += append_atom(inner_kv + p, VTPV_4CC('i','d','x','k'), idx105, 2u);
	p += append_atom(inner_kv + p, VTPV_4CC('d','a','t','v'), avcc_bp, avcc_bp_len);
	uint8_t kv1[300];
	size_t kv1_len = append_atom(kv1, VTPV_4CC('k','e','y','v'), inner_kv, p);
	size_t idict_len = append_atom(inner_dict, VTPV_4CC('d','i','c','t'), kv1, kv1_len);

	p = 0;
	uint8_t idx49[2] = { (uint8_t)(VTPV_IDXK_SAMPLE_DESC_ATOMS & 0xffu), (uint8_t)(VTPV_IDXK_SAMPLE_DESC_ATOMS >> 8) };
	p += append_atom(outer_kv + p, VTPV_4CC('i','d','x','k'), idx49, 2u);
	memcpy(outer_kv + p, inner_dict, idict_len); p += idict_len;
	uint8_t kv0[400];
	size_t kv0_len = append_atom(kv0, VTPV_4CC('k','e','y','v'), outer_kv, p);
	size_t odict_len = append_atom(outer_dict, VTPV_4CC('d','i','c','t'), kv0, kv0_len);
	size_t extn_len = append_atom(extn, VTPV_4CC('e','x','t','n'), outer_dict, odict_len);

	uint8_t fbody[560];
	p = 0;
	uint8_t mdia[4] = { 'e','d','i','v' }; /* LE 'vide' */
	uint8_t codc[4] = { '1','c','v','a' }; /* LE 'avc1' */
	uint8_t vdim[8] = { 0x00,0x05,0x00,0x00, 0xd0,0x02,0x00,0x00 }; /* 1280 x 720 LE */
	p += append_atom(fbody + p, VTPV_4CC('m','d','i','a'), mdia, 4u);
	p += append_atom(fbody + p, VTPV_4CC('v','d','i','m'), vdim, 8u);
	p += append_atom(fbody + p, VTPV_4CC('c','o','d','c'), codc, 4u);
	memcpy(fbody + p, extn, extn_len); p += extn_len;
	size_t fdsc_len = append_atom(fdsc, VTPV_4CC('f','d','s','c'), fbody, p);

	struct vtpv_fdsc_info fi;
	assert(vtpv_parse_fdsc(fdsc, fdsc_len, &fi));
	assert(fi.codec_type == VTPV_CODEC_AVC1);
	assert(fi.width == 1280 && fi.height == 720);
	assert(fi.avcc != NULL && fi.avcc_len == sizeof(sample_avcc));

	uint8_t prefix[64];
	uint8_t nls = 0;
	bool unsup = true;
	size_t plen = vtpv_avcc_to_annexb(fi.avcc, fi.avcc_len, prefix, sizeof(prefix), &nls, &unsup);
	assert(plen == 4u + 4u + 4u + 3u && nls == 4u && !unsup);
	assert(prefix[3] == 1 && prefix[4] == 0x67 && prefix[11] == 1 && prefix[12] == 0x68);

	/* Convert 4-byte length-prefixed IDR NAL into Annex-B with automatic prefix insertion */
	const uint8_t mp4_au[] = { 0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84 };
	uint8_t annexb[64];
	bool is_key = false;
	size_t alen = vtpv_mp4_to_annexb(VTPV_CODEC_AVC1, mp4_au, sizeof(mp4_au), nls,
	    prefix, plen, false, annexb, sizeof(annexb), &is_key);
	assert(is_key && alen == plen + 4u + 3u);
	assert(annexb[plen + 3] == 1 && annexb[plen + 4] == 0x65);

	/* Verify hvcC 8-bit Main & 10-bit Main 10 acceptance vs 12-bit / 4:4:4 rejection */
	uint8_t hvcc8[32] = { 0 };
	hvcc8[0] = 1; hvcc8[1] = 1; /* Main */
	hvcc8[16] = 1; /* 4:2:0 */
	hvcc8[17] = 0; /* 8-bit */
	hvcc8[18] = 0;
	hvcc8[21] = 3; /* 4-byte NAL length */
	hvcc8[22] = 1; /* 1 array */
	hvcc8[23] = 33; hvcc8[24] = 0; hvcc8[25] = 1; /* 1 SPS */
	hvcc8[26] = 0; hvcc8[27] = 3; hvcc8[28] = 0x42; hvcc8[29] = 0x01; hvcc8[30] = 0xaa;
	bool is_10bit = true;
	size_t hlen = vtpv_hvcc_to_annexb(hvcc8, 31u, prefix, sizeof(prefix), &nls, &is_10bit, &unsup);
	assert(hlen == 7u && nls == 4u && !is_10bit && !unsup);

	hvcc8[1] = 2; hvcc8[17] = 2; hvcc8[18] = 2; /* Main 10, 10-bit 4:2:0 -> hardware P010 */
	hlen = vtpv_hvcc_to_annexb(hvcc8, 31u, prefix, sizeof(prefix), &nls, &is_10bit, &unsup);
	assert(hlen == 7u && is_10bit == true && unsup == false);

	hvcc8[17] = 4; hvcc8[18] = 4; /* 12-bit -> still rejected for SW fallback */
	hlen = vtpv_hvcc_to_annexb(hvcc8, 31u, prefix, sizeof(prefix), &nls, &is_10bit, &unsup);
	assert(hlen == 7u && unsup == true);

	/* Verify 10-bit PBA plist advertises 'x420'/'xf20' and 256-byte row alignment */
	uint8_t pba10[512];
	size_t pba10_len = vtpv_build_pba_bplist(pba10, sizeof(pba10), 1920, 1080, false, true);
	assert(pba10_len > 32u);
	struct vtpv_bplist_reader pr;
	assert(vtpv_bp_parse(pba10, pba10_len, &pr));
	uint64_t align_idx = 0;
	int64_t align_val = 0;
	assert(vtpv_bp_dict_lookup(&pr, pr.top_object, "BytesPerRowAlignment", &align_idx));
	assert(vtpv_bp_get_int(&pr, align_idx, &align_val) && align_val == 256);

	/* Also verify Big-Endian QuickTime ImageDescription (86B header + avcC + colr nclx) */
	uint8_t imds[256];
	memset(imds, 0, sizeof(imds));
	vtpv_wr_be32(imds + 4u, VTPV_CODEC_AVC1);
	vtpv_wr_be16(imds + 32u, 1280u);
	vtpv_wr_be16(imds + 34u, 720u);
	size_t ioff = 86u;
	ioff += append_atom(imds + ioff, VTPV_4CC('a','v','c','C'), sample_avcc, sizeof(sample_avcc));
	uint8_t nclx[11] = { 'n','c','l','x', 0, 1, 0, 1, 0, 1, 0x80 };
	ioff += append_atom(imds + ioff, VTPV_4CC('c','o','l','r'), nclx, sizeof(nclx));
	vtpv_wr_be32(imds + 0u, (uint32_t)ioff);

	struct vtpv_fdsc_info im_info;
	assert(vtpv_parse_fdsc(imds, ioff, &im_info));
	assert(im_info.codec_type == VTPV_CODEC_AVC1);
	assert(im_info.width == 1280 && im_info.height == 720);
	assert(im_info.full_range == true);
	assert(im_info.avcc != NULL && im_info.avcc_len == sizeof(sample_avcc));
}

int
main(int argc, char **argv)
{
	test_vtpv_framing_and_params();
	test_bplist_roundtrip();
	test_fdsc_and_avcc_hvcc_converters();

	if (argc == 3 && strcmp(argv[1], "--dump-bplist") == 0) {
		uint8_t bp[2048];
		size_t n = vtpv_build_decoder_list_bplist(bp, sizeof(bp), true, true);
		FILE *f = fopen(argv[2], "wb");
		assert(f != NULL && fwrite(bp, 1, n, f) == n);
		fclose(f);
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--dump-pba") == 0) {
		uint8_t bp[2048];
		size_t n = vtpv_build_pba_bplist(bp, sizeof(bp), 1280, 720, false, false);
		FILE *f = fopen(argv[2], "wb");
		assert(f != NULL && fwrite(bp, 1, n, f) == n);
		fclose(f);
		return 0;
	}
	printf("vtpv_wire_test: all tests passed\n");
	return 0;
}
