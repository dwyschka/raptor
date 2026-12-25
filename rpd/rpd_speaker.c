/*
 * rpd_speaker.c -- talkback: raptor's speaker ring -> the vendor's ring
 *
 * Raptor's inbound audio path already ends in a ring: RSD's ONVIF Profile
 * T backchannel, RWD's WebRTC mic and `rac play` all decode whatever the
 * client sent into PCM16 mono 16 kHz and publish it as the `speaker` ring.
 * On a normal camera RAD reads that ring and hands the PCM to the audio
 * hardware. Here RAD does not run, because the vendor firmware owns the
 * hardware -- so this is the other end of that pipe: read the speaker
 * ring, encode to AAC, and write it into the vendor's own ring tagged for
 * its loudspeaker thread.
 *
 * Three things about the vendor side shape this file:
 *
 *   - It wants ADTS, not raw AAC. Its decoder is fdk-aac driven through
 *     aacDecoder_Fill + DecodeFrame, and aacDecoder_ConfigRaw is not
 *     linked into the daemon at all -- a raw-transport decoder could
 *     never be configured, so the frames have to describe themselves.
 *     (On the AXERA firmwares the same conclusion comes from the ADEC
 *     channel being created with TT_MP4_ADTS and ConfLen 0.)
 *   - Its reader is not permanent. media logs "not recv audio-out data
 *     over 5s, exist audio_out_thread" and exits the thread, so a session
 *     that pauses longer than that has to be opened again.
 *   - Writing into its ring takes the lock its real-time video writer
 *     uses, so a write that cannot get the lock promptly is dropped
 *     instead of queued (see rpd_mbuf_write_speaker).
 *
 * Without AAC in the build there is nothing to encode with, so the whole
 * file compiles away and rpd reports talkback as unavailable.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rpd.h"

#ifdef RAPTOR_AAC
#include <faac.h>
#endif

/*
 * Idle handling. The vendor tears its reader down after 5 s of silence,
 * so the session is closed well before that and reopened on the next
 * frame: a deterministic stop/start beats racing its timeout.
 */
#define RPD_TALKBACK_IDLE_MS 2000

struct rpd_speaker {
	char ring_name[32];
	rss_ring_t *ring;
	uint64_t read_seq;
	uint8_t *pcm; /* ring read buffer (PCM16 from the backchannel) */
	uint32_t pcm_cap;
	int64_t next_open_ms; /* don't hammer rss_ring_open while absent     */

	bool speaking; /* a speak session is open on the device       */
	int64_t last_frame_ms;

	uint64_t n_frames, n_bytes, n_dropped, n_lock_busy;

#ifdef RAPTOR_AAC
	faac_encoder *enc;
	uint8_t *out; /* one encoded ADTS frame */
	uint32_t out_cap;
#endif
};

bool rpd_speaker_available(void)
{
#ifdef RAPTOR_AAC
	return true;
#else
	return false;
#endif
}

#ifndef RAPTOR_AAC

/* Stubs for a build without an AAC encoder. The caller has already logged
 * why talkback is off; these keep the pump loop free of #ifdefs. */
rpd_speaker_t *rpd_speaker_create(const char *ring_name, int bitrate)
{
	(void)ring_name;
	(void)bitrate;
	return NULL;
}

void rpd_speaker_destroy(rpd_speaker_t *sp)
{
	(void)sp;
}

void rpd_speaker_pump(rpd_speaker_t *sp, rpd_mbuf_t *mb, int64_t now_ms)
{
	(void)sp;
	(void)mb;
	(void)now_ms;
}

void rpd_speaker_stats(const rpd_speaker_t *sp, char *buf, size_t buf_size)
{
	(void)sp;
	if (buf_size)
		buf[0] = '\0';
}

#else /* RAPTOR_AAC */

