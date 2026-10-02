/*
 * rpd_mbuffer.c -- reader for the vendor's shared-memory media ring
 *
 * A port of libbase's mbuffer_read_frame with one deliberate deviation:
 * the hot path is LOCK-FREE.
 *
 * The ring carries a process-shared pthread_mutex at offset 0, and the
 * vendor's real-time writer (media's VencGetStreamProc, which calls
 * AX_VENC_GetStream -> mbuffer_write_frame) holds it on every encoded
 * frame. A consumer that takes the same mutex a few hundred times a
 * second, and can be descheduled while holding it, blocks that writer;
 * the writer then stops calling AX_VENC_ReleaseStream, the hardware
 * encoder backs up, and media's own watchdog reboots the daemon on
 * "IMP_Encoder_PollingStream timeout". This was observed and fixed in
 * the go2rtc driver this code is derived from; do not reintroduce the
 * lock here.
 *
 * Instead: read the commit counters with relaxed atomic loads, stay one
 * frame behind the live edge, and re-validate against min_num after the
 * copy so an eviction that raced us is reported as loss instead of handed
 * on as a torn access unit.
 *
 * The one-frame lag is not a precaution, it is required. libbase's
 * mbuffer_write_frame increments write_num and stamps it into the
 * descriptor BEFORE it copies the header and payload into the ring -- the
 * mutex, not the counter, is what makes a frame atomic there. So the frame
 * numbered write_num is by construction the one being written right now,
 * and reading it lock-free yields a torn frame every time, not
 * occasionally. Frame write_num - 1 was finished during the previous call,
 * whose unlock_mbuffer released its bytes before this call stored the new
 * write_num, so observing the new counter implies observing the older
 * frame's payload.
 *
 * Slot registration (create/filter/release) does take the mutex -- once
 * per daemon lifetime, which is free.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/futex.h>
#include <semaphore.h>
#include <sys/syscall.h>

#include "rpd.h"

/* ================================================================
 * Firmware profiles
 * ================================================================ */

/*
 * layoutARM -- descriptor 0x38 bytes, with a 64-bit capture timestamp at
 * +0x18 that pushes type/flags to +0x20/+0x22.
 *
 * Read side pinned from tserver (AXERA/ARM), tserver_d4sh2 and
 * tserver_d4h; write side from agora_arm, agora_w7h and agora_d4h's ring
 * writers. Three otherwise unrelated firmwares share it byte for byte:
 *
 *   - AXERA ARM (Petkit D4SH, D4SH2), 8 MiB ring.
 *   - Ingenic MIPS (Petkit D4H feeder), verified independently --
 *     tserver_d4h's avget_get_sample memsets a 0x38 descriptor and reads
 *     size@0x04, index@0x08, pts(u64)@0x10, type@0x20, flags@0x22,
 *     SPS/PPS@0x32/0x34; agora_d4h's writer fills the descriptor at
 *     sp+72 with wall_sec@0x0c, capture_us@0x18, type@0x20=0,
 *     codec@0x21=4, flags@0x22=2, samples@0x2e=0x400, khz@0x30=16.
 *     The SoC family does not predict the descriptor -- the vendor's
 *     libbase version does.
 */
static const rpd_layout_t layout_arm = {
	.name = "arm",
	.hdr_size = 0x38,
	.off_num = 0x00,
	.off_size = 0x04,
	.off_index = 0x08,
	.off_pts = 0x10,
	.off_type = 0x20,
	.off_flags = 0x22,
	.off_sps = 0x32,
	.off_pps = 0x34,
	.speaker = true,
	.off_wall_sec = 0x0c,
	.off_capture_us = 0x18,
	.off_codec = 0x21,
	.off_samples = 0x2e,
	.off_khz = 0x30,
};

/*
 * layoutT7 -- Ingenic T7, little-endian MIPS. 2 MiB ring. Pinned from
 * t7_tserver + t7_libbase.so: mbuffer_read_frame/write_frame copy 0x35
 * bytes, the reader filter compares the uint16 at +0x1A against the
 * slot mask, the keyframe test reads the byte at +0x18, and
 * avget_get_sample derives SPS/PPS lengths from +0x2F/+0x31. There is
 * no capture timestamp before type/flags, so everything from +0x18 on
 * sits 8 bytes earlier than on ARM.
 *
 * The T7 has a microphone but no loudspeaker, so there is no talkback
 * write path to mirror here -- RPD is read-only against this ring.
 */
static const rpd_layout_t layout_t7 = {
	.name = "t7",
	.hdr_size = 0x35,
	.off_num = 0x00,
	.off_size = 0x04,
	.off_index = 0x08,
	.off_pts = 0x10,
	.off_type = 0x18,
	.off_flags = 0x1a,
	.off_sps = 0x2f,
	.off_pps = 0x31,
	/* Mic but no loudspeaker, and the smaller descriptor has no room for
	 * the write-side fields anyway: read-only firmware. */
	.speaker = false,
	.off_wall_sec = -1,
	.off_capture_us = -1,
	.off_codec = -1,
	.off_samples = -1,
	.off_khz = -1,
};

/*
 * layoutW7H -- "w7h" firmware (ARM v8, statically linked libbase),
 * 2 MiB ring. Pinned from tserver_w7h: descriptor 0x3D bytes, identical
 * to ARM through type_flags at +0x22, with SPS/PPS -- and the write-side
 * sample hints, from agora_w7h's writer -- five bytes later.
 */
