/*
 * test_rpd.c -- RPD's vendor-ring reader, descriptor profiles, and the
 * two bitstream parsers that feed the ring's stream-info cluster.
 *
 * The descriptor profiles are reverse-engineered constants: nothing in
 * the build catches a typo in one, and a wrong flags offset classifies
 * every video frame as audio, so the offsets are pinned here against
 * the values read out of the vendor binaries (see rpd_mbuffer.c for
 * which binary each came from).
 *
 * The ring tests build a synthetic vendor ring in a temp file and write
 * frames into it exactly as libbase's mbuffer_write_frame does, then
 * assert on what the lock-free reader hands back -- including the cases
 * that only happen on a live camera: wrap-around, the writer lapping a
 * slow reader, and a corrupt descriptor.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "greatest.h"
#include "rpd.h"

/* ================================================================
 * Descriptor profiles
 * ================================================================ */

TEST rpd_layout_offsets_match_re(void)
{
	const rpd_layout_t *t7 = rpd_layout_find("t7");
	const rpd_layout_t *arm = rpd_layout_find("arm");
	const rpd_layout_t *w7h = rpd_layout_find("w7h");

	/* Ingenic T7, from t7_libbase.so + t7_tserver. */
	ASSERT_EQ(0x35, t7->hdr_size);
	ASSERT_EQ(0x00, t7->off_num);
	ASSERT_EQ(0x04, t7->off_size);
	ASSERT_EQ(0x10, t7->off_pts);
	ASSERT_EQ(0x18, t7->off_type);
	ASSERT_EQ(0x1a, t7->off_flags);
	ASSERT_EQ(0x2f, t7->off_sps);
	ASSERT_EQ(0x31, t7->off_pps);

	/* AXERA, from tserver/media_arm/agora_arm. The 64-bit capture
	 * timestamp at +0x18 is what pushes type/flags 8 bytes later. */
	ASSERT_EQ(0x38, arm->hdr_size);
	ASSERT_EQ(0x20, arm->off_type);
	ASSERT_EQ(0x22, arm->off_flags);
	ASSERT_EQ(0x32, arm->off_sps);
	ASSERT_EQ(0x34, arm->off_pps);

	/* w7h, from tserver_w7h: identical to ARM through flags, tail +5. */
	ASSERT_EQ(0x3d, w7h->hdr_size);
	ASSERT_EQ(0x20, w7h->off_type);
	ASSERT_EQ(0x22, w7h->off_flags);
	ASSERT_EQ(0x37, w7h->off_sps);
	ASSERT_EQ(0x39, w7h->off_pps);

	/* Every profile must survive its own validator. */
	ASSERT_EQ(0, rpd_layout_validate(t7));
	ASSERT_EQ(0, rpd_layout_validate(arm));
	ASSERT_EQ(0, rpd_layout_validate(w7h));
	PASS();
}

/*
 * The write-side fields exist only to satisfy the vendor's loudspeaker
 * path, and nothing in a read-only run would notice them being wrong.
 * Pinned from the ring writers: agora_arm, agora_w7h and -- independently,
 * decoded from the raw MIPS instructions that fill the descriptor at
 * sp+72 -- agora_d4h.
 */
TEST rpd_layout_write_offsets_match_re(void)
{
	const rpd_layout_t *arm = rpd_layout_find("arm");
	const rpd_layout_t *w7h = rpd_layout_find("w7h");
	const rpd_layout_t *t7 = rpd_layout_find("t7");

	ASSERT(arm->speaker);
	ASSERT_EQ(0x0c, arm->off_wall_sec);
	ASSERT_EQ(0x18, arm->off_capture_us);
	ASSERT_EQ(0x21, arm->off_codec);
	ASSERT_EQ(0x2e, arm->off_samples);
	ASSERT_EQ(0x30, arm->off_khz);

	/* w7h's whole tail sits five bytes later, sample hints included. */
	ASSERT(w7h->speaker);
	ASSERT_EQ(0x0c, w7h->off_wall_sec);
	ASSERT_EQ(0x18, w7h->off_capture_us);
	ASSERT_EQ(0x21, w7h->off_codec);
	ASSERT_EQ(0x33, w7h->off_samples);
	ASSERT_EQ(0x35, w7h->off_khz);

	/* T7: microphone only, and no room in a 0x35 descriptor either. */
	ASSERT_FALSE(t7->speaker);
	ASSERT_EQ(-1, t7->off_wall_sec);
	ASSERT_EQ(-1, t7->off_capture_us);
	ASSERT_EQ(-1, t7->off_codec);
	ASSERT_EQ(-1, t7->off_samples);
	ASSERT_EQ(-1, t7->off_khz);
	PASS();
}

