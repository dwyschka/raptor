# raptor.conf pro Gerät

Was in `raptor.conf` stehen muss, damit `rpd` und `rsd` auf einem
Petkit-Gerät laufen. Alle Defaults sind aus dem Code gelesen
(`rpd_main.c settings_load()`, `rsd_main.c`, `rss_daemon.c`), nicht erinnert.

Gegenstück für den go2rtc-Treiber, der denselben Ring liest:
[`../../go2rtc/pkg/petkit/DEVICES.md`](../../go2rtc/pkg/petkit/DEVICES.md).
RE-Arbeitsstand: [`../raptor_memory.md`](../raptor_memory.md).

---

## Was mindestens dastehen muss

```ini
[petkit]
enabled   = true      # Default FALSE -- rpd tut sonst gar nichts
hdr_size  = 0x38      # Groesse des Frame-Deskriptors
num_off   = 0x00      # u32 Sequenznummer
size_off  = 0x04      # u32 Payload-Laenge
flags_off = 0x22      # u16 type_flags, die Maske des Lesers

[log]
target = file         # Default syslog -- sonst findest du kein Log
file   = /tmp/raptor.log
```

Die vier Deskriptorfelder sind Pflicht: über `num`/`size` findet man den
nächsten Frame überhaupt, und `flags` ist, woran der Vendor-Leser entscheidet,
dass ein Frame für ihn ist. Fehlt eines, dekodiert es als 0 und das Symptom ist
„keine Frames" ohne Fehlermeldung irgendwo — deshalb lehnt `rpd` es beim Start
ab und sagt, welches fehlt.

`[log] target` ist keine Funktions-, sondern eine Debugging-Frage: `rpd` und
`rsd` daemonisieren sich und loggen dann nach syslog. Eine Umleitung
`>> datei` im Startskript fängt nur das Startbanner.

Und falls Talkback über RTSP gebraucht wird, eine fünfte:

```ini
[rtsp]
backchannel = true  # Default FALSE -- ohne das fehlt die sendonly-Spur im SDP
```

## Komplette Config pro Gerät

### D4H Feeder — geprüft

Ingenic MIPS, aber der Deskriptor der ARM-Kameras. Wer nach dem SoC geht, rät
falsch — genau deshalb stehen hier Zahlen und kein Name.

Verifiziert aus `media_d4h` und `libbase_d4h.so`; Schreibseite aus agoras
`__on_audio_data`.

```ini
[log]
target = file
file   = /tmp/raptor.log
level  = info

[petkit]
enabled = true

hdr_size   = 0x38
num_off    = 0x00
size_off   = 0x04
index_off  = 0x08
pts_off    = 0x10
type_off   = 0x20
flags_off  = 0x22
sps_off    = 0x32
pps_off    = 0x34

wall_sec_off   = 0x0c
capture_us_off = 0x18
codec_off      = 0x21
samples_off    = 0x2e
khz_off        = 0x30

speaker = true

plane = main
audio = true
talkback = true
talkback_bitrate = 32000

[rtsp]
port = 8554
max_clients = 4         # go2rtc hält für Talkback ZWEI Sessions offen
backchannel = true
```

Ergibt `rtsp://<ip>:8554/stream0` mit H.264 1728×1080 @ 25 fps + AAC 16 kHz
mono, und Talkback über den ONVIF-Rückkanal.

Diese Datei liegt fertig unter
[`../../d4h-appimg/localkit/raptor.conf`](../../d4h-appimg/localkit/raptor.conf).

### AXERA / D4SH / D4SH2

Byte-identisch zum D4H oben (geprüft gegen `tserver_d4sh2`s
`mbuffer_read_frame`), nur ein 8-MiB-Ring statt 4 MiB — und die Ringgröße steht
nicht in der Config, die kommt aus `fstat`. Also derselbe `[petkit]`-Block.

### W7H

