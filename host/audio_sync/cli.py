"""audio-sync: measure the playback offset between two Music Assistant players.

Subcommands:
  measure   full run: record on the ESP32, play the chirp train via HA, analyse
  level     show the microphone level (wiring / slot check)
  analyze   analyse a saved recording
  chirp     write the test signal to a WAV file
"""

from __future__ import annotations

import argparse
import http.server
import json
import os
import socket
import sys
import threading
import time
import urllib.parse
import urllib.request

from . import analysis
from .ha import HomeAssistant, Silencer


def _print_result(res: analysis.OffsetResult) -> None:
    print(f"chirps: target part {res.target_count}, reference part {res.reference_count}")
    if res.target_snr is not None:
        print(f"SNR: target {res.target_snr:.1f}, reference {res.reference_snr:.1f}")
    print(f"scatter: target {res.target_spread_ms:.2f} ms, reference {res.reference_spread_ms:.2f} ms")
    direction = "later" if res.offset_ms > 0 else "earlier"
    print(f"offset: target plays {abs(res.offset_ms):.1f} ms {direction} than the reference "
          f"(target - reference = {res.offset_ms:+.1f} ms)")
    for w in res.warnings():
        print(f"WARNING: {w}", file=sys.stderr)


def cmd_chirp(args) -> int:
    sig = analysis.make_test_signal(period=args.period, count=args.count)
    with open(args.output, "wb") as f:
        f.write(analysis.to_wav_bytes(sig))
    print(f"wrote {args.output} ({len(sig) / analysis.SAMPLE_RATE:.1f} s)")
    return 0


def cmd_analyze(args) -> int:
    x, fs = analysis.read_wav(args.recording)
    if args.split is not None:
        res = analysis.estimate_offset_split(x, fs, args.period, args.split, settle=args.settle)
        arrivals = res.arrivals
    else:
        arrivals = analysis.detect_arrivals(x, fs, args.period)
        res = analysis.estimate_offset(arrivals, args.period)
    if args.verbose:
        print("arrivals (s):", " ".join(f"{t:.4f}" for t in arrivals))
    _print_result(res)
    return 0