static const rpd_layout_t layout_w7h = {
	.name = "w7h",
	.hdr_size = 0x3d,
	.off_num = 0x00,
	.off_size = 0x04,
	.off_index = 0x08,
	.off_pts = 0x10,
	.off_type = 0x20,
	.off_flags = 0x22,
	.off_sps = 0x37,
	.off_pps = 0x39,
	.speaker = true,
	.off_wall_sec = 0x0c,
	.off_capture_us = 0x18,
	.off_codec = 0x21,
	.off_samples = 0x33,
	.off_khz = 0x35,
};

/*
 * The blank descriptor: every field absent. This is the base when the config
 * describes the device field by field, which is the normal way -- nothing is
 * inherited, so a half-written descriptor fails validation instead of quietly
 * borrowing another firmware's offsets. The named profiles below are only
 * shorthand that preloads these same fields.
 */
static const rpd_layout_t layout_blank = {
	.name = "configured",
	.hdr_size = -1,
	.speaker = false,
	.off_num = -1,
	.off_size = -1,
	.off_index = -1,
	.off_pts = -1,
	.off_type = -1,
	.off_flags = -1,
	.off_sps = -1,
	.off_pps = -1,
	.off_wall_sec = -1,
	.off_capture_us = -1,
	.off_codec = -1,
	.off_samples = -1,
	.off_khz = -1,
};

const rpd_layout_t *rpd_layout_blank(void)
{
	return &layout_blank;
}

const rpd_layout_t *rpd_layout_find(const char *name)
{
	if (!name || !*name)
		return &layout_blank;
	if (!strcmp(name, "none") || !strcmp(name, "custom") || !strcmp(name, "configured"))
		return &layout_blank;
	if (!strcmp(name, "t7") || !strcmp(name, "mips") || !strcmp(name, "ingenic") ||
	    !strcmp(name, "d4"))
		return &layout_t7;
	/* d4h is the MIPS feeder; it shares this descriptor with the AXERA
	 * cameras, verified from its own binaries. */
	if (!strcmp(name, "arm") || !strcmp(name, "axera") || !strcmp(name, "d4sh") ||
	    !strcmp(name, "d4sh2") || !strcmp(name, "d4h"))
		return &layout_arm;
	if (!strcmp(name, "w7h") || !strcmp(name, "w7") || !strcmp(name, "w7hc"))
		return &layout_w7h;
	return NULL;
}

int rpd_layout_override(rpd_layout_t *l, const char *key, int value)
{
	struct {
		const char *key;
		int *field;
		bool allow_absent;
	} map[] = {
		{"hdr_size", &l->hdr_size, false},
		{"num_off", &l->off_num, false},
		{"size_off", &l->off_size, false},
		{"index_off", &l->off_index, true},
		{"pts_off", &l->off_pts, true},
		{"type_off", &l->off_type, true},
		{"flags_off", &l->off_flags, false},
		{"sps_off", &l->off_sps, true},
		{"pps_off", &l->off_pps, true},
		{"wall_sec_off", &l->off_wall_sec, true},
		{"capture_us_off", &l->off_capture_us, true},
		{"codec_off", &l->off_codec, true},
		{"samples_off", &l->off_samples, true},
		{"khz_off", &l->off_khz, true},
	};

	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if (strcmp(key, map[i].key) != 0)
			continue;
		if (value < 0 && !map[i].allow_absent)
			return -1;
		if (value < -1 || value > 0x200)
			return -1;
		*map[i].field = value;
		return 0;
	}
	return -1;
}

/* Every field must fit inside the descriptor the firmware copies. A
 * typo in raptor.conf otherwise reads whatever follows the header in
 * the ring and calls it a frame type. */
int rpd_layout_validate(const rpd_layout_t *l)
{
	struct {
		const char *name;
		int off;
		int width;
		bool required;
	} f[] = {
		{"num", l->off_num, 4, true},	   {"size", l->off_size, 4, true},
		{"index", l->off_index, 4, false}, {"pts", l->off_pts, 8, false},
		{"type", l->off_type, 1, false},   {"flags", l->off_flags, 2, true},
		{"sps", l->off_sps, 2, false},	   {"pps", l->off_pps, 2, false},
	};

	/* Fields the talkback writer stamps. Checked for the same overrun as the
	 * read side -- they were not before, so a bad samples_off wrote past the
	 * descriptor into the next frame's header. */
	struct {
		const char *name;
		int off;
		int width;
	} w[] = {
		{"num", l->off_num, 4},		  {"size", l->off_size, 4},
		{"wall_sec", l->off_wall_sec, 4}, {"pts", l->off_pts, 8},
		{"capture_us", l->off_capture_us, 8},
		{"type", l->off_type, 1},	  {"codec", l->off_codec, 1},
		{"flags", l->off_flags, 2},	  {"samples", l->off_samples, 2},
		{"khz", l->off_khz, 2},
	};

	if (l->hdr_size < 0) {
		RSS_ERROR("no frame descriptor configured: set hdr_size, num_off, "
			  "size_off and flags_off in [petkit]");
		return -1;
	}
	if (l->hdr_size < 8 || l->hdr_size > 0x200) {
		RSS_ERROR("hdr_size %d out of range (8..0x200)", l->hdr_size);
		return -1;
	}
	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		if (f[i].off < 0) {
			if (f[i].required) {
				RSS_ERROR("layout '%s': %s offset is required", l->name, f[i].name);
				return -1;
			}
			continue;
		}
		if (f[i].off + f[i].width > l->hdr_size) {
			RSS_ERROR("%s_off at +0x%x (+%d) overruns hdr_size 0x%x", f[i].name,
				  f[i].off, f[i].width, l->hdr_size);
			return -1;
		}
	}

	for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
		if (w[i].off < 0)
			continue;
		if (w[i].off + w[i].width > l->hdr_size) {
			RSS_ERROR("%s_off at +0x%x (+%d) overruns hdr_size 0x%x", w[i].name,
				  w[i].off, w[i].width, l->hdr_size);
			return -1;
		}
		/* Two written fields sharing a byte means one clobbers the
		 * other, and the symptom is a vendor decoder mis-reading its own
		 * configuration. The read side may legitimately overlap: the ARM
		 * firmware packs type and codec into adjacent bytes of one word
		 * that other code reads as a unit. */
		for (size_t j = 0; j < i; j++) {
			if (w[j].off < 0)
				continue;
			if (w[i].off < w[j].off + w[j].width &&
			    w[j].off < w[i].off + w[i].width) {
				RSS_ERROR("%s_off +0x%x overlaps %s_off +0x%x -- the talkback "
					  "writer would clobber one with the other",
					  w[i].name, w[i].off, w[j].name, w[j].off);
				return -1;
			}
		}
	}
	return 0;
}

