/*
 * rwd_rtx.c -- Retransmission of lost video packets (RTCP generic NACK)
 */

#include <stdlib.h>
#include <string.h>

#include "rwd_rtx.h"

#define RTCP_RTPFB     205
#define RTPFB_FMT_NACK 1

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)rd16(p) << 16 | rd16(p + 2);
}

rwd_rtx_t *rwd_rtx_new(void)
{
	rwd_rtx_t *rtx = calloc(1, sizeof(*rtx));
	if (rtx)
		pthread_mutex_init(&rtx->lock, NULL);
	return rtx;
}

void rwd_rtx_free(rwd_rtx_t *rtx)
{
	if (!rtx)
		return;
	pthread_mutex_destroy(&rtx->lock);
	free(rtx);
}

void rwd_rtx_store(rwd_rtx_t *rtx, const struct iovec *iov, size_t iovcnt)
{
	uint8_t head[4];
	size_t have = 0, total = 0;

	/* The sequence number may span iovecs, so collect the header first. */
	for (size_t i = 0; i < iovcnt; i++) {
		const uint8_t *p = iov[i].iov_base;
		for (size_t j = 0; j < iov[i].iov_len && have < sizeof(head); j++)
			head[have++] = p[j];
		total += iov[i].iov_len;
	}
	if (have < sizeof(head) || total > RWD_RTX_MAX_SIZE)
		return;

	uint16_t seq = rd16(head + 2);
	rwd_rtx_slot_t *slot = &rtx->slots[seq % RWD_RTX_PACKETS];

	pthread_mutex_lock(&rtx->lock);
	size_t off = 0;
	for (size_t i = 0; i < iovcnt; i++) {
		if (!iov[i].iov_len)
			continue;
		memcpy(slot->data + off, iov[i].iov_base, iov[i].iov_len);
		off += iov[i].iov_len;
	}
	slot->len = (uint16_t)total;
	slot->seq = seq;
	slot->last_repeat_us = 0;
	pthread_mutex_unlock(&rtx->lock);
}

static int repeat(rwd_rtx_t *rtx, uint16_t seq, int64_t now_us, rwd_rtx_send_fn send, void *arg)
{
	rwd_rtx_slot_t *slot = &rtx->slots[seq % RWD_RTX_PACKETS];

	if (!slot->len || slot->seq != seq)
		return 0;
	if (slot->last_repeat_us && now_us - slot->last_repeat_us < RWD_RTX_MIN_INTERVAL_US)
		return 0;
	slot->last_repeat_us = now_us;
	send(arg, slot->data, slot->len);
	return 1;
}

int rwd_rtx_handle_rtcp(rwd_rtx_t *rtx, uint32_t media_ssrc, const uint8_t *rtcp, size_t len,
			int64_t now_us, rwd_rtx_send_fn send, void *arg)
{
	int sent = 0;

	pthread_mutex_lock(&rtx->lock);
	while (len >= 4) {
		size_t size = ((size_t)rd16(rtcp + 2) + 1) * 4;
		if ((rtcp[0] >> 6) != 2 || size > len)
			break;

		if (rtcp[1] == RTCP_RTPFB && (rtcp[0] & 0x1F) == RTPFB_FMT_NACK && size >= 16 &&
		    rd32(rtcp + 8) == media_ssrc) {
			for (size_t off = 12; off + 4 <= size; off += 4) {
				uint16_t pid = rd16(rtcp + off);
				uint16_t blp = rd16(rtcp + off + 2);

				sent += repeat(rtx, pid, now_us, send, arg);
				for (int bit = 0; bit < 16; bit++)
					if (blp & (1u << bit))
						sent += repeat(rtx, (uint16_t)(pid + bit + 1),
							       now_us, send, arg);
			}
		}
		rtcp += size;
		len -= size;
	}
	pthread_mutex_unlock(&rtx->lock);
	return sent;
}
