/*
 * rpd_main.c -- Raptor Petkit/vendor-ring Daemon
 *
 * Reads already-encoded H.264 and AAC out of the vendor firmware's
 * shared-memory ring and republishes it into raptor's rings, so RSD,
 * RHD, RMR, RWD, RSR and RSP work on a camera whose encoder raptor
 * does not own. See rpd.h for why this daemon exists; rpd_mbuffer.c
 * for the ring contract and the lock-free rule it enforces.
 *
 * Configuration lives in [petkit] in raptor.conf.
 */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rpd.h"

#define RPD_DEFAULT_SHM	   "/dev/shm/media_buffer_frame_buf"
#define RPD_DEFAULT_READER "raptor"
#define RPD_POLL_US	   4000 /* ring poll interval, matches the go2rtc driver */
#define RPD_IDR_MIN_MS	   1000 /* floor between two request_IDR messages        */
#define RPD_STAT_SEC	   60	/* throughput line cadence                       */

typedef struct {
	bool enabled;
	char shm_path[128];
	char layout_name[16];
	char plane[8]; /* "main" or "sub" */
	bool audio;
	bool idr;
	bool timestamps_device;

	char reader_name[16];
	char video_ring_name[32];
	char audio_ring_name[32];
	int video_slots;
	int video_data_mb;
	int audio_slots;
	int audio_data_kb;
	int max_frame_kb;
	int idr_msg_id;
	int fps;       /* 0 = measure from frame arrivals */
	int stream_id; /* -1 = derive from video_ring_name */

	int talkback; /* -1 = whatever the firmware supports */
	int talkback_bitrate;
	char speaker_ring_name[32];

	char log_file[128]; /* empty unless [log] target = file */
	int log_max_kb;	    /* 0 = never emptied */
} rpd_config_t;

typedef struct {
	rpd_config_t settings;
	rpd_layout_t layout;
	rpd_mbuf_t mb;

	rss_ring_t *video_ring;
	rss_ring_t *audio_ring;
	rpd_speaker_t *speaker;

	uint8_t *scratch;
	uint32_t scratch_cap;

	uint16_t media_type; /* ring filter + request_IDR payload */
	uint16_t video_bit;

	bool need_key; /* drop video until the next keyframe */
	bool video_info_set;
	bool audio_info_set;
	int64_t last_idr_ms;

	/* Measured frame rate. The vendor tells us nothing and the SPS
	 * carries no VUI timing on these encoders, but RSD needs a rate for
	 * the RTP clock, so it is counted off the arrivals. */
	uint32_t fps_published;
	uint32_t fps_count;
	int64_t fps_window_start;

	/* Last timestamp handed to each ring, for de-bursting (see next_ts). */
	int64_t last_video_ts;
	int64_t last_audio_ts;

	/* Stream-info fields, resolved once at startup. */
	uint32_t stream_id;
	uint32_t width, height;
	uint8_t profile, level;
	uint32_t audio_rate;

	uint64_t n_video, n_audio, n_lost, n_oversize, n_discarded;
} rpd_state_t;

static volatile sig_atomic_t *running;

static int64_t now_ms(void)
{
	return rss_timestamp_us() / 1000;
}

/* ================================================================
 * Config
 * ================================================================ */

/*
 * The frame descriptor, configured field by field.
 *
 *   [petkit]
 *   hdr_size   = 0x38
 *   num_off    = 0x00
 *   size_off   = 0x04
 *   flags_off  = 0x22
 *   type_off   = 0x20
 *   ...
 *
 * Those four -- hdr_size, num_off, size_off, flags_off -- are required; they
 * are how a frame is found at all and how the vendor's reader decides a frame
 * is for it. Everything else is optional and absent by default.
 *
 * `layout = <name>` is the old shorthand: it preloads a built-in profile's
 * fields and then the explicit keys override them. It still works, so existing
 * configs keep running, but it is deprecated -- a name hides which bytes are
 * actually being read, and the write-side fields it brings along are invisible
 * until talkback writes into the wrong place. Write the parameters instead;
 * rpd/CONFIG.md has a block per device.
 */
