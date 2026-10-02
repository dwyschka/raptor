# RPD -- Vendor Ring Daemon

RPD is a producer for cameras raptor cannot drive. The stock firmware owns
the ISP and the encoder and publishes already-encoded H.264 and AAC into its
own POSIX shared-memory ring; RPD registers as a reader on that ring and
republishes the frames into raptor's `main`/`sub`/`audio` rings, so RSD, RHD,
RMR, RWD, RSR and RSP work unchanged.

It links neither the HAL nor the vendor SDK -- only `raptor-common` and
`raptor-ipc` -- and therefore builds and runs anywhere, including x86 under
the test suite.

Known devices: Petkit D3/D4 (Ingenic T7, MIPS), D4SH/D4SH2 (AXERA, ARM),
the D4H feeder (Ingenic MIPS) and the "w7h" generation (ARM v8). The
firmware's own HTTP streamer is called `tserver`; RPD takes the same role,
reading the same ring.

Where the device has a loudspeaker, RPD also runs talkback in the other
direction: raptor's `speaker` ring to the firmware's own audio-out path.

## Status

The ring reader and writer, both bitstream parsers and the descriptor
profiles are covered by `tests/test_rpd.c` (20 tests against a synthetic
ring: wrap-around, writer-laps-reader loss, corrupt descriptors, the exact
descriptor bytes a vendor reader would see, and -- the one that matters for
talkback -- that interleaving our frames does not desync a video consumer
reading the same shared sequence counter).

End to end against a stand-in firmware: vendor ring -> `rpd` -> raptor rings
-> `rsd` -> RTSP, pulled with ffmpeg and decoded clean with correct geometry
and audio parameters; and for talkback, `rac play` -> `speaker` ring ->
`rpd` -> vendor ring -> a stand-in `"auido-out"` reader, whose output
decodes back to the tone that went in.

It has **not** yet been run on a real camera.

## Where the constants come from

Everything below was read out of the vendor binaries in Ghidra, not from any
documentation. `rpd_mbuffer.c` names the specific function for each value.

The shared-memory object is `/dev/shm/media_buffer_frame_buf`: a 0x3E8-byte
control block followed by a power-of-two ring. The ring size differs by
device (2 MiB on T7 and w7h, 8 MiB on AXERA) and is taken from `fstat`, so it
needs no profile entry.

Control block, byte-identical on every known firmware:

| Offset | Field |
| --- | --- |
| 0x00 | process-shared `pthread_mutex` (see below) |
| 0x18 | `write_num` -- sequence of the newest committed frame |
| 0x1c | `min_num` -- oldest sequence still in the ring |
| 0x20 | `data_len` -- bytes currently occupied |
| 0x24 | `tail_pos` -- ring offset of the oldest frame |
| 0x28 | `head_pos` -- ring offset of the write head |
| 0x2c | reader-slot array: 20 slots of 0x2c bytes |

Reader slot: `name` char[16] at +0x00, `index` u16 at +0x10, filter mask u16
at +0x12, `last_num` u32 at +0x14, producer copy-out buffer at +0x1c/+0x20,
`active` u32 at +0x24, `want_wakeup` u32 at +0x28. RPD leaves the copy-out
buffer null (it copies frames itself) and `want_wakeup` at 0 (it polls, so
the producer must never try to post to it).

The media-type bitmask is shared by the frame descriptor's `type_flags`
field, the slot's filter mask, and the `request_IDR` payload: bit 0 (0x01)
captured audio, bit 2 (0x04) main video / encoder channel 0, bit 3 (0x08)
sub video / channel 1.

The frame descriptor is the **only** thing that varies between firmware
generations:

