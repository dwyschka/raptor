/*
 * rpd.h -- Raptor Petkit/vendor-ring Daemon
 *
 * RVD owns the ISP and encoder and publishes into raptor's rings. On a
 * camera whose vendor firmware already owns the hardware -- Petkit/
 * Ingenic-T7 and its AXERA siblings -- that path is closed: the vendor's
 * `media` daemon drives the encoder and publishes H.264 + AAC into its
 * own POSIX shared-memory ring, `/dev/shm/media_buffer_frame_buf`.
 *
 * RPD replaces RVD+RAD there. It registers as a reader on the vendor
 * ring, copies the already-encoded frames out, and republishes them into
 * raptor's `main`/`sub`/`audio` rings, so every raptor consumer (RSD,
 * RHD, RMR, RWD, RSR, RSP) works unchanged. No HAL, no vendor SDK, no
 * encoder: this daemon links only raptor-common and raptor-ipc.
 *
 * The vendor ring's layout is reverse-engineered, not documented, and it
 * differs per firmware generation -- see rpd_layout_t and the profiles in
 * rpd_mbuffer.c for what was pinned from which binary.
 */

#ifndef RPD_H
#define RPD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rss_common.h"
#include "rss_ipc.h"

/*
 * Codec ids as they appear in the ring header. The video value matches
 * rss_codec_t in raptor_hal.h and the audio one matches RSD_CODEC_AAC
 * (the RTP payload type RSD assigns AAC); they are repeated here so RPD
 * stays free of both the HAL headers and RSD's private header -- it
 * links neither.
 */
#define RPD_CODEC_H264 0
#define RPD_CODEC_AAC  97

/* ================================================================
 * Vendor ring geometry (identical across every known firmware --
 * these are application-level values in libbase, not kernel ABI)
 * ================================================================ */

#define RPD_CTRL_SIZE  0x3e8 /* control block; ring data begins here      */
#define RPD_SLOT_SIZE  0x2c  /* per-reader slot size                      */
#define RPD_SLOT_COUNT 20    /* reader slots in the control block         */
#define RPD_SLOT_ARRAY 0x2c  /* control-block offset of the slot array    */
#define RPD_NAME_MAX   15    /* strncpy(name, 0xf) in libbase             */

/* Control-block field offsets (uint32 each). */
#define RPD_OFF_WRITE_NUM 0x18 /* newest committed frame sequence        */
#define RPD_OFF_MIN_NUM	  0x1c /* oldest still-available sequence        */
#define RPD_OFF_DATA_LEN  0x20 /* bytes currently occupied               */
#define RPD_OFF_TAIL_POS  0x24 /* ring offset of the oldest frame        */
#define RPD_OFF_HEAD_POS  0x28 /* ring offset of the write head          */

/* Reader-slot field offsets, relative to the slot base. */
#define RPD_SLOT_NAME	     0x00 /* char[16]                            */
#define RPD_SLOT_INDEX	     0x10 /* uint16, slot number                 */
#define RPD_SLOT_FILTER	     0x12 /* uint16, wanted media bits           */
#define RPD_SLOT_LAST_NUM    0x14 /* uint32, producer-side bookkeeping   */
#define RPD_SLOT_BUF_CAP     0x1c /* uint32, producer copy-out capacity  */
#define RPD_SLOT_BUF_PTR     0x20 /* void*, producer copy-out buffer     */
#define RPD_SLOT_ACTIVE	     0x24 /* uint32, 1 = slot in use             */
#define RPD_SLOT_WANT_WAKEUP 0x28 /* uint32, reader parks on semaphore   */

/* Media-type bits, shared by the frame descriptor's type_flags field,
 * the reader slot's filter mask, and the request_IDR dispatch payload. */
#define RPD_MEDIA_AUDIO 0x1 /* bit 0: captured microphone audio          */
#define RPD_MEDIA_MAIN	0x4 /* bit 2: main-stream video   (encoder chn0) */
#define RPD_MEDIA_SUB	0x8 /* bit 3: sub-stream video    (encoder chn1) */

