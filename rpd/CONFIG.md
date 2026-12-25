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

### T6 Purobot Ultra — der zweite MIPS, und wieder anders

Ingenic MIPS wie der T7, aber **nicht** der T7-Deskriptor: `0x31` statt `0x35`
Bytes, und der ganze Schwanz von `samples` an sitzt **4 Bytes früher**. Bis
`flags_off` sind beide identisch — wer eine T7-Config übernimmt, bekommt also
Video und hält die Zahlen für richtig, während SPS/PPS zwei Bytes neben dem
Zähler gelesen werden und der Talkback-Writer die AAC-Hinweise in den
SPS-Zähler des Nachbarframes stempelt.

Und im Gegensatz zum T7 **hat der T6 einen Lautsprecher**: `media_t6`s
`audio_out_thread` registriert einen Ring-Reader `auido-out` mit Filter `0x2`
und schiebt den Payload durch `aacDecoder_Open(TT_MP4_ADTS, 1)` in
`IMP_AO_SendFrame` — also 16 kHz mono ADTS-AAC, genau was `rpd` liefert. Die
fünf Schreibfelder existieren folglich auch, bis auf eines (siehe unten).

```ini
[petkit]
enabled = true

hdr_size   = 0x31
num_off    = 0x00
size_off   = 0x04
index_off  = 0x08
pts_off    = 0x10
type_off   = 0x18
flags_off  = 0x1a
sps_off    = 0x2b      # -4 gegen T7
pps_off    = 0x2d      # -4 gegen T7

wall_sec_off   = 0x0c
codec_off      = 0x19
samples_off    = 0x27  # -4 gegen T7
khz_off        = 0x29  # -4 gegen T7

# capture_us_off GIBT ES NICHT. Bei 0x18 liegt das type-Byte: ein u64 dorthin
# überschreibt type, codec und flags in einem Rutsch. Weglassen (oder -1).

speaker = true

plane = main
audio = true
talkback = true
talkback_bitrate = 32000

[rtsp]
port = 8554
max_clients = 32
backchannel = true

# Der Schwenkmotor. Gelesen von rptz, nicht von rpd -- Schluessel und
# Begruendung unter "[ptz]" weiter unten.
[ptz]
enabled = true
```

Belegt aus drei unabhängigen Binaries derselben Firmware
(`Purobot-Ultra-T6-FW951-app-bin`), die alle libbase statisch linken und ihre
`mbuffer_*`-Symbole exportieren:

| Quelle | Funktion | woraus |
| --- | --- | --- |
| `tserver_t6` | `mbuffer_read_frame` @`0x411ec8` | `hdr_size 0x31` (Header-Copy und Ring-Vorschub), `flags` = u16 bei `+0x1a` gegen `slot+0x12`, `num@0`, `size@4` |
| `tserver_t6` | `avget_get_sample` @`0x403060` | `index@8`, `pts@0x10` (u64 µs, `*90/1000` → 90 kHz), `type@0x18` (1 = I, 2 = P), `sps@0x2b`, `pps@0x2d` |
| `media_t6` | Video-Publisher @`0x41ae4c` | dieselben Offsets von der Schreibseite, `codec@0x19 = 1` (H.264), `samples@0x27`/`khz@0x29` tragen hier Breite/Höhe |
| `media_t6` | `audio_in_thread` @`0x423290` | Mikrofon: Wort bei `0x18` = `0x00010400` → `type 0`, `codec 4`, `flags 0x0001`; `0x27` = 16, `0x29` = 16000 |
| `agora_t6` | `__on_audio_data` @`0x407380` | Talkback: `wall_sec@0x0c = time(0)`, `pts@0x10 = ms*1000`, Wort bei `0x18` = `0x00020400` → `type 0`, `codec 4`, `flags 0x0002`, `samples@0x27 = 0x400`, `khz@0x29 = 0x10` |
| `media_t6` | `AudioOutThread` @`0x4257a0` | `mbuffer_create_reader("auido-out", 1)` + `mbuffer_update_media_type(…, 2)`, FDK-AAC mit `TT_MP4_ADTS`, mono |

Die zwei u16 bei `0x27`/`0x29` bestätigen nebenbei die Notiz in `rpd.h`, dass
sie *keine* feste Bedeutung haben: der Video-Writer legt Breite/Höhe dorthin,
der Mikrofon-Writer `16`/`16000`, der Talkback-Writer `1024`/`16`. Drei
Produzenten, drei Bedeutungen — also liest sie kein Konsument. `rpd` schreibt,
was der Talkback-Produzent schreibt.