static int load_layout(rss_config_t *cfg, rpd_config_t *c, rpd_layout_t *out)
{
	static const char *keys[] = {
		"hdr_size",     "num_off",        "size_off",  "index_off",
		"pts_off",      "type_off",       "flags_off", "sps_off",
		"pps_off",      "wall_sec_off",   "codec_off", "samples_off",
		"khz_off",      "capture_us_off",
	};

	if (*c->layout_name) {
		const rpd_layout_t *base = rpd_layout_find(c->layout_name);

		if (!base) {
			RSS_ERROR("unknown layout '%s' -- drop the layout key and write the "
				  "descriptor fields instead (hdr_size, num_off, size_off, "
				  "flags_off, ...); see rpd/CONFIG.md",
				  c->layout_name);
			return -1;
		}
		*out = *base;
		if (base != rpd_layout_blank()) {
			RSS_WARN("[petkit] layout = %s is deprecated; it preloads "
				 "hdr_size=0x%x num_off=0x%x size_off=0x%x flags_off=0x%x "
				 "type_off=0x%x -- write those directly (rpd/CONFIG.md)",
				 c->layout_name, out->hdr_size, out->off_num, out->off_size,
				 out->off_flags, out->off_type);
		}
	} else {
		*out = *rpd_layout_blank();
	}

	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		char legacy[48];
		const char *raw;
		long v;
		char *end;

		/* The bare key is the documented one. The layout_-prefixed spelling
		 * stays accepted so a config written against the old shorthand keeps
		 * working; it is not documented any more. */
		raw = rss_config_get_str(cfg, "petkit", keys[i], NULL);
		if (!raw || !*raw) {
			snprintf(legacy, sizeof(legacy), "layout_%s", keys[i]);
			raw = rss_config_get_str(cfg, "petkit", legacy, NULL);
			if (raw && *raw)
				RSS_WARN("[petkit] %s is deprecated, use %s", legacy, keys[i]);
		}
		if (!raw || !*raw)
			continue;

		v = strtol(raw, &end, 0); /* accepts decimal and 0x-hex */
		if (*end != '\0') {
			RSS_ERROR("%s = '%s' is not a number", keys[i], raw);
			return -1;
		}
		if (rpd_layout_override(out, keys[i], (int)v) < 0) {
			RSS_ERROR("%s = %ld is out of range", keys[i], v);
			return -1;
		}
		RSS_INFO("descriptor: %s = 0x%lx", keys[i], v);
	}

	/* Whether the device has a loudspeaker. This is only the default for
	 * talkback -- `talkback = true|false` still wins. A named profile brings
	 * its own value along; a field-by-field config has to say so. */
	out->speaker = rss_config_get_bool(cfg, "petkit", "speaker", out->speaker);

	return rpd_layout_validate(out);
}

