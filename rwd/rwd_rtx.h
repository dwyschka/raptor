/*
 * rwd_rtx.h -- Retransmission of lost video packets (RTCP generic NACK)
 *
 * Keeps the most recently sent SRTP packets of one client and sends the ones
 * the receiver reports missing again, byte for byte (RFC 4585 without RTX).
 */

#ifndef RWD_RTX_H
#define RWD_RTX_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#define RWD_RTX_PACKETS	 256  /* power of two; about 1 s of a 2 Mbit/s stream */
#define RWD_RTX_MAX_SIZE 1400 /* larger packets are sent but not kept */

/* A packet is not repeated again before this, however often it is reported:
 * the first repeat may still be on its way. */
#define RWD_RTX_MIN_INTERVAL_US 30000

typedef struct {
	uint16_t len; /* 0 = empty */
	uint16_t seq;
	int64_t last_repeat_us;
	uint8_t data[RWD_RTX_MAX_SIZE];
} rwd_rtx_slot_t;

typedef struct {
	pthread_mutex_t lock; /* send thread stores, main thread repeats */
	rwd_rtx_slot_t slots[RWD_RTX_PACKETS];
} rwd_rtx_t;

typedef void (*rwd_rtx_send_fn)(void *arg, const uint8_t *data, size_t len);

rwd_rtx_t *rwd_rtx_new(void);
void rwd_rtx_free(rwd_rtx_t *rtx);

/* Remember one outgoing SRTP packet. */
void rwd_rtx_store(rwd_rtx_t *rtx, const struct iovec *iov, size_t iovcnt);

/* Answer every generic NACK for media_ssrc in a decrypted (compound) RTCP
 * packet. Returns the number of packets handed to send. */
int rwd_rtx_handle_rtcp(rwd_rtx_t *rtx, uint32_t media_ssrc, const uint8_t *rtcp, size_t len,
			int64_t now_us, rwd_rtx_send_fn send, void *arg);

#endif