TEST rpd_layout_aliases(void)
{
	ASSERT_EQ(rpd_layout_find("t7"), rpd_layout_find("mips"));
	ASSERT_EQ(rpd_layout_find("t7"), rpd_layout_find("ingenic"));
	ASSERT_EQ(rpd_layout_find("arm"), rpd_layout_find("axera"));
	ASSERT_EQ(rpd_layout_find("arm"), rpd_layout_find("d4sh2"));
	/* The D4H feeder is MIPS but shares the AXERA descriptor, read and
	 * write side both -- verified from tserver_d4h and agora_d4h. The SoC
	 * family does not predict the layout; the libbase version does. */
	ASSERT_EQ(rpd_layout_find("arm"), rpd_layout_find("d4h"));
	ASSERT_EQ(rpd_layout_find("w7h"), rpd_layout_find("w7"));
	/* An empty name gives the BLANK descriptor, not some firmware's
	 * default. The descriptor is configured field by field; a name is only
	 * shorthand. A default profile here would mean a config that forgot to
	 * describe its device still reads -- just at the wrong offsets, which
	 * is the one failure mode that looks like a network problem. */
	ASSERT_EQ(rpd_layout_blank(), rpd_layout_find(""));
	ASSERT_EQ(rpd_layout_blank(), rpd_layout_find("none"));
	ASSERT_EQ(rpd_layout_blank(), rpd_layout_find("configured"));
	/* An unknown name is an error, not a silent fallback. */
	ASSERT_EQ(NULL, rpd_layout_find("t31"));

	/* The blank descriptor must not validate: nothing is configured yet. */
	ASSERT_EQ(-1, rpd_layout_validate(rpd_layout_blank()));
	PASS();
}

/* The descriptor built purely from parameters, with no profile name --
 * the documented way. */
TEST rpd_layout_from_parameters(void)
{
	rpd_layout_t l = *rpd_layout_blank();

	/* The four required fields, nothing else. */
	ASSERT_EQ(0, rpd_layout_override(&l, "hdr_size", 0x38));
	ASSERT_EQ(0, rpd_layout_override(&l, "num_off", 0x00));
	ASSERT_EQ(0, rpd_layout_override(&l, "size_off", 0x04));
	ASSERT_EQ(0, rpd_layout_override(&l, "flags_off", 0x22));
	ASSERT_EQ(0, rpd_layout_validate(&l));

	/* Nothing leaked in from a profile. */
	ASSERT_EQ(-1, l.off_codec);
	ASSERT_EQ(-1, l.off_samples);
	ASSERT_EQ(-1, l.off_pts);
	ASSERT_EQ(false, l.speaker);

	/* Leaving out any required field fails, and says which. */
	for (size_t i = 0; i < 3; i++) {
		const char *k[] = {"num_off", "size_off", "flags_off"};
		rpd_layout_t bad = l;

		ASSERT_EQ(-1, rpd_layout_override(&bad, k[i], -1));
	}

	/* Hand-building the ARM descriptor from parameters must come out
	 * byte-identical to the built-in profile -- that is what makes the
	 * per-device blocks in CONFIG.md trustworthy. */
	rpd_layout_t arm = *rpd_layout_blank();
	const struct {
		const char *key;
		int val;
	} armfields[] = {
		{"hdr_size", 0x38},	  {"num_off", 0x00},    {"size_off", 0x04},
		{"index_off", 0x08},	  {"pts_off", 0x10},    {"type_off", 0x20},
		{"flags_off", 0x22},	  {"sps_off", 0x32},    {"pps_off", 0x34},
		{"wall_sec_off", 0x0c},	  {"capture_us_off", 0x18},
		{"codec_off", 0x21},	  {"samples_off", 0x2e}, {"khz_off", 0x30},
	};
	for (size_t i = 0; i < sizeof(armfields) / sizeof(armfields[0]); i++)
		ASSERT_EQ(0, rpd_layout_override(&arm, armfields[i].key, armfields[i].val));
	arm.speaker = true;
	ASSERT_EQ(0, rpd_layout_validate(&arm));

	const rpd_layout_t *ref = rpd_layout_find("arm");
	ASSERT_EQ(ref->hdr_size, arm.hdr_size);
	ASSERT_EQ(ref->off_num, arm.off_num);
	ASSERT_EQ(ref->off_size, arm.off_size);
	ASSERT_EQ(ref->off_index, arm.off_index);
	ASSERT_EQ(ref->off_pts, arm.off_pts);
	ASSERT_EQ(ref->off_type, arm.off_type);
	ASSERT_EQ(ref->off_flags, arm.off_flags);
	ASSERT_EQ(ref->off_sps, arm.off_sps);
	ASSERT_EQ(ref->off_pps, arm.off_pps);
	ASSERT_EQ(ref->off_wall_sec, arm.off_wall_sec);
	ASSERT_EQ(ref->off_capture_us, arm.off_capture_us);
	ASSERT_EQ(ref->off_codec, arm.off_codec);
	ASSERT_EQ(ref->off_samples, arm.off_samples);
	ASSERT_EQ(ref->off_khz, arm.off_khz);
	ASSERT_EQ(ref->speaker, arm.speaker);
	PASS();
}

