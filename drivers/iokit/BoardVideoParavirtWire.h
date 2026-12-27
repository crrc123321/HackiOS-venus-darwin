// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * Clean-room freestanding wire protocol, binary plist (bplist00), FigAtom
 * (CMFormatDescription / CMSampleBuffer), and ISO/IEC 14496-15 (avcC/hvcC -> Annex-B)
 * codec for AppleVideoToolboxParavirtualizationDriver (iOS 27.2 protocol v6).
 *
 * Intentionally has zero XNU dependencies so every parser and serializer can be
 * exhaustively unit-tested on the build host (including against Python plistlib).
 */
#ifndef _IOKIT_BOARD_VIDEO_PARAVIRT_WIRE_H
#define _IOKIT_BOARD_VIDEO_PARAVIRT_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- FourCC helpers --------------------------------------------------------------------- */

#define VTPV_4CC(a, b, c, d) \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
	 ((uint32_t)(uint8_t)(c) << 8)  | ((uint32_t)(uint8_t)(d)))

/* Protocol version observed in iOS 27.2 (24B119) VideoToolbox.framework */
#define VTPV_PROTOCOL_VERSION           6u

/* 48-byte 'vtpv' top-level header box */
#define VTPV_HDR_SIZE                   48u
#define VTPV_BOX_VTPV                   VTPV_4CC('v','t','p','v')
#define VTPV_BOX_PARA                   VTPV_4CC('p','a','r','a')

/* 'vtpv' header flags (exact bitmask from iOS 27.2 VideoToolbox) */
#define VTPV_FLAG_G2H_REQ               0x01u   /* Guest -> Host request expecting reply */
#define VTPV_FLAG_H2G_REQ               0x02u   /* Host -> Guest request expecting reply */
#define VTPV_FLAG_H2G_REPLY             0x04u   /* Host -> Guest reply to G2H_REQ */
#define VTPV_FLAG_G2H_REPLY             0x08u   /* Guest -> Host reply to H2G_REQ */
#define VTPV_FLAG_MORE_FRAGS            0x10u   /* Fragmented G2H message; more chunks follow */

/* Top-level & session message types */
#define VTPV_MSG_DECS                   VTPV_4CC('d','e','c','s') /* CopyDecoderList */
#define VTPV_MSG_ENCS                   VTPV_4CC('e','n','c','s') /* CopyEncoderList */
#define VTPV_MSG_MEPS                   VTPV_4CC('m','e','p','s') /* CopyMotionEstList */
#define VTPV_MSG_JCAP                   VTPV_4CC('j','c','a','p') /* JPEG capabilities */
#define VTPV_MSG_DCAP                   VTPV_4CC('d','c','a','p') /* Decoder capabilities */
#define VTPV_MSG_CREATE_DEC             VTPV_4CC('+','d','e','c') /* Create decoder session */
#define VTPV_MSG_DESTROY_DEC            VTPV_4CC('-','d','e','c') /* Destroy decoder session */
#define VTPV_MSG_DESTROY_ALL            VTPV_4CC('-','a','l','l') /* Terminate all sessions */
#define VTPV_MSG_DESTROY_UUID           VTPV_4CC('-','u','u','i') /* Remove guest UUID */

/* Decoder session Guest -> Host requests */
#define VTPV_MSG_DSTA                   VTPV_4CC('d','s','t','a') /* StartSession */
#define VTPV_MSG_DFRM                   VTPV_4CC('d','f','r','m') /* DecodeFrame(WithOptions) */
#define VTPV_MSG_DFIN                   VTPV_4CC('d','f','i','n') /* FinishDelayedFrames */
#define VTPV_MSG_DINV                   VTPV_4CC('d','i','n','v') /* Invalidate */
#define VTPV_MSG_DCOP                   VTPV_4CC('d','c','o','p') /* CopyProperty */
#define VTPV_MSG_DSET                   VTPV_4CC('d','s','e','t') /* SetProperty */
#define VTPV_MSG_DMUL                   VTPV_4CC('d','m','u','l') /* SetProperties */
#define VTPV_MSG_DSUP                   VTPV_4CC('d','s','u','p') /* CopySupportedPropertyDict */
#define VTPV_MSG_DSAV                   VTPV_4CC('d','s','a','v') /* CopySerializableProperties */
#define VTPV_MSG_DCAN                   VTPV_4CC('d','c','a','n') /* CanAcceptFormatDescription */

/* Decoder session Host -> Guest messages */
#define VTPV_MSG_DPBA                   VTPV_4CC('D','p','b','a') /* SetPixelBufferAttributes (flags=0, no reply) */
#define VTPV_MSG_DDPA                   VTPV_4CC('D','d','p','a') /* GetDestinationPixelBufferAttributes (flags=2) */
#define VTPV_MSG_DRPA                   VTPV_4CC('D','r','p','a') /* CopyResolvedPixelBufferAttributes (flags=2) */
#define VTPV_MSG_DBUF                   VTPV_4CC('D','b','u','f') /* CreatePixelBufferWithOptions (flags=2) */
#define VTPV_MSG_DEMT                   VTPV_4CC('D','e','m','t') /* EmitDecodedFrame (flags=2) */
#define VTPV_MSG_DFUB                   VTPV_4CC('D','f','u','b') /* ForgetPendingPixelBuffers (flags=0) */

/* Parameter names (inside 'para' boxes) */
#define VTPV_PARAM_ERR                  VTPV_4CC(',','e','r','r')
#define VTPV_PARAM_VER                  VTPV_4CC(',','v','e','r')
#define VTPV_PARAM_DEC                  VTPV_4CC(',','d','e','c')
#define VTPV_PARAM_ENC                  VTPV_4CC(',','e','n','c')
#define VTPV_PARAM_COD                  VTPV_4CC(',','c','o','d')
#define VTPV_PARAM_CID                  VTPV_4CC(',','c','i','d')
#define VTPV_PARAM_GIN                  VTPV_4CC(',','g','i','n')
#define VTPV_PARAM_HIN                  VTPV_4CC(',','h','i','n')
#define VTPV_PARAM_FDS                  VTPV_4CC(',','f','d','s')
#define VTPV_PARAM_BLU                  VTPV_4CC(',','b','l','u')
#define VTPV_PARAM_FRM                  VTPV_4CC(',','f','r','m')
#define VTPV_PARAM_DFL                  VTPV_4CC(',','d','f','l')
#define VTPV_PARAM_FOP                  VTPV_4CC(',','f','o','p')
#define VTPV_PARAM_SBF                  VTPV_4CC(',','s','b','f')
#define VTPV_PARAM_INF                  VTPV_4CC(',','i','n','f')
#define VTPV_PARAM_PBA                  VTPV_4CC(',','p','b','a')
#define VTPV_PARAM_POP                  VTPV_4CC(',','p','o','p')
#define VTPV_PARAM_UUI                  VTPV_4CC(',','u','u','i')
#define VTPV_PARAM_KEY                  VTPV_4CC(',','k','e','y')
#define VTPV_PARAM_VAL                  VTPV_4CC(',','v','a','l')
#define VTPV_PARAM_PRO                  VTPV_4CC(',','p','r','o')
#define VTPV_PARAM_SUP                  VTPV_4CC(',','s','u','p')
#define VTPV_PARAM_CAN                  VTPV_4CC(',','c','a','n')