| Field | `t7` | `arm` | `w7h` |
| --- | --- | --- | --- |
| descriptor size | 0x35 | 0x38 | 0x3d |
| `num` | 0x00 | 0x00 | 0x00 |
| `size` | 0x04 | 0x04 | 0x04 |
| `index` | 0x08 | 0x08 | 0x08 |
| `wall_sec` (u32, write side) | -- | 0x0c | 0x0c |
| `pts` (u64, µs) | 0x10 | 0x10 | 0x10 |
| `capture_us` (u64, write side) | -- | 0x18 | 0x18 |
| `frame_type` (1=I, 2=P) | 0x18 | 0x20 | 0x20 |
| `codec` (u8, write side; 4=AAC) | -- | 0x21 | 0x21 |
| `type_flags` (u16) | 0x1a | 0x22 | 0x22 |
| `samples` (u16, write side) | -- | 0x2e | 0x33 |
| `khz` (u16, write side) | -- | 0x30 | 0x35 |
| SPS length (u16) | 0x2f | 0x32 | 0x37 |
| PPS length (u16) | 0x31 | 0x34 | 0x39 |

`arm` carries a 64-bit capture timestamp at +0x18 that T7 does not, which is
why everything from the frame type onward sits eight bytes earlier on T7.
`w7h` is byte-identical to `arm` through `type_flags` and has its whole tail
five bytes later.

The "write side" rows are the fields the vendor's own ring writer fills and
its readers then ignore. They exist here because filling them is free and
because a future firmware might start reading them.

**The SoC family does not predict the layout -- the libbase version does.**
The D4H feeder is little-endian MIPS like the T7 and yet uses the `arm`
descriptor exactly, read and write side both:

- `tserver_d4h`'s `avget_get_sample` memsets a 0x38 descriptor and reads
  `size`@0x04, `index`@0x08, `pts`(u64)@0x10, `frame_type`@0x20,
  `type_flags`@0x22, SPS/PPS@0x32/0x34.
- `agora_d4h`'s ring writer fills the descriptor at `sp+72` with
  `wall_sec`@0x0c, `capture_us`@0x18, `type`@0x20=0, `codec`@0x21=4,
  `type_flags`@0x22=2, `samples`@0x2e=0x400, `khz`@0x30=16, and
  `save_audio_out_stop_frame` writes a zero-length frame with just
  `type_flags`=2.

So `d4h` is an alias of `arm`, not a profile of its own. Always check a new
device rather than inferring from its CPU.

The payloads are ready to forward: video is Annex B H.264, audio is
ADTS-framed AAC-LC (16 kHz mono on every device seen so far).

`request_IDR` is dispatch message 1 to module 1 (the vendor `media` daemon)
over the POSIX message queue `/msg_dispatch_1`. The wire format is
`[u16 msg_id][u16 src][payload]`, and the handler requires a payload: its
first u16 is a channel bitmask using the same plane bits as above. RPD sends
one at startup, after frame loss, and whenever a consumer raises the ring's
`idr_request` flag -- rate-limited to one per second, because a burst of
reconnects would otherwise flood a queue nothing is draining.

## The two rules that are not negotiable

**Never take the ring's mutex in the read hot path.** The vendor's real-time
writer holds that same process-shared mutex on every encoded frame. A
consumer that takes it a few hundred times a second, and can be descheduled
while holding it, blocks the writer; the writer stops releasing encoder
buffers, the hardware encoder backs up, and the vendor daemon's own watchdog
reboots on an encoder polling timeout. This was observed on a real D4SH2 and
is why `rpd_mbuf_read` reads the commit counters with atomic loads instead.
Slot registration does take the mutex -- once per daemon lifetime.

**Stay one frame behind the live edge.** Without the writer's mutex there is
no acquire barrier pairing its payload stores with the `write_num` advance,
so on a weakly-ordered core the newest frame's sequence number can be
visible before its bytes are. Reading `write_num - 1` costs about one frame
of latency and is what stops an intermittently torn keyframe -- which shows
up as a black picture that persists until the next IDR.

Both lessons were paid for once already in the go2rtc driver this code
derives from (`go2rtc/pkg/petkit`). Do not re-learn them.

## Talkback