Der Rest ist byte-identisch zu den anderen Geräten und braucht keine Config:
Kontrollblock `0x3e8`, 20 Reader-Slots ab `+0x2c` mit Schrittweite `0x2c`
(`mbuffer_create_reader` @`0x411ce4` läuft bis `+0x39c`), Ring `0x200000`
(2 MiB, `shm_open`-Größe `0x2003e8`), Semaphore
`media_buffer_reader_<slot>` über glibcs `sem_open` (`open_sem` @`0x4111dc`),
Dispatch-Queue `/msg_dispatch_%u`.

Ebenfalls geprüft und unverändert: `media_t6`s `main` registriert
`dispatch_handler_request_IDR` auf Nachricht **1**, `speak_start` auf **0x0a**,
`speak_stop` auf **0x0b** — die IDs, die `rpd_dispatch.c` benutzt. Der
IDR-Handler liest eine u16-Kanalmaske und ruft `request_IDR(chn)` für `0x4` →
chn0, `0x8` → chn1, `0x10` → chn2. Die Planbits sind also wie überall
`0x1` Mikrofon, `0x2` Lautsprecher, `0x4` Haupt-Video, `0x8` Sub-Video — plus
ein drittes Video `0x10`, das `rpd` nicht anfasst.

Encoder-Tabelle `g_enc_conf` (`media_t6`, 3 × `0x88` Bytes):

| Flag | venc chn | Auflösung | fps | GOP | Bitrate |
| --- | --- | --- | --- | --- | --- |
| `0x4` (`plane = main`) | 0 | 1056 × 1056 | 25 | 100 | 1500 kbit/s |
| `0x8` (`plane = sub`) | 1 | 528 × 528 | 25 | 100 | 500 kbit/s |
| `0x10` (nicht nutzbar) | 2 | 528 × 528 | 5 | 10 | 128 kbit/s |

Mikrofon ist AAC-LC 16 kHz mono ADTS (`aacEncoder_SetParam` 0x100=2 AOT_AAC_LC,
0x103=16000, 0x106=1 mono, 0x300=2 TT_MP4_ADTS). Ergibt
`rtsp://<ip>:8554/stream0` mit H.264 1056×1056 @ 25 fps + AAC 16 kHz mono und
Talkback über den ONVIF-Rückkanal.

Diese Config liegt fertig unter
[`../../install_scripts/localkit/t6/raptor.conf`](../../install_scripts/localkit/t6/raptor.conf).

### T5 — derselbe Deskriptor wie der T6

Ingenic MIPS32 LE, libbase statisch gelinkt. Der `[petkit]`-Block ist
**Feld für Feld identisch zum T6** — aus den T5-Binaries selbst gelesen, nicht
übernommen. Wer den T7-Block nimmt, hat dasselbe Problem wie beim T6: Video
kommt, SPS/PPS-Längen sind falsch.

| Quelle | Funktion | woraus |
| --- | --- | --- |
| `tserver` | `mbuffer_init` @`0x4111a0` | shm `0x2003e8` → 2-MiB-Ring, Slot-Index bei `+0x3c` im Schritt `0x2c` |
| `tserver` | `mbuffer_read_frame` @`0x411a44` | `hdr_size 0x31`, `flags` = u16 `+0x1a` gegen `slot+0x12`, `num@0`, `size@4`, Maske `0x1fffff` |
| `tserver` | `avget_get_sample` @`0x402f30` | `index@8`, `pts@0x10` (`*90/1000`), `type@0x18`, `sps@0x2b`, `pps@0x2d`; IDR = `dispatch_send_msg(1, 1, &mask, 4)` |
| `agora` | `mbuffer_write_frame` @`0x41de88` | Schreibseite rückt ebenfalls um `0x31` vor |
| `agora` | Talkback-Writer (unbenannt, ruft `mbuffer_write_frame` @`0x407434`) | `wall_sec@0x0c = time(0)`, `pts@0x10 = ms*1000`, Wort `+0x18 = 0x00020400`, `+0x27 = 0x400`, `+0x29 = 0x10` |
| `agora` | `agora_rtsa_start_audio_play` @`0x4063ac` | `speak_start` = Nachricht `0x0a` an Modul 1 |

Einzige Abweichung auf der Lese-Seite: `tserver` schickt die IDR-Maske als
**u32** (4 Bytes), `rpd_request_idr` als u16. Little Endian, die Maske steht in
beiden Fällen in den ersten zwei Bytes — solange media die Länge nicht prüft,
egal. Prüfen ließe sich das erst im T5-`media`, das im Ghidra-Projekt fehlt.
Seine Strings belegen immerhin den Lautsprecher-Pfad — `auido-out`,
`dispatch_handler_request_IDR`, `dispatch_handler_speak_start`/`_stop`,
FDK-`aacDecoder_*` —, nicht aber Filter, Nachrichten-IDs und die
Encoder-Auflösung; die sind für den T5 nicht dekompiliert.