rpd_speaker_t *rpd_speaker_create(const char *ring_name, int bitrate)
{
	rpd_speaker_t *sp = calloc(1, sizeof(*sp));
	faac_encoder_info info = {.struct_size = sizeof(info)};
	faac_params params;
	faac_status status;

	if (!sp)
		return NULL;

	status = faac_params_init(&params, (uint32_t)sizeof(params));
	if (status != FAAC_OK) {
		RSS_ERROR("talkback: faac_params_init: %s", faac_strerror(status));
		goto fail;
	}
	params.sample_rate = RPD_SPEAKER_RATE;
	params.channels = 1;
	/* AAC-LC specifically: the vendor decoder's 1024-sample frame and the
	 * descriptor's sample hint both assume it, and HE-AAC needs 32 kHz. */
	params.object_type = FAAC_OBJ_LC;
	params.stereo_mode = FAAC_STEREO_LR;
	/* No TNS or PNS: only plain AAC-LC is proven on the vendor decoder. */
	params.flags = 0;
	params.bit_rate = (uint32_t)bitrate;
	params.bandwidth = 0;
	params.input_format = FAAC_INPUT_16BIT;
	/* ADTS from the encoder itself -- see the file header for why, and so
	 * there is no hand-rolled header to get wrong. */
	params.stream_format = FAAC_STREAM_ADTS;

	status = faac_encoder_open(&params, &sp->enc);
	if (status != FAAC_OK) {
		RSS_ERROR("talkback: aac encoder open: %s", faac_strerror(status));
		goto fail;
	}
	status = faac_encoder_get_info(sp->enc, &info);
	if (status != FAAC_OK) {
		RSS_ERROR("talkback: aac encoder info: %s", faac_strerror(status));
		goto fail;
	}
	if (info.frame_samples != RPD_SPEAKER_SAMPLES)
		RSS_WARN("talkback: encoder frame is %u samples, descriptor declares %d",
			 info.frame_samples, RPD_SPEAKER_SAMPLES);

	sp->out_cap = info.max_output_bytes;
	sp->out = malloc(sp->out_cap);
	if (!sp->out)
		goto fail;

	rss_strlcpy(sp->ring_name, ring_name, sizeof(sp->ring_name));

	RSS_INFO("talkback: AAC-LC %d Hz mono @ %d bps, ADTS", RPD_SPEAKER_RATE, bitrate);
	return sp;

fail:
	rpd_speaker_destroy(sp);
	return NULL;
}

void rpd_speaker_destroy(rpd_speaker_t *sp)
{
	if (!sp)
		return;
	if (sp->ring) {
		rss_ring_release(sp->ring);
		rss_ring_close(sp->ring);
	}
	if (sp->enc)
		faac_encoder_close(&sp->enc);
	free(sp->out);
	free(sp->pcm);
	free(sp);
}

/* Open the ring when it appears. RSD and RWD create it on the first
 * backchannel packet, so at startup there is usually nothing there; retry
 * at a human pace rather than every poll. */
static bool ensure_ring(rpd_speaker_t *sp, const char *name, int64_t now_ms)
{
	const rss_ring_header_t *hdr;

	if (sp->ring) {
		if (!rss_ring_stale(sp->ring))
			return true;
		/* The producer restarted and unlinked the old object; our
		 * mapping can only ever yield frozen bytes now. */
		RSS_DEBUG("talkback: speaker ring went stale, reopening");
		rss_ring_release(sp->ring);
		rss_ring_close(sp->ring);
		sp->ring = NULL;
		sp->read_seq = 0;
	}
	if (now_ms < sp->next_open_ms)
		return false;
	sp->next_open_ms = now_ms + 1000;

	sp->ring = rss_ring_open(name);
	if (!sp->ring)
		return false;

	rss_ring_check_version(sp->ring, name);
	rss_ring_acquire(sp->ring);
	hdr = rss_ring_get_header(sp->ring);
	if (hdr && hdr->data_size > sp->pcm_cap) {
		free(sp->pcm);
		sp->pcm_cap = hdr->data_size;
		sp->pcm = malloc(sp->pcm_cap);
		if (!sp->pcm) {
			RSS_ERROR("talkback: out of memory for %u byte PCM buffer", sp->pcm_cap);
			sp->pcm_cap = 0;
			rss_ring_release(sp->ring);
			rss_ring_close(sp->ring);
			sp->ring = NULL;
			return false;
		}
	}
	/* Start at the live edge: a backlog of backchannel audio is stale
	 * speech, and playing it late is worse than not playing it. */
	sp->read_seq = hdr ? atomic_load(&hdr->write_seq) : 0;
	RSS_INFO("talkback: speaker ring '%s' opened", name);
	return true;
}