/* Parameter value type FourCCs */
#define VTPV_TYPE_S32                   VTPV_4CC('=','s','3','2')
#define VTPV_TYPE_U32                   VTPV_4CC('=','u','3','2')
#define VTPV_TYPE_S64                   VTPV_4CC('=','s','6','4')
#define VTPV_TYPE_UUI                   VTPV_4CC('=','u','u','i')
#define VTPV_TYPE_PLS                   VTPV_4CC('=','p','l','s')
#define VTPV_TYPE_FDS                   VTPV_4CC('=','f','d','s')
#define VTPV_TYPE_SBF                   VTPV_4CC('=','s','b','f')
#define VTPV_TYPE_DAT                   VTPV_4CC('=','d','a','t')

/* Video codec & pixel format FourCCs */
#define VTPV_CODEC_AVC1                 VTPV_4CC('a','v','c','1')
#define VTPV_CODEC_HVC1                 VTPV_4CC('h','v','c','1')
#define VTPV_CODEC_VP09                 VTPV_4CC('v','p','0','9')
#define VTPV_PIXFMT_420V                VTPV_4CC('4','2','0','v') /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange */
#define VTPV_PIXFMT_420F                VTPV_4CC('4','2','0','f') /* kCVPixelFormatType_420YpCbCr8BiPlanarFullRange */
#define VTPV_PIXFMT_X420                VTPV_4CC('x','4','2','0') /* kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange */
#define VTPV_PIXFMT_XF20                VTPV_4CC('x','f','2','0') /* kCVPixelFormatType_420YpCbCr10BiPlanarFullRange */

/* VideoToolbox OSStatus error codes */
#define VTPV_ERR_NONE                   0
#define VTPV_ERR_PROP_NOT_SUPPORTED     (-12900) /* kVTPropertyNotSupportedErr */
#define VTPV_ERR_PROP_READ_ONLY         (-12901) /* kVTPropertyReadOnlyErr */
#define VTPV_ERR_PARAM                  (-12902) /* kVTParameterErr */
#define VTPV_ERR_BAD_DATA               (-12909) /* kVTVideoDecoderBadDataErr */
#define VTPV_ERR_UNSUPPORTED_FORMAT     (-12910) /* kVTVideoDecoderUnsupportedDataFormatErr */
#define VTPV_ERR_DECODER_MALFUNCTION    (-12911) /* kVTVideoDecoderMalfunctionErr */
#define VTPV_ERR_UNAVAILABLE            (-19090) /* kVTParavirtualizationNotAvailableErr */

/* VideoToolbox decode flags / info flags */
#define VTPV_DECODE_FLAG_ASYNC          0x00000001u
#define VTPV_DECODE_FLAG_DO_NOT_OUTPUT  0x00000002u
#define VTPV_DECODE_INFO_ASYNC          0x00000001u
#define VTPV_DECODE_INFO_FRAME_DROPPED  0x00000002u

/* Exact iOS 27.2 (24B119) _sVTParavirtualizationArrayOfIndexedKeys indices (verified 212/212) */
#define VTPV_IDXK_SAMPLE_DESC_ATOMS     49u     /* SampleDescriptionExtensionAtoms */
#define VTPV_IDXK_FULL_RANGE_VIDEO      84u     /* FullRangeVideo */
#define VTPV_IDXK_AVCC                  105u    /* avcC */
#define VTPV_IDXK_HVCC                  112u    /* hvcC */
#define VTPV_IDXK_BITS_PER_COMPONENT    122u    /* BitsPerComponent */
#define VTPV_IDXK_VPCC                  211u    /* vpcC */

/* ---- Unaligned endian helpers ----------------------------------------------------------- */

static inline uint16_t
vtpv_rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint16_t
vtpv_rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
vtpv_rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	    ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint32_t
vtpv_rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
vtpv_rd_be64(const uint8_t *p)
{
	return ((uint64_t)vtpv_rd_be32(p) << 32) | vtpv_rd_be32(p + 4);
}

static inline void
vtpv_wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline void
vtpv_wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline void
vtpv_wr_be64(uint8_t *p, uint64_t v)
{
	vtpv_wr_be32(p, (uint32_t)(v >> 32));
	vtpv_wr_be32(p + 4, (uint32_t)v);
}

/* ---- 'vtpv' message header & 'para' parameter box reader / builder ---------------------- */

struct vtpv_hdr {
	uint32_t msg_type;
	uint32_t flags;
	uint8_t  guest_uuid[16];
	uint64_t reply_id;
};

static inline bool
vtpv_parse_header(const uint8_t *msg, size_t len, struct vtpv_hdr *out)
{
	if (msg == NULL || out == NULL || len < VTPV_HDR_SIZE) {
		return false;
	}
	uint32_t box_sz = vtpv_rd_be32(msg);
	uint32_t box_ty = vtpv_rd_be32(msg + 4);
	if (box_sz < VTPV_HDR_SIZE || box_sz > len || box_ty != VTPV_BOX_VTPV) {
		return false;
	}
	out->msg_type = vtpv_rd_be32(msg + 8);
	out->flags    = vtpv_rd_be32(msg + 12);
	memcpy(out->guest_uuid, msg + 16, 16);
	out->reply_id = vtpv_rd_be64(msg + 32);
	return true;
}

/* Parse an ISO BMFF / FigAtom box header at [pos..end); handles 32-bit and 64-bit (size==1) sizes. */
static inline bool
vtpv_read_box(const uint8_t *buf, size_t len, size_t pos,
    uint32_t *type_out, size_t *hdr_len_out, size_t *box_len_out)
{
	if (pos + 8u > len) {
		return false;
	}
	uint32_t sz32 = vtpv_rd_be32(buf + pos);
	uint32_t ty   = vtpv_rd_be32(buf + pos + 4u);
	size_t hdr = 8u;
	size_t total = sz32;

	if (sz32 == 1u) {
		if (pos + 16u > len) {
			return false;
		}
		uint64_t sz64 = vtpv_rd_be64(buf + pos + 8u);
		if (sz64 < 16u || sz64 > len - pos) {
			return false;
		}
		hdr = 16u;
		total = (size_t)sz64;
	} else if (sz32 == 0u) {
		total = len - pos;
	} else if (sz32 < 8u || sz32 > len - pos) {
		return false;
	}
	*type_out = ty;
	*hdr_len_out = hdr;
	*box_len_out = total;
	return true;
}

/* Find the first 'para' box in msg matching param_name and (if != 0) param_type. */
static inline bool
vtpv_find_param(const uint8_t *msg, size_t len, uint32_t param_name, uint32_t param_type,
    const uint8_t **payload_out, size_t *payload_len_out)
{
	size_t pos = 0;

	while (pos + 8u <= len) {
		uint32_t ty = 0;
		size_t hdr = 0, total = 0;
		if (!vtpv_read_box(msg, len, pos, &ty, &hdr, &total)) {
			break;
		}
		if (ty == VTPV_BOX_PARA && total >= hdr + 8u) {
			uint32_t pname = vtpv_rd_be32(msg + pos + hdr);
			uint32_t ptype = vtpv_rd_be32(msg + pos + hdr + 4u);
			if (pname == param_name && (param_type == 0 || ptype == param_type)) {
				if (payload_out != NULL) {
					*payload_out = msg + pos + hdr + 8u;
				}
				if (payload_len_out != NULL) {
					*payload_len_out = total - (hdr + 8u);
				}
				return true;
			}
		}
		pos += total;
	}
	return false;
}

static inline bool
vtpv_get_s32(const uint8_t *msg, size_t len, uint32_t name, int32_t *out)
{
	const uint8_t *p = NULL;
	size_t plen = 0;
	if (!vtpv_find_param(msg, len, name, VTPV_TYPE_S32, &p, &plen) || plen < 4u) {
		return false;
	}
	*out = (int32_t)vtpv_rd_be32(p);
	return true;
}

