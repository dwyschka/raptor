#include "greatest.h"
#include <string.h>

#include "../rwd/rwd_rtx.h"

#define SSRC 0x11223344u

typedef struct {
	int count;
	uint16_t seqs[32];
	size_t last_len;
	uint8_t last[RWD_RTX_MAX_SIZE];
} sink_t;

static void sink(void *arg, const uint8_t *data, size_t len)
{
	sink_t *s = arg;
	if (s->count < 32)
		s->seqs[s->count] = (uint16_t)(data[2] << 8 | data[3]);
	s->count++;
	s->last_len = len;
	memcpy(s->last, data, len);
}

/* Header split across iovecs, as the transports hand it over. */
static void store(rwd_rtx_t *rtx, uint16_t seq)
{
	uint8_t a[3] = {0x80, 96, (uint8_t)(seq >> 8)};
	uint8_t b[5] = {(uint8_t)seq, 1, 2, 3, 4};
	struct iovec iov[2] = {{a, sizeof(a)}, {b, sizeof(b)}};
	rwd_rtx_store(rtx, iov, 2);
}

static int nack(rwd_rtx_t *rtx, uint32_t ssrc, uint16_t pid, uint16_t blp, int64_t now, sink_t *s)
{
	uint8_t p[] = {/* empty receiver report in front: compound packet */
		       0x80, 201, 0, 1, 0, 0, 0, 1,
		       /* generic NACK */
		       0x81, 205, 0, 3, 0, 0, 0, 1, (uint8_t)(ssrc >> 24), (uint8_t)(ssrc >> 16),
		       (uint8_t)(ssrc >> 8), (uint8_t)ssrc, (uint8_t)(pid >> 8), (uint8_t)pid,
		       (uint8_t)(blp >> 8), (uint8_t)blp};
	return rwd_rtx_handle_rtcp(rtx, SSRC, p, sizeof(p), now, sink, s);
}

TEST rwd_rtx_repeats_reported_packets(void)
{
	rwd_rtx_t *rtx = rwd_rtx_new();
	sink_t s = {0};

	/* across the sequence number wrap */
	store(rtx, 65535);
	store(rtx, 0);
	store(rtx, 1);
	ASSERT_EQ(2, nack(rtx, SSRC, 65535, 0x0002, 1000000, &s));
	ASSERT_EQ(65535, s.seqs[0]);
	ASSERT_EQ(1, s.seqs[1]);

	const uint8_t want[8] = {0x80, 96, 0, 1, 1, 2, 3, 4};
	ASSERT_EQ(sizeof(want), s.last_len);
	ASSERT_EQ(0, memcmp(want, s.last, sizeof(want)));
	rwd_rtx_free(rtx);
	PASS();
}

TEST rwd_rtx_ignores_unknown_packets(void)
{
	rwd_rtx_t *rtx = rwd_rtx_new();
	sink_t s = {0};

	store(rtx, 10);
	ASSERT_EQ(0, nack(rtx, SSRC, 11, 0, 1000000, &s));
	ASSERT_EQ(0, nack(rtx, SSRC + 1, 10, 0, 1000000, &s));
	/* overwritten by a newer packet in the same slot */
	store(rtx, 10 + RWD_RTX_PACKETS);
	ASSERT_EQ(0, nack(rtx, SSRC, 10, 0, 1000000, &s));
	rwd_rtx_free(rtx);
	PASS();
}

TEST rwd_rtx_limits_repeats(void)
{
	rwd_rtx_t *rtx = rwd_rtx_new();
	sink_t s = {0};

	store(rtx, 7);
	ASSERT_EQ(1, nack(rtx, SSRC, 7, 0, 1000000, &s));
	ASSERT_EQ(0, nack(rtx, SSRC, 7, 0, 1000000 + RWD_RTX_MIN_INTERVAL_US - 1, &s));
	ASSERT_EQ(1, nack(rtx, SSRC, 7, 0, 1000000 + RWD_RTX_MIN_INTERVAL_US, &s));
	rwd_rtx_free(rtx);
	PASS();
}

TEST rwd_rtx_rejects_malformed_rtcp(void)
{
	rwd_rtx_t *rtx = rwd_rtx_new();
	sink_t s = {0};
	/* claims more words than it has */
	const uint8_t longer[] = {0x81, 205, 0, 9, 0, 0, 0, 1, 0x11, 0x22, 0x33, 0x44, 0, 7, 0, 0};
	const uint8_t shorter[] = {0x81, 205, 0, 2, 0, 0, 0, 1, 0x11, 0x22, 0x33, 0x44};

	store(rtx, 7);
	ASSERT_EQ(0, rwd_rtx_handle_rtcp(rtx, SSRC, longer, sizeof(longer), 1, sink, &s));
	ASSERT_EQ(0, rwd_rtx_handle_rtcp(rtx, SSRC, shorter, sizeof(shorter), 1, sink, &s));
	ASSERT_EQ(0, rwd_rtx_handle_rtcp(rtx, SSRC, longer, 3, 1, sink, &s));
	rwd_rtx_free(rtx);
	PASS();
}

SUITE(rwd_rtx_suite)
{
	RUN_TEST(rwd_rtx_repeats_reported_packets);
	RUN_TEST(rwd_rtx_ignores_unknown_packets);
	RUN_TEST(rwd_rtx_limits_repeats);
	RUN_TEST(rwd_rtx_rejects_malformed_rtcp);
}