/*
 * Talkback audio goes the other way, and on a DIFFERENT bit: the vendor
 * media daemon's loudspeaker thread registers a ring reader named
 * "auido-out" (the firmware's spelling) whose filter is bit 1. Captured
 * microphone audio is bit 0 and is not the same plane.
 */
#define RPD_MEDIA_SPEAKER 0x2

/* The media daemon's AAC decoder is fed 16 kHz mono, 1024 samples per
 * AAC-LC frame, and the descriptor's codec tag for AAC is 4. */
#define RPD_SPEAKER_RATE      16000
#define RPD_SPEAKER_SAMPLES   1024
#define RPD_SPEAKER_CODEC_AAC 4

/* ================================================================
 * Per-firmware frame descriptor
 * ================================================================ */

/*
 * The frame descriptor that precedes every payload in the vendor ring.
 * Its size and field offsets are the only thing that varies between
 * firmware generations; everything else above is byte-identical.
 *
 * A negative offset marks a field this firmware's descriptor does not
 * have. Readers treat it as zero rather than indexing outside the
 * copied header.
 */
typedef struct {
	const char *name;
	int hdr_size; /* total descriptor bytes before the payload   */
	int off_num;  /* uint32 monotonic frame sequence             */
	int off_size; /* uint32 payload length                       */
	int off_index;
	int off_pts;   /* uint64 presentation time, microseconds      */
	int off_type;  /* uint8  1 = video I-frame, 2 = P             */
	int off_flags; /* uint16 type_flags / filter bitmask          */
	int off_sps;   /* uint16 SPS length prefixed into the payload */
	int off_pps;   /* uint16 PPS length prefixed into the payload */

	/*
	 * Write-side only, for talkback. These are the fields the vendor's
	 * own ring writer fills that a reader never looks at, pinned from
	 * the Agora client's audio-out path on each firmware. Absent on a
	 * descriptor that has no room for them (T7).
	 */
	bool speaker;	    /* device has a loudspeaker at all         */
	int off_wall_sec;   /* uint32 wall-clock seconds              */
	int off_capture_us; /* uint64 capture time, microseconds      */
	int off_codec; /* uint8  payload codec (4 = AAC)          */
	/*
	 * Two u16 codec hints whose meaning is NOT fixed: observed live on
	 * a D4H ring, the vendor's own writer puts width/height there for
	 * video (576/360 on its sub plane) and 16/16000 for microphone
	 * audio, while its Agora client puts 1024/16 on talkback frames.
	 * Producers disagree, which is the clearest evidence that no
	 * consumer reads them. We write what the talkback producer writes.
	 */
	int off_samples;
	int off_khz;
} rpd_layout_t;

/* Parsed descriptor, layout-independent. */
typedef struct {
	uint32_t num;
	uint32_t size;
	uint32_t index;
	uint64_t pts;
	uint8_t type;
	uint16_t flags;
	uint16_t sps;
	uint16_t pps;
} rpd_frame_t;

/* Look up a built-in profile by name: "t7"/"mips"/"ingenic",
 * "arm"/"axera"/"d4sh"/"d4sh2", "w7h"/"w7". Returns NULL if unknown. */
/* The blank descriptor -- every field absent. Base for a device described
 * field by field in [petkit], which is the normal way; the named profiles are
 * only shorthand. */
const rpd_layout_t *rpd_layout_blank(void);

/* Look up a named profile. "none"/"custom"/"configured" and an empty name all
 * give the blank descriptor. */
const rpd_layout_t *rpd_layout_find(const char *name);

/* Apply a single per-field override ("hdr_size", "flags_off", ...) so a
 * firmware matching no built-in profile is describable in raptor.conf.
 * Returns 0 on success, -1 on an unknown key or an out-of-range value. */
int rpd_layout_override(rpd_layout_t *l, const char *key, int value);