Bis einschließlich `flags_off` identisch mit dem D4H; der ganze Schwanz sitzt
genau **5 Bytes später**. Quelle: `tserver_w7h` (Leseseite), `agora_w7h`
`__on_audio_data` (Schreibseite).

```ini
[petkit]
enabled = true

hdr_size   = 0x3d
num_off    = 0x00
size_off   = 0x04
index_off  = 0x08
pts_off    = 0x10
type_off   = 0x20
flags_off  = 0x22
sps_off    = 0x37      # +5
pps_off    = 0x39      # +5

wall_sec_off   = 0x0c
capture_us_off = 0x18
codec_off      = 0x21
samples_off    = 0x33  # +5
khz_off        = 0x35  # +5

speaker = true

plane = main
audio = true
talkback = true

[rtsp]
port = 8554
backchannel = true
```

Der `auido-out`-Leser des w7h-media-Daemons ignoriert die Sample-Hinweise und
schiebt den Payload direkt in einen AX_ADEC-Kanal mit `enTransType=2`
(TT_MP4_ADTS) — Talkback braucht also 16 kHz mono ADTS-AAC, und genau das
liefert `rpd`.

### T7 — kein Lautsprecher

Kein 64-Bit-Capture-Zeitstempel vor dem type/flags-Block, deshalb sitzt alles
von `0x18` an **8 Bytes früher** als beim D4H. Der kleinere Deskriptor hat die
Schreibfelder gar nicht, also bleiben sie weg. Quelle: `t7_libbase.so`,
SPS/PPS aus `avget_get_sample` in `t7_tserver`.

```ini
[petkit]
enabled = true

hdr_size   = 0x35
num_off    = 0x00
size_off   = 0x04
index_off  = 0x08
pts_off    = 0x10
type_off   = 0x18      # -8
flags_off  = 0x1a      # -8
sps_off    = 0x2f
pps_off    = 0x31

# wall_sec_off / capture_us_off / codec_off / samples_off / khz_off
# existieren in diesem Deskriptor nicht -- weglassen.

speaker = false        # Mikrofon, kein Lautsprecher

plane = main
audio = true

[rtsp]
port = 8554
# backchannel weglassen -- ein Rückkanal ins Nichts hilft niemandem
```

### Unbekanntes Gerät

Dasselbe Verfahren, nur dass du die Zahlen erst herausliest. Reihenfolge, in
der es am schnellsten geht:

1. **`hdr_size`** aus `mbuffer_read_frame` der Geräte-`libbase`/`tserver`: um
   wie viele Bytes rückt der Ring pro Frame vor?
2. **`flags_off`**: welche u16 im Deskriptor wird gegen die Slot-Maske bei
   `reader+0x12` verglichen? Diese beiden sind die kritischen — ist eines
   falsch, kommt kein Video, und zwar ohne Fehlermeldung.
3. **`num_off`/`size_off`** sind auf allen bisher gesehenen Firmwares
   `0x00`/`0x04`.
4. **`type_off`**: das Byte, das beim Keyframe-Test gegen `1` geprüft wird.
5. **`sps_off`/`pps_off`** aus der Funktion, die den Keyframe zerlegt.
6. **Schreibseite** nur, wenn Talkback gebraucht wird: nimm den
   Agora-Schreiber (`__on_audio_data`) als Vorlage, nicht den Leser.

`rpd` loggt beim Start jeden gesetzten Wert (`descriptor: flags_off = 0x22`),
den gewählten Deskriptor und die registrierten Leser. Damit trennst du
„Kamera produziert nichts" (alles null) von „falsche Offsets" (Frames kommen
an, passen aber keinem Filter).

## `[petkit]` — alle Schlüssel

Gelesen von `rpd`. Quelle: `rpd_main.c settings_load()`.