static void end_session(rpd_speaker_t *sp, const char *why)
{
	if (!sp->speaking)
		return;
	sp->speaking = false;
	rpd_speak_stop();
	RSS_INFO("talkback: session ended (%s): frames=%llu bytes=%llu dropped=%llu busy=%llu", why,
		 (unsigned long long)sp->n_frames, (unsigned long long)sp->n_bytes,
		 (unsigned long long)sp->n_dropped, (unsigned long long)sp->n_lock_busy);
}

/* Encode one chunk of PCM and write whatever frames come out. faac
 * batches internally and emits one frame per 1024 samples, so a chunk
 * smaller than a frame produces nothing and a larger one produces
 * several -- hence the loop. */
static void encode_and_write(rpd_speaker_t *sp, rpd_mbuf_t *mb, const int16_t *pcm, int samples,
			     int64_t now_ms)
{
	int fed = 0;

	while (fed < samples) {
		int chunk = samples - fed;
		uint32_t len = 0;
		faac_status status;
		int rc;

		if (chunk > RPD_SPEAKER_SAMPLES)
			chunk = RPD_SPEAKER_SAMPLES;

		status = faac_encoder_encode(sp->enc, pcm + fed, (uint32_t)chunk, sp->out,
					     sp->out_cap, &len);
		fed += chunk;
		if (status != FAAC_OK) {
			RSS_WARN("talkback: aac encode: %s", faac_strerror(status));
			continue;
		}
		if (len == 0)
			continue; /* encoder still filling its frame */

		/* Open the device's speaker path on the first frame, and again
		 * after a pause -- its reader thread exits on a 5 s gap. */
		if (!sp->speaking) {
			sp->speaking = true;
			rpd_speak_start();
			RSS_INFO("talkback: session started");
		}

		rc = rpd_mbuf_write_speaker(mb, sp->out, len, (uint64_t)now_ms * 1000);
		if (rc == 0) {
			sp->n_frames++;
			sp->n_bytes += len;
			sp->last_frame_ms = now_ms;
			continue;
		}
		if (rc == -EAGAIN) {
			/* The vendor's video writer had the ring. Dropping is
			 * the policy, not a failure -- but count it, because a
			 * steady stream of these is audible. */
			sp->n_lock_busy++;
		} else {
			sp->n_dropped++;
			RSS_DEBUG("talkback: write failed: %s", strerror(-rc));
		}
	}
}

void rpd_speaker_pump(rpd_speaker_t *sp, rpd_mbuf_t *mb, int64_t now_ms)
{
	if (!sp)
		return;

	if (!ensure_ring(sp, sp->ring_name, now_ms)) {
		end_session(sp, "ring gone");
		return;
	}

	for (int burst = 0; burst < 16; burst++) {
		rss_ring_slot_t meta;
		uint32_t length = 0;
		int ret;

		ret = rss_ring_read(sp->ring, &sp->read_seq, sp->pcm, sp->pcm_cap, &length, &meta);
		if (ret == RSS_EOVERFLOW) {
			/* We fell behind the backchannel. Speech we skipped is
			 * gone; carry on from wherever the read left us. */
			RSS_DEBUG("talkback: speaker ring overflow, skipping ahead");
			continue;
		}
		if (ret != 0 || length < 2)
			break;

		encode_and_write(sp, mb, (const int16_t *)(const void *)sp->pcm, (int)(length / 2),
				 now_ms);
	}

	if (sp->speaking && now_ms - sp->last_frame_ms > RPD_TALKBACK_IDLE_MS)
		end_session(sp, "idle");
}

void rpd_speaker_stats(const rpd_speaker_t *sp, char *buf, size_t buf_size)
{
	if (!buf_size)
		return;
	if (!sp) {
		buf[0] = '\0';
		return;
	}
	snprintf(buf, buf_size, " talkback=%s frames=%llu busy=%llu dropped=%llu",
		 sp->speaking ? "on" : "idle", (unsigned long long)sp->n_frames,
		 (unsigned long long)sp->n_lock_busy, (unsigned long long)sp->n_dropped);
}

#endif /* RAPTOR_AAC */