/* Validate that every offset fits inside hdr_size. Returns 0 or -1. */
int rpd_layout_validate(const rpd_layout_t *l);

/* ================================================================
 * Vendor ring mapping
 * ================================================================ */

typedef struct {
	int fd;
	uint8_t *base;	    /* whole mapping: control block + ring      */
	uint8_t *ring;	    /* base + RPD_CTRL_SIZE                     */
	size_t map_size;    /* bytes mapped                             */
	uint32_t ring_size; /* power of two                             */
	uint32_t ring_mask; /* ring_size - 1                            */
	rpd_layout_t layout;

	/* Reader state. Only name/index/filter/active live in the shared
	 * slot; the read cursor is process-local -- the vendor producer
	 * never consults it. */
	int slot;
	int slot_off;
	uint16_t filter;
	uint32_t last_num;
	uint32_t last_pos;
	bool lost; /* a gap was seen; consumer should resync on a keyframe */
} rpd_mbuf_t;

/* Map the existing vendor ring. Does not create it -- the vendor
 * pipeline owns its lifecycle. Returns 0 on success, -1 on error. */
int rpd_mbuf_open(rpd_mbuf_t *mb, const char *shm_path, const rpd_layout_t *layout);
void rpd_mbuf_close(rpd_mbuf_t *mb);

/* Register (or re-use) a reader slot. start_newest begins at the live
 * edge and discards the backlog, which is what the vendor's own
 * "ts-server" reader does. Returns 0 or -1. */
int rpd_mbuf_reader_create(rpd_mbuf_t *mb, const char *name, bool start_newest);
int rpd_mbuf_reader_filter(rpd_mbuf_t *mb, uint16_t mask);
void rpd_mbuf_reader_release(rpd_mbuf_t *mb);

/*
 * Copy the next matching frame into dest. Returns the payload length,
 * 0 when nothing is ready yet, -ENOSPC when the frame exceeds dest_size
 * and -EIO on a desync (the cursor is resynced and mb->lost is set).
 *
 * This never takes the ring's process-shared mutex -- see rpd_mbuffer.c.
 */
int rpd_mbuf_read(rpd_mbuf_t *mb, uint8_t *dest, uint32_t dest_size, rpd_frame_t *out);

/*
 * Append one AAC frame to the vendor ring, tagged for the loudspeaker
 * (RPD_MEDIA_SPEAKER), and wake any reader filtering on that bit.
 *
 * Unlike the read path this MUST take the ring's process-shared mutex --
 * it mutates the same write cursor the vendor's video writer does, and
 * there is no lock-free way to add a second writer. It therefore takes
 * the lock only with a short bounded wait and gives up rather than
 * queue behind the real-time writer: a dropped talkback frame is a
 * click, a stalled video encoder is a camera reboot.
 *
 * Returns 0 on success, -ENOTSUP when the firmware has no loudspeaker,
 * -EAGAIN when the lock was busy (frame dropped), -EMSGSIZE when the
 * frame cannot fit the ring, -EBADF when the ring is not open.
 */
int rpd_mbuf_write_speaker(rpd_mbuf_t *mb, const uint8_t *payload, uint32_t len, uint64_t pts_us);

uint32_t rpd_mbuf_write_num(const rpd_mbuf_t *mb);
/* Writes a one-line census of the registered reader slots into buf. */
void rpd_mbuf_readers(const rpd_mbuf_t *mb, char *buf, size_t buf_size);

/* ================================================================
 * Dispatch (vendor control messages over POSIX message queues)
 * ================================================================ */

/*
 * Module ids, read out of each daemon's own dispatch_init_name() call in
 * the T6 firmware (951) rather than inferred from who sends what:
 *
 *   1 media   2 ctrl   4 cloud   5 watchdog   7 agora   8 ble
 *   9 pktool  10 logUpload
 *
 * Only media is addressed from here. ctrl is module 2 and owns the T6's
 * pan motor (msg 0x1004) -- see raptor_memory.md section 10; RPD does not
 * speak to it.
 */