**Der T5 hat keinen Schwenkmotor**, also auch kein `[ptz]`. Im T5-`ctrl` und
-`agora` steckt zwar noch der PTZ-Code des T6 (`ctrl` registriert `0x1004`
@`0x40e7d0`, `agora` sendet `0x1004` an Modul 2 mit 12 Bytes @`0x40f050`), aber
er ist tot: `ctrl` enthält kein `/dev/motor`, und auf den Motor-Deskriptor bei
`+0x4564` gibt es nur Lese-, keinen einzigen Schreibzugriff. Die
`pk_motor_*`-Funktionen brechen deshalb mit fd < 1 ab. Eine frühere Fassung
dieses Abschnitts hatte aus dem vorhandenen Handler auf einen Motor
geschlossen; das war falsch.

Die Config liegt fertig unter
[`../../install_scripts/localkit/t5/raptor.conf`](../../install_scripts/localkit/t5/raptor.conf).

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

`type_flags`-Bits aus `rpd.h`, am Gerät bestätigt: `0x1` Mikrofon-Audio,
`0x2` Lautsprecher, `0x4` Haupt-Video (chn0), `0x8` Sub-Video (chn1).
Der `raptor`-Reader filtert damit auf `0x5`, `auido-out` auf `0x2`.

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

## `[ptz]` — der Schwenkmotor (nur T6)

Gelesen von **`rptz`**, nicht von `rpd`. Der Motor gehört nicht raptor: der
Hersteller-Daemon `ctrl` fährt ihn, inklusive der ADC-Endlagenerkennung, die
die Mechanik vor dem Anschlag schützt. `rptz` schickt ihm dieselbe
Dispatch-Nachricht, die sein eigener Agora-Client schickt, und bekommt das alles
geschenkt.

```ini
[ptz]
enabled = true        # Default FALSE -- ohne das tut rptz nichts
```

Das ist alles, was dastehen muss. Der Rest hat Defaults, die am Gerät gelesen
sind:

| Schlüssel | Default | Bedeutung |
| --- | --- | --- |
| `enabled` | **`false`** | Ohne `true` sendet `rptz` nichts und sagt warum. Kein Flag überschreibt das — ein Gerät ohne Motor darf nicht per Tippfehler angestoßen werden, und die einzige ehrliche Stelle für „dieses Gerät hat einen" ist seine `raptor.conf`. |
| `dispatch` | `2` | Das Hersteller-Modul, dem der Motor gehört. `ctrl` ist 2 (`dispatch_init_name(2, "DISPATCH_RECEIVER_CTRL")`). Bereich 1..20, weil libbase selbst `dst - 1u < 0x14` prüft und außerhalb davon **lautlos nichts** tut. |
| `msg_id` | `0x1004` | Die Nachricht, auf die `ctrl` seinen `dispatch_handler_pk_motor_ptz_ctrl` registriert. |
| `src` | `7` | Als wen wir senden. 7 ist agora — derselbe Absender, den der Handler immer gesehen hat. |
| `user_id` | `0` | `ctrl` behandelt das als **Sperrinhaber**: es merkt sich die erste id ≠ 0 und weist jede andere ab, bis ein Stop sie freigibt. `0` heißt „die freie Sperre belegen". |
| `coarse` | `true` | `true` = 500 Schritte pro Kommando (`ctrl_type 1`), `false` = 0x46 = 70 (`ctrl_type 0`). Beide Zahlen sind die des Herstellers, aus dem Handler gelesen. |
| `invert` | `false` | Vertauscht `left` und `right`. |
| `password` | *(leer)* | Nur für den Server-Modus (`rptz -s`): jede Anfrage muss es als `?password=` mitbringen. **Leer heißt: der Server startet nicht** — ein offener Motor-Endpunkt ließe jeden im LAN die Kamera wegdrehen. Höchstens 63 Zeichen, kein ` #` darin (das beginnt in `raptor.conf` einen Kommentar). |
| `http_port` | `8081` | Port des Server-Modus. |

### Benutzung

```sh
rptz left          # ein Schritt, Größe aus coarse
rptz right
rptz stop          # stoppt UND gibt ctrls PTZ-Sperre frei
rptz rotate        # die Rotate-Camera-Aktion des Herstellers
rptz -n left       # dry run: zeigt die 12 Bytes, sendet nichts
rptz -f left       # einmalig feiner Schritt;  -C einmalig grob
rptz -i left       # einmalig umgedreht
rptz -s            # HTTP-Server, siehe unten
```

