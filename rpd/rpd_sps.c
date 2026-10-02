/*
 * rpd_sps.c -- Annex B scanning, H.264 SPS geometry, ADTS parsing
 *
 * RVD knows its own encoder's geometry because it configured it. RPD
 * does not: the vendor firmware owns the encoder and tells us nothing,
 * so the stream's resolution, profile and level have to come out of the
 * SPS in the bitstream itself, and the audio rate out of the ADTS
 * header. Both land in the ring's stream-info cluster, which is what
 * RSD turns into SDP.
 *
 * Only what the stream-info cluster needs is parsed -- this is not a
 * general H.264 parser.
 */

#include <string.h>

#include "rpd.h"

/* ================================================================
 * Annex B
 * ================================================================ */

/* Find the next start code at or after *pos. Returns the offset of the
 * first byte AFTER the start code, or len when there is none. */
static uint32_t next_nal(const uint8_t *au, uint32_t len, uint32_t pos)
{
	for (uint32_t i = pos; i + 3 <= len; i++) {
		if (au[i] != 0 || au[i + 1] != 0)
			continue;
		if (au[i + 2] == 1)
			return i + 3;
		if (i + 4 <= len && au[i + 2] == 0 && au[i + 3] == 1)
			return i + 4;
	}
	return len;
}

uint8_t rpd_annexb_first_nal(const uint8_t *au, uint32_t len)
{
	uint32_t p = next_nal(au, len, 0);

	return p < len ? (uint8_t)(au[p] & 0x1f) : 0;
}

bool rpd_annexb_is_key(const uint8_t *au, uint32_t len)
{
	uint32_t p = 0;

	while ((p = next_nal(au, len, p)) < len) {
		uint8_t t = au[p] & 0x1f;

		if (t == 5 || t == 7) /* IDR slice, or SPS */
			return true;
		p++;
	}
	return false;
}

/* ================================================================
 * Bit reader over an RBSP (emulation-prevention bytes removed)
 * ================================================================ */

typedef struct {
	const uint8_t *data;
	uint32_t size;
	uint32_t pos; /* bit position */
} bits_t;

static uint32_t bits_read(bits_t *b, int n)
{
	uint32_t v = 0;

	for (int i = 0; i < n; i++) {
		uint32_t byte = b->pos >> 3;

		if (byte >= b->size)
			return v << (n - i); /* ran off the end; pad with zeros */
		v = (v << 1) | ((b->data[byte] >> (7 - (b->pos & 7))) & 1);
		b->pos++;
	}
	return v;
}

static uint32_t bits_ue(bits_t *b)
{
	int zeros = 0;

	while (zeros < 32 && bits_read(b, 1) == 0) {
		if ((b->pos >> 3) >= b->size)
			return 0;
		zeros++;
	}
	if (zeros == 0)
		return 0;
	return (1u << zeros) - 1 + bits_read(b, zeros);
}

static int32_t bits_se(bits_t *b)
{
	uint32_t v = bits_ue(b);

	return (v & 1) ? (int32_t)((v + 1) / 2) : -(int32_t)(v / 2);
}