#define RPD_DISPATCH_MEDIA  1 /* module id of the vendor media daemon   */
#define RPD_MSG_REQUEST_IDR 1 /* media's dispatch_handler_request_IDR   */

/*
 * Talkback verbs, and the source module we send them as.
 *
 * The loudspeaker path is not running until something asks for it: the
 * media daemon registers its "auido-out" ring reader only on speak_start.
 * The vendor's own Agora client sends exactly this one message and
 * nothing else -- notably NOT set_volume (0x14), which does work but
 * changes a persisted device setting, so the cloud announces "settings
 * updated" over the loudspeaker. Volume comes from the device config and
 * is already correct, or Agora's own talkback would be silent too.
 */
#define RPD_MSG_SPEAK_START 0x0a
#define RPD_MSG_SPEAK_STOP  0x0b
#define RPD_SRC_AGORA	    7 /* agora_t6: dispatch_init_name(7, ...)   */

/* ================================================================
 * PTZ -- the pan motor, which lives in ctrl and not in media
 * ================================================================ */

/*
 * The T6 (Purobot Ultra) is the first device in this family with a camera
 * pan motor. It is NOT reachable the way everything else here is: media
 * owns the encoder and the ring, but the motor belongs to ctrl, which is
 * dispatch module 2.
 *
 * Pinned from both ends of the same message, which is what makes the
 * field order trustworthy:
 *
 *   reader  ctrl_t6!dispatch_handler_pk_motor_ptz_ctrl @0x487e8c,
 *           registered as dispatch_set_handler(0x1004, ...); it memcpys
 *           exactly 12 bytes out of the payload
 *   writer  agora_t6!__on_rtm_message @0x40ee34, which fills those 12
 *           bytes from the RTM JSON command "ptz_ctrl" (payload.type ->
 *           ctrl_type, payload.ptz_dir -> dir, the sender's RTM uid ->
 *           user_id) and calls dispatch_send_msg(0x1004, 2, &p, 12)
 *
 * RPD itself never sends this -- the pan motor has nothing to do with
 * publishing frames. It lives here because this file is the one place
 * that knows libbase's dispatch wire format, and RPTZ builds against it.
 *
 * Deliberately fire-and-forget, like request_IDR: ctrl answers with msg
 * 0x5004 to module 7, i.e. to agora, not to us. Reading that reply would
 * mean draining agora's own queue, which would break the vendor app.
 */
#define RPD_DISPATCH_CTRL 2	 /* ctrl_t6: dispatch_init_name(2, ...)   */
#define RPD_MSG_PTZ_CTRL  0x1004 /* ctrl's dispatch_handler_pk_motor_ptz */

/*
 * ctrl_type. The two step sizes are the vendor's own, read out of the
 * handler: coarse moves the target by 500 steps, fine by 0x46 (70).
 * ROTATE runs pk_motor_turn_rotaring_camera() instead of stepping.
 */
#define RPD_PTZ_FINE   0
#define RPD_PTZ_COARSE 1
#define RPD_PTZ_ROTATE 2

/* dir. Which sign is physically left is NOT established -- see rptz.h. */
#define RPD_PTZ_DIR_STOP 0
#define RPD_PTZ_DIR_POS	 1
#define RPD_PTZ_DIR_NEG	 (-1)

/* The payload ctrl copies out, 12 bytes, little endian on every device
 * this family ships. */
typedef struct {
	int32_t ctrl_type;
	int32_t dir;
	int32_t user_id; /* ctrl's lock holder; 0 claims a free lock */
} rpd_ptz_cmd_t;

#define RPD_PTZ_WIRE_LEN 12

/*
 * Serialise a command into the bytes ctrl expects. Split out from the
 * send so the field order is testable without a message queue -- it is
 * the one thing here that cannot be checked by looking at the device.
 */
void rpd_ptz_encode(uint8_t out[RPD_PTZ_WIRE_LEN], const rpd_ptz_cmd_t *cmd);