TEST rpd_layout_overrides(void)
{
	rpd_layout_t l = *rpd_layout_find("t7");

	ASSERT_EQ(0, rpd_layout_override(&l, "flags_off", 0x1c));
	ASSERT_EQ(0x1c, l.off_flags);
	ASSERT_EQ(0, rpd_layout_validate(&l));

	/* -1 marks an absent field, but only where absence is meaningful:
	 * without num/size/flags there is no frame to find at all. */
	ASSERT_EQ(0, rpd_layout_override(&l, "sps_off", -1));
	ASSERT_EQ(-1, rpd_layout_override(&l, "num_off", -1));
	ASSERT_EQ(-1, rpd_layout_override(&l, "flags_off", -1));
	ASSERT_EQ(-1, rpd_layout_override(&l, "nonsense", 4));

	/* An offset past the descriptor would read whatever follows the
	 * header in the ring and call it a frame type. */
	l = *rpd_layout_find("t7");
	ASSERT_EQ(0, rpd_layout_override(&l, "flags_off", 0x34));
	ASSERT_EQ(-1, rpd_layout_validate(&l));

	/* The talkback write side must be reachable too. These were accepted
	 * here all along but load_layout() never asked the config for them, so
	 * a hand-pinned layout could describe how to read an unknown firmware
	 * and not how to write talkback into it -- the writer kept stamping the
	 * base profile's offsets into a differently shaped descriptor. The
	 * key list in rpd_main.c load_layout() is what makes these live; if
	 * someone trims it again, this test still passes, so keep the two in
	 * step by hand. */
	l = *rpd_layout_find("arm");
	ASSERT_EQ(0, rpd_layout_override(&l, "wall_sec_off", 0x0c));
	ASSERT_EQ(0x0c, l.off_wall_sec);
	ASSERT_EQ(0, rpd_layout_override(&l, "capture_us_off", 0x18));
	ASSERT_EQ(0x18, l.off_capture_us);
	ASSERT_EQ(0, rpd_layout_override(&l, "codec_off", 0x21));
	ASSERT_EQ(0x21, l.off_codec);
	ASSERT_EQ(0, rpd_layout_override(&l, "samples_off", 0x2e));
	ASSERT_EQ(0x2e, l.off_samples);
	ASSERT_EQ(0, rpd_layout_override(&l, "khz_off", 0x30));
	ASSERT_EQ(0x30, l.off_khz);
	ASSERT_EQ(0, rpd_layout_validate(&l));

	/* All five are optional: a firmware whose media daemon reads no
	 * decoder hints simply has none of them. */
	ASSERT_EQ(0, rpd_layout_override(&l, "khz_off", -1));
	ASSERT_EQ(0, rpd_layout_override(&l, "samples_off", -1));
	ASSERT_EQ(0, rpd_layout_override(&l, "codec_off", -1));
	ASSERT_EQ(0, rpd_layout_validate(&l));

	/* d4h is the Ingenic MIPS feeder on the ARM descriptor -- guessing
	 * "mips" for it picks t7 and finds no frames. */
	ASSERT_EQ(rpd_layout_find("arm")->hdr_size, rpd_layout_find("d4h")->hdr_size);
	ASSERT_EQ(rpd_layout_find("arm")->off_flags, rpd_layout_find("d4h")->off_flags);
	PASS();
}

SUITE(rpd_layout_suite)
{
	RUN_TEST(rpd_layout_offsets_match_re);
	RUN_TEST(rpd_layout_write_offsets_match_re);
	RUN_TEST(rpd_layout_aliases);
	RUN_TEST(rpd_layout_from_parameters);
	RUN_TEST(rpd_layout_overrides);
}

/* ================================================================
 * SPS / ADTS
 * ================================================================ */

/* Real 2560x1440 H.264 High SPS from a T31 encoder, with Annex B start
 * code prefixed -- it carries emulation-prevention sequences, which is
 * the part a hand-rolled parser gets wrong. */
static const uint8_t au_sps[] = {
	0x00, 0x00, 0x00, 0x01, 0x27, 0x64, 0x00, 0x33, 0xad, 0x00, 0xce, 0x80, 0x28, 0x00, 0xb5,
	0xa6, 0xa0, 0x20, 0x20, 0x3e, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x78,
	0x60, 0x40, 0x00, 0x2d, 0xc6, 0xc0, 0x00, 0x11, 0x2a, 0x8f, 0xff, 0xf8, 0x14,
	/* a PPS and an IDR slice NAL follow in a real keyframe AU */
	0x00, 0x00, 0x00, 0x01, 0x28, 0xee, 0x3c, 0xb0, 0x00, 0x00, 0x00, 0x01, 0x25, 0xb8, 0x00};

TEST rpd_sps_geometry(void)
{
	rpd_sps_info_t info;

	ASSERT_EQ(0, rpd_sps_parse(au_sps, sizeof(au_sps), &info));
	ASSERT_EQ(2560u, info.width);
	ASSERT_EQ(1440u, info.height);
	ASSERT_EQ(100, info.profile); /* High */
	ASSERT_EQ(0x33, info.level);  /* 5.1 */
	PASS();
}