static int load_config(rss_config_t *cfg, rpd_state_t *st)
{
	rpd_config_t *c = &st->settings;

	c->enabled = rss_config_get_bool(cfg, "petkit", "enabled", false);

	rss_strlcpy(c->shm_path, rss_config_get_str(cfg, "petkit", "shm_path", RPD_DEFAULT_SHM),
		    sizeof(c->shm_path));
	/* No default profile: the descriptor comes from the explicit fields.
	 * Empty means "nothing preloaded" and validate() then names what is
	 * missing, instead of a wrong-firmware default that reads garbage. */
	rss_strlcpy(c->layout_name, rss_config_get_str(cfg, "petkit", "layout", ""),
		    sizeof(c->layout_name));
	rss_strlcpy(c->plane, rss_config_get_str(cfg, "petkit", "plane", "main"), sizeof(c->plane));
	rss_strlcpy(c->reader_name,
		    rss_config_get_str(cfg, "petkit", "reader_name", RPD_DEFAULT_READER),
		    sizeof(c->reader_name));
	rss_strlcpy(c->video_ring_name,
		    rss_config_get_str(cfg, "petkit", "video_ring_name", "main"),
		    sizeof(c->video_ring_name));
	rss_strlcpy(c->audio_ring_name,
		    rss_config_get_str(cfg, "petkit", "audio_ring_name", "audio"),
		    sizeof(c->audio_ring_name));

	c->audio = rss_config_get_bool(cfg, "petkit", "audio", true);
	c->idr = rss_config_get_bool(cfg, "petkit", "request_idr", true);
	c->idr_msg_id = rss_config_get_int(cfg, "petkit", "idr_msg_id", RPD_MSG_REQUEST_IDR);

	/*
	 * The vendor descriptor carries a presentation timestamp, but on
	 * the AXERA firmware it was observed to be wrong often enough to
	 * freeze WebRTC outright. Arrival time from the local monotonic
	 * clock is the default for the same reason it is in the go2rtc
	 * driver; set timestamps = device to trust the camera instead.
	 */
	c->timestamps_device =
		strcmp(rss_config_get_str(cfg, "petkit", "timestamps", "arrival"), "device") == 0;

	c->video_slots = rss_config_get_int(cfg, "petkit", "video_slots", 32);
	c->video_data_mb = rss_config_get_int(cfg, "petkit", "video_data_mb", 2);
	c->audio_slots = rss_config_get_int(cfg, "petkit", "audio_slots", 32);
	c->audio_data_kb = rss_config_get_int(cfg, "petkit", "audio_data_kb", 64);
	c->max_frame_kb = rss_config_get_int(cfg, "petkit", "max_frame_kb", 512);
	c->fps = rss_config_get_int(cfg, "petkit", "fps", 0);
	c->stream_id = rss_config_get_int(cfg, "petkit", "stream_id", -1);

	if (strcmp(rss_config_get_str(cfg, "log", "target", "syslog"), "file") == 0)
		rss_strlcpy(c->log_file, rss_config_get_str(cfg, "log", "file", ""),
			    sizeof(c->log_file));
	c->log_max_kb = rss_config_get_int(cfg, "log", "max_kb", 512);

	/*
	 * Talkback defaults to whether the firmware has a loudspeaker at all
	 * -- the T7 has a microphone and nothing to play through, so there is
	 * no point starting a backchannel consumer on it. 32 kbit/s is ample
	 * for 16 kHz mono speech.
	 */
	{
		const char *tb = rss_config_get_str(cfg, "petkit", "talkback", "auto");

		if (!strcmp(tb, "auto"))
			c->talkback = -1;
		else
			c->talkback = rss_config_get_bool(cfg, "petkit", "talkback", false) ? 1 : 0;
	}
	c->talkback_bitrate = rss_config_get_int(cfg, "petkit", "talkback_bitrate", 32000);
	rss_strlcpy(c->speaker_ring_name,
		    rss_config_get_str(cfg, "petkit", "speaker_ring_name", "speaker"),
		    sizeof(c->speaker_ring_name));

	if (!strcmp(c->plane, "main")) {
		st->video_bit = RPD_MEDIA_MAIN;
	} else if (!strcmp(c->plane, "sub")) {
		st->video_bit = RPD_MEDIA_SUB;
	} else {
		RSS_ERROR("unknown plane '%s' (want main or sub)", c->plane);
		return -1;
	}
	st->media_type = st->video_bit;
	if (c->audio)
		st->media_type |= RPD_MEDIA_AUDIO;

	if (c->video_slots < 4 || c->video_slots > RSS_RING_MAX_SLOTS || c->audio_slots < 4 ||
	    c->audio_slots > RSS_RING_MAX_SLOTS) {
		RSS_ERROR("ring slot counts must be 4..%d", RSS_RING_MAX_SLOTS);
		return -1;
	}
	if (c->max_frame_kb < 32 || c->max_frame_kb > 8192) {
		RSS_ERROR("max_frame_kb must be 32..8192");
		return -1;
	}
	if (c->fps < 0 || c->fps > 120) {
		RSS_ERROR("fps must be 0 (measure) or 1..120");
		return -1;
	}
	if (c->talkback_bitrate < 8000 || c->talkback_bitrate > 128000) {
		RSS_ERROR("talkback_bitrate must be 8000..128000");
		return -1;
	}

	/*
	 * RSD maps ring NAMES to stream indices ("main" -> 0, "sub" -> 1),
	 * and the stream-info cluster's stream_id has to agree with that
	 * mapping, not with which vendor plane we happen to be reading --
	 * reading the vendor's sub plane into the ring called "main" is a
	 * perfectly ordinary setup on a camera whose main plane is 4K.
	 */
	if (c->stream_id >= 0) {
		st->stream_id = (uint32_t)c->stream_id;
	} else if (!strcmp(c->video_ring_name, "sub")) {
		st->stream_id = 1;
	} else {
		st->stream_id = 0;
	}
	st->fps_published = (uint32_t)c->fps;

	return load_layout(cfg, c, &st->layout);
}

