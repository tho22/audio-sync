# audio-sync

Measures the playback offset between Music Assistant players in a multiroom
sync group, so each player's sync delay can be corrected.

An ESP32 with an INMP441 MEMS microphone records at the listening position.
A host tool plays a chirp train via Home Assistant on a reference and a target
player and computes the target's offset from the recording.

## How it works

1. The target joins the reference's sync group (`media_player.join`).
2. The recorder starts a recording (`GET /record`, chirp train + 5 s).
3. The reference plays a train of 30 chirps (50 ms log sweep 0.5–8 kHz, one
   per second). At first only the target is audible (the reference is at
   volume 0); halfway through the part after the settle time (default 12 s)
   the target goes to volume 0 and the reference back to its volume.
4. A matched filter correlates the recording with the chirp. For each part
   the envelope is folded modulo the period and averaged, so the chirps add
   up while interference averages out. Since the recording is one continuous
   clock, the arrival phase of both parts differs by exactly the offset,
   independent of when playback actually started. The first `--settle`
   seconds are skipped because some players shift their timing once after
   the start (a Sendspin Bluetooth bridge jumped by ~41 ms between 7.5 and
   11 s into the recording, in 3 of 4 runs).
5. Volumes and the group are restored.

Volume is used instead of mute because Music Assistant restarts the group
stream when a member is muted or unmuted, which would shift the phase in the
middle of the measurement (`--mute` forces mute anyway). The tool warns when
a part's SNR is below 8: raise that player's volume or move the recorder
closer.

Result: `target - reference` in ms; positive means the target plays later.
Offsets are unambiguous within ±period/2 (default period 1 s → ±500 ms,
reliable to about ±400 ms). Sound travel time is included (~2.9 ms/m), which
is intended: measure at the listening position.

## Hardware

Parts (partsbin project "Audio-Sync-Einmessung"): ESP32-DevKit, 38 pins
(ESP32-W module, USB-C; ESP32-DevKitC V4 layout), INMP441 module; optional
LiPo + TP4056 charger.

| INMP441 | ESP32-DevKit        |
|---------|---------------------|
| VDD     | 3V3 (J2-1)          |
| GND     | GND (J2-14)         |
| L/R     | GND (left slot)     |
| SD      | GPIO33 (J2-8)       |
| WS      | GPIO25 (J2-9)       |
| SCK     | GPIO26 (J2-10)      |

The three signal pins sit next to each other on J2 and are no strapping pins.
Pins and slot are configurable in `idf.py menuconfig` → *Audio Sync Recorder*.

Schematic: `hardware/audio-sync.kicad_sch` (KiCad 7 format, opens in 7, 8 and 9;
project symbols in `hardware/audio-sync.kicad_sym`), PDF export in
`hardware/audio-sync.pdf`. Breadboard layout: `hardware/breadboard.svg` (open
in a browser).

Power: USB-C (e.g. a power bank). A LiPo through the TP4056 into the board's
5V pin works only while the cell is above ~3.6 V because of the board's LDO.

## Firmware

ESP-IDF v5.4. Default target is the classic ESP32; it needs no PSRAM, so other
chips work too (`idf.py set-target esp32s3`, then adjust the pins).

```sh
cd firmware
cp sdkconfig.local.example sdkconfig.local   # WiFi credentials, git-ignored
. ~/esp/esp-idf/export.sh
idf.py set-target esp32
idf.py build flash monitor
```

The serial log prints the IP. DHCP hostname: `audio-sync`.

HTTP API:

| Endpoint | |
|----------|---|
| `GET /status` | JSON: hostname, sample rate, limits, free heap |
| `GET /record?ms=N` | records N ms (≤ 60000), streams a WAV: 48 kHz, 16 bit, mono |
| `GET /level?ms=N` | JSON: mic peak / RMS in dBFS and the stream's clip level |

`/record` streams while it records (chunked transfer, ~96 KB/s), with a 64 KB
ring buffer plus ~170 ms of I2S DMA buffers to absorb WiFi stalls. If a sample
is lost anyway, the stream is cut off without its final chunk: the client gets
an incomplete response instead of a WAV with a timing gap.

The 32-bit I2S frames are shifted right by 14 bits (+12 dB over the top 16
bits): the stream clips at −12 dBFS of the microphone, about 108 dB SPL.

First check after wiring: `audio-sync level --device http://<ip>`. About
−150 dBFS means no data: check SD and the L/R slot setting.

## Host tool

```sh
python3 -m venv .venv
.venv/bin/pip install -e 'host[dev]'
.venv/bin/pytest host/tests
```

Measure:

```sh
export HA_URL=http://homeassistant.local:8123
export HA_TOKEN=...            # long-lived access token
.venv/bin/audio-sync measure \
    --device http://<recorder-ip> \
    --reference media_player.<reference> \
    --target media_player.<target> \
    --save run.wav
```

Music Assistant fetches the test signal from a small HTTP server of the tool
(port 8765). The default address is this host's IP towards Home Assistant; set
`--serve-host` if MA cannot reach it there.

Other commands: `audio-sync level --device ...`,
`audio-sync analyze run.wav --split <s> --settle <s>` (values as printed by
`measure --save`), `audio-sync chirp test.wav`.

Apply the result as the target's sync delay correction in the Music Assistant
player settings, then measure again to confirm.

## Status

Analysis is tested against synthetic recordings (offsets −120…+410 ms, echoes,
noise, supply clicks). Firmware runs on an ESP32-D0WD DevKit with an INMP441.
First real measurement: a Sendspin Bluetooth speaker against a Music Assistant
player on an AV receiver, both parts with a scatter of about 0.2 ms.

Known issue: the breadboard recorder picks up short clicks (~0.4 ms, about
−37 dBFS) at irregular intervals, probably WiFi transmit current on the
supply. The folded analysis tolerates them; 100 nF + 10 µF at the INMP441 and
short wires should reduce them.