TEST rpd_annexb_classification(void)
{
	/* A P-slice AU: no SPS, no IDR. */
	static const uint8_t au_p[] = {0x00, 0x00, 0x00, 0x01, 0x21, 0x9a, 0x00};

	ASSERT_EQ(7, rpd_annexb_first_nal(au_sps, sizeof(au_sps)));
	ASSERT(rpd_annexb_is_key(au_sps, sizeof(au_sps)));

	ASSERT_EQ(1, rpd_annexb_first_nal(au_p, sizeof(au_p)));
	ASSERT_FALSE(rpd_annexb_is_key(au_p, sizeof(au_p)));

	/* Garbage must not be read as a keyframe. */
	ASSERT_FALSE(rpd_annexb_is_key((const uint8_t *)"\xde\xad\xbe\xef", 4));
	PASS();
}

TEST rpd_adts_header(void)
{
	/* AAC-LC, 16 kHz, mono, no CRC, 32-byte frame. */
	uint8_t adts[32] = {0xff, 0xf1, 0x40 | (8 << 2) | 0x00, 0x40 | 0x00, 0x04, 0x00, 0xfc};
	rpd_adts_t out;

	/* frame_length is 13 bits split across bytes 3..5. */
	adts[3] = (uint8_t)(0x40 | ((32 >> 11) & 0x03));
	adts[4] = (uint8_t)((32 >> 3) & 0xff);
	adts[5] = (uint8_t)(((32 & 0x07) << 5) | 0x1f);

	ASSERT_EQ(0, rpd_adts_parse(adts, sizeof(adts), &out));
	ASSERT_EQ(16000u, out.sample_rate);
	ASSERT_EQ(1, out.channels);
	ASSERT_EQ(2, out.aot); /* AAC-LC */
	ASSERT_EQ(7, out.hdr_len);
	ASSERT_EQ(32u, out.frame_len);

	/* Raw AAC has no syncword and must be reported as such, so the
	 * caller passes it through instead of eating seven bytes of it. */
	ASSERT_EQ(-1, rpd_adts_parse((const uint8_t *)"\x21\x00\x49\x90", 4, &out));
	PASS();
}

SUITE(rpd_parse_suite)
{
	RUN_TEST(rpd_sps_geometry);
	RUN_TEST(rpd_annexb_classification);
	RUN_TEST(rpd_adts_header);
}

/* ================================================================
 * Synthetic vendor ring
 * ================================================================ */

#define FAKE_RING_SIZE 0x10000u
#define FAKE_MAP_SIZE  (RPD_CTRL_SIZE + FAKE_RING_SIZE)

typedef struct {
	char path[64];
	int fd;
	uint8_t *base;
	uint8_t *ring;
	const rpd_layout_t *layout;
} fake_ring_t;

static void fake_put32(uint8_t *p, int off, uint32_t v)
{
	memcpy(p + off, &v, sizeof(v));
}

static uint32_t fake_get32(const uint8_t *p, int off)
{
	uint32_t v;

	memcpy(&v, p + off, sizeof(v));
	return v;
}

static int fake_open(fake_ring_t *fr, const char *layout_name)
{
	strcpy(fr->path, "/tmp/rpd_fake_ring_XXXXXX");
	fr->fd = mkstemp(fr->path);
	if (fr->fd < 0)
		return -1;
	if (ftruncate(fr->fd, FAKE_MAP_SIZE) < 0)
		return -1;
	fr->base = mmap(NULL, FAKE_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fr->fd, 0);
	if (fr->base == MAP_FAILED)
		return -1;
	memset(fr->base, 0, FAKE_MAP_SIZE);
	fr->ring = fr->base + RPD_CTRL_SIZE;
	fr->layout = rpd_layout_find(layout_name);
	return 0;
}

static void fake_close(fake_ring_t *fr)
{
	munmap(fr->base, FAKE_MAP_SIZE);
	close(fr->fd);
	unlink(fr->path);
}

static void fake_ring_write(fake_ring_t *fr, uint32_t off, const uint8_t *src, uint32_t n)
{
	if (off + n <= FAKE_RING_SIZE) {
		memcpy(fr->ring + off, src, n);
	} else {
		uint32_t first = FAKE_RING_SIZE - off;

		memcpy(fr->ring + off, src, first);
		memcpy(fr->ring, src + first, n - first);
	}
}

/*
 * Append one frame, mirroring libbase's mbuffer_write_frame: evict from
 * the tail until the new frame fits, lay down descriptor + payload at
 * the head, then advance the counters.
 */