| Schlüssel | Default | Bedeutung |
| --- | --- | --- |
| `enabled` | **`false`** | Ohne `true` macht `rpd` nichts. |
| `plane` | `main` | `main` oder `sub` — welcher Videostrom. |
| `audio` | `true` | Audio mit aus dem Vendor-Ring ziehen. |
| `shm_path` | `/dev/shm/media_buffer_frame_buf` | Der Vendor-Ring. |
| `reader_name` | `raptor` | Unter welchem Namen `rpd` sich im Ring registriert (max. 15 Zeichen). |
| `video_ring_name` | `main` | Name des raptor-Videorings → `/dev/shm/rss_ring_main`. |
| `audio_ring_name` | `audio` | Name des raptor-Audiorings. |
| `speaker_ring_name` | `speaker` | Ring, aus dem Talkback gelesen wird. **Legt `rpd` nicht an** — das macht der Schreiber (`rsd` beim RTSP-Rückkanal, `rac` beim Test). |
| `speaker` | `false` | Hat das Gerät einen Lautsprecher? Setzt nur den Default für `talkback`. |
| `talkback` | `auto` | `auto` = was `speaker` sagt. Sonst `true`/`false`. |
| `talkback_bitrate` | `32000` | AAC-Bitrate des Rückkanals. |
| `request_idr` | `true` | Beim Start einen Keyframe anfordern. |
| `idr_msg_id` | `1` | Dispatch-Message-ID für die IDR-Anforderung. |
| `timestamps` | `arrival` | Zeitbasis der Frames. |
| `fps` | `0` | `0` = aus dem Strom erkennen. |
| `stream_id` | `-1` | `-1` = nicht gesetzt. |
| `video_slots` | `32` | Slots im raptor-Videoring. |
| `video_data_mb` | `2` | Datenbereich des Videorings in MiB. |
| `audio_slots` | `32` | Slots im Audioring. |
| `audio_data_kb` | `64` | Datenbereich des Audiorings in KiB. |
| `max_frame_kb` | `512` | Obergrenze pro Frame. |

### Frame-Deskriptor — die Parameter

Das ist die eigentliche Gerätebeschreibung. Werte dezimal oder `0x`-hex,
`-1` heißt „Feld existiert in diesem Deskriptor nicht" (gleichbedeutend mit
Weglassen).

| Schlüssel | Breite | Pflicht | |
| --- | --- | --- | --- |
| `hdr_size` | — | **ja** | Größe des Deskriptors; so viele Bytes rückt der Ring pro Frame vor |
| `num_off` | 4 | **ja** | u32 Sequenznummer |
| `size_off` | 4 | **ja** | u32 Payload-Länge |
| `flags_off` | 2 | **ja** | u16 `type_flags`, die Maske des Lesers |
| `index_off` | 4 | nein | u32 Frame-/Slice-Zähler |
| `pts_off` | 8 | nein | u64 Präsentationszeit in µs |
| `type_off` | 1 | nein | u8 Frame-Typ, 1 = I, 2 = P |
| `sps_off` | 2 | nein | u16 SPS-Länge bei Keyframes |
| `pps_off` | 2 | nein | u16 PPS-Länge bei Keyframes |
| `wall_sec_off` | 4 | nein | *schreiben:* u32 Wanduhr-Sekunden |
| `capture_us_off` | 8 | nein | *schreiben:* u64 Capture-Zeit in µs |
| `codec_off` | 1 | nein | *schreiben:* u8 Codec-Tag, 4 = AAC |
| `samples_off` | 2 | nein | *schreiben:* u16 Samples/Frame, `0x400` für AAC-LC |
| `khz_off` | 2 | nein | *schreiben:* u16 Rate-Marker, `0x10` |

Die fünf `*schreiben*`-Felder braucht nur Talkback. Eine Firmware, deren
media-Daemon keine Decoder-Hinweise liest, hat sie gar nicht.

`type_flags`-Bits: `0x1` Haupt-Video, `0x2` Lautsprecher, `0x4` Audio.