def _serve_bytes(data: bytes, port: int) -> http.server.ThreadingHTTPServer:
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "audio/wav")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, fmt, *a):
            print(f"[http] {self.client_address[0]} {fmt % a}")

    srv = http.server.ThreadingHTTPServer(("0.0.0.0", port), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def _local_ip_towards(url: str) -> str:
    host = urllib.parse.urlparse(url).hostname
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((host, 80))
        return s.getsockname()[0]


def _wait_for_state(ha: HomeAssistant, entity_id: str, state: str, timeout: float) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if ha.state(entity_id).get("state") == state:
            return True
        time.sleep(0.2)
    return False


def cmd_measure(args) -> int:
    ha_url = args.ha_url or os.environ.get("HA_URL")
    token = os.environ.get("HA_TOKEN")
    if not ha_url or not token:
        print("set HA_URL (or --ha-url) and HA_TOKEN (long-lived access token)", file=sys.stderr)
        return 2
    ha = HomeAssistant(ha_url, token)
    ref, tgt = args.reference, args.target

    signal = analysis.make_test_signal(period=args.period, count=args.count)
    train_s = len(signal) / analysis.SAMPLE_RATE
    if args.settle >= train_s - 4 * args.period:
        print(f"--settle {args.settle} s leaves too little of the {train_s:.1f} s train: "
              "raise --count", file=sys.stderr)
        return 2
    # Recording covers the train plus start latency; MA may start a few seconds late
    record_ms = args.record_ms or int((train_s + 5.0) * 1000)
    serve_host = args.serve_host or _local_ip_towards(ha_url)
    srv = _serve_bytes(analysis.to_wav_bytes(signal), args.serve_port)
    chirp_url = f"http://{serve_host}:{args.serve_port}/chirp-{int(time.time())}.wav"
    print(f"serving test signal at {chirp_url}")

    members = ha.state(ref).get("attributes", {}).get("group_members") or []
    joined = False
    if tgt not in members and not args.no_join:
        print(f"joining {tgt} to {ref}")
        ha.call("media_player", "join", entity_id=ref, group_members=[tgt])
        joined = True
        time.sleep(1.0)

    ref_sil = Silencer(ha, ref, prefer_mute=args.mute)
    tgt_sil = Silencer(ha, tgt, prefer_mute=args.mute)
    result: dict = {}

    def record():
        try:
            url = f"{args.device.rstrip('/')}/record?ms={record_ms}"
            with urllib.request.urlopen(url, timeout=record_ms / 1000 + 30) as resp:
                result["wav"] = resp.read()
        except Exception as exc:  # reported after the run
            result["error"] = exc

    try:
        # Part 1: only the target is audible
        ref_sil.set(True)
        tgt_sil.set(False)
        rec = threading.Thread(target=record)
        t_rec = time.monotonic()
        rec.start()
        time.sleep(0.3)
        print(f"playing on {ref} (+ {tgt})")
        ha.call("media_player", "play_media", entity_id=ref,
                media_content_id=chirp_url, media_content_type="music")
        if not _wait_for_state(ha, ref, "playing", 15):
            print(f"WARNING: {ref} did not report 'playing' within 15 s", file=sys.stderr)
        # Switch halfway through the part of the train left after settling
        time.sleep(args.settle + (train_s - args.settle) / 2)
        # Part 2: only the reference is audible (silence target first: a gap is harmless)
        print("switching to the reference")
        t_a = time.monotonic()
        tgt_sil.set(True)
        ref_sil.set(False)
        split = (t_a + time.monotonic()) / 2 - t_rec
        rec.join()
    finally:
        try:
            ha.call("media_player", "media_stop", entity_id=ref)
        finally:
            ref_sil.restore()
            tgt_sil.restore()
            if joined:
                ha.call("media_player", "unjoin", entity_id=tgt)
            srv.shutdown()

    if "error" in result:
        print(f"recording failed: {result['error']}", file=sys.stderr)
        return 1
    if args.save:
        with open(args.save, "wb") as f:
            f.write(result["wav"])
        print(f"saved recording to {args.save} "
              f"(re-analyse with: analyze --split {split:.2f} --settle {args.settle:g})")
    x, fs = analysis.read_wav(result["wav"])
    expected = int(fs * record_ms / 1000)
    if len(x) != expected:
        print(f"recording incomplete: {len(x)} of {expected} samples", file=sys.stderr)
        return 1
    print(f"switch at {split:.2f} s into the recording")
    _print_result(analysis.estimate_offset_split(x, fs, args.period, split, settle=args.settle))
    return 0


def cmd_level(args) -> int:
    url = f"{args.device.rstrip('/')}/level?ms={args.ms}"
    with urllib.request.urlopen(url, timeout=args.ms / 1000 + 10) as resp:
        lv = json.load(resp)
    print(f"peak {lv['peak_dbfs']:.1f} dBFS, rms {lv['rms_dbfs']:.1f} dBFS "
          f"(stream clips at {lv['clip_dbfs']:.1f} dBFS)")
    if lv["peak_dbfs"] < -120:
        print("WARNING: no signal: check SD wiring and the L/R slot setting", file=sys.stderr)
    elif lv["peak_dbfs"] >= lv["clip_dbfs"]:
        print("WARNING: the stream would clip: lower the volume", file=sys.stderr)
    return 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="audio-sync", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--period", type=float, default=1.0,
                   help="chirp spacing in s; offsets are unambiguous within +-period/2 (default 1.0)")
    sub = p.add_subparsers(dest="cmd", required=True)

    m = sub.add_parser("measure", help="record, play via Home Assistant, analyse")
    m.add_argument("--device", required=True, help="recorder base URL, e.g. http://audio-sync")
    m.add_argument("--reference", required=True, help="media_player entity of the reference player")
    m.add_argument("--target", required=True, help="media_player entity of the player to calibrate")
    m.add_argument("--ha-url", help="Home Assistant URL (default: $HA_URL)")
    m.add_argument("--serve-host", help="address Music Assistant uses to fetch the test signal "
                                        "(default: this host's IP towards HA)")
    m.add_argument("--serve-port", type=int, default=8765)
    m.add_argument("--count", type=int, default=30, help="number of chirps (default 30)")
    m.add_argument("--settle", type=float, default=10.0,
                   help="seconds after the recording starts that are not analysed, so that "
                        "players settle their timing first (default 10)")
    m.add_argument("--record-ms", type=int,
                   help="recording length (default: chirp train + 5 s)")
    m.add_argument("--no-join", action="store_true", help="players are already grouped")
    m.add_argument("--save", help="also save the recording to this WAV file")
    m.add_argument("--mute", action="store_true",
                   help="silence players by muting instead of volume 0 (Music Assistant "
                        "restarts the stream on mute changes, which spoils the measurement)")
    m.set_defaults(func=cmd_measure)

    lv = sub.add_parser("level", help="show the microphone level")
    lv.add_argument("--device", required=True, help="recorder base URL")
    lv.add_argument("--ms", type=int, default=1000)
    lv.set_defaults(func=cmd_level)

    a = sub.add_parser("analyze", help="analyse a saved recording (target part first)")
    a.add_argument("recording")
    a.add_argument("--split", type=float,
                   help="switch time in s from the start of the recording (as printed by "
                        "measure); without it the switch is guessed from the arrivals")
    a.add_argument("--settle", type=float, default=0.0,
                   help="with --split: ignore the first seconds of the recording")
    a.add_argument("-v", "--verbose", action="store_true")
    a.set_defaults(func=cmd_analyze)

    c = sub.add_parser("chirp", help="write the test signal to a WAV file")
    c.add_argument("output")
    c.add_argument("--count", type=int, default=14)
    c.set_defaults(func=cmd_chirp)

    args = p.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