Raptor's inbound audio already ends in a ring. RSD's ONVIF Profile T
backchannel, RWD's WebRTC microphone and `rac play` all decode whatever the
client sent into PCM16 mono 16 kHz and publish it as the `speaker` ring; on
an ordinary camera RAD reads that ring and feeds the hardware. Here RAD
cannot run, so `rpd_speaker.c` is the other end of that pipe: read the
`speaker` ring, encode AAC-LC, write it into the vendor ring tagged for its
loudspeaker thread.

Four facts from the firmware shape it:

- **The loudspeaker path is closed until asked.** The media daemon registers
  its `"auido-out"` ring reader (the firmware's spelling) only on dispatch
  message **0x0a** to module 1. `agora_rtsa_start_audio_play` in
  `agora_arm`, `agora_w7h` and `agora_d4h` all send exactly that one
  message. It does *not* send `set_volume` (0x14): that works, but it writes
  a persisted device setting, and the vendor cloud answers by announcing
  "settings updated" through the very speaker you are talking through. The
  configured volume is already correct, or Agora's own talkback would be
  silent too.
- **The frames must be ADTS, not raw AAC.** On MIPS (`media_d4h`) the
  decoder is fdk-aac driven through `aacDecoder_Fill` + `DecodeFrame`, and
  `aacDecoder_ConfigRaw` is not linked into the daemon at all -- a
  raw-transport decoder could never be configured, so the frames have to
  describe themselves. On AXERA (`media_arm`, `media_w7h`) the same
  conclusion comes from the ADEC channel being created with `TT_MP4_ADTS`
  and `u32ConfLen = 0`. RPD has faac emit ADTS directly rather than
  hand-rolling the header.
- **The reader is not permanent.** `media_d4h` logs *"not recv audio-out
  data over 5s, exist audio_out_thread !!"* and exits the thread. A talkback
  session that pauses has to be opened again, so RPD closes its session
  after 2 s of silence -- comfortably inside that window -- and sends
  `speak_start` again on the next frame rather than racing the timeout.
- **16 kHz mono.** `media_ao_init` sets the AO channel to 16000 Hz, 16-bit,
  one channel, which is also what raptor's backchannel decoders converge on.

Writing is the one place RPD must take the ring mutex, because it moves the
same write cursor the vendor's video writer moves and there is no lock-free
way to add a second writer. What it can do is refuse to queue: the lock is
taken with a 2 ms bound and a frame that cannot get it is dropped and
counted. A dropped talkback frame is a click; a stalled video encoder is a
camera reboot.

Talkback needs an `AAC=1` build (faac, which RAD already uses). Without it
`rpd_speaker.c` compiles to stubs and rpd says so at startup. It defaults to
whether the selected layout's device has a loudspeaker at all, so a T7 --
microphone but no speaker -- never starts a backchannel consumer.

## What the vendor keeps

RPD forwards frames, keyframe requests and talkback audio. It cannot set
bitrate, GOP, ISP parameters or OSD, because the vendor firmware owns the
encoder -- so `raptorctl`'s encoder and ISP commands do not apply on such a
camera, and ROD and RMD (which need RVD) stay down.

## Configuration

**Ready-made config per device, with every key and its default:
[`CONFIG.md`](CONFIG.md).**

See the `[petkit]` section of `config/raptor.conf`. The two settings that
matter are `layout` (which firmware descriptor profile) and `plane` (`main`
or `sub`) -- and note `enabled` defaults to `false`, so a config without it
leaves RPD idle. Every descriptor offset is individually overridable
(`layout_hdr_size`, `layout_flags_off`, `layout_samples_off`, ...) -- read side
and talkback write side -- so a device matching no built-in profile is
describable in config without a new build.

Diagnosing a new device: `rpd` logs the layout it chose and the offsets it
will use at startup, and a census of the vendor ring's registered readers
plus the live `write_num` and talkback counters once a minute. If talkback
is silent, that census is the first place to look: after `speak_start` the
firmware's `"auido-out"` reader should appear with mask `0x02`, and its
`busy` counter shows how often the vendor's video writer held the lock. A frozen `write_num` means the
vendor pipeline is not producing at all (check that its own app still shows
video); frames arriving but none classified as video means the `flags`
offset is wrong for this firmware.