/* Strip emulation-prevention bytes (00 00 03 -> 00 00) into dest. */
static uint32_t to_rbsp(const uint8_t *nal, uint32_t len, uint8_t *dest, uint32_t dest_size)
{
	uint32_t out = 0, zeros = 0;

	for (uint32_t i = 0; i < len && out < dest_size; i++) {
		if (zeros == 2 && nal[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = nal[i] == 0 ? zeros + 1 : 0;
		dest[out++] = nal[i];
	}
	return out;
}

static void skip_scaling_list(bits_t *b, int size)
{
	int last = 8, next = 8;

	for (int i = 0; i < size; i++) {
		if (next != 0)
			next = (last + bits_se(b) + 256) % 256;
		last = next == 0 ? last : next;
	}
}

/* ================================================================
 * SPS
 * ================================================================ */

static int parse_sps(const uint8_t *rbsp, uint32_t size, rpd_sps_info_t *out)
{
	bits_t b = {.data = rbsp, .size = size, .pos = 0};
	uint32_t chroma_format = 1, mbs_w, mbs_h, frame_mbs_only;
	uint32_t pic_order_cnt_type;

	bits_read(&b, 8); /* NAL header */
	out->profile = (uint8_t)bits_read(&b, 8);
	bits_read(&b, 8); /* constraint flags + reserved */
	out->level = (uint8_t)bits_read(&b, 8);
	bits_ue(&b); /* seq_parameter_set_id */

	if (out->profile == 100 || out->profile == 110 || out->profile == 122 ||
	    out->profile == 244 || out->profile == 44 || out->profile == 83 || out->profile == 86 ||
	    out->profile == 118 || out->profile == 128) {
		chroma_format = bits_ue(&b);
		if (chroma_format == 3)
			bits_read(&b, 1); /* separate_colour_plane_flag */
		bits_ue(&b);		  /* bit_depth_luma_minus8 */
		bits_ue(&b);		  /* bit_depth_chroma_minus8 */
		bits_read(&b, 1);	  /* qpprime_y_zero_transform_bypass */
		if (bits_read(&b, 1)) {	  /* seq_scaling_matrix_present */
			int lists = chroma_format != 3 ? 8 : 12;

			for (int i = 0; i < lists; i++)
				if (bits_read(&b, 1))
					skip_scaling_list(&b, i < 6 ? 16 : 64);
		}
	}

	bits_ue(&b); /* log2_max_frame_num_minus4 */
	pic_order_cnt_type = bits_ue(&b);
	if (pic_order_cnt_type == 0) {
		bits_ue(&b); /* log2_max_pic_order_cnt_lsb_minus4 */
	} else if (pic_order_cnt_type == 1) {
		uint32_t n;

		bits_read(&b, 1); /* delta_pic_order_always_zero_flag */
		bits_se(&b);	  /* offset_for_non_ref_pic */
		bits_se(&b);	  /* offset_for_top_to_bottom_field */
		n = bits_ue(&b);
		if (n > 255)
			return -1;
		for (uint32_t i = 0; i < n; i++)
			bits_se(&b);
	}

	bits_ue(&b);	  /* max_num_ref_frames */
	bits_read(&b, 1); /* gaps_in_frame_num_value_allowed_flag */

	mbs_w = bits_ue(&b) + 1;
	mbs_h = bits_ue(&b) + 1;
	frame_mbs_only = bits_read(&b, 1);
	if (!frame_mbs_only)
		bits_read(&b, 1); /* mb_adaptive_frame_field_flag */
	bits_read(&b, 1);	  /* direct_8x8_inference_flag */

	if (mbs_w == 0 || mbs_w > 1024 || mbs_h == 0 || mbs_h > 1024)
		return -1;

	out->width = mbs_w * 16;
	out->height = mbs_h * 16 * (2 - frame_mbs_only);

	if (bits_read(&b, 1)) { /* frame_cropping_flag */
		uint32_t left = bits_ue(&b), right = bits_ue(&b);
		uint32_t top = bits_ue(&b), bottom = bits_ue(&b);
		/* SubWidthC/SubHeightC for the 4:2:0 and 4:2:2 cases the
		 * vendor encoders actually emit. */
		uint32_t sub_w = chroma_format == 3 ? 1 : 2;
		uint32_t sub_h = chroma_format == 1 ? 2 : 1;
		uint32_t crop_w = (left + right) * sub_w;
		uint32_t crop_h = (top + bottom) * sub_h * (2 - frame_mbs_only);

		if (crop_w < out->width)
			out->width -= crop_w;
		if (crop_h < out->height)
			out->height -= crop_h;
	}
	return 0;
}

int rpd_sps_parse(const uint8_t *au, uint32_t len, rpd_sps_info_t *out)
{
	uint8_t rbsp[256];
	uint32_t p = 0;

	memset(out, 0, sizeof(*out));
	while ((p = next_nal(au, len, p)) < len) {
		uint32_t end, size;

		if ((au[p] & 0x1f) != 7) { /* not an SPS */
			p++;
			continue;
		}
		end = next_nal(au, len, p);
		/* next_nal returns the byte after the start code; back up
		 * over the longest start code it could have skipped. */
		if (end < len) {
			end -= 3;
			while (end > p && au[end - 1] == 0)
				end--;
		}
		size = to_rbsp(au + p, end - p, rbsp, sizeof(rbsp));
		if (parse_sps(rbsp, size, out) == 0 && out->width && out->height)
			return 0;
		p++;
	}
	return -1;
}

/* ================================================================
 * ADTS
 * ================================================================ */

static const uint32_t adts_rates[16] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
					16000, 12000, 11025, 8000,  7350,  0,	  0,	 0};

int rpd_adts_parse(const uint8_t *buf, uint32_t len, rpd_adts_t *out)
{
	uint32_t rate_idx, frame_len;

	if (len < 7)
		return -1;
	/* syncword 0xFFF + layer == 0 */
	if (buf[0] != 0xff || (buf[1] & 0xf0) != 0xf0 || (buf[1] & 0x06) != 0)
		return -1;

	rate_idx = (buf[2] >> 2) & 0x0f;
	if (adts_rates[rate_idx] == 0)
		return -1;

	frame_len = ((uint32_t)(buf[3] & 0x03) << 11) | ((uint32_t)buf[4] << 3) |
		    ((uint32_t)buf[5] >> 5);
	if (frame_len < 7 || frame_len > len)
		return -1;

	out->sample_rate = adts_rates[rate_idx];
	out->channels = (uint8_t)(((buf[2] & 0x01) << 2) | ((buf[3] >> 6) & 0x03));
	out->aot = (uint8_t)(((buf[2] >> 6) & 0x03) + 1);
	out->hdr_len = (buf[1] & 0x01) ? 7 : 9; /* protection_absent */
	out->frame_len = frame_len;

	if (frame_len <= out->hdr_len)
		return -1;
	return 0;
}