static inline bool
vtpv_get_u32(const uint8_t *msg, size_t len, uint32_t name, uint32_t *out)
{
	const uint8_t *p = NULL;
	size_t plen = 0;
	if (!vtpv_find_param(msg, len, name, VTPV_TYPE_U32, &p, &plen) || plen < 4u) {
		return false;
	}
	*out = vtpv_rd_be32(p);
	return true;
}

static inline bool
vtpv_get_s64(const uint8_t *msg, size_t len, uint32_t name, int64_t *out)
{
	const uint8_t *p = NULL;
	size_t plen = 0;
	if (!vtpv_find_param(msg, len, name, VTPV_TYPE_S64, &p, &plen) || plen < 8u) {
		return false;
	}
	*out = (int64_t)vtpv_rd_be64(p);
	return true;
}

static inline bool
vtpv_get_uuid(const uint8_t *msg, size_t len, uint32_t name, uint8_t out[16])
{
	const uint8_t *p = NULL;
	size_t plen = 0;
	if (!vtpv_find_param(msg, len, name, VTPV_TYPE_UUI, &p, &plen) || plen < 16u) {
		return false;
	}
	memcpy(out, p, 16u);
	return true;
}

/* Message builder over caller-supplied buffer */
struct vtpv_msg_builder {
	uint8_t *buf;
	size_t   cap;
	size_t   len;
	bool     overflow;
};

static inline void
vtpv_msg_begin(struct vtpv_msg_builder *b, uint8_t *buf, size_t cap,
    uint32_t msg_type, uint32_t flags, const uint8_t guest_uuid[16], uint64_t reply_id)
{
	b->buf = buf;
	b->cap = cap;
	b->len = 0;
	b->overflow = false;
	if (cap < VTPV_HDR_SIZE) {
		b->overflow = true;
		return;
	}
	vtpv_wr_be32(buf + 0, VTPV_HDR_SIZE);
	vtpv_wr_be32(buf + 4, VTPV_BOX_VTPV);
	vtpv_wr_be32(buf + 8, msg_type);
	vtpv_wr_be32(buf + 12, flags);
	if (guest_uuid != NULL) {
		memcpy(buf + 16, guest_uuid, 16u);
	} else {
		memset(buf + 16, 0, 16u);
	}
	vtpv_wr_be64(buf + 32, reply_id);
	memset(buf + 40, 0, 8u);
	b->len = VTPV_HDR_SIZE;
}

static inline void
vtpv_msg_add_param(struct vtpv_msg_builder *b, uint32_t name, uint32_t type,
    const void *payload, size_t plen)
{
	if (b->overflow || plen > 0x7ffffff0u || b->len + 16u + plen > b->cap) {
		b->overflow = true;
		return;
	}
	uint8_t *dst = b->buf + b->len;
	vtpv_wr_be32(dst + 0, (uint32_t)(16u + plen));
	vtpv_wr_be32(dst + 4, VTPV_BOX_PARA);
	vtpv_wr_be32(dst + 8, name);
	vtpv_wr_be32(dst + 12, type);
	if (plen > 0 && payload != NULL) {
		memcpy(dst + 16, payload, plen);
	}
	b->len += 16u + plen;
}

static inline void
vtpv_msg_add_s32(struct vtpv_msg_builder *b, uint32_t name, int32_t val)
{
	uint8_t tmp[4];
	vtpv_wr_be32(tmp, (uint32_t)val);
	vtpv_msg_add_param(b, name, VTPV_TYPE_S32, tmp, 4u);
}

static inline void
vtpv_msg_add_u32(struct vtpv_msg_builder *b, uint32_t name, uint32_t val)
{
	uint8_t tmp[4];
	vtpv_wr_be32(tmp, val);
	vtpv_msg_add_param(b, name, VTPV_TYPE_U32, tmp, 4u);
}

static inline void
vtpv_msg_add_s64(struct vtpv_msg_builder *b, uint32_t name, int64_t val)
{
	uint8_t tmp[8];
	vtpv_wr_be64(tmp, (uint64_t)val);
	vtpv_msg_add_param(b, name, VTPV_TYPE_S64, tmp, 8u);
}

static inline void
vtpv_msg_add_uuid(struct vtpv_msg_builder *b, uint32_t name, const uint8_t uuid[16])
{
	vtpv_msg_add_param(b, name, VTPV_TYPE_UUI, uuid, 16u);
}

/* ---- Minimal clean-room Apple binary plist (bplist00) writer & reader ------------------- */

#define VTPV_BPLIST_MAX_OBJS            256u

struct vtpv_bplist_writer {
	uint8_t *buf;
	size_t   cap;
	size_t   len;
	uint32_t obj_offsets[VTPV_BPLIST_MAX_OBJS];
	uint32_t obj_count;
	bool     overflow;
};

static inline void
vtpv_bp_init(struct vtpv_bplist_writer *w, uint8_t *buf, size_t cap)
{
	w->buf = buf;
	w->cap = cap;
	w->len = 0;
	w->obj_count = 0;
	w->overflow = false;
	if (cap < 8u + 32u) {
		w->overflow = true;
		return;
	}
	memcpy(buf, "bplist00", 8u);
	w->len = 8u;
}

static inline void
vtpv_bp_put(struct vtpv_bplist_writer *w, const void *src, size_t n)
{
	if (w->overflow || w->len + n > w->cap) {
		w->overflow = true;
		return;
	}
	memcpy(w->buf + w->len, src, n);
	w->len += n;
}

static inline void
vtpv_bp_put_u8(struct vtpv_bplist_writer *w, uint8_t v)
{
	if (w->overflow || w->len + 1u > w->cap) {
		w->overflow = true;
		return;
	}
	w->buf[w->len++] = v;
}

static inline uint32_t
vtpv_bp_alloc_obj(struct vtpv_bplist_writer *w)
{
	if (w->overflow || w->obj_count >= VTPV_BPLIST_MAX_OBJS) {
		w->overflow = true;
		return 0;
	}
	uint32_t idx = w->obj_count++;
	w->obj_offsets[idx] = (uint32_t)w->len;
	return idx;
}

static inline void
vtpv_bp_write_tag_len(struct vtpv_bplist_writer *w, uint8_t hi_nibble, size_t count)
{
	if (count < 15u) {
		vtpv_bp_put_u8(w, (uint8_t)(hi_nibble | (uint8_t)count));
	} else {
		vtpv_bp_put_u8(w, (uint8_t)(hi_nibble | 0x0fu));
		if (count <= 0xffu) {
			vtpv_bp_put_u8(w, 0x10u);
			vtpv_bp_put_u8(w, (uint8_t)count);
		} else if (count <= 0xffffu) {
			uint8_t t[2];
			vtpv_bp_put_u8(w, 0x11u);
			vtpv_wr_be16(t, (uint16_t)count);
			vtpv_bp_put(w, t, 2u);
		} else {
			uint8_t t[4];
			vtpv_bp_put_u8(w, 0x12u);
			vtpv_wr_be32(t, (uint32_t)count);
			vtpv_bp_put(w, t, 4u);
		}
	}
}

static inline uint32_t
vtpv_bp_bool(struct vtpv_bplist_writer *w, bool val)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	vtpv_bp_put_u8(w, val ? 0x09u : 0x08u);
	return id;
}