#### Was beim Start abgelehnt wird

- `hdr_size` außerhalb `8..0x200`, oder gar nicht gesetzt
- ein Feld, das über `hdr_size` hinausreicht — auf **beiden** Seiten
- ein fehlendes Pflichtfeld, mit Namen
- zwei *geschriebene* Felder, die sich ein Byte teilen

Die Leseseite darf sich überlappen: die ARM-Firmware packt `type` und `codec`
in benachbarte Bytes eines Worts, das anderer Firmware-Code als Einheit liest.
Nur die Felder, die der Talkback-Writer stempelt, werden auf Kollisionen
geprüft.

Die Geräteblöcke oben sind durch einen Unit-Test gedeckt
(`rpd_layout_from_parameters` in `tests/test_rpd.c`), der den ARM-Deskriptor aus
genau diesen Parametern aufbaut und gegen die eingebauten Werte vergleicht — die
Zahlen in dieser Datei sind also nicht abgeschrieben, sondern getestet.

Dass diese Tabelle und der Code nicht auseinanderlaufen, prüft

```sh
python3 rpd/check-descriptor-keys.py
```

Es vergleicht drei Stellen, die nichts im Compiler verbindet: wer einen
Schlüssel umsetzen kann (`rpd_layout_override`), wen die Config überhaupt fragt
(`keys[]` in `load_layout`), und was hier dokumentiert ist. Genau diese Drift
hat die fünf Schreibfelder eine Weile zu totem Code gemacht.

#### `layout = <name>` — veraltet

Die alte Kurzschreibweise (`t7`, `arm`, `axera`, `d4sh`, `d4sh2`, `d4h`, `w7h`,
`w7`, `w7hc`) lädt ein eingebautes Profil vor; explizite Schlüssel überschreiben
es danach. Sie funktioniert weiter, damit bestehende Configs laufen, wird aber
nicht mehr empfohlen und `rpd` warnt beim Start mit den Werten, die sie setzt.

Zwei Gründe:

- Ein Name verbirgt, welche Bytes tatsächlich gelesen werden. Der D4H ist das
  Beispiel: ein Ingenic-MIPS-Gerät mit dem Deskriptor der ARM-Kameras. `mips`
  oder `ingenic` zu raten wählt T7, und das Symptom ist „kein Video" ohne
  Fehlermeldung.
- Ein Profil bringt **Schreib**-Offsets mit, die man nicht sieht. Überschreibt
  man nur die Leseseite, bleiben sie stehen und Talkback stempelt
  AAC-Hinweise in die falschen Bytes eines fremden Deskriptors.

Ohne `layout` gibt es keinen Default — ein Deskriptor, der nicht beschrieben
ist, führt zum Abbruch mit Hinweis, nicht zu einer Vermutung. Die
`layout_`-präfigierten Schlüssel (`layout_flags_off` usw.) werden ebenfalls
noch akzeptiert und mit einer Warnung quittiert.

## `[rtsp]` — alle Schlüssel

Gelesen von `rsd`. Quelle: `rsd_main.c`, `rsd_session.c`.

| Schlüssel | Default | Bedeutung |
| --- | --- | --- |
| `enabled` | `true` | |
| `port` | `554`, mit TLS `322` | |
| `tls` | `false` | Braucht einen Build mit `TLS=1` und mbedTLS im Sysroot. |
| `tls_cert` / `tls_key` | — | Nur mit `tls = true`. |
| `max_clients` | `8` | Jede Session zählt einzeln — go2rtc braucht für Talkback zwei. |
| `session_timeout` | `60` | Sekunden. |
| `username` / `password` | leer | Leer = keine Authentifizierung. |
| `session_name` | `Raptor Live` | `s=` im SDP. |
| `session_info` | leer | |
| **`backchannel`** | **`false`** | Talkback über RTSP. Ohne `true` wird nichts angeboten. |
| `backchannel_codecs` | leer | Leer = alle verfügbaren. Dieser Build: `pcmu`, `pcma`, `l16`. |
| `idr_on_join` | `true` | Keyframe beim Verbinden anfordern. |
| `rtcp_sr` | `true` | |
| `sei_timecode` | `true` | |
| `jpeg` | `false` | JPEG-Spur anbieten. |
| `tcp_sndbuf` | `65536` | |
| `endpoint_main` | leer | Alias statt `/stream0`. Auch `endpoint_sub`, `endpoint_jpeg` usw. |

