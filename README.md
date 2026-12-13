# audio-sync

Measures the playback offset between Music Assistant players in a multiroom
sync group, so each player's sync delay can be corrected.

An ESP32-S3 with an INMP441 MEMS microphone records at the listening position.
A host tool plays a chirp train via Home Assistant on a reference and a target
player and computes the target's offset from the recording.

## How it works

1. The target joins the reference's sync group (`media_player.join`).
2. The recorder starts a 20 s recording (`GET /record`).
3. The reference plays a train of 14 chirps (50 ms log sweep 0.5–8 kHz, one
   per second). For the first half only the target is audible (the reference
   is muted), for the second half only the reference.
4. A matched filter finds each chirp's arrival. Since the chirps are exactly
   one period apart and the recording is one continuous clock, the arrival
   phase (time modulo period) of both parts differs by exactly the offset,
   independent of when playback actually started.
5. Mutes, volumes and the group are restored.

Result: `target - reference` in ms; positive means the target plays later.
Offsets are unambiguous within ±period/2 (default period 1 s → ±500 ms,
reliable to about ±400 ms). Sound travel time is included (~2.9 ms/m), which
is intended: measure at the listening position.

## Hardware

Parts (partsbin project "Audio-Sync-Einmessung"): ESP32-S3-DevKitC-1 N16R8,
INMP441 module, tactile button; optional LiPo + TP4056 charger.

| INMP441 | ESP32-S3 |
|---------|----------|
| VDD     | 3V3      |
| GND     | GND      |
| L/R     | GND (left slot) |
| SCK     | GPIO4    |
| WS      | GPIO5    |
| SD      | GPIO6    |

Schematic: `hardware/audio-sync.kicad_sch` (KiCad 7 format, opens in 7, 8 and 9; project symbols in
`hardware/audio-sync.kicad_sym`), PDF export in `hardware/audio-sync.pdf`.
Breadboard layout: `hardware/breadboard.svg` (open in a browser). The SKQG button
from the parts bin is SMD; on a breadboard use a 6x6 mm THT tactile switch.

Button: GPIO7 to GND (internal pull-up). Pins are configurable in
`idf.py menuconfig` → *Audio Sync Recorder*.

Power: USB-C (e.g. a power bank). A LiPo through the TP4056 into the board's
5V pin works only while the cell is above ~3.6 V because of the board's LDO.

## Firmware

ESP-IDF v5.4.

```sh
cd firmware
cp sdkconfig.local.example sdkconfig.local   # WiFi credentials, git-ignored
. ~/esp/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build flash monitor                    # use the UART (CH343) port
```

The serial log prints the IP. DHCP hostname: `audio-sync`.

HTTP API:

| Endpoint | |
|----------|---|
| `GET /status` | JSON: hostname, sample rate, limits |
| `GET /record?ms=N` | records N ms (≤ 20000), returns WAV, 48 kHz, 32 bit, mono |
| `GET /last.wav` | last button-triggered recording (15 s) |

The button is for manual runs: press it, start playback yourself (e.g. in the
MA app), fetch `/last.wav` and run `audio-sync analyze` on it. The analysis
expects the target-only part first.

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
`--serve-host` if MA cannot reach it there. Players that cannot mute are
silenced via `volume_set 0`.

Other commands: `audio-sync analyze run.wav`, `audio-sync chirp test.wav`.

Apply the result as the target's sync delay correction in the Music Assistant
player settings, then measure again to confirm.

## Status

Analysis is tested against synthetic recordings (offsets −120…+410 ms, echoes,
noise). Firmware builds; not yet tested on hardware. The Home Assistant / Music
Assistant flow is not yet tested against real players.