static inline uint32_t
vtpv_bp_int(struct vtpv_bplist_writer *w, int64_t val)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	if (val >= 0 && val <= 0xff) {
		vtpv_bp_put_u8(w, 0x10u);
		vtpv_bp_put_u8(w, (uint8_t)val);
	} else if (val >= 0 && val <= 0xffff) {
		uint8_t t[2];
		vtpv_bp_put_u8(w, 0x11u);
		vtpv_wr_be16(t, (uint16_t)val);
		vtpv_bp_put(w, t, 2u);
	} else if (val >= 0 && val <= 0xffffffffll) {
		uint8_t t[4];
		vtpv_bp_put_u8(w, 0x12u);
		vtpv_wr_be32(t, (uint32_t)val);
		vtpv_bp_put(w, t, 4u);
	} else {
		/* Negative integers in bplist00 MUST always be encoded as 8-byte signed (0x13). */
		uint8_t t[8];
		vtpv_bp_put_u8(w, 0x13u);
		vtpv_wr_be64(t, (uint64_t)val);
		vtpv_bp_put(w, t, 8u);
	}
	return id;
}

static inline uint32_t
vtpv_bp_str(struct vtpv_bplist_writer *w, const char *s)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	size_t n = strlen(s);
	vtpv_bp_write_tag_len(w, 0x50u, n);
	vtpv_bp_put(w, s, n);
	return id;
}

static inline uint32_t
vtpv_bp_data(struct vtpv_bplist_writer *w, const uint8_t *data, size_t n)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	vtpv_bp_write_tag_len(w, 0x40u, n);
	vtpv_bp_put(w, data, n);
	return id;
}

/*
 * Object references use 1 byte (since VTPV_BPLIST_MAX_OBJS == 256 -> max ref index 255).
 * Always build children BEFORE calling vtpv_bp_array / vtpv_bp_dict so root_id is the final object.
 */
static inline uint32_t
vtpv_bp_array(struct vtpv_bplist_writer *w, const uint32_t *elems, size_t count)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	vtpv_bp_write_tag_len(w, 0xa0u, count);
	for (size_t i = 0; i < count; i++) {
		vtpv_bp_put_u8(w, (uint8_t)elems[i]);
	}
	return id;
}

static inline uint32_t
vtpv_bp_dict(struct vtpv_bplist_writer *w, const uint32_t *keys, const uint32_t *vals, size_t count)
{
	uint32_t id = vtpv_bp_alloc_obj(w);
	vtpv_bp_write_tag_len(w, 0xd0u, count);
	for (size_t i = 0; i < count; i++) {
		vtpv_bp_put_u8(w, (uint8_t)keys[i]);
	}
	for (size_t i = 0; i < count; i++) {
		vtpv_bp_put_u8(w, (uint8_t)vals[i]);
	}
	return id;
}

static inline size_t
vtpv_bp_finish(struct vtpv_bplist_writer *w, uint32_t root_id)
{
	if (w->overflow || root_id >= w->obj_count) {
		w->overflow = true;
		return 0;
	}
	size_t off_tbl = w->len;
	uint8_t off_sz = (off_tbl <= 0xffu) ? 1u : ((off_tbl <= 0xffffu) ? 2u : 4u);
	for (uint32_t i = 0; i < w->obj_count; i++) {
		uint32_t o = w->obj_offsets[i];
		if (off_sz == 1u) {
			vtpv_bp_put_u8(w, (uint8_t)o);
		} else if (off_sz == 2u) {
			uint8_t t[2];
			vtpv_wr_be16(t, (uint16_t)o);
			vtpv_bp_put(w, t, 2u);
		} else {
			uint8_t t[4];
			vtpv_wr_be32(t, o);
			vtpv_bp_put(w, t, 4u);
		}
	}
	uint8_t trailer[32];
	memset(trailer, 0, sizeof(trailer));
	trailer[6] = off_sz;
	trailer[7] = 1u; /* object_ref_size = 1 byte (up to 256 objects) */
	vtpv_wr_be64(trailer + 8, (uint64_t)w->obj_count);
	vtpv_wr_be64(trailer + 16, (uint64_t)root_id);
	vtpv_wr_be64(trailer + 24, (uint64_t)off_tbl);
	vtpv_bp_put(w, trailer, sizeof(trailer));
	return w->overflow ? 0 : w->len;
}

/* ---- Minimal clean-room Apple binary plist (bplist00) reader ---------------------------- */

struct vtpv_bplist_reader {
	const uint8_t *buf;
	size_t         len;
	uint8_t        off_int_size;
	uint8_t        obj_ref_size;
	uint64_t       num_objects;
	uint64_t       top_object;
	uint64_t       off_table_offset;
};

static inline uint64_t
vtpv_bp_read_uint(const uint8_t *p, uint8_t nbytes)
{
	uint64_t v = 0;
	for (uint8_t i = 0; i < nbytes; i++) {
		v = (v << 8) | p[i];
	}
	return v;
}

static inline bool
vtpv_bp_parse(const uint8_t *buf, size_t len, struct vtpv_bplist_reader *r)
{
	if (buf == NULL || r == NULL || len < 40u || memcmp(buf, "bplist00", 8u) != 0) {
		return false;
	}
	const uint8_t *tr = buf + len - 32u;
	r->buf = buf;
	r->len = len;
	r->off_int_size = tr[6];
	r->obj_ref_size = tr[7];
	r->num_objects = vtpv_rd_be64(tr + 8);
	r->top_object = vtpv_rd_be64(tr + 16);
	r->off_table_offset = vtpv_rd_be64(tr + 24);
	if (r->off_int_size < 1u || r->off_int_size > 8u ||
	    r->obj_ref_size < 1u || r->obj_ref_size > 8u ||
	    r->num_objects == 0 || r->top_object >= r->num_objects ||
	    r->off_table_offset >= len - 32u ||
	    r->num_objects > (len - 32u - r->off_table_offset) / r->off_int_size) {
		return false;
	}
	return true;
}

static inline bool
vtpv_bp_obj_offset(const struct vtpv_bplist_reader *r, uint64_t obj_idx, size_t *off_out)
{
	if (obj_idx >= r->num_objects) {
		return false;
	}
	size_t tbl_pos = (size_t)r->off_table_offset + (size_t)obj_idx * r->off_int_size;
	if (tbl_pos + r->off_int_size > r->len - 32u) {
		return false;
	}
	uint64_t off = vtpv_bp_read_uint(r->buf + tbl_pos, r->off_int_size);
	if (off < 8u || off >= r->off_table_offset) {
		return false;
	}
	*off_out = (size_t)off;
	return true;
}

static inline bool
vtpv_bp_read_length(const struct vtpv_bplist_reader *r, size_t pos, uint8_t marker,
    size_t *count_out, size_t *data_pos_out)
{
	uint8_t lo = marker & 0x0fu;
	if (lo != 0x0fu) {
		*count_out = lo;
		*data_pos_out = pos + 1u;
		return true;
	}
	if (pos + 2u > r->off_table_offset) {
		return false;
	}
	uint8_t im = r->buf[pos + 1u];
	if ((im & 0xf0u) != 0x10u) {
		return false;
	}
	uint8_t nbytes = (uint8_t)(1u << (im & 0x0fu));
	if (nbytes > 8u || pos + 2u + nbytes > r->off_table_offset) {
		return false;
	}
	uint64_t cnt = vtpv_bp_read_uint(r->buf + pos + 2u, nbytes);
	if (cnt > r->off_table_offset) {
		return false;
	}
	*count_out = (size_t)cnt;
	*data_pos_out = pos + 2u + nbytes;
	return true;
}