static void fake_publish(fake_ring_t *fr, uint16_t flags, uint8_t type, const uint8_t *payload,
			 uint32_t len)
{
	const rpd_layout_t *l = fr->layout;
	uint8_t hdr[0x40];
	uint32_t write_num = fake_get32(fr->base, RPD_OFF_WRITE_NUM);
	uint32_t min_num = fake_get32(fr->base, RPD_OFF_MIN_NUM);
	uint32_t data_len = fake_get32(fr->base, RPD_OFF_DATA_LEN);
	uint32_t tail = fake_get32(fr->base, RPD_OFF_TAIL_POS);
	uint32_t head = fake_get32(fr->base, RPD_OFF_HEAD_POS);
	uint32_t total = len + (uint32_t)l->hdr_size;

	while (data_len + total > FAKE_RING_SIZE) {
		uint32_t old_size, old_num;
		uint8_t old[0x40];

		if (tail + (uint32_t)l->hdr_size <= FAKE_RING_SIZE) {
			memcpy(old, fr->ring + tail, (size_t)l->hdr_size);
		} else {
			uint32_t first = FAKE_RING_SIZE - tail;

			memcpy(old, fr->ring + tail, first);
			memcpy(old + first, fr->ring, (size_t)l->hdr_size - first);
		}
		old_size = fake_get32(old, l->off_size);
		old_num = fake_get32(old, l->off_num);
		tail = (tail + old_size + (uint32_t)l->hdr_size) & (FAKE_RING_SIZE - 1);
		data_len -= old_size + (uint32_t)l->hdr_size;
		min_num = old_num + 1;
	}

	write_num++;
	memset(hdr, 0, sizeof(hdr));
	fake_put32(hdr, l->off_num, write_num);
	fake_put32(hdr, l->off_size, len);
	hdr[l->off_type] = type;
	memcpy(hdr + l->off_flags, &flags, sizeof(flags));

	if (data_len == 0) {
		min_num = write_num;
		tail = head;
	}
	fake_ring_write(fr, head, hdr, (uint32_t)l->hdr_size);
	head = (head + (uint32_t)l->hdr_size) & (FAKE_RING_SIZE - 1);
	fake_ring_write(fr, head, payload, len);
	head = (head + len) & (FAKE_RING_SIZE - 1);
	data_len += total;

	fake_put32(fr->base, RPD_OFF_MIN_NUM, min_num);
	fake_put32(fr->base, RPD_OFF_DATA_LEN, data_len);
	fake_put32(fr->base, RPD_OFF_TAIL_POS, tail);
	fake_put32(fr->base, RPD_OFF_HEAD_POS, head);
	/* write_num last: it is the commit. */
	fake_put32(fr->base, RPD_OFF_WRITE_NUM, write_num);
}

static void fake_publish_n(fake_ring_t *fr, uint16_t flags, uint8_t type, uint8_t fill,
			   uint32_t len)
{
	uint8_t *buf = malloc(len);

	memset(buf, fill, len);
	fake_publish(fr, flags, type, buf, len);
	free(buf);
}