/* ================================================================
 * Keyframe requests
 * ================================================================ */

/*
 * Ask the vendor encoder for an immediate IDR. Rate-limited: RSD sets
 * the ring's idr_request flag for every consumer that overflows, and a
 * burst of reconnects would otherwise flood the dispatch queue (which
 * returns EAGAIN when nothing drains it) without producing keyframes
 * any faster than the encoder can emit them.
 */
static void request_idr(rpd_state_t *st, const char *why)
{
	int64_t now = now_ms();
	int rc;

	if (!st->settings.idr)
		return;
	if (st->last_idr_ms && now - st->last_idr_ms < RPD_IDR_MIN_MS)
		return;
	st->last_idr_ms = now;

	rc = rpd_request_idr((uint16_t)st->settings.idr_msg_id, st->media_type);
	if (rc < 0) {
		/* Not fatal: without it the next natural keyframe still
		 * arrives. EAGAIN specifically means the vendor's queue is
		 * full, which usually means its media daemon is wedged. */
		RSS_DEBUG("request_IDR (%s) failed: %s", why, strerror(-rc));
		return;
	}
	RSS_DEBUG("request_IDR sent (%s)", why);
}

/* ================================================================
 * Publish paths
 * ================================================================ */

/*
 * Timestamps, de-bursted.
 *
 * A poll finds whatever the vendor committed since the last one, which is
 * normally one frame but is two whenever the poll lands late -- and the
 * arrival clock then stamps both within microseconds of each other. RSD
 * turns slot timestamps into RTP timestamps, so a pair that close becomes
 * one RTP timestamp for two frames, which a downstream remux reports as
 * duplicate DTS and a strict consumer may reject outright.
 *
 * Forcing a minimum step restores a sane cadence from the same clock: the
 * burst is spread over the interval it was actually produced in. The step
 * is half a frame interval, so it never runs the stream ahead of real time
 * faster than the source can refill it.
 */
static int64_t next_ts(int64_t *last, int64_t now, int64_t min_step)
{
	if (*last != 0 && now < *last + min_step)
		now = *last + min_step;
	*last = now;
	return now;
}

/*
 * Publish the stream-info cluster. Called once the geometry is known and
 * again whenever the measured frame rate moves: the cluster is seqlocked
 * precisely so a producer can rewrite it under live consumers.
 */
static void publish_stream_info(rpd_state_t *st)
{
	rss_ring_set_stream_info(st->video_ring, st->stream_id, RPD_CODEC_H264, st->width,
				 st->height, st->fps_published, 1, st->profile, st->level);
}

/*
 * Frame rate. RSD derives its RTP timestamp step from the ring's declared
 * rate (`frame_dur = 90000 / fps`) and falls back to 30 when the ring
 * declares none, so on a 15 fps camera an undeclared rate doubles every
 * step. Nothing in the bitstream says what the rate is -- these encoders
 * emit no VUI timing -- so it gets counted off the arrivals.
 *
 * Two refinements, both learned from the raw measurement being worse than
 * useless: the window is long enough to average out scheduling jitter,
 * and a measurement close to a rate an encoder would plausibly be
 * configured for snaps to it. A camera running at 15 fps measured as 14.4
 * and declared as 14 gives RSD a timestamp step 3% too large, which is
 * visible downstream as duplicate DTS in a remux; snapping reports the 15
 * the encoder was actually set to. A measurement near nothing in the
 * table is declared as measured, rounded.
 */