/* Extract ASCII (or UTF-16BE ASCII subset) string from bplist object into dst (NUL-terminated). */
static inline bool
vtpv_bp_get_string(const struct vtpv_bplist_reader *r, uint64_t obj_idx, char *dst, size_t dst_cap)
{
	size_t pos = 0, cnt = 0, dpos = 0;
	if (dst == NULL || dst_cap == 0 || !vtpv_bp_obj_offset(r, obj_idx, &pos)) {
		return false;
	}
	uint8_t m = r->buf[pos];
	uint8_t hi = m & 0xf0u;
	if (hi == 0x50u) {
		if (!vtpv_bp_read_length(r, pos, m, &cnt, &dpos) || dpos + cnt > r->off_table_offset) {
			return false;
		}
		size_t n = (cnt < dst_cap - 1u) ? cnt : (dst_cap - 1u);
		memcpy(dst, r->buf + dpos, n);
		dst[n] = '\0';
		return true;
	}
	if (hi == 0x60u) {
		if (!vtpv_bp_read_length(r, pos, m, &cnt, &dpos) || dpos + cnt * 2u > r->off_table_offset) {
			return false;
		}
		size_t n = (cnt < dst_cap - 1u) ? cnt : (dst_cap - 1u);
		for (size_t i = 0; i < n; i++) {
			uint16_t ch = vtpv_rd_be16(r->buf + dpos + i * 2u);
			dst[i] = (ch < 128u) ? (char)ch : '?';
		}
		dst[n] = '\0';
		return true;
	}
	return false;
}

/* Extract raw CFData slice from bplist object. */
static inline bool
vtpv_bp_get_data(const struct vtpv_bplist_reader *r, uint64_t obj_idx,
    const uint8_t **data_out, size_t *len_out)
{
	size_t pos = 0, cnt = 0, dpos = 0;
	if (!vtpv_bp_obj_offset(r, obj_idx, &pos)) {
		return false;
	}
	uint8_t m = r->buf[pos];
	if ((m & 0xf0u) != 0x40u) {
		return false;
	}
	if (!vtpv_bp_read_length(r, pos, m, &cnt, &dpos) || dpos + cnt > r->off_table_offset) {
		return false;
	}
	*data_out = r->buf + dpos;
	*len_out = cnt;
	return true;
}

static inline bool
vtpv_bp_get_bool(const struct vtpv_bplist_reader *r, uint64_t obj_idx, bool *val_out)
{
	size_t pos = 0;
	if (!vtpv_bp_obj_offset(r, obj_idx, &pos)) {
		return false;
	}
	if (r->buf[pos] == 0x08u) { *val_out = false; return true; }
	if (r->buf[pos] == 0x09u) { *val_out = true; return true; }
	return false;
}

static inline bool
vtpv_bp_get_int(const struct vtpv_bplist_reader *r, uint64_t obj_idx, int64_t *val_out)
{
	size_t pos = 0;
	if (!vtpv_bp_obj_offset(r, obj_idx, &pos)) {
		return false;
	}
	uint8_t m = r->buf[pos];
	if ((m & 0xf0u) != 0x10u) {
		return false;
	}
	uint8_t nbytes = (uint8_t)(1u << (m & 0x0fu));
	if (nbytes > 8u || pos + 1u + nbytes > r->off_table_offset) {
		return false;
	}
	uint64_t u = vtpv_bp_read_uint(r->buf + pos + 1u, nbytes);
	*val_out = (int64_t)u;
	return true;
}

/* Lookup a key string inside a bplist dictionary object, returning its value object index. */
static inline bool
vtpv_bp_dict_lookup(const struct vtpv_bplist_reader *r, uint64_t dict_idx,
    const char *want_key, uint64_t *val_idx_out)
{
	size_t pos = 0, cnt = 0, dpos = 0;
	if (!vtpv_bp_obj_offset(r, dict_idx, &pos)) {
		return false;
	}
	uint8_t m = r->buf[pos];
	if ((m & 0xf0u) != 0xd0u) {
		return false;
	}
	if (!vtpv_bp_read_length(r, pos, m, &cnt, &dpos)) {
		return false;
	}
	size_t refs_bytes = cnt * 2u * r->obj_ref_size;
	if (dpos + refs_bytes > r->off_table_offset) {
		return false;
	}
	for (size_t i = 0; i < cnt; i++) {
		uint64_t k_idx = vtpv_bp_read_uint(r->buf + dpos + i * r->obj_ref_size, r->obj_ref_size);
		char kbuf[96];
		if (vtpv_bp_get_string(r, k_idx, kbuf, sizeof(kbuf)) && strcmp(kbuf, want_key) == 0) {
			*val_idx_out = vtpv_bp_read_uint(
			    r->buf + dpos + (cnt + i) * r->obj_ref_size, r->obj_ref_size);
			return true;
		}
	}
	return false;
}

/* ---- FigAtom 'fdsc' (CMFormatDescription) & 'sbuf' (CMSampleBuffer) parsers ------------- */

struct vtpv_fdsc_info {
	uint32_t       media_type;      /* 'vide' */
	uint32_t       codec_type;      /* 'avc1', 'hvc1', 'vp09' */
	int32_t        width;
	int32_t        height;
	bool           full_range;
	int32_t        bits_per_comp;   /* 0 if unspecified, 8 or 10 */
	const uint8_t *avcc;
	size_t         avcc_len;
	const uint8_t *hvcc;
	size_t         hvcc_len;
	const uint8_t *vpcc;
	size_t         vpcc_len;
};

/* Parse either 'datv' (bplist00-wrapped CFData) or 'datu' (raw CFData bytes). */
static inline bool
vtpv_atom_extract_data(uint32_t val_type, const uint8_t *val_body, size_t val_len,
    const uint8_t **data_out, size_t *len_out)
{
	if (val_type == VTPV_4CC('d','a','t','u')) {
		*data_out = val_body;
		*len_out = val_len;
		return true;
	}
	if (val_type == VTPV_4CC('d','a','t','v')) {
		struct vtpv_bplist_reader r;
		if (vtpv_bp_parse(val_body, val_len, &r)) {
			return vtpv_bp_get_data(&r, r.top_object, data_out, len_out);
		}
		/* Fallback if a future iOS version emits raw bytes inside datv */
		*data_out = val_body;
		*len_out = val_len;
		return true;
	}
	return false;
}

static inline bool
vtpv_atom_extract_bool(uint32_t val_type, const uint8_t *val_body, size_t val_len, bool *out)
{
	if (val_type == VTPV_4CC('b','u','l','v')) {
		struct vtpv_bplist_reader r;
		if (vtpv_bp_parse(val_body, val_len, &r)) {
			return vtpv_bp_get_bool(&r, r.top_object, out);
		}
		if (val_len >= 1u) {
			*out = (val_body[0] != 0);
			return true;
		}
	}
	return false;
}

static inline bool
vtpv_atom_extract_int(uint32_t val_type, const uint8_t *val_body, size_t val_len, int64_t *out)
{
	if (val_type == VTPV_4CC('n','m','b','v')) {
		struct vtpv_bplist_reader r;
		if (vtpv_bp_parse(val_body, val_len, &r)) {
			return vtpv_bp_get_int(&r, r.top_object, out);
		}
	}
	return false;
}