### Talkback-Codecs

Angeboten wird nur, was einkompiliert ist: **PCMU (0), PCMA (8),
L16/16000 (114)**. Opus und AAC fehlen, weil `build-binaries.sh` nur `rpd` mit
`AAC=1` baut.

Jeder Codec landet als PCM16 mono 16 kHz im `speaker`-Ring. G.711 kommt mit
8 kHz und wird durch **Sample-Doubling ohne Filter** verdoppelt — verständlich,
aber rau. `L16/16000` kommt schon mit der richtigen Rate und ist geprüft;
go2rtc bietet es für den Rückkanal allerdings nicht an.

---

## `[log]` — für beide Daemons

Quelle: `rss_daemon.c` ab Zeile 359.

| Schlüssel | Default | |
| --- | --- | --- |
| `level` | `info` | `fatal`, `error`, `warn`, `info`, `debug`, `trace` |
| `target` | **`syslog`** | `syslog`, `stderr`, `file` |
| `file` | leer | Pfad, wenn `target = file` |

Der Schlüssel heißt `[log] level`, **nicht** `[system] log_level`.

Zwei Flags überschreiben die Config:

- `-d` setzt `level` auf `trace`
- `-f` setzt `target` auf `stderr` (Vordergrund)

Deshalb landet bei `rpd -f -d` nichts in der Logdatei, sondern alles im
Terminal. Für Trace *in die Datei*: `level = trace` und **kein** `-f`.

Das Log nach `/tmp` legen, nicht nach `/system`: dort liegt `app.img`, und eine
mitlaufende Logdatei füllt die Partition.

---

## Reihenfolge beim Starten

`rsd` braucht die Ringe, die `rpd` anlegt:

```text
media (Vendor)  ->  /dev/shm/media_buffer_frame_buf
       rpd      ->  /dev/shm/rss_ring_main, rss_ring_audio
       rsd      ->  rtsp://<ip>:8554/stream0
```

`rsd` ohne `rpd`s Ringe startet zwar, liefert aber keinen Stream und meldet
`ring unavailable`. Auf dem D4H erledigen das die Boot-Chunks `08_raptor.sh`
(rpd) und `09_raptor.sh` (rsd), die auf ihre jeweilige Abhängigkeit warten
statt zu schlafen — siehe [`../../d4h-appimg/localkit/`](../../d4h-appimg/localkit/).

---

## Prüfen, ob die Config greift

```sh
# Layout, Ringgröße und registrierte Reader im Log
grep -E 'vendor ring|rpd running|registered as' /tmp/raptor.log

#   descriptor: flags_off = 0x22
#   vendor ring …: 4096 KiB (hdr=0x38 flags@0x22 type@0x20)
#   registered as vendor ring reader 'raptor' in slot 0
#   rpd running (plane=main audio=yes talkback=yes layout=arm, ring 4096 KiB)

# Wird der Rückkanal angeboten?
grep 'backchannel' /tmp/raptor.log
#   client SETUP: backchannel ready (pcmu,pcma,l16 offered)
#   backchannel: receiving PCMU (payload type 0)
```

Kommt kein Video, ist fast immer `flags_off` oder `hdr_size` falsch: die Frames
liegen im Ring, passen aber keinem Filter. `rpd`s periodische Statistikzeile zeigt den
Unterschied — `write_num` steigt (die Kamera schreibt), aber `video=0`.
