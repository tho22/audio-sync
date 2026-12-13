"""Test signal generation and offset estimation.

Measurement principle: reference and target player play the same chirp train
(one chirp every `period` seconds) as a Music Assistant sync group. During the
first part only the target is audible, during the second part only the
reference. Within one continuous recording the arrival phase (time modulo
period) of each part therefore differs by exactly the target's offset,
independent of when playback started.
"""

from __future__ import annotations

import io
import wave
from dataclasses import dataclass

import numpy as np

SAMPLE_RATE = 48000


def make_chirp(fs: int = SAMPLE_RATE, duration: float = 0.05,
               f0: float = 500.0, f1: float = 8000.0) -> np.ndarray:
    """Logarithmic sine sweep with a Hann window, peak amplitude 1."""
    t = np.arange(int(fs * duration)) / fs
    k = np.log(f1 / f0)
    phase = 2 * np.pi * f0 * duration / k * (np.exp(t / duration * k) - 1)
    return np.sin(phase) * np.hanning(len(t))


def make_test_signal(fs: int = SAMPLE_RATE, period: float = 1.0, count: int = 14,
                     lead: float = 0.5, level: float = 0.5) -> np.ndarray:
    """Chirp train: `lead` seconds of silence, then `count` chirps `period` apart."""
    chirp = make_chirp(fs) * level
    step = int(round(period * fs))
    start = int(round(lead * fs))
    out = np.zeros(start + count * step)
    for i in range(count):
        out[start + i * step:start + i * step + len(chirp)] = chirp
    return out


def to_wav_bytes(signal: np.ndarray, fs: int = SAMPLE_RATE) -> bytes:
    """16-bit stereo WAV (both channels identical) for playback."""
    pcm = np.clip(signal * 32767, -32768, 32767).astype("<i2")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(fs)
        w.writeframes(np.repeat(pcm, 2).tobytes())
    return buf.getvalue()


def read_wav(data: bytes | str) -> tuple[np.ndarray, int]:
    """Reads a PCM WAV (bytes or path) into float samples of the first channel."""
    src = io.BytesIO(data) if isinstance(data, (bytes, bytearray)) else data
    with wave.open(src, "rb") as w:
        fs, ch, width = w.getframerate(), w.getnchannels(), w.getsampwidth()
        raw = w.readframes(w.getnframes())
    if width == 4:
        x = np.frombuffer(raw, "<i4").astype(np.float64) / 2**31
    elif width == 2:
        x = np.frombuffer(raw, "<i2").astype(np.float64) / 2**15
    else:
        raise ValueError(f"unsupported sample width {width}")
    return x[::ch], fs


