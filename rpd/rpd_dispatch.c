/*
 * rpd_dispatch.c -- vendor control messages over POSIX message queues
 *
 * libbase's msgdispatch delivers small control messages between the
 * camera's processes over queues named "/msg_dispatch_<module>". The
 * wire format is little-endian: [0:2] msg_id, [2:4] source module,
 * [4:] payload.
 *
 * The only message RPD sends is request_IDR (msg 1 to module 1, the
 * media daemon), verified against media_arm's handler registrar and
 * media_w7h's handler body. Its payload's first uint16 is a channel
 * bitmask whose bits are exactly the RPD_MEDIA_* plane bits, so the
 * media_type mask we already use for the ring filter doubles as the
 * payload. The handler rejects an empty payload outright.
 *
 * Everything here is best-effort. A camera whose firmware lacks the
 * queue, or whose queue is full because nothing is draining it, still
 * streams -- it just waits out the encoder's natural GOP for the first
 * keyframe instead of getting one on demand.
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <string.h>

#include "rpd.h"

/* mq_attr values libbase creates its queues with, used only if the
 * queue does not exist yet. */
#define RPD_MQ_MAXMSG	   128
#define RPD_MQ_MSGSIZE	   544 /* 0x220 */

#define RPD_MQ_PAYLOAD_MAX 64

static mqd_t dispatch_open(uint16_t dst, char *name, size_t name_size)
{
	struct mq_attr attr;
	mqd_t mqd;

	snprintf(name, name_size, "/msg_dispatch_%u", dst);

	/* Open the existing queue first, exactly like libbase's
	 * open_mqueue (O_RDWR|O_NONBLOCK). This sidesteps create-time
	 * mqueue limits and mode checks on a queue somebody else owns. */
	mqd = mq_open(name, O_RDWR | O_NONBLOCK);
	if (mqd != (mqd_t)-1)
		return mqd;
	if (errno != ENOENT)
		return (mqd_t)-1;

	memset(&attr, 0, sizeof(attr));
	attr.mq_maxmsg = RPD_MQ_MAXMSG;
	attr.mq_msgsize = RPD_MQ_MSGSIZE;
	return mq_open(name, O_RDWR | O_NONBLOCK | O_CREAT, 0777, &attr);
}

int rpd_dispatch_send(uint16_t dst, uint16_t msg_id, uint16_t src, const void *payload,
		      size_t payload_len)
{
	uint8_t msg[4 + RPD_MQ_PAYLOAD_MAX];
	char name[32];
	mqd_t mqd;
	int rc = 0;

	if (payload_len > RPD_MQ_PAYLOAD_MAX)
		return -EINVAL;

	mqd = dispatch_open(dst, name, sizeof(name));
	if (mqd == (mqd_t)-1)
		return -errno;

	memcpy(msg + 0, &msg_id, sizeof(msg_id));
	memcpy(msg + 2, &src, sizeof(src));
	if (payload_len)
		memcpy(msg + 4, payload, payload_len);

	if (mq_send(mqd, (const char *)msg, 4 + payload_len, 0) < 0)
		rc = -errno;

	mq_close(mqd);
	return rc;
}

int rpd_request_idr(uint16_t msg_id, uint32_t media_bits)
{
	uint16_t channels = (uint16_t)media_bits;

	return rpd_dispatch_send(RPD_DISPATCH_MEDIA, msg_id, 0, &channels, sizeof(channels));
}

/*
 * Open the loudspeaker path.
 *
 * The media daemon registers its "auido-out" ring reader only on this
 * message, so a frame written before it arrives has nobody to read it. We
 * impersonate the vendor's Agora client (src module 7) because that is the
 * sender the handler has always seen; the handler does not inspect it, but
 * a log line that matches the firmware's own is worth the constant.
 *
 * Deliberately alone: media_d4h/media_arm/media_w7h all accept msg 0x14
 * (set_volume) too, and it does raise the output level -- but it writes a
 * persisted device setting, which the vendor cloud answers by announcing
 * "settings updated" through the very speaker we are trying to talk
 * through. The device's configured volume already works; Agora's own
 * talkback never touches it.
 *
 * Note the reader is not permanent: media logs "not recv audio-out data
 * over 5s, exist audio_out_thread" and tears the thread down, so a
 * talkback session that pauses must start again -- see rpd_speaker.c.
 */
int rpd_speak_start(void)
{
	return rpd_dispatch_send(RPD_DISPATCH_MEDIA, RPD_MSG_SPEAK_START, RPD_SRC_AGORA, NULL, 0);
}

int rpd_speak_stop(void)
{
	return rpd_dispatch_send(RPD_DISPATCH_MEDIA, RPD_MSG_SPEAK_STOP, RPD_SRC_AGORA, NULL, 0);
}

/* ================================================================
 * PTZ -- ctrl's pan motor, module 2 instead of media's module 1
 * ================================================================ */

/*
 * Why there is an encode step at all, for twelve bytes of three int32s:
 * the field ORDER is the whole risk. It was read off two independent
 * binaries (ctrl's handler and agora's writer, see rpd.h) and nothing in
 * a build or on a running device would notice if it were wrong -- ctrl
 * would just see a ctrl_type where the direction belongs and move the
 * camera somewhere nobody asked for. A pure function makes it a unit
 * test instead of a field report.
 *
 * Explicit little-endian stores rather than memcpy of the struct: the
 * vendor's layout is fixed, ours is whatever the compiler picks, and
 * those agreeing today is not a reason to let the compiler decide.
 */
static void put_le32(uint8_t *p, int32_t v)
{
	uint32_t u = (uint32_t)v;

	p[0] = (uint8_t)(u & 0xff);
	p[1] = (uint8_t)((u >> 8) & 0xff);
	p[2] = (uint8_t)((u >> 16) & 0xff);
	p[3] = (uint8_t)((u >> 24) & 0xff);
}

void rpd_ptz_encode(uint8_t out[RPD_PTZ_WIRE_LEN], const rpd_ptz_cmd_t *cmd)
{
	put_le32(out + 0, cmd->ctrl_type);
	put_le32(out + 4, cmd->dir);
	put_le32(out + 8, cmd->user_id);
}

int rpd_ptz_send(uint16_t dst, uint16_t msg_id, uint16_t src, const rpd_ptz_cmd_t *cmd)
{
	uint8_t wire[RPD_PTZ_WIRE_LEN];

	if (!cmd)
		return -EINVAL;

	rpd_ptz_encode(wire, cmd);
	return rpd_dispatch_send(dst, msg_id, src, wire, sizeof(wire));
}