#define RPD_FPS_WINDOW_MS  8000
#define RPD_FPS_SNAP_PCT   10

/*
 * Snap a measured rate to a rate an encoder would plausibly be configured
 * for. Takes hundredths, because rounding first and snapping after throws
 * away exactly the information that decides it: a real 25 fps camera
 * measures anywhere around 24.4-25.1 depending on where the poll lands,
 * and 24.4 rounds to 24 while 24.6 rounds to 25 -- a coin flip between
 * two answers that differ by 4% in RSD's RTP timestamp step. Measured on
 * the device: a 25 fps stream reported 24.
 *
 * Nearest wins, not first match, so a value between two table entries
 * picks the closer one instead of whichever is listed earlier.
 */
static uint32_t snap_fps(uint32_t fps_x100)
{
	static const uint32_t nominal[] = {1, 2, 5, 8, 10, 12, 15, 20, 24, 25, 30, 50, 60};
	uint32_t best = 0, best_diff = UINT32_MAX;

	for (size_t i = 0; i < sizeof(nominal) / sizeof(nominal[0]); i++) {
		uint32_t n100 = nominal[i] * 100;
		uint32_t diff = fps_x100 > n100 ? fps_x100 - n100 : n100 - fps_x100;

		if (diff < best_diff) {
			best_diff = diff;
			best = nominal[i];
		}
	}
	if (best && best_diff * 100 <= best * 100 * RPD_FPS_SNAP_PCT)
		return best;
	return (fps_x100 + 50) / 100; /* nothing close; report what we saw */
}

/*
 * Frame rate. RSD derives its RTP timestamp step from the ring's declared
 * rate (`frame_dur = 90000 / fps`) and falls back to 30 when the ring
 * declares none, so on a 25 fps camera an undeclared rate makes every
 * step 20% short. Nothing in the bitstream says what the rate is -- these
 * encoders emit no VUI timing -- so it gets counted off the arrivals over
 * a window long enough to average out scheduling jitter.
 */
static void measure_fps(rpd_state_t *st)
{
	int64_t now = now_ms();
	int64_t elapsed;
	uint32_t fps;

	if (st->settings.fps > 0) /* operator pinned it */
		return;
	if (st->fps_window_start == 0) {
		st->fps_window_start = now;
		st->fps_count = 0;
		return;
	}
	st->fps_count++;
	elapsed = now - st->fps_window_start;
	if (elapsed < RPD_FPS_WINDOW_MS)
		return;

	fps = snap_fps((uint32_t)(((uint64_t)st->fps_count * 100000) / (uint64_t)elapsed));
	st->fps_window_start = now;
	st->fps_count = 0;

	if (fps == 0 || fps > 120 || fps == st->fps_published)
		return;
	st->fps_published = fps;
	if (st->video_info_set) {
		publish_stream_info(st);
		RSS_INFO("video: rate now %u fps", fps);
	}
}