/* ================================================================
 * Typed access into the mapping
 * ================================================================ */

static inline uint32_t load_u32(const rpd_mbuf_t *mb, int off)
{
	uint32_t v;
	memcpy(&v, mb->base + off, sizeof(v));
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	return v;
}

static inline void store_u32(rpd_mbuf_t *mb, int off, uint32_t v)
{
	__atomic_thread_fence(__ATOMIC_RELEASE);
	memcpy(mb->base + off, &v, sizeof(v));
}

static inline void store_u16(rpd_mbuf_t *mb, int off, uint16_t v)
{
	memcpy(mb->base + off, &v, sizeof(v));
}

static inline uint16_t hdr_u16(const uint8_t *h, int hdr_size, int off)
{
	uint16_t v;
	if (off < 0 || off + 2 > hdr_size)
		return 0;
	memcpy(&v, h + off, sizeof(v));
	return v;
}

static inline uint32_t hdr_u32(const uint8_t *h, int hdr_size, int off)
{
	uint32_t v;
	if (off < 0 || off + 4 > hdr_size)
		return 0;
	memcpy(&v, h + off, sizeof(v));
	return v;
}

static inline uint64_t hdr_u64(const uint8_t *h, int hdr_size, int off)
{
	uint64_t v;
	if (off < 0 || off + 8 > hdr_size)
		return 0;
	memcpy(&v, h + off, sizeof(v));
	return v;
}

static inline uint8_t hdr_u8(const uint8_t *h, int hdr_size, int off)
{
	if (off < 0 || off >= hdr_size)
		return 0;
	return h[off];
}

/* Descriptor writers. A negative or out-of-range offset is a no-op, so a
 * firmware whose descriptor lacks a field never gets bytes written past
 * the descriptor the caller allocated. */

static inline void put_u8(uint8_t *h, int hdr_size, int off, uint8_t v)
{
	if (off >= 0 && off < hdr_size)
		h[off] = v;
}

static inline void put_u16(uint8_t *h, int hdr_size, int off, uint16_t v)
{
	if (off >= 0 && off + 2 <= hdr_size)
		memcpy(h + off, &v, sizeof(v));
}

static inline void put_u32(uint8_t *h, int hdr_size, int off, uint32_t v)
{
	if (off >= 0 && off + 4 <= hdr_size)
		memcpy(h + off, &v, sizeof(v));
}

static inline void put_u64(uint8_t *h, int hdr_size, int off, uint64_t v)
{
	if (off >= 0 && off + 8 <= hdr_size)
		memcpy(h + off, &v, sizeof(v));
}

/* Copy n bytes out of the power-of-two ring at byte offset off. */
static void ring_copy(const rpd_mbuf_t *mb, uint32_t off, uint32_t n, uint8_t *dest)
{
	if (off + n <= mb->ring_size) {
		memcpy(dest, mb->ring + off, n);
	} else {
		uint32_t first = mb->ring_size - off;
		memcpy(dest, mb->ring + off, first);
		memcpy(dest + first, mb->ring, n - first);
	}
}

/* ================================================================
 * The process-shared mutex, for slot registration only
 * ================================================================ */

/*
 * The lock at ring offset 0 is a glibc/uClibc NPTL pthread_mutex_t
 * created with PTHREAD_PROCESS_SHARED. We implement the low-level
 * lll protocol directly rather than casting the mapping to
 * pthread_mutex_t: our libc need not be the vendor's, and only the
 * first word (0 = free, 1 = locked, 2 = locked with waiters) is
 * actually part of the contract we need.
 *
 * Every acquisition is bounded, so a crashed vendor process holding
 * the lock delays startup instead of wedging the daemon forever.
 */
#define RPD_LOCK_TIMEOUT_MS 2000

static int futex_wait(uint32_t *addr, uint32_t val, int timeout_ms)
{
	struct timespec ts = {
		.tv_sec = timeout_ms / 1000,
		.tv_nsec = (long)(timeout_ms % 1000) * 1000000L,
	};
	return (int)syscall(SYS_futex, addr, FUTEX_WAIT, val, &ts, NULL, 0);
}