/* Walk a 'dict' atom containing 'keyv' children, extracting SampleDescriptionExtensionAtoms & color metadata. */
static inline void
vtpv_parse_fdsc_dict(const uint8_t *buf, size_t len, bool in_sample_atoms, struct vtpv_fdsc_info *out)
{
	size_t pos = 0;

	while (pos + 8u <= len) {
		uint32_t ty = 0;
		size_t hdr = 0, total = 0;
		if (!vtpv_read_box(buf, len, pos, &ty, &hdr, &total)) {
			break;
		}
		if (ty == VTPV_4CC('k','e','y','v') && total > hdr + 16u) {
			const uint8_t *kv = buf + pos + hdr;
			size_t kv_len = total - hdr;
			uint32_t kty = 0, vty = 0;
			size_t khdr = 0, ktot = 0, vhdr = 0, vtot = 0;

			if (vtpv_read_box(kv, kv_len, 0, &kty, &khdr, &ktot) &&
			    ktot < kv_len &&
			    vtpv_read_box(kv, kv_len, ktot, &vty, &vhdr, &vtot)) {
				uint16_t idxk = 0xffffu;
				char key_str[64] = "";

				if (kty == VTPV_4CC('i','d','x','k') && ktot - khdr >= 2u) {
					/* Verified in iOS 27.2 AtomDataReaderCopyCFDictionary: 2-byte LE uint16! */
					idxk = vtpv_rd_le16(kv + khdr);
				} else if (kty == VTPV_4CC('s','t','r','k')) {
					struct vtpv_bplist_reader kr;
					if (vtpv_bp_parse(kv + khdr, ktot - khdr, &kr)) {
						(void)vtpv_bp_get_string(&kr, kr.top_object, key_str, sizeof(key_str));
					} else if (ktot - khdr < sizeof(key_str)) {
						memcpy(key_str, kv + khdr, ktot - khdr);
						key_str[ktot - khdr] = '\0';
					}
				}

				const uint8_t *vbody = kv + ktot + vhdr;
				size_t vblen = vtot - vhdr;

				if (!in_sample_atoms) {
					if ((idxk == VTPV_IDXK_SAMPLE_DESC_ATOMS ||
					     strcmp(key_str, "SampleDescriptionExtensionAtoms") == 0) &&
					    vty == VTPV_4CC('d','i','c','t')) {
						vtpv_parse_fdsc_dict(vbody, vblen, true, out);
					} else if (idxk == VTPV_IDXK_FULL_RANGE_VIDEO ||
					    strcmp(key_str, "FullRangeVideo") == 0) {
						(void)vtpv_atom_extract_bool(vty, vbody, vblen, &out->full_range);
					} else if (idxk == VTPV_IDXK_BITS_PER_COMPONENT ||
					    strcmp(key_str, "BitsPerComponent") == 0) {
						int64_t bpc = 0;
						if (vtpv_atom_extract_int(vty, vbody, vblen, &bpc)) {
							out->bits_per_comp = (int32_t)bpc;
						}
					}
				} else {
					if (idxk == VTPV_IDXK_AVCC || strcmp(key_str, "avcC") == 0) {
						(void)vtpv_atom_extract_data(vty, vbody, vblen, &out->avcc, &out->avcc_len);
					} else if (idxk == VTPV_IDXK_HVCC || strcmp(key_str, "hvcC") == 0) {
						(void)vtpv_atom_extract_data(vty, vbody, vblen, &out->hvcc, &out->hvcc_len);
					} else if (idxk == VTPV_IDXK_VPCC || strcmp(key_str, "vpcC") == 0) {
						(void)vtpv_atom_extract_data(vty, vbody, vblen, &out->vpcc, &out->vpcc_len);
					}
				}
			}
		}
		pos += total;
	}
}

/*
 * Parse a '=fds' parameter payload.
 *
 * Verified from iOS 27.2 (24B119) _VTParavirtualizationMessageAppendCMFormatDescription ->
 * CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer:
 *   Primary wire format is a Big-Endian QuickTime ImageDescription (ISO/IEC 14496-12 VisualSampleEntry):
 *     [0x00..0x03] be32 idSize (>= 86)
 *     [0x04..0x07] be32 cType  ('avc1', 'hvc1', 'vp09', ...)
 *     [0x20..0x21] be16 width
 *     [0x22..0x23] be16 height
 *     [0x56..end]  standard ISO BMFF extension atoms: 'avcC', 'hvcC', 'vpcC', 'colr' ('nclx' full-range)
 *
 * Also retains FigAtom 'fdsc' ('mdia'/'codc'/'vdim'/'extn'->'dict') parsing as a fallback.
 */
static inline bool
vtpv_parse_fdsc(const uint8_t *buf, size_t len, struct vtpv_fdsc_info *out)
{
	if (buf == NULL || out == NULL || len < 8u) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	uint32_t top_ty = 0;
	size_t top_hdr = 0, top_tot = 0;
	if (vtpv_read_box(buf, len, 0, &top_ty, &top_hdr, &top_tot) &&
	    top_ty != VTPV_4CC('f','d','s','c') &&
	    top_ty != VTPV_4CC('m','d','i','a') &&
	    top_ty != VTPV_4CC('c','o','d','c') &&
	    top_ty != VTPV_4CC('v','d','i','m') &&
	    top_ty != VTPV_4CC('e','x','t','n') &&
	    top_tot >= 86u) {
		/* Big-Endian QuickTime ImageDescription (86-byte header + ISO BMFF child atoms) */
		out->media_type = VTPV_4CC('v','i','d','e');
		out->codec_type = top_ty;
		out->width      = (int32_t)vtpv_rd_be16(buf + 32u);
		out->height     = (int32_t)vtpv_rd_be16(buf + 34u);

		size_t pos = 86u;
		while (pos + 8u <= top_tot) {
			uint32_t ty = 0;
			size_t hdr = 0, total = 0;
			if (!vtpv_read_box(buf, top_tot, pos, &ty, &hdr, &total)) {
				break;
			}
			const uint8_t *body = buf + pos + hdr;
			size_t blen = total - hdr;
			if (ty == VTPV_4CC('a','v','c','C')) {
				out->avcc = body;
				out->avcc_len = blen;
			} else if (ty == VTPV_4CC('h','v','c','C')) {
				out->hvcc = body;
				out->hvcc_len = blen;
			} else if (ty == VTPV_4CC('v','p','c','C')) {
				out->vpcc = body;
				out->vpcc_len = blen;
			} else if (ty == VTPV_4CC('c','o','l','r') && blen >= 11u &&
			    vtpv_rd_be32(body) == VTPV_4CC('n','c','l','x')) {
				out->full_range = (body[10] & 0x80u) != 0;
			}
			pos += total;
		}
		return out->codec_type != 0 && out->width > 0 && out->height > 0;
	}

	if (top_ty == VTPV_4CC('f','d','s','c')) {
		buf += top_hdr;
		len = top_tot - top_hdr;
	}

	size_t pos = 0;
	while (pos + 8u <= len) {
		uint32_t ty = 0;
		size_t hdr = 0, total = 0;
		if (!vtpv_read_box(buf, len, pos, &ty, &hdr, &total)) {
			break;
		}
		const uint8_t *body = buf + pos + hdr;
		size_t blen = total - hdr;

		if (ty == VTPV_4CC('m','d','i','a') && blen >= 4u) {
			out->media_type = vtpv_rd_le32(body);
		} else if (ty == VTPV_4CC('c','o','d','c') && blen >= 4u) {
			out->codec_type = vtpv_rd_le32(body);
		} else if (ty == VTPV_4CC('v','d','i','m') && blen >= 8u) {
			out->width  = (int32_t)vtpv_rd_le32(body);
			out->height = (int32_t)vtpv_rd_le32(body + 4u);
		} else if (ty == VTPV_4CC('e','x','t','n') && blen >= 8u) {
			uint32_t dty = 0;
			size_t dhdr = 0, dtot = 0;
			if (vtpv_read_box(body, blen, 0, &dty, &dhdr, &dtot) &&
			    dty == VTPV_4CC('d','i','c','t')) {
				vtpv_parse_fdsc_dict(body + dhdr, dtot - dhdr, false, out);
			}
		}
		pos += total;
	}
	return out->codec_type != 0 && out->width > 0 && out->height > 0;
}

struct vtpv_sbuf_info {
	uint32_t              num_samples;
	const uint8_t        *sdat;
	size_t                sdat_len;
	bool                  has_fdsc;
	struct vtpv_fdsc_info fdsc;
};