static void publish_video(rpd_state_t *st, const rpd_frame_t *f, uint32_t len)
{
	bool is_key = f->type == 1 || rpd_annexb_is_key(st->scratch, len);
	int64_t ts;

	/*
	 * After a gap, everything up to the next keyframe references frames
	 * we never forwarded. Publishing it hands every consumer a stream
	 * that decodes into garbage until the next IDR; dropping it costs
	 * at most one GOP, and we have already asked for an IDR.
	 */
	if (st->need_key) {
		if (!is_key) {
			st->n_discarded++;
			return;
		}
		st->need_key = false;
		RSS_INFO("resynced on keyframe num=%u", f->num);
	}

	/* The stream-info cluster is what RSD turns into SDP, so it has to
	 * be right before the first client arrives. The vendor tells us
	 * nothing: take it from the first SPS we see. */
	if (!st->video_info_set && is_key) {
		rpd_sps_info_t sps;

		if (rpd_sps_parse(st->scratch, len, &sps) == 0) {
			st->width = sps.width;
			st->height = sps.height;
			st->profile = sps.profile;
			st->level = sps.level;
			publish_stream_info(st);
			st->video_info_set = true;
			RSS_INFO("video: H.264 %ux%u profile=%u level=%u", sps.width, sps.height,
				 sps.profile, sps.level);
		}
	}

	measure_fps(st);
	if (st->settings.timestamps_device) {
		ts = (int64_t)f->pts;
	} else {
		uint32_t fps = st->fps_published ? st->fps_published : 30;

		ts = next_ts(&st->last_video_ts, rss_timestamp_us(), 500000 / fps);
	}

	/*
	 * No source sequence. The vendor's frame counter is monotonic
	 * across EVERY media type in its ring -- main video, sub video and
	 * audio share one series -- so handing it to a single-plane ring
	 * would report every frame of the other planes as a lost source
	 * frame (measured: ~35% phantom drop_source on a video+audio
	 * camera). There is no per-plane counter in the descriptor to use
	 * instead, so loss is reported through rpd's own lost/discarded
	 * counters rather than through a fabricated src_seq.
	 */
	rss_ring_publish(st->video_ring, st->scratch, len, ts,
			 rpd_annexb_first_nal(st->scratch, len), is_key ? 1 : 0, RSS_SRC_SEQ_NONE);
	st->n_video++;
}

static void publish_audio(rpd_state_t *st, const rpd_frame_t *f, uint32_t len)
{
	const uint8_t *payload = st->scratch;
	uint32_t payload_len = len;
	rpd_adts_t adts;
	int64_t ts;

	/*
	 * The vendor ring carries ADTS-framed AAC; RTP's mpeg4-generic
	 * payload (and raptor's own AAC producers) carry raw access
	 * units, so the header comes off here. Firmware that publishes
	 * raw AAC already passes through untouched.
	 */
	if (rpd_adts_parse(payload, payload_len, &adts) == 0) {
		payload += adts.hdr_len;
		payload_len = adts.frame_len - adts.hdr_len;

		if (!st->audio_info_set) {
			rss_ring_set_stream_info(st->audio_ring, 0x10, RPD_CODEC_AAC,
						 1024 /* samples per AAC-LC frame */, 0,
						 adts.sample_rate, 1, adts.aot, 0);
			st->audio_rate = adts.sample_rate;
			st->audio_info_set = true;
			RSS_INFO("audio: AAC %u Hz, %u channel(s), aot=%u", adts.sample_rate,
				 adts.channels, adts.aot);
		}
	} else if (!st->audio_info_set) {
		/* No ADTS to read the rate from. 16 kHz mono is what every
		 * firmware in this family captures; override in config by
		 * disabling audio and running RAD if it ever differs. */
		rss_ring_set_stream_info(st->audio_ring, 0x10, RPD_CODEC_AAC, 1024, 0, 16000, 1, 2,
					 0);
		st->audio_rate = 16000;
		st->audio_info_set = true;
		RSS_WARN("audio: payload is not ADTS, assuming raw AAC-LC 16 kHz");
	}

	/* 1024 samples at the declared rate is the frame interval; half of
	 * that is the minimum step, as for video. */
	if (st->settings.timestamps_device)
		ts = (int64_t)f->pts;
	else
		ts = next_ts(&st->last_audio_ts, rss_timestamp_us(),
			     st->audio_rate ? 512000000 / (int64_t)st->audio_rate : 32000);
	rss_ring_publish(st->audio_ring, payload, payload_len, ts, RPD_CODEC_AAC, 0,
			 RSS_SRC_SEQ_NONE);
	st->n_audio++;
}

/* ================================================================
 * Setup / teardown
 * ================================================================ */