### Server-Modus: `rptz -s`

Für eine UI ohne Login-Dialog nimmt `rptz -s` Kommandos per HTTP-GET an. Jede
Anfrage wird genau die eine Dispatch-Nachricht, die ein Aufruf auf der
Kommandozeile schicken würde — der Server hält keinen Zustand und bildet nichts
eigenes ab.

```
GET /ptz?cmd=left|right|stop|rotate&password=<password>
```

| Antwort | wann |
| --- | --- |
| `200` `{"ok":true,"sent":true,"cmd":"left","ctrl_type":1,"dir":-1}` | an `ctrl` geschickt — **geschickt, nicht gefahren**, siehe unten |
| `403` | Passwort fehlt, ist falsch, doppelt oder kaputt kodiert |
| `400` | `cmd` fehlt, ist unbekannt oder doppelt; kaputte Anfragezeile |
| `404` / `405` | anderer Pfad als `/ptz` / andere Methode als GET |
| `503` | `[ptz]` abgeschaltet, oder die Queue war nicht zu beschreiben |

- Startet nur mit `enabled = true` **und** einem Passwort; sonst eine Zeile auf
  stderr und Exit 1.
- Eine Verbindung nach der anderen, je höchstens 2 s und 2 KiB Anfragekopf.
  Zwei Klicks können ihre Nachrichten an `ctrl` also nie verschränken, und ein
  stiller Client blockiert den Server nicht.
- `Access-Control-Allow-Origin: *`: die UI wird von woanders ausgeliefert (Home
  Assistant, ein Panel), der Schutz ist das Passwort, nicht die Herkunft.
- Das Passwort steht in der URL. Es schützt gegen Herumklicken im LAN, nicht
  gegen jemanden, der mitliest. `rptz` selbst loggt die Anfragezeile nie, nur
  Adresse, Status und Verb.
- `-n -s` ist ein Server im Trockenlauf: er antwortet vollständig, sendet aber
  nichts.

Auf dem T6 startet ihn `rptz.sh` über `raptor.sh` (localkit).

### Was daran ungeprüft ist

**Welche Seite `left` ist, weiß niemand.** Das wurde nie an Hardware probiert,
und der Hersteller hat selbst einen `ptz_X_inverse`-Parameter — die Firmware
behandelt es also auch nicht als feststehend. Dreht die Kamera falsch herum:
`invert = true`, und danach stimmen die Namen.

**Es gibt keine Rückmeldung.** `ctrl` antwortet mit Nachricht `0x5004` an Modul
**7**, also an agora, nicht an uns. Diese Antwort zu lesen hieße, agoras eigene
Queue zu leeren, und damit die Hersteller-App zu zerlegen. `rptz` ist deshalb
bewusst fire-and-forget, genau wie `rpd`s request_IDR. Ob `ctrl` das Kommando
angenommen hat, steht in **seinem** Log — die Ablehnungsgründe sind „ein anderer
hält die Sperre", „Kamera deaktiviert" und „es läuft schon eine Motoraktion".

**`/dev/motor` wird absichtlich nicht benutzt.** Die ioctl-Schnittstelle ist
bekannt (0 STOP, 2 STEPS, 3 COORDINATE, 4 GET_STATUS, 5 SET_SPEED, 6 RESET,
7 NO_RESET — die ioctl-Nummer *ist* die Aktionsnummer), aber die
Endlagenerkennung sitzt nicht im Treiber, sondern in `ctrl`. Ein eigener
Treiber, der das nicht nachbaut, fährt die Mechanik gegen den Anschlag. Das ist
ein mechanisches Risiko, keine Geschmacksfrage.

Herleitung und Fundstellen: `../raptor_memory.md` §10. Das Nachrichtenformat ist
aus **beiden** Richtungen gepinnt (`ctrl`s Handler und agoras Schreiber) und in
`tests/test_rpd.c` (`rpd_ptz_suite`) byteweise festgenagelt — bei zwölf Bytes aus
drei int32 ist die Feldreihenfolge das ganze Risiko, und nichts im Build oder am
laufenden Gerät würde eine falsche bemerken.

---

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
| `max_kb` | `512` | Ab dieser Größe leert `rpd` die Datei (`/tmp` ist RAM). `0` = nie. |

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
`ring unavailable`. Auf dem D4H erledigt das der Boot-Chunk `08_raptor.sh`,
dessen Startskripte auf ihre jeweilige Abhängigkeit warten statt zu schlafen — siehe [`../../d4h-appimg/localkit/`](../../d4h-appimg/localkit/).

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