def matched_envelope(recording: np.ndarray, template: np.ndarray) -> np.ndarray:
    """Envelope of the cross-correlation; index i = template starting at sample i."""
    n = 1 << int(np.ceil(np.log2(len(recording) + len(template))))
    corr = np.fft.irfft(np.fft.rfft(recording, n) * np.conj(np.fft.rfft(template, n)), n)
    # Analytic signal via FFT (Hilbert transform) for a phase-independent envelope
    spec = np.fft.fft(corr)
    h = np.zeros(n)
    h[0] = 1
    h[1:n // 2] = 2
    h[n // 2] = 1
    return np.abs(np.fft.ifft(spec * h))[:len(recording)]


def detect_arrivals(recording: np.ndarray, fs: int, period: float,
                    threshold: float = 0.25, onset_window: float = 0.03) -> np.ndarray:
    """Arrival times (s) of the chirps: at most one per `0.3 * period`.

    Each arrival is the onset (first crossing of half the peak height) of the
    strongest correlation peak, which favours direct sound over reflections.
    """
    env = matched_envelope(recording - np.mean(recording), make_chirp(fs))
    thr = threshold * env.max()
    cand = np.flatnonzero((env[1:-1] > env[:-2]) & (env[1:-1] >= env[2:]) & (env[1:-1] > thr)) + 1
    min_dist = int(0.3 * period * fs)
    accepted: list[int] = []
    for i in cand[np.argsort(env[cand])[::-1]]:
        if all(abs(i - j) >= min_dist for j in accepted):
            accepted.append(i)
    w = int(onset_window * fs)
    onsets = []
    for p in sorted(accepted):
        seg = env[max(0, p - w):p + 1]
        below = np.flatnonzero(seg < 0.5 * env[p])
        start = max(0, p - w)
        onsets.append((start + below[-1] + 1) if len(below) else start)
    return np.asarray(onsets, dtype=np.float64) / fs


MIN_SNR = 8.0


@dataclass
class OffsetResult:
    offset_ms: float          # target minus reference; > 0: target plays later
    target_spread_ms: float   # median absolute deviation within each part
    reference_spread_ms: float
    target_count: int
    reference_count: int
    arrivals: np.ndarray
    target_snr: float | None = None     # folded peak over noise (split analysis only)
    reference_snr: float | None = None

    def warnings(self) -> list[str]:
        out = []
        for name, snr in (("target", self.target_snr), ("reference", self.reference_snr)):
            if snr is not None and snr < MIN_SNR:
                out.append(f"{name} barely audible (SNR {snr:.1f} < {MIN_SNR:g}): "
                           "raise its volume or move the microphone closer")
        if min(self.target_count, self.reference_count) < 3:
            out.append("fewer than 3 chirps in one part: did the mute switch happen during playback?")
        if max(self.target_spread_ms, self.reference_spread_ms) > 1.0:
            out.append("arrival times scatter by more than 1 ms: noisy room, too quiet, or a mute did not take effect")
        return out


def _wrap(x: np.ndarray | float, period: float):
    return (np.asarray(x) + period / 2) % period - period / 2


def _circular_median(phases: np.ndarray, period: float) -> float:
    """Median phase, robust to the wrap at the period boundary."""
    anchor = phases[0]
    rel = _wrap(phases - anchor, period)
    return float((anchor + np.median(rel)) % period)


def estimate_offset(arrivals: np.ndarray, period: float) -> OffsetResult:
    """Splits the arrivals into target part (first) and reference part (second)
    at the point that minimises the phase scatter and returns their offset."""
    if len(arrivals) < 4:
        raise ValueError(f"only {len(arrivals)} chirps detected, need at least 4")
    phases = arrivals % period

    def cost(part: np.ndarray) -> float:
        med = _circular_median(part, period)
        return float(np.sum(np.abs(_wrap(part - med, period))))

    best = min(range(2, len(phases) - 1), key=lambda s: cost(phases[:s]) + cost(phases[s:]))
    tgt, ref = phases[:best], phases[best:]
    tgt_med, ref_med = _circular_median(tgt, period), _circular_median(ref, period)

    def spread(part: np.ndarray, med: float) -> float:
        return float(np.median(np.abs(_wrap(part - med, period)))) * 1000

    return OffsetResult(
        offset_ms=float(_wrap(tgt_med - ref_med, period)) * 1000,
        target_spread_ms=spread(tgt, tgt_med),
        reference_spread_ms=spread(ref, ref_med),
        target_count=len(tgt),
        reference_count=len(ref),
        arrivals=arrivals,
    )


@dataclass
class PartResult:
    phase: float            # onset phase (s, modulo period) of the folded chirp response
    snr: float              # folded peak height over robust noise level
    arrivals: np.ndarray    # onset times (s) of the individual chirps that were found
    spread_ms: float        # median absolute deviation of the individual onset phases


def _moving_median_circular(x: np.ndarray, width: int) -> np.ndarray:
    from numpy.lib.stride_tricks import sliding_window_view
    padded = np.concatenate([x[-(width // 2):], x, x[:width - width // 2 - 1]])
    return np.median(sliding_window_view(padded, width), axis=1)


def _onset(env: np.ndarray, peak: int, window: int, circular: bool) -> int:
    """First crossing of half the peak height within `window` samples before `peak`."""
    idx = np.arange(peak - window, peak + 1)
    if circular:
        idx %= len(env)
    else:
        idx = idx[idx >= 0]
    below = np.flatnonzero(env[idx] < 0.5 * env[peak])
    return int(idx[below[-1] + 1] if len(below) else idx[0])


def analyze_part(env: np.ndarray, fs: int, period: float, t0: float, t1: float,
                 onset_window: float = 0.03) -> PartResult:
    """Folds the matched-filter envelope of [t0, t1) modulo `period` and averages it.

    Averaging over all periods adds the chirps coherently, while interference
    such as the recorder's supply clicks lands at random phases. Clicks also
    correlate into broad humps, which a 10 ms moving median removes, whereas a
    chirp compresses to a sharp peak.
    """
    n = int(round(period * fs))
    # Start on a whole period so that the folded phase is relative to the recording start
    t0 = np.ceil(t0 / period - 1e-9) * period
    seg = env[int(round(t0 * fs)):int(t1 * fs)]
    k = len(seg) // n
    if k < 2:
        raise ValueError(f"part {t0:.1f}-{t1:.1f} s is shorter than two periods")
    rows = seg[:k * n].reshape(k, n)
    folded = rows.mean(axis=0)
    hp = folded - _moving_median_circular(folded, int(0.01 * fs))
    peak = int(np.argmax(hp))
    noise = float(np.median(np.abs(hp)) * 1.4826) or 1e-12
    w = int(onset_window * fs)
    phase = _onset(np.maximum(hp, 0), peak, w, circular=True) / fs

    # Individual chirps near the folded peak, for the scatter estimate
    search = int(0.005 * fs)
    arrivals = []
    for r in range(k):
        idx = (np.arange(peak - search, peak + search + 1)) % n
        i = idx[np.argmax(rows[r, idx])]
        if rows[r, i] > 3 * np.median(rows[r]):
            row_env = rows[r]
            arrivals.append(t0 + (r * n + _onset(row_env, int(i), w, circular=True)) / fs)
    arrivals = np.asarray(arrivals)
    spread = (float(np.median(np.abs(_wrap(arrivals % period - phase, period)))) * 1000
              if len(arrivals) else float("nan"))
    return PartResult(phase=phase, snr=float(hp[peak] / noise), arrivals=arrivals, spread_ms=spread)


def estimate_offset_split(recording: np.ndarray, fs: int, period: float, split: float,
                          guard: float = 1.0, settle: float = 0.0) -> OffsetResult:
    """Offset when the time of the switch from target to reference is known.

    `split` is the switch time in seconds from the start of the recording;
    `guard` seconds on each side are ignored because the switch takes effect
    with an unknown latency. The first `settle` seconds are ignored as well:
    some players (e.g. a Sendspin Bluetooth bridge) shift their timing once
    shortly after playback starts.
    """
    env = matched_envelope(recording - np.mean(recording), make_chirp(fs))
    end = len(recording) / fs
    tgt = analyze_part(env, fs, period, settle, split - guard)
    ref = analyze_part(env, fs, period, split + guard, end)
    return OffsetResult(
        offset_ms=float(_wrap(tgt.phase - ref.phase, period)) * 1000,
        target_spread_ms=tgt.spread_ms,
        reference_spread_ms=ref.spread_ms,
        target_count=len(tgt.arrivals),
        reference_count=len(ref.arrivals),
        arrivals=np.concatenate([tgt.arrivals, ref.arrivals]),
        target_snr=tgt.snr,
        reference_snr=ref.snr,
    )