static int rings_create(rpd_state_t *st)
{
	const rpd_config_t *c = &st->settings;

	st->video_ring = rss_ring_create(c->video_ring_name, (uint32_t)c->video_slots,
					 (uint32_t)c->video_data_mb * 1024 * 1024);
	if (!st->video_ring) {
		RSS_ERROR("failed to create video ring '%s'", c->video_ring_name);
		return -1;
	}
	RSS_INFO("video ring '%s': %d slots, %d MB", c->video_ring_name, c->video_slots,
		 c->video_data_mb);

	if (c->audio) {
		st->audio_ring = rss_ring_create(c->audio_ring_name, (uint32_t)c->audio_slots,
						 (uint32_t)c->audio_data_kb * 1024);
		if (!st->audio_ring) {
			RSS_ERROR("failed to create audio ring '%s'", c->audio_ring_name);
			return -1;
		}
		RSS_INFO("audio ring '%s': %d slots, %d KB", c->audio_ring_name, c->audio_slots,
			 c->audio_data_kb);
	}
	return 0;
}

static void rings_destroy(rpd_state_t *st)
{
	if (st->video_ring)
		rss_ring_destroy(st->video_ring);
	if (st->audio_ring)
		rss_ring_destroy(st->audio_ring);
	st->video_ring = NULL;
	st->audio_ring = NULL;
}

/* ================================================================
 * Main loop
 * ================================================================ */

/*
 * The log usually lives in /tmp, which is RAM on these cameras: left alone it
 * grew to 14 MB in a month, and the kernel then OOM-killed the vendor's media
 * daemon. Emptying it in place is safe for RSD too, which shares the file:
 * every raptor daemon has it open for append.
 */