TEST rpd_ring_reads_filtered_frames(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t buf[4096];
	int n;

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN | RPD_MEDIA_AUDIO));

	/* Nothing published yet. */
	ASSERT_EQ(0, rpd_mbuf_read(&mb, buf, sizeof(buf), &f));

	fake_publish_n(&fr, RPD_MEDIA_MAIN, 1, 0xa1, 100); /* keyframe   */
	fake_publish_n(&fr, RPD_MEDIA_SUB, 2, 0xb2, 100);  /* other plane */
	fake_publish_n(&fr, RPD_MEDIA_AUDIO, 0, 0xc3, 40); /* audio       */
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0xd4, 100); /* P-frame     */
	/* One more so the first four are all behind the live edge. */
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0xe5, 100);

	n = rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
	ASSERT_EQ(100, n);
	ASSERT_EQ(1u, f.num);
	ASSERT_EQ(1, f.type);
	ASSERT_EQ(RPD_MEDIA_MAIN, f.flags);
	ASSERT_EQ(0xa1, buf[0]);

	/* The sub-stream frame is skipped, not returned: the next read is
	 * the audio frame, and the sequence number proves nothing was
	 * silently consumed in between. */
	n = rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
	ASSERT_EQ(40, n);
	ASSERT_EQ(3u, f.num);
	ASSERT_EQ(RPD_MEDIA_AUDIO, f.flags);
	ASSERT_EQ(0xc3, buf[0]);

	n = rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
	ASSERT_EQ(100, n);
	ASSERT_EQ(4u, f.num);
	ASSERT_EQ(0xd4, buf[0]);

	/* Frame 5 is the live edge and must NOT be handed out yet -- the
	 * reader deliberately stays one frame behind it. */
	ASSERT_EQ(0, rpd_mbuf_read(&mb, buf, sizeof(buf), &f));
	ASSERT_FALSE(mb.lost);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_wraps(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t buf[8192];
	uint32_t expect = 1;

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	/*
	 * Publish one frame, read it, repeat -- far enough past the ring
	 * size that both the descriptor and the payload straddle the
	 * wrap. A reader that forgets to wrap returns garbage long before
	 * the loop ends.
	 */
	for (int i = 0; i < 400; i++) {
		int n;

		fake_publish_n(&fr, RPD_MEDIA_MAIN, (uint8_t)(i % 10 == 0 ? 1 : 2),
			       (uint8_t)(i & 0xff), 700);
		/* Reader lags one frame behind the edge by design. */
		n = rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
		if (i == 0) {
			ASSERT_EQ(0, n);
			continue;
		}
		ASSERT_EQ(700, n);
		ASSERT_EQ(expect, f.num);
		ASSERT_EQ((uint8_t)((expect - 1) & 0xff), buf[0]);
		ASSERT_EQ((uint8_t)((expect - 1) & 0xff), buf[699]);
		ASSERT_FALSE(mb.lost);
		expect++;
	}

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_reports_loss(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t buf[4096];

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	fake_publish_n(&fr, RPD_MEDIA_MAIN, 1, 0x11, 1000);
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x22, 1000);
	ASSERT_EQ(1000, rpd_mbuf_read(&mb, buf, sizeof(buf), &f));
	ASSERT_EQ(1u, f.num);

	/* The writer laps the reader: more than a ring's worth of data
	 * while we read nothing. */
	for (int i = 0; i < 200; i++)
		fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, (uint8_t)i, 1000);

	ASSERT_FALSE(mb.lost);
	rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
	ASSERT(mb.lost); /* the caller must now wait for a keyframe */

	/* After the resync, reading continues from the oldest surviving
	 * frame without another loss report. */
	mb.lost = false;
	for (int i = 0; i < 5; i++) {
		fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x55, 1000);
		rpd_mbuf_read(&mb, buf, sizeof(buf), &f);
	}
	ASSERT_FALSE(mb.lost);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_resyncs_on_corrupt_descriptor(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t buf[4096];

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	fake_publish_n(&fr, RPD_MEDIA_MAIN, 1, 0x11, 100);
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x22, 100);

	/* Corrupt the first descriptor's size in place. The reader must
	 * refuse it and resync rather than copy a frame-sized slab of
	 * whatever happens to follow. */
	fake_put32(fr.ring, fr.layout->off_size, 0xffffffffu);

	ASSERT_EQ(-EIO, rpd_mbuf_read(&mb, buf, sizeof(buf), &f));
	ASSERT(mb.lost);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_slot_bookkeeping(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb, mb2;
	char readers[256];

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	rpd_mbuf_readers(&mb, readers, sizeof(readers));
	ASSERT(strstr(readers, "raptor") != NULL);
	ASSERT(strstr(readers, "mask=0x04") != NULL);

	/* A second open with the same name re-uses the slot rather than
	 * burning one per restart -- 20 restarts would otherwise exhaust
	 * the table on a camera that never reboots. */
	ASSERT_EQ(0, rpd_mbuf_open(&mb2, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb2, "raptor", true));
	ASSERT_EQ(mb.slot, mb2.slot);
	rpd_mbuf_close(&mb2);

	/* Release frees the slot. */
	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_readers(&mb, readers, sizeof(readers));
	ASSERT_EQ(0, (int)strlen(readers));

	/* Names must fit libbase's 15-byte field. */
	ASSERT_EQ(-1, rpd_mbuf_reader_create(&mb, "", true));
	ASSERT_EQ(-1, rpd_mbuf_reader_create(&mb, "sixteen-char-nam", true));

	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_rejects_bad_geometry(void)
{
	rpd_mbuf_t mb;
	char path[] = "/tmp/rpd_bad_ring_XXXXXX";
	int fd = mkstemp(path);

	ASSERT(fd >= 0);
	/* Ring region not a power of two: the firmware's offset masking
	 * assumption does not hold, so opening must fail loudly instead
	 * of computing offsets into the wrong place. */
	ASSERT_EQ(0, ftruncate(fd, RPD_CTRL_SIZE + 12345));
	ASSERT_EQ(-1, rpd_mbuf_open(&mb, path, rpd_layout_find("t7")));

	/* Smaller than the control block. */
	ASSERT_EQ(0, ftruncate(fd, 64));
	ASSERT_EQ(-1, rpd_mbuf_open(&mb, path, rpd_layout_find("t7")));

	close(fd);
	unlink(path);

	ASSERT_EQ(-1, rpd_mbuf_open(&mb, "/tmp/rpd_does_not_exist", rpd_layout_find("t7")));
	PASS();
}

TEST rpd_ring_arm_layout(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t buf[4096];

	/* The same reader against the 0x38-byte AXERA descriptor, so a
	 * profile change cannot quietly break the other family. */
	ASSERT_EQ(0, fake_open(&fr, "arm"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	fake_publish_n(&fr, RPD_MEDIA_MAIN, 1, 0x77, 256);
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x88, 256);

	ASSERT_EQ(256, rpd_mbuf_read(&mb, buf, sizeof(buf), &f));
	ASSERT_EQ(1u, f.num);
	ASSERT_EQ(1, f.type);
	ASSERT_EQ(RPD_MEDIA_MAIN, f.flags);
	ASSERT_EQ(0x77, buf[0]);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_ring_oversize_frame_is_skipped(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t small[128];

	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	fake_publish_n(&fr, RPD_MEDIA_MAIN, 1, 0x33, 2000); /* > dest */
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x44, 64);
	fake_publish_n(&fr, RPD_MEDIA_MAIN, 2, 0x45, 64);

	/* The big frame is reported, not silently dropped... */
	ASSERT_EQ(-ENOSPC, rpd_mbuf_read(&mb, small, sizeof(small), &f));
	/* ...and the cursor stays consistent, so the next frame is intact
	 * rather than a resync away. */
	ASSERT_EQ(64, rpd_mbuf_read(&mb, small, sizeof(small), &f));
	ASSERT_EQ(2u, f.num);
	ASSERT_EQ(0x44, small[0]);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

SUITE(rpd_ring_suite)
{
	RUN_TEST(rpd_ring_reads_filtered_frames);
	RUN_TEST(rpd_ring_wraps);
	RUN_TEST(rpd_ring_reports_loss);
	RUN_TEST(rpd_ring_resyncs_on_corrupt_descriptor);
	RUN_TEST(rpd_ring_slot_bookkeeping);
	RUN_TEST(rpd_ring_rejects_bad_geometry);
	RUN_TEST(rpd_ring_arm_layout);
	RUN_TEST(rpd_ring_oversize_frame_is_skipped);
}

/* ================================================================
 * The talkback write path
 * ================================================================ */

/* Read one descriptor straight out of the synthetic ring, so the test can
 * assert on the bytes the vendor daemon would actually see rather than on
 * what our own parser makes of them. */
static void fake_desc_at(const fake_ring_t *fr, uint32_t pos, uint8_t *out)
{
	uint32_t n = (uint32_t)fr->layout->hdr_size;

	if (pos + n <= FAKE_RING_SIZE) {
		memcpy(out, fr->ring + pos, n);
	} else {
		uint32_t first = FAKE_RING_SIZE - pos;

		memcpy(out, fr->ring + pos, first);
		memcpy(out + first, fr->ring, n - first);
	}
}

TEST rpd_write_fills_vendor_descriptor(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	uint8_t aac[64], desc[0x40];
	uint16_t u16;
	uint32_t u32;

	memset(aac, 0xa7, sizeof(aac));
	ASSERT_EQ(0, fake_open(&fr, "arm"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));

	ASSERT_EQ(0, rpd_mbuf_write_speaker(&mb, aac, sizeof(aac), 1234567));

	/* First frame in an empty ring lands at offset 0. */
	fake_desc_at(&fr, 0, desc);
	memcpy(&u32, desc + fr.layout->off_num, 4);
	ASSERT_EQ(1u, u32);
	memcpy(&u32, desc + fr.layout->off_size, 4);
	ASSERT_EQ(sizeof(aac), u32);
	/* The loudspeaker reader filters on bit 1 -- not the microphone's
	 * bit 0, which is a different plane entirely. */
	memcpy(&u16, desc + fr.layout->off_flags, 2);
	ASSERT_EQ(RPD_MEDIA_SPEAKER, u16);
	ASSERT_EQ(0, desc[fr.layout->off_type]);
	ASSERT_EQ(RPD_SPEAKER_CODEC_AAC, desc[fr.layout->off_codec]);
	memcpy(&u16, desc + fr.layout->off_samples, 2);
	ASSERT_EQ(RPD_SPEAKER_SAMPLES, u16);
	memcpy(&u16, desc + fr.layout->off_khz, 2);
	ASSERT_EQ(RPD_SPEAKER_RATE / 1000, u16);
	memcpy(&u32, desc + fr.layout->off_wall_sec, 4);
	ASSERT(u32 > 1600000000u); /* a real wall clock, not zero */

	/* Payload follows the descriptor verbatim. */
	ASSERT_EQ(0xa7, fr.ring[fr.layout->hdr_size]);

	/* Control block advanced the way a reader expects. */
	ASSERT_EQ(1u, fake_get32(fr.base, RPD_OFF_WRITE_NUM));
	ASSERT_EQ(1u, fake_get32(fr.base, RPD_OFF_MIN_NUM));
	ASSERT_EQ(sizeof(aac) + (uint32_t)fr.layout->hdr_size,
		  fake_get32(fr.base, RPD_OFF_DATA_LEN));

	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_write_refused_without_speaker(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	uint8_t aac[16] = {0};

	/* A T7 has no loudspeaker and no room in its descriptor for the
	 * fields the vendor writer fills; writing there is a bug, not a
	 * silent no-op. */
	ASSERT_EQ(0, fake_open(&fr, "t7"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(-ENOTSUP, rpd_mbuf_write_speaker(&mb, aac, sizeof(aac), 0));
	ASSERT_EQ(0u, fake_get32(fr.base, RPD_OFF_WRITE_NUM));
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

TEST rpd_write_rejects_oversize(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	uint8_t *big = malloc(FAKE_RING_SIZE);

	ASSERT(big != NULL);
	memset(big, 0, FAKE_RING_SIZE);
	ASSERT_EQ(0, fake_open(&fr, "arm"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(-EMSGSIZE, rpd_mbuf_write_speaker(&mb, big, FAKE_RING_SIZE, 0));
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	free(big);
	PASS();
}

TEST rpd_write_read_roundtrip_wraps(void)
{
	fake_ring_t fr;
	rpd_mbuf_t wmb, rmb;
	rpd_frame_t f;
	uint8_t aac[400], buf[1024];
	uint32_t expect = 1;

	ASSERT_EQ(0, fake_open(&fr, "arm"));
	ASSERT_EQ(0, rpd_mbuf_open(&wmb, fr.path, fr.layout));
	/* A second handle stands in for the vendor's loudspeaker reader. */
	ASSERT_EQ(0, rpd_mbuf_open(&rmb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&rmb, "auido-out", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&rmb, RPD_MEDIA_SPEAKER));

	/* Far enough past the ring size that descriptors and payloads
	 * straddle the wrap, and eviction has run many times. */
	for (int i = 0; i < 400; i++) {
		int n;

		memset(aac, (uint8_t)i, sizeof(aac));
		ASSERT_EQ(0, rpd_mbuf_write_speaker(&wmb, aac, sizeof(aac), (uint64_t)i * 64000));

		n = rpd_mbuf_read(&rmb, buf, sizeof(buf), &f);
		if (i == 0) {
			ASSERT_EQ(0, n); /* reader stays one frame behind */
			continue;
		}
		ASSERT_EQ((int)sizeof(aac), n);
		ASSERT_EQ(expect, f.num);
		ASSERT_EQ(RPD_MEDIA_SPEAKER, f.flags);
		ASSERT_EQ((uint8_t)(expect - 1), buf[0]);
		ASSERT_EQ((uint8_t)(expect - 1), buf[sizeof(aac) - 1]);
		ASSERT_FALSE(rmb.lost);
		expect++;
	}

	rpd_mbuf_reader_release(&rmb);
	rpd_mbuf_close(&rmb);
	rpd_mbuf_close(&wmb);
	fake_close(&fr);
	PASS();
}

TEST rpd_write_does_not_desync_video_reader(void)
{
	fake_ring_t fr;
	rpd_mbuf_t mb;
	rpd_frame_t f;
	uint8_t aac[120], buf[2048];
	uint32_t video_seen = 0;

	/*
	 * The whole risk of being a second writer: the vendor's frame
	 * counter is one series across every plane, and a video consumer
	 * verifies it is strictly consecutive. Interleaving talkback frames
	 * must therefore leave a video reader intact -- it has to skip ours
	 * by media type without losing its place.
	 */
	ASSERT_EQ(0, fake_open(&fr, "arm"));
	ASSERT_EQ(0, rpd_mbuf_open(&mb, fr.path, fr.layout));
	ASSERT_EQ(0, rpd_mbuf_reader_create(&mb, "raptor", true));
	ASSERT_EQ(0, rpd_mbuf_reader_filter(&mb, RPD_MEDIA_MAIN));

	memset(aac, 0x5a, sizeof(aac));
	for (int i = 0; i < 120; i++) {
		int n;

		/* One video frame from the vendor, one talkback frame from us. */
		fake_publish_n(&fr, RPD_MEDIA_MAIN, (uint8_t)(i % 10 == 0 ? 1 : 2), (uint8_t)i,
			       600);
		ASSERT_EQ(0, rpd_mbuf_write_speaker(&mb, aac, sizeof(aac), (uint64_t)i * 64000));

		while ((n = rpd_mbuf_read(&mb, buf, sizeof(buf), &f)) > 0) {
			ASSERT_EQ(600, n);
			ASSERT_EQ(RPD_MEDIA_MAIN, f.flags);
			video_seen++;
		}
		ASSERT_FALSE(mb.lost);
	}

	/*
	 * All 120 of them. The reader deliberately stays one frame behind the
	 * live edge, and here the frame at that edge is always ours -- so
	 * interleaved talkback actually releases each video frame a touch
	 * sooner than a video-only ring would.
	 */
	ASSERT_EQ(120u, video_seen);

	rpd_mbuf_reader_release(&mb);
	rpd_mbuf_close(&mb);
	fake_close(&fr);
	PASS();
}

SUITE(rpd_write_suite)
{
	RUN_TEST(rpd_write_fills_vendor_descriptor);
	RUN_TEST(rpd_write_refused_without_speaker);
	RUN_TEST(rpd_write_rejects_oversize);
	RUN_TEST(rpd_write_read_roundtrip_wraps);
	RUN_TEST(rpd_write_does_not_desync_video_reader);
}