/* Parse a '=sbf' parameter payload (outer 'sbuf' atom containing 'sdat', optional 'fdsc', 'nsmp'). */
static inline bool
vtpv_parse_sbuf(const uint8_t *buf, size_t len, struct vtpv_sbuf_info *out)
{
	if (buf == NULL || out == NULL || len < 8u) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	uint32_t top_ty = 0;
	size_t top_hdr = 0, top_tot = 0;
	if (vtpv_read_box(buf, len, 0, &top_ty, &top_hdr, &top_tot) &&
	    top_ty == VTPV_4CC('s','b','u','f')) {
		buf += top_hdr;
		len = top_tot - top_hdr;
	}

	size_t pos = 0;
	while (pos + 8u <= len) {
		uint32_t ty = 0;
		size_t hdr = 0, total = 0;
		if (!vtpv_read_box(buf, len, pos, &ty, &hdr, &total)) {
			break;
		}
		const uint8_t *body = buf + pos + hdr;
		size_t blen = total - hdr;

		if (ty == VTPV_4CC('n','s','m','p') && blen >= 4u) {
			out->num_samples = vtpv_rd_le32(body);
		} else if (ty == VTPV_4CC('s','d','a','t')) {
			out->sdat = body;
			out->sdat_len = blen;
		} else if (ty == VTPV_4CC('f','d','s','c')) {
			out->has_fdsc = vtpv_parse_fdsc(buf + pos, total, &out->fdsc);
		}
		pos += total;
	}
	return out->sdat != NULL && out->sdat_len > 0;
}

/* ---- ISO/IEC 14496-15 avcC / hvcC & length-prefixed NAL -> Annex-B converters ----------- */

/*
 * Parse an ISO/IEC 14496-15 AVCDecoderConfigurationRecord ('avcC') into Annex-B SPS/PPS bytes.
 * Sets *nal_len_size_out (1..4) and *unsupported_profile_out (true for 10-bit / 4:2:2 / 4:4:4).
 * Returns Annex-B prefix byte length, or 0 on error.
 */
static inline size_t
vtpv_avcc_to_annexb(const uint8_t *avcc, size_t len, uint8_t *dst, size_t dst_cap,
    uint8_t *nal_len_size_out, bool *unsupported_profile_out)
{
	if (avcc == NULL || len < 7u || avcc[0] != 1u) {
		return 0;
	}
	uint8_t profile_idc = avcc[1];
	uint8_t nal_len_size = (uint8_t)((avcc[4] & 0x03u) + 1u);
	bool unsup = (profile_idc == 110u || profile_idc == 122u || profile_idc == 244u ||
	    profile_idc == 44u);
	if (nal_len_size_out != NULL) *nal_len_size_out = nal_len_size;
	if (unsupported_profile_out != NULL) *unsupported_profile_out = unsup;

	size_t pos = 5u, out_len = 0;
	uint8_t num_sps = avcc[pos++] & 0x1fu;
	for (uint8_t i = 0; i < num_sps; i++) {
		if (pos + 2u > len) return 0;
		uint16_t nlen = vtpv_rd_be16(avcc + pos);
		pos += 2u;
		if (pos + nlen > len || out_len + 4u + nlen > dst_cap) return 0;
		dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 1;
		memcpy(dst + out_len, avcc + pos, nlen);
		out_len += nlen;
		pos += nlen;
	}
	if (pos >= len) return 0;
	uint8_t num_pps = avcc[pos++];
	for (uint8_t i = 0; i < num_pps; i++) {
		if (pos + 2u > len) return 0;
		uint16_t nlen = vtpv_rd_be16(avcc + pos);
		pos += 2u;
		if (pos + nlen > len || out_len + 4u + nlen > dst_cap) return 0;
		dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 1;
		memcpy(dst + out_len, avcc + pos, nlen);
		out_len += nlen;
		pos += nlen;
	}
	return out_len;
}

/*
 * Parse an ISO/IEC 14496-15 HEVCDecoderConfigurationRecord ('hvcC') into Annex-B VPS/SPS/PPS.
 * Accepts 8-bit 4:2:0 (Main) and 10-bit 4:2:0 (Main 10 -> linear P010 on SM8350 VPU 2.0);
 * sets *is_10bit_out and rejects 12-bit / non-4:2:0 via *unsupported_profile_out for SW fallback.
 * Returns Annex-B prefix byte length, or 0 on error.
 */
static inline size_t
vtpv_hvcc_to_annexb(const uint8_t *hvcc, size_t len, uint8_t *dst, size_t dst_cap,
    uint8_t *nal_len_size_out, bool *is_10bit_out, bool *unsupported_profile_out)
{
	if (hvcc == NULL || len < 23u || hvcc[0] != 1u) {
		return 0;
	}
	uint8_t profile_idc = hvcc[1] & 0x1fu;
	uint8_t chroma_fmt = hvcc[16] & 0x03u;       /* 1 = 4:2:0 */
	uint8_t luma_depth_m8 = hvcc[17] & 0x07u;    /* 0 = 8-bit, 2 = 10-bit */
	uint8_t chroma_depth_m8 = hvcc[18] & 0x07u;
	uint8_t nal_len_size = (uint8_t)((hvcc[21] & 0x03u) + 1u);
	uint8_t num_arrays = hvcc[22];

	bool is_8bit = (luma_depth_m8 == 0 && chroma_depth_m8 == 0);
	bool is_10bit = (luma_depth_m8 == 2u && chroma_depth_m8 == 2u) ||
	    (profile_idc == 2u && luma_depth_m8 <= 2u && chroma_depth_m8 <= 2u && (luma_depth_m8 == 2u || chroma_depth_m8 == 2u));
	bool unsup = (chroma_fmt != 1u) || (!is_8bit && !is_10bit);
	if (nal_len_size_out != NULL) *nal_len_size_out = nal_len_size;
	if (is_10bit_out != NULL) *is_10bit_out = is_10bit;
	if (unsupported_profile_out != NULL) *unsupported_profile_out = unsup;

	size_t pos = 23u, out_len = 0;
	for (uint8_t a = 0; a < num_arrays; a++) {
		if (pos + 3u > len) return 0;
		pos += 1u; /* array_completeness | reserved | NAL_unit_type */
		uint16_t num_nalus = vtpv_rd_be16(hvcc + pos);
		pos += 2u;
		for (uint16_t j = 0; j < num_nalus; j++) {
			if (pos + 2u > len) return 0;
			uint16_t nlen = vtpv_rd_be16(hvcc + pos);
			pos += 2u;
			if (pos + nlen > len || out_len + 4u + nlen > dst_cap) return 0;
			dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 0; dst[out_len++] = 1;
			memcpy(dst + out_len, hvcc + pos, nlen);
			out_len += nlen;
			pos += nlen;
		}
	}
	return out_len;
}

/*
 * Convert AVCC/HVCC length-prefixed NAL units in src into Annex-B (00 00 00 01 <NAL>).
 * Prepends (prefix, prefix_len) if force_prefix is true OR if the AU contains a keyframe (IDR/CRA/BLA).
 * Returns total bytes written to dst, or 0 on overflow/malformed input.
 */