/* Send one PTZ command. Best-effort, like every dispatch here.
 * Returns 0 or -errno. */
int rpd_ptz_send(uint16_t dst, uint16_t msg_id, uint16_t src, const rpd_ptz_cmd_t *cmd);

/* Send one control message to /msg_dispatch_<dst>. Best-effort: a
 * missing or full queue is reported, never fatal. Returns 0 or -errno. */
int rpd_dispatch_send(uint16_t dst, uint16_t msg_id, uint16_t src, const void *payload,
		      size_t payload_len);

/* Ask the vendor encoder for an immediate keyframe on the planes named
 * by media_bits (the same RPD_MEDIA_* mask used for the ring filter). */
int rpd_request_idr(uint16_t msg_id, uint32_t media_bits);

/* Open / close the loudspeaker path. Best-effort, like every dispatch. */
int rpd_speak_start(void);
int rpd_speak_stop(void);

/* Post the POSIX semaphore the vendor reader in `slot` parks on, so a
 * written frame is consumed now instead of after its poll timeout. */
/* Wake the vendor reader described by the slot at `slot_off` and clear its
 * want_wakeup handshake. Writes directly to glibc's named-semaphore file
 * rather than calling sem_open -- see the comment in rpd_mbuffer.c. */
void rpd_sem_post_reader(rpd_mbuf_t *mb, int slot_off);

/* ================================================================
 * Talkback: raptor's speaker ring -> the vendor's loudspeaker
 * ================================================================ */

typedef struct rpd_speaker rpd_speaker_t;

/* False in a build without an AAC encoder (no AAC=1): there is then
 * nothing to encode the backchannel PCM with, and talkback stays off. */
bool rpd_speaker_available(void);

/* Create the talkback path. `ring_name` is raptor's inbound audio ring
 * (normally "speaker"); it need not exist yet -- RSD and RWD create it on
 * the first backchannel packet, and this polls for it. NULL on failure. */
rpd_speaker_t *rpd_speaker_create(const char *ring_name, int bitrate);
void rpd_speaker_destroy(rpd_speaker_t *sp);

/* Move whatever the backchannel has produced into the vendor ring. Called
 * from the main poll loop; never blocks. */
void rpd_speaker_pump(rpd_speaker_t *sp, rpd_mbuf_t *mb, int64_t now_ms);

/* One-line counters for the periodic status log. */
void rpd_speaker_stats(const rpd_speaker_t *sp, char *buf, size_t buf_size);

/* ================================================================
 * H.264 SPS geometry
 * ================================================================ */

typedef struct {
	uint32_t width;
	uint32_t height;
	uint8_t profile;
	uint8_t level;
} rpd_sps_info_t;

/* Parse the first SPS found in an Annex B access unit. Returns 0 on
 * success, -1 if the AU carries no parseable SPS. */
int rpd_sps_parse(const uint8_t *au, uint32_t len, rpd_sps_info_t *out);

/* NAL type of the first VCL/parameter-set NAL in an Annex B AU, or 0. */
uint8_t rpd_annexb_first_nal(const uint8_t *au, uint32_t len);
/* True when the AU carries an IDR slice or an SPS. */
bool rpd_annexb_is_key(const uint8_t *au, uint32_t len);

/* ================================================================
 * ADTS
 * ================================================================ */

typedef struct {
	uint32_t sample_rate;
	uint8_t channels;
	uint8_t aot;	    /* audio object type (2 = AAC-LC)           */
	uint8_t hdr_len;    /* 7, or 9 when the frame carries a CRC     */
	uint32_t frame_len; /* total ADTS frame length incl. header     */
} rpd_adts_t;

/* Parse an ADTS header. Returns 0 on success, -1 when buf is not ADTS
 * (then the payload is raw AAC and passes through untouched). */
int rpd_adts_parse(const uint8_t *buf, uint32_t len, rpd_adts_t *out);

#endif /* RPD_H */