static int futex_wake(uint32_t *addr)
{
	return (int)syscall(SYS_futex, addr, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static int shm_lock(rpd_mbuf_t *mb)
{
	uint32_t *lock = (uint32_t *)(void *)mb->base;
	uint32_t expect = 0;
	int waited = 0;

	if (__atomic_compare_exchange_n(lock, &expect, 1, false, __ATOMIC_ACQUIRE,
					__ATOMIC_RELAXED))
		return 0;

	while (waited < RPD_LOCK_TIMEOUT_MS) {
		uint32_t prev = __atomic_exchange_n(lock, 2, __ATOMIC_ACQUIRE);
		if (prev == 0)
			return 0;
		futex_wait(lock, 2, 50);
		waited += 50;
	}
	RSS_ERROR("vendor ring mutex held for %d ms -- is the media daemon wedged?",
		  RPD_LOCK_TIMEOUT_MS);
	return -1;
}

static void shm_unlock(rpd_mbuf_t *mb)
{
	uint32_t *lock = (uint32_t *)(void *)mb->base;

	if (__atomic_exchange_n(lock, 0, __ATOMIC_RELEASE) == 2)
		futex_wake(lock);
}

/* ================================================================
 * Open / close
 * ================================================================ */

int rpd_mbuf_open(rpd_mbuf_t *mb, const char *shm_path, const rpd_layout_t *layout)
{
	struct stat st;

	memset(mb, 0, sizeof(*mb));
	mb->fd = -1;
	mb->slot = -1;
	mb->layout = *layout;

	mb->fd = open(shm_path, O_RDWR | O_CLOEXEC);
	if (mb->fd < 0) {
		if (errno == EACCES)
			RSS_ERROR("open %s: %s -- rpd must run as the same user as the "
				  "vendor media daemon (normally root)",
				  shm_path, strerror(errno));
		else if (errno == ENOENT)
			RSS_ERROR("%s does not exist -- the vendor media pipeline must be "
				  "running to publish the ring",
				  shm_path);
		else
			RSS_ERROR("open %s: %s", shm_path, strerror(errno));
		return -1;
	}

	if (fstat(mb->fd, &st) < 0) {
		RSS_ERROR("fstat %s: %s", shm_path, strerror(errno));
		goto fail;
	}
	if (st.st_size <= RPD_CTRL_SIZE) {
		RSS_ERROR("%s is %lld bytes, smaller than the %d-byte control block", shm_path,
			  (long long)st.st_size, RPD_CTRL_SIZE);
		goto fail;
	}

	mb->map_size = (size_t)st.st_size;
	mb->ring_size = (uint32_t)(mb->map_size - RPD_CTRL_SIZE);

	/* Every known firmware sizes the ring as a power of two and masks
	 * offsets with ring_size-1. If this one does not, the layout
	 * assumption is wrong for this device: say so instead of computing
	 * garbage offsets into someone else's memory. */
	if (mb->ring_size == 0 || (mb->ring_size & (mb->ring_size - 1)) != 0) {
		RSS_ERROR("unexpected ring geometry: map=%zu ring=%u is not a power of two "
			  "-- this firmware's layout differs from the known spec",
			  mb->map_size, mb->ring_size);
		goto fail;
	}
	mb->ring_mask = mb->ring_size - 1;

	mb->base = mmap(NULL, mb->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, mb->fd, 0);
	if (mb->base == MAP_FAILED) {
		mb->base = NULL;
		RSS_ERROR("mmap %s (%zu bytes): %s", shm_path, mb->map_size, strerror(errno));
		goto fail;
	}
	mb->ring = mb->base + RPD_CTRL_SIZE;

	RSS_INFO("vendor ring %s: %u KiB, layout '%s' (hdr=0x%x flags@0x%x type@0x%x)", shm_path,
		 mb->ring_size / 1024, mb->layout.name, mb->layout.hdr_size, mb->layout.off_flags,
		 mb->layout.off_type);
	return 0;

fail:
	close(mb->fd);
	mb->fd = -1;
	return -1;
}

void rpd_mbuf_close(rpd_mbuf_t *mb)
{
	if (mb->base) {
		munmap(mb->base, mb->map_size);
		mb->base = NULL;
		mb->ring = NULL;
	}
	if (mb->fd >= 0) {
		close(mb->fd);
		mb->fd = -1;
	}
}

/* ================================================================
 * Reader slot registration
 * ================================================================ */

static void slot_name(const rpd_mbuf_t *mb, int base, char *out)
{
	memcpy(out, mb->base + base + RPD_SLOT_NAME, 16);
	out[16] = '\0';
}

int rpd_mbuf_reader_create(rpd_mbuf_t *mb, const char *name, bool start_newest)
{
	size_t name_len = name ? strlen(name) : 0;
	int slot = -1, freeslot = -1, base;

	if (name_len == 0 || name_len > RPD_NAME_MAX) {
		RSS_ERROR("reader name must be 1..%d characters", RPD_NAME_MAX);
		return -1;
	}
	if (shm_lock(mb) < 0)
		return -1;

	for (int i = 0; i < RPD_SLOT_COUNT; i++) {
		char cur[17];
		int off = RPD_SLOT_ARRAY + i * RPD_SLOT_SIZE;

		if (load_u32(mb, off + RPD_SLOT_ACTIVE) == 0) {
			if (freeslot < 0)
				freeslot = i;
			continue;
		}
		slot_name(mb, off, cur);
		if (strcmp(cur, name) == 0) {
			slot = i; /* re-use our own slot across a restart */
			break;
		}
	}
	if (slot < 0)
		slot = freeslot;
	if (slot < 0) {
		shm_unlock(mb);
		RSS_ERROR("no free reader slot in the vendor ring (all %d in use)", RPD_SLOT_COUNT);
		return -1;
	}

	base = RPD_SLOT_ARRAY + slot * RPD_SLOT_SIZE;
	memset(mb->base + base + RPD_SLOT_NAME, 0, 16);
	memcpy(mb->base + base + RPD_SLOT_NAME, name, name_len);
	/* mbuffer_init seeds every slot's index with its own position and
	 * create_reader never rewrites it; re-asserting the same value costs
	 * nothing and keeps the wake semaphore correctly named even on a ring
	 * laid out by some other libbase. */
	store_u16(mb, base + RPD_SLOT_INDEX, (uint16_t)slot);
	store_u16(mb, base + RPD_SLOT_FILTER, 0);
	/* We copy frames out ourselves, so the producer-side copy-out
	 * buffer stays null -- a stale pointer here would be a pointer
	 * into a dead process's address space. */
	store_u32(mb, base + RPD_SLOT_BUF_CAP, 0);
	store_u32(mb, base + RPD_SLOT_BUF_PTR, 0);
	/* Left at 0 for the lifetime of the daemon: we poll rather than
	 * park on the slot's semaphore, so the producer must never try to
	 * post to us. */
	store_u32(mb, base + RPD_SLOT_WANT_WAKEUP, 0);
	store_u32(mb, base + RPD_SLOT_ACTIVE, 1);

	mb->slot = slot;
	mb->slot_off = base;
	mb->filter = 0;
	if (start_newest) {
		mb->last_num = load_u32(mb, RPD_OFF_WRITE_NUM);
		mb->last_pos = load_u32(mb, RPD_OFF_HEAD_POS) & mb->ring_mask;
	} else {
		mb->last_num = load_u32(mb, RPD_OFF_MIN_NUM) - 1;
		mb->last_pos = load_u32(mb, RPD_OFF_TAIL_POS) & mb->ring_mask;
	}

	shm_unlock(mb);
	RSS_INFO("registered as vendor ring reader '%s' in slot %d", name, slot);
	return 0;
}

int rpd_mbuf_reader_filter(rpd_mbuf_t *mb, uint16_t mask)
{
	if (mb->slot < 0)
		return -1;
	if (shm_lock(mb) < 0)
		return -1;
	mb->filter = mask;
	store_u16(mb, mb->slot_off + RPD_SLOT_FILTER, mask);
	shm_unlock(mb);
	return 0;
}

void rpd_mbuf_reader_release(rpd_mbuf_t *mb)
{
	if (mb->slot < 0 || !mb->base)
		return;
	if (shm_lock(mb) < 0)
		return;
	store_u32(mb, mb->slot_off + RPD_SLOT_ACTIVE, 0);
	shm_unlock(mb);
	mb->slot = -1;
}

uint32_t rpd_mbuf_write_num(const rpd_mbuf_t *mb)
{
	return load_u32(mb, RPD_OFF_WRITE_NUM);
}

void rpd_mbuf_readers(const rpd_mbuf_t *mb, char *buf, size_t buf_size)
{
	size_t used = 0;

	buf[0] = '\0';
	for (int i = 0; i < RPD_SLOT_COUNT; i++) {
		int off = RPD_SLOT_ARRAY + i * RPD_SLOT_SIZE;
		char name[17];
		uint16_t mask;
		int n;

		if (load_u32(mb, off + RPD_SLOT_ACTIVE) == 0)
			continue;
		slot_name(mb, off, name);
		memcpy(&mask, mb->base + off + RPD_SLOT_FILTER, sizeof(mask));
		n = snprintf(buf + used, buf_size - used, "%s%s(idx=%d mask=0x%02x)",
			     used ? " " : "", name, i, mask);
		if (n < 0 || (size_t)n >= buf_size - used)
			return;
		used += (size_t)n;
	}
}

/* Write src into the ring at byte offset off, wrapping at the boundary. */
static void ring_put(rpd_mbuf_t *mb, uint32_t off, const uint8_t *src, uint32_t n)
{
	if (off + n <= mb->ring_size) {
		memcpy(mb->ring + off, src, n);
	} else {
		uint32_t first = mb->ring_size - off;

		memcpy(mb->ring + off, src, first);
		memcpy(mb->ring, src + first, n - first);
	}
}

/*
 * Take the ring mutex, but only briefly.
 *
 * The write path has no lock-free option: it moves the same write cursor
 * the vendor's real-time video writer moves. What it can do is refuse to
 * queue. The vendor writer holds this lock for one frame copy, so if it
 * is not free within a couple of milliseconds something is wrong, and the
 * right answer is to drop one talkback frame rather than to sit in the
 * way of the encoder (see the file header for what that costs).
 */
#define RPD_WRITE_LOCK_MS 2

static int shm_trylock(rpd_mbuf_t *mb)
{
	uint32_t *lock = (uint32_t *)(void *)mb->base;
	uint32_t expect = 0;

	for (int ms = 0; ms <= RPD_WRITE_LOCK_MS; ms++) {
		expect = 0;
		if (__atomic_compare_exchange_n(lock, &expect, 1, false, __ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED))
			return 0;
		if (ms < RPD_WRITE_LOCK_MS)
			usleep(1000);
	}
	return -1;
}

/*
 * Wake the vendor reader in `slot`.
 *
 * Its thread parks in sem_timedwait on the named POSIX semaphore
 * "media_buffer_reader_<index>", so without a post it picks our frame up
 * only when its 5 s timeout expires -- and `mbuffer_read_frame` refuses to
 * scan the ring at all while the slot's want_wakeup flag is set, so without
 * the matching clear it never picks the frame up at all.
 *
 * Why this does not call sem_open
 * ------------------------------------------------------------------
 * Because rpd is linked against musl and the firmware against glibc, and
 * the two disagree about where a named semaphore lives:
 *
 *     glibc   sem_open("media_buffer_reader_1")  ->  /dev/shm/sem.media_buffer_reader_1
 *     musl    sem_open("media_buffer_reader_1")  ->  /dev/shm/media_buffer_reader_1
 *
 * So musl's sem_open returned ENOENT on a semaphore that was sitting right
 * there under the other name. Even with the path forced, the post would
 * still be wrong: musl keeps the count in __val[0] with negative meaning
 * "waiters", glibc keeps it shifted left by one with bit 0 meaning
 * "waiters". Writing one layout through the other's accessor corrupts it.
 *
 * So open the file by its real path and do what glibc's sem_post does.
 * Verified against the live device while media was parked:
 *
 *     idle    value=0  private=0x80  pad=<uninitialised>  nwaiters=0
 *     parked  value=1  private=0x80  pad=<uninitialised>  nwaiters=1
 *
 * which is glibc's 32-bit `struct new_sem` (no 64-bit atomics on MIPS32):
 * value carries count << 1 with bit 0 set while a waiter is present. The
 * garbage in `pad` is this struct's fingerprint -- glibc's sem_open writes
 * the initial 16 bytes from an uninitialised stack union.
 *
 * Note `private` is 0x80 == FUTEX_PRIVATE_FLAG and yet this is a *shared*
 * semaphore. That is not a contradiction: glibc computes the futex op as
 * (FUTEX_WAKE | FUTEX_PRIVATE_FLAG) ^ private, so 0x80 cancels the flag out
 * and yields a shared futex. The field is a mask to cancel, not a flag to
 * copy -- hence the same expression here instead of a hardcoded op.
 */

/* glibc's struct new_sem for targets without 64-bit atomics. Not a guess:
 * the two states above were read off the device. */
struct glibc_sem32 {
	uint32_t value; /* count << 1, bit 0 = a waiter is parked */
	int32_t private;
	int32_t pad;
	uint32_t nwaiters;
};
#define GSEM_VALUE_SHIFT   1
#define GSEM_NWAITERS_MASK 1u

/* One mapping per reader index, kept for the life of the process.
 * mbuffer_delete_reader frees the slot's copy-out buffer and nothing else
 * -- it never calls sem_unlink -- so the semaphore outlives its reader and
 * a cached mapping stays valid. Confirmed on the device: the file survived
 * a full restart of the media daemon. */
static struct {
	struct glibc_sem32 *sem;
	int tried;
} g_sem_cache[RPD_SLOT_COUNT];

static struct glibc_sem32 *reader_sem(uint16_t index)
{
	char path[64];
	void *map;
	int fd;

	if (index >= RPD_SLOT_COUNT)
		return NULL;
	if (g_sem_cache[index].sem)
		return g_sem_cache[index].sem;

	snprintf(path, sizeof(path), "/dev/shm/sem.media_buffer_reader_%u", index);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		/* Logged once per index. The reader creates the semaphore the
		 * first time it parks, so a miss before the first talkback
		 * session is expected; a permanent miss means it never parks. */
		if (!g_sem_cache[index].tried) {
			g_sem_cache[index].tried = 1;
			RSS_WARN("open(%s): %s -- reader %u will not be woken", path,
				 strerror(errno), index);
		}
		return NULL;
	}
	/* A 16-byte file; the kernel maps a whole page and we touch only the
	 * struct. MAP_SHARED is what makes the futex key the inode. */
	map = mmap(NULL, sizeof(struct glibc_sem32), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (map == MAP_FAILED) {
		if (!g_sem_cache[index].tried) {
			g_sem_cache[index].tried = 1;
			RSS_WARN("mmap(%s): %s", path, strerror(errno));
		}
		return NULL;
	}
	g_sem_cache[index].sem = map;
	RSS_DEBUG("reader %u: semaphore %s mapped", index, path);
	return map;
}

/*
 * The post is deliberately NOT gated on want_wakeup, where libbase's
 * notify_new_frame does gate on it. libbase has a lost-wakeup window there:
 * the reader tests "am I caught up", then sets want_wakeup, then parks, and
 * a frame committed between the test and the flag write is a frame the
 * writer skips posting for -- the reader then sleeps the full 5 s on data
 * that is already in the ring. Posting unconditionally closes it, and costs
 * nothing: a POSIX semaphore counts, so a post to a reader that is not
 * parked just leaves a token it consumes on its next wait.
 *
 * Clearing want_wakeup, on the other hand, follows libbase exactly, because
 * mbuffer_read_frame aborts its scan while the flag is set. Only the writer
 * clears it. An earlier version of this file left it alone on the theory
 * that it was the reader's private business; that deadlocked every reader
 * it ever woke.
 */
void rpd_sem_post_reader(rpd_mbuf_t *mb, int slot_off)
{
	struct glibc_sem32 *sem;
	uint16_t index;
	uint32_t v;

	memcpy(&index, mb->base + slot_off + RPD_SLOT_INDEX, sizeof(index));

	sem = reader_sem(index);
	if (sem) {
		v = __atomic_fetch_add(&sem->value, 1u << GSEM_VALUE_SHIFT, __ATOMIC_RELEASE);
		if (v & GSEM_NWAITERS_MASK)
			syscall(SYS_futex, &sem->value,
				(FUTEX_WAKE | FUTEX_PRIVATE_FLAG) ^ sem->private, 1, NULL, NULL,
				0);
	}

	/* Even without a semaphore, clear the flag: it is what unblocks the
	 * reader's scan, and leaving it set is the deadlock described above. */
	if (load_u32(mb, slot_off + RPD_SLOT_WANT_WAKEUP) != 0)
		store_u32(mb, slot_off + RPD_SLOT_WANT_WAKEUP, 0);
}

int rpd_mbuf_write_speaker(rpd_mbuf_t *mb, const uint8_t *payload, uint32_t len, uint64_t pts_us)
{
	const rpd_layout_t *l = &mb->layout;
	const uint32_t hdr_size = (uint32_t)l->hdr_size;
	uint8_t hdr[0x200];
	uint32_t write_num, min_num, data_len, tail_pos, head_pos;

	if (!l->speaker)
		return -ENOTSUP;
	if (!mb->base)
		return -EBADF;
	if (len + hdr_size > mb->ring_size)
		return -EMSGSIZE;

	if (shm_trylock(mb) < 0)
		return -EAGAIN;

	write_num = load_u32(mb, RPD_OFF_WRITE_NUM);
	min_num = load_u32(mb, RPD_OFF_MIN_NUM);
	data_len = load_u32(mb, RPD_OFF_DATA_LEN);
	tail_pos = load_u32(mb, RPD_OFF_TAIL_POS);
	head_pos = load_u32(mb, RPD_OFF_HEAD_POS);

	/* A control block this far out of range is not a ring we can append
	 * to safely; treat it as empty rather than compute from garbage. */
	if (head_pos > mb->ring_mask || tail_pos > mb->ring_mask || data_len > mb->ring_size)
		write_num = min_num = data_len = tail_pos = head_pos = 0;

	/* Evict from the tail until the new frame fits -- the vendor writer's
	 * own policy; the ring never blocks a producer. */
	while (len + hdr_size + data_len > mb->ring_size) {
		uint8_t old[0x200];
		uint32_t old_size, old_num;

		ring_copy(mb, tail_pos, hdr_size, old);
		old_size = hdr_u32(old, (int)hdr_size, l->off_size);
		old_num = hdr_u32(old, (int)hdr_size, l->off_num);
		if (data_len < old_size + hdr_size || old_num != min_num) {
			/* Tail does not describe the frame the counters claim:
			 * reset to empty instead of walking off into the ring. */
			write_num = min_num = data_len = tail_pos = head_pos = 0;
			break;
		}
		tail_pos = (tail_pos + old_size + hdr_size) & mb->ring_mask;
		data_len -= old_size + hdr_size;
		min_num = old_num + 1;
	}

	write_num++;
	memset(hdr, 0, hdr_size);
	put_u32(hdr, (int)hdr_size, l->off_num, write_num);
	put_u32(hdr, (int)hdr_size, l->off_size, len);
	put_u32(hdr, (int)hdr_size, l->off_wall_sec, (uint32_t)time(NULL));
	put_u64(hdr, (int)hdr_size, l->off_pts, pts_us);
	put_u64(hdr, (int)hdr_size, l->off_capture_us, pts_us);
	put_u8(hdr, (int)hdr_size, l->off_type, 0); /* not a video frame */
	put_u8(hdr, (int)hdr_size, l->off_codec, RPD_SPEAKER_CODEC_AAC);
	put_u16(hdr, (int)hdr_size, l->off_flags, RPD_MEDIA_SPEAKER);
	put_u16(hdr, (int)hdr_size, l->off_samples, RPD_SPEAKER_SAMPLES);
	put_u16(hdr, (int)hdr_size, l->off_khz, RPD_SPEAKER_RATE / 1000);

	/* libbase does exactly this and no more: when the ring was empty, the
	 * new frame is also the oldest one. It does not also move tail_pos,
	 * because tail_pos == head_pos already holds at data_len == 0 -- and
	 * writing a field the algorithm leaves alone would paper over the
	 * corruption the sanity check above exists to catch. */
	if (data_len == 0)
		min_num = write_num;
	ring_put(mb, head_pos, hdr, hdr_size);
	head_pos = (head_pos + hdr_size) & mb->ring_mask;
	if (len) {
		ring_put(mb, head_pos, payload, len);
		head_pos = (head_pos + len) & mb->ring_mask;
	}
	data_len += len + hdr_size;

	store_u32(mb, RPD_OFF_MIN_NUM, min_num);
	store_u32(mb, RPD_OFF_DATA_LEN, data_len);
	store_u32(mb, RPD_OFF_TAIL_POS, tail_pos);
	store_u32(mb, RPD_OFF_HEAD_POS, head_pos);
	store_u32(mb, RPD_OFF_WRITE_NUM, write_num); /* the commit, last */

	shm_unlock(mb);

	/*
	 * Wake every reader whose filter matches -- the same predicate
	 * libbase uses: slot active, and the descriptor's type_flags overlap
	 * the slot's filter mask.
	 *
	 * Done outside the lock: the first wake per reader opens and maps a
	 * file, which is not something to do while holding the ring's mutex.
	 */
	for (int i = 0; i < RPD_SLOT_COUNT; i++) {
		int off = RPD_SLOT_ARRAY + i * RPD_SLOT_SIZE;
		uint16_t mask;

		if (load_u32(mb, off + RPD_SLOT_ACTIVE) == 0)
			continue;
		memcpy(&mask, mb->base + off + RPD_SLOT_FILTER, sizeof(mask));
		if ((mask & RPD_MEDIA_SPEAKER) == 0)
			continue;
		rpd_sem_post_reader(mb, off);
	}
	return 0;
}

/* ================================================================
 * The read path
 * ================================================================ */

static void resync_to_edge(rpd_mbuf_t *mb, uint32_t write_num, uint32_t head_pos)
{
	mb->last_num = write_num;
	mb->last_pos = head_pos;
	mb->lost = true;
}

int rpd_mbuf_read(rpd_mbuf_t *mb, uint8_t *dest, uint32_t dest_size, rpd_frame_t *out)
{
	const int hdr_size = mb->layout.hdr_size;
	uint8_t hdr[0x200];
	uint32_t write_num, min_num, tail_pos, head_pos, read_edge;

	write_num = load_u32(mb, RPD_OFF_WRITE_NUM);
	min_num = load_u32(mb, RPD_OFF_MIN_NUM);
	tail_pos = load_u32(mb, RPD_OFF_TAIL_POS) & mb->ring_mask;
	head_pos = load_u32(mb, RPD_OFF_HEAD_POS) & mb->ring_mask;

	/* Loss behind us: the writer evicted past our cursor. */
	if ((int32_t)((mb->last_num + 1) - min_num) < 0) {
		mb->last_num = min_num - 1;
		mb->last_pos = tail_pos;
		mb->lost = true;
	}

	/* Loss ahead of us: the ring lapped. Nothing valid to read. */
	if ((int32_t)(write_num - mb->last_num) < 0) {
		resync_to_edge(mb, write_num, head_pos);
		return 0;
	}

	/*
	 * Stop one frame short of the live edge -- see the file header.
	 * libbase advances write_num before it writes the frame's bytes, so
	 * the frame AT the edge is the one currently being written. The cost
	 * is one frame of latency (~13 ms at 75 fps); the alternative is a
	 * torn frame on every read, which on a keyframe shows up as a black
	 * screen that persists until the next IDR.
	 */
	read_edge = write_num - 1;

	while ((int32_t)(mb->last_num - read_edge) < 0) {
		uint32_t size, data_off;

		ring_copy(mb, mb->last_pos, (uint32_t)hdr_size, hdr);
		size = hdr_u32(hdr, hdr_size, mb->layout.off_size);

		/*
		 * The sequence number is monotonic across every media type,
		 * so the frame under our cursor must be exactly the next one.
		 * If it is not -- or the size is impossible -- the cursor has
		 * desynced and anything we copy from here is garbage. Snap to
		 * the live edge and let the caller wait for a fresh keyframe.
		 *
		 * libbase's own reader does not forgive this: it calls
		 * __assert_fail and takes the process down. Being gentler here
		 * is deliberate -- but it is also why the write path must never
		 * break the sequence for anybody else, because the vendor's
		 * loudspeaker reader is one of the processes that would die.
		 */
		if (hdr_u32(hdr, hdr_size, mb->layout.off_num) != mb->last_num + 1 || size == 0 ||
		    size > mb->ring_size) {
			resync_to_edge(mb, write_num, head_pos);
			return -EIO;
		}

		if (hdr_u16(hdr, hdr_size, mb->layout.off_flags) & mb->filter) {
			if (size > dest_size) {
				/* Skipping keeps the cursor consistent; the
				 * caller resizes and the next frame lands. */
				mb->last_num++;
				mb->last_pos =
					(mb->last_pos + (uint32_t)hdr_size + size) & mb->ring_mask;
				return -ENOSPC;
			}

			data_off = (mb->last_pos + (uint32_t)hdr_size) & mb->ring_mask;
			ring_copy(mb, data_off, size, dest);

			/* Re-validate: if the writer evicted past this frame
			 * while we copied it, the bytes may be torn. */
			if ((int32_t)(hdr_u32(hdr, hdr_size, mb->layout.off_num) -
				      load_u32(mb, RPD_OFF_MIN_NUM)) < 0) {
				mb->last_num = load_u32(mb, RPD_OFF_MIN_NUM) - 1;
				mb->last_pos = load_u32(mb, RPD_OFF_TAIL_POS) & mb->ring_mask;
				mb->lost = true;
				return 0;
			}

			out->num = hdr_u32(hdr, hdr_size, mb->layout.off_num);
			out->size = size;
			out->index = hdr_u32(hdr, hdr_size, mb->layout.off_index);
			out->pts = hdr_u64(hdr, hdr_size, mb->layout.off_pts);
			out->type = hdr_u8(hdr, hdr_size, mb->layout.off_type);
			out->flags = hdr_u16(hdr, hdr_size, mb->layout.off_flags);
			out->sps = hdr_u16(hdr, hdr_size, mb->layout.off_sps);
			out->pps = hdr_u16(hdr, hdr_size, mb->layout.off_pps);

			mb->last_num++;
			mb->last_pos = (data_off + size) & mb->ring_mask;
			return (int)size;
		}

		/* A plane we are not streaming: skip the whole frame. */
		mb->last_num++;
		mb->last_pos = (mb->last_pos + (uint32_t)hdr_size + size) & mb->ring_mask;
	}

	return 0;
}