static void log_limit(const rpd_config_t *c)
{
	struct stat sb;

	if (!c->log_file[0] || c->log_max_kb <= 0)
		return;
	if (stat(c->log_file, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    sb.st_size <= (off_t)c->log_max_kb * 1024)
		return;
	if (truncate(c->log_file, 0) == 0)
		RSS_INFO("log emptied, it had reached %d KiB", c->log_max_kb);
	else
		RSS_WARN("cannot empty %s: %s", c->log_file, strerror(errno));
}

static void pump(rpd_state_t *st)
{
	int64_t next_stat = now_ms() + RPD_STAT_SEC * 1000;
	uint64_t last_video = 0, last_audio = 0;

	while (*running) {
		rpd_frame_t f;
		int n;
		bool idle = true;

		/* Drain everything the ring has before sleeping: at 75 fps
		 * with a 4 ms poll there is usually more than one frame
		 * waiting, and leaving them queued only adds latency. */
		for (int burst = 0; burst < 64; burst++) {
			n = rpd_mbuf_read(&st->mb, st->scratch, st->scratch_cap, &f);
			if (n == 0)
				break;
			idle = false;

			if (n == -ENOSPC) {
				st->n_oversize++;
				RSS_WARN("frame larger than max_frame_kb=%d, dropped -- raise it",
					 st->settings.max_frame_kb);
				continue;
			}
			if (n == -EIO) {
				/* Cursor desync; rpd_mbuf_read already
				 * resynced and set the lost flag. */
				continue;
			}

			if (f.flags & RPD_MEDIA_AUDIO) {
				if (st->audio_ring)
					publish_audio(st, &f, (uint32_t)n);
			} else {
				publish_video(st, &f, (uint32_t)n);
			}
		}

		if (st->mb.lost) {
			st->mb.lost = false;
			st->n_lost++;
			if (!st->need_key) {
				st->need_key = true;
				request_idr(st, "frame loss");
			}
		}

		/* A consumer that overflowed (a client that just connected,
		 * or one that fell behind) asks for a keyframe through the
		 * ring header; forward that to the vendor encoder. */
		if (rss_ring_check_idr(st->video_ring)) {
			request_idr(st, "consumer request");
		}

		/* Talkback runs in this same loop rather than a thread: it
		 * keeps the one place that touches the vendor ring's mutex
		 * single-threaded and auditable, and encoding a 64 ms AAC
		 * frame costs far less than the frame interval it buys. */
		rpd_speaker_pump(st->speaker, &st->mb, now_ms());

		if (now_ms() >= next_stat) {
			char readers[256];
			char talk[128];

			rpd_mbuf_readers(&st->mb, readers, sizeof(readers));
			rpd_speaker_stats(st->speaker, talk, sizeof(talk));
			RSS_INFO("video=%llu (+%llu) audio=%llu (+%llu) lost=%llu "
				 "discarded=%llu write_num=%u readers=[%s]%s",
				 (unsigned long long)st->n_video,
				 (unsigned long long)(st->n_video - last_video),
				 (unsigned long long)st->n_audio,
				 (unsigned long long)(st->n_audio - last_audio),
				 (unsigned long long)st->n_lost,
				 (unsigned long long)st->n_discarded, rpd_mbuf_write_num(&st->mb),
				 readers, talk);
			last_video = st->n_video;
			last_audio = st->n_audio;
			next_stat = now_ms() + RPD_STAT_SEC * 1000;
			log_limit(&st->settings);
		}

		if (idle)
			usleep(RPD_POLL_US);
	}
}

int main(int argc, char **argv)
{
	rss_daemon_ctx_t ctx;
	rpd_state_t st;
	int ret;

	memset(&st, 0, sizeof(st));
	st.mb.fd = -1;
	st.mb.slot = -1;

	ret = rss_daemon_init(&ctx, "rpd", argc, argv, NULL);
	if (ret != 0)
		return ret < 0 ? 1 : 0;
	running = ctx.running;

	if (load_config(ctx.cfg, &st) < 0) {
		rss_config_free(ctx.cfg);
		return 1;
	}
	if (!st.settings.enabled) {
		RSS_INFO("rpd disabled in config, exiting");
		rss_config_free(ctx.cfg);
		return 0;
	}

	st.scratch_cap = (uint32_t)st.settings.max_frame_kb * 1024;
	st.scratch = malloc(st.scratch_cap);
	if (!st.scratch) {
		RSS_ERROR("out of memory allocating %u byte frame buffer", st.scratch_cap);
		rss_config_free(ctx.cfg);
		return 1;
	}

	if (rpd_mbuf_open(&st.mb, st.settings.shm_path, &st.layout) < 0)
		goto out;

	if (rpd_mbuf_reader_create(&st.mb, st.settings.reader_name, true) < 0)
		goto out;
	if (rpd_mbuf_reader_filter(&st.mb, st.media_type) < 0)
		goto out;

	if (rings_create(&st) < 0)
		goto out;

	/*
	 * Talkback, if the firmware has a loudspeaker and the build has an
	 * encoder. It is a consumer of raptor's own `speaker` ring, which RSD
	 * or RWD creates when a client first sends audio, so nothing is
	 * opened here -- the pump polls for it.
	 */
	if (st.settings.talkback < 0 ? st.layout.speaker : st.settings.talkback != 0) {
		if (!rpd_speaker_available()) {
			RSS_WARN("talkback requested but this build has no AAC encoder "
				 "(build with AAC=1)");
		} else {
			st.speaker = rpd_speaker_create(st.settings.speaker_ring_name,
							st.settings.talkback_bitrate);
			if (!st.speaker)
				RSS_WARN("talkback disabled: encoder setup failed");
		}
	} else if (!st.layout.speaker) {
		RSS_INFO("talkback off: firmware '%s' has no loudspeaker", st.layout.name);
	}

	/* The first keyframe decides how long the first client waits. */
	st.need_key = true;
	request_idr(&st, "startup");

	RSS_INFO("rpd running (plane=%s audio=%s talkback=%s layout=%s, ring %u KiB)",
		 st.settings.plane, st.settings.audio ? "yes" : "no", st.speaker ? "yes" : "no",
		 st.layout.name, st.mb.ring_size / 1024);

	pump(&st);

	RSS_INFO("rpd stopping: video=%llu audio=%llu lost=%llu discarded=%llu oversize=%llu",
		 (unsigned long long)st.n_video, (unsigned long long)st.n_audio,
		 (unsigned long long)st.n_lost, (unsigned long long)st.n_discarded,
		 (unsigned long long)st.n_oversize);
	ret = 0;

out:
	rpd_speaker_destroy(st.speaker);
	rings_destroy(&st);
	rpd_mbuf_reader_release(&st.mb);
	rpd_mbuf_close(&st.mb);
	free(st.scratch);
	rss_daemon_cleanup("rpd");
	rss_config_free(ctx.cfg);
	return ret == 0 ? 0 : 1;
}