static inline size_t
vtpv_mp4_to_annexb(uint32_t codec_type, const uint8_t *src, size_t src_len, uint8_t nal_len_size,
    const uint8_t *prefix, size_t prefix_len, bool force_prefix,
    uint8_t *dst, size_t dst_cap, bool *is_keyframe_out)
{
	if (src == NULL || src_len == 0 || dst == NULL ||
	    nal_len_size < 1u || nal_len_size > 4u) {
		return 0;
	}

	/* First pass: scan NAL types to detect IDR/IRAP keyframes and check inline parameter sets. */
	bool is_key = false;
	bool has_inline_sps = false;
	size_t pos = 0;
	while (pos + nal_len_size <= src_len) {
		uint32_t nlen = 0;
		for (uint8_t k = 0; k < nal_len_size; k++) {
			nlen = (nlen << 8) | src[pos + k];
		}
		pos += nal_len_size;
		if (nlen == 0 || pos + nlen > src_len) {
			break;
		}
		uint8_t b0 = src[pos];
		if (codec_type == VTPV_CODEC_AVC1) {
			uint8_t nt = b0 & 0x1fu;
			if (nt == 5u) is_key = true;
			if (nt == 7u) has_inline_sps = true;
		} else if (codec_type == VTPV_CODEC_HVC1) {
			uint8_t nt = (b0 >> 1) & 0x3fu;
			if (nt >= 16u && nt <= 21u) is_key = true; /* BLA / IDR / CRA */
			if (nt == 33u) has_inline_sps = true;
		}
		pos += nlen;
	}
	if (is_keyframe_out != NULL) {
		*is_keyframe_out = is_key;
	}

	size_t out_len = 0;
	if (prefix != NULL && prefix_len > 0 && (force_prefix || (is_key && !has_inline_sps))) {
		if (prefix_len > dst_cap) return 0;
		memcpy(dst, prefix, prefix_len);
		out_len += prefix_len;
	}

	pos = 0;
	while (pos + nal_len_size <= src_len) {
		uint32_t nlen = 0;
		for (uint8_t k = 0; k < nal_len_size; k++) {
			nlen = (nlen << 8) | src[pos + k];
		}
		pos += nal_len_size;
		if (nlen == 0) {
			continue;
		}
		if (pos + nlen > src_len) {
			break;
		}
		if (out_len + 4u + nlen > dst_cap) {
			return 0;
		}
		dst[out_len++] = 0;
		dst[out_len++] = 0;
		dst[out_len++] = 0;
		dst[out_len++] = 1;
		memcpy(dst + out_len, src + pos, nlen);
		out_len += nlen;
		pos += nlen;
	}
	return out_len;
}

/* ---- Standard VideoToolbox bplist00 reply builders -------------------------------------- */

/*
 * Build the ',dec' binary plist array for 'decs' (CopyDecoderList):
 *   [
 *     { "VTCodecType": "avc1", "CMClassImplementationID": "com.hakios.vt.sm8350.avc",
 *       "CMClassImplementationName": "SM8350 VPU 2.0 H.264 Decoder",
 *       "VTRating": 100, "IsPreferredInternalPlugin": true,
 *       "VTDecoderCapabilities": {} },
 *     { "VTCodecType": "hvc1", "CMClassImplementationID": "com.hakios.vt.sm8350.hevc",
 *       "CMClassImplementationName": "SM8350 VPU 2.0 HEVC Decoder",
 *       "VTRating": 100, "IsPreferredInternalPlugin": true,
 *       "VTDecoderCapabilities": {} }
 *   ]
 */
static inline size_t
vtpv_build_decoder_list_bplist(uint8_t *dst, size_t cap, bool enable_h264, bool enable_hevc)
{
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, dst, cap);

	uint32_t k_codec = vtpv_bp_str(&w, "VTCodecType");
	uint32_t k_id    = vtpv_bp_str(&w, "CMClassImplementationID");
	uint32_t k_name  = vtpv_bp_str(&w, "CMClassImplementationName");
	uint32_t k_rate  = vtpv_bp_str(&w, "VTRating");
	uint32_t k_pref  = vtpv_bp_str(&w, "IsPreferredInternalPlugin");
	uint32_t k_caps  = vtpv_bp_str(&w, "VTDecoderCapabilities");

	uint32_t v_rate  = vtpv_bp_int(&w, 100);
	uint32_t v_true  = vtpv_bp_bool(&w, true);
	uint32_t v_caps  = vtpv_bp_dict(&w, NULL, NULL, 0);

	uint32_t items[2];
	size_t count = 0;

	if (enable_h264) {
		uint32_t vc = vtpv_bp_str(&w, "avc1");
		uint32_t vi = vtpv_bp_str(&w, "com.hakios.videotoolbox.videodecoder.sm8350.avc");
		uint32_t vn = vtpv_bp_str(&w, "SM8350 VPU 2.0 H.264 Decoder");
		uint32_t ks[6] = { k_codec, k_id, k_name, k_rate, k_pref, k_caps };
		uint32_t vs[6] = { vc, vi, vn, v_rate, v_true, v_caps };
		items[count++] = vtpv_bp_dict(&w, ks, vs, 6u);
	}
	if (enable_hevc) {
		uint32_t vc = vtpv_bp_str(&w, "hvc1");
		uint32_t vi = vtpv_bp_str(&w, "com.hakios.videotoolbox.videodecoder.sm8350.hevc");
		uint32_t vn = vtpv_bp_str(&w, "SM8350 VPU 2.0 HEVC Decoder");
		uint32_t ks[6] = { k_codec, k_id, k_name, k_rate, k_pref, k_caps };
		uint32_t vs[6] = { vc, vi, vn, v_rate, v_true, v_caps };
		items[count++] = vtpv_bp_dict(&w, ks, vs, 6u);
	}

	uint32_t root = vtpv_bp_array(&w, items, count);
	return vtpv_bp_finish(&w, root);
}

/* Build ',pba' binary plist for 'Dpba' (SetPixelBufferAttributes): NV12 ('420v'/'420f') or P010 ('x420'/'xf20'). */
static inline size_t
vtpv_build_pba_bplist(uint8_t *dst, size_t cap, int32_t width, int32_t height, bool full_range, bool is_10bit)
{
	struct vtpv_bplist_writer w;
	vtpv_bp_init(&w, dst, cap);

	uint32_t k_fmt   = vtpv_bp_str(&w, "PixelFormatType");
	uint32_t k_w     = vtpv_bp_str(&w, "Width");
	uint32_t k_h     = vtpv_bp_str(&w, "Height");
	uint32_t k_align = vtpv_bp_str(&w, "BytesPerRowAlignment");
	uint32_t k_ios   = vtpv_bp_str(&w, "IOSurfaceProperties");

	uint32_t p_vid = is_10bit ? VTPV_PIXFMT_X420 : VTPV_PIXFMT_420V;
	uint32_t p_ful = is_10bit ? VTPV_PIXFMT_XF20 : VTPV_PIXFMT_420F;
	uint32_t f0 = vtpv_bp_int(&w, full_range ? (int64_t)p_ful : (int64_t)p_vid);
	uint32_t f1 = vtpv_bp_int(&w, full_range ? (int64_t)p_vid : (int64_t)p_ful);
	uint32_t fmts[2] = { f0, f1 };
	uint32_t v_fmt   = vtpv_bp_array(&w, fmts, 2u);
	uint32_t v_w     = vtpv_bp_int(&w, width);
	uint32_t v_h     = vtpv_bp_int(&w, height);
	uint32_t v_align = vtpv_bp_int(&w, is_10bit ? 256 : 128);
	uint32_t v_ios   = vtpv_bp_dict(&w, NULL, NULL, 0);

	uint32_t ks[5] = { k_fmt, k_w, k_h, k_align, k_ios };
	uint32_t vs[5] = { v_fmt, v_w, v_h, v_align, v_ios };
	uint32_t root = vtpv_bp_dict(&w, ks, vs, 5u);
	return vtpv_bp_finish(&w, root);
}

#ifdef __cplusplus
}
#endif

#endif /* _IOKIT_BOARD_VIDEO_PARAVIRT_WIRE_H */
