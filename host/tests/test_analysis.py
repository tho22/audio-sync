import numpy as np
import pytest

from audio_sync import analysis

FS = analysis.SAMPLE_RATE


def synth_recording(offset_ms: float, start_s: float = 2.3, period: float = 1.0, count: int = 14,
                    switch_after: int = 7, noise: float = 0.01, seed: int = 0) -> np.ndarray:
    """Simulated recording: target audible for the first chirps, reference afterwards.
    Each speaker has its own echo; the target lags the reference by offset_ms."""
    rng = np.random.default_rng(seed)
    x = rng.normal(0, noise, int((start_s + count * period + 2) * FS))
    chirp = analysis.make_chirp(FS) * 0.3
    for i in range(count):
        is_target = i < switch_after
        t = start_s + i * period + (offset_ms / 1000 if is_target else 0)
        gain = 0.8 if is_target else 1.0
        n = int(round(t * FS))
        x[n:n + len(chirp)] += gain * chirp
        e = n + int((0.012 if is_target else 0.007) * FS)  # one wall reflection
        x[e:e + len(chirp)] += 0.4 * gain * chirp
    return x


@pytest.mark.parametrize("offset_ms", [0.0, 3.2, 37.5, -120.0, 410.0])
def test_offset_is_recovered(offset_ms):
    x = synth_recording(offset_ms)
    res = analysis.estimate_offset(analysis.detect_arrivals(x, FS, 1.0), 1.0)
    assert res.offset_ms == pytest.approx(offset_ms, abs=0.2)
    assert res.target_count + res.reference_count == 14


@pytest.mark.parametrize("width", [2, 4])
def test_offset_survives_wav_roundtrip(width):
    import io
    import wave
    x = synth_recording(55.0)
    buf = io.BytesIO()
    dtype, scale = ("<i2", 2**15 - 1) if width == 2 else ("<i4", 2**31 - 1)
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(width)
        w.setframerate(FS)
        w.writeframes((np.clip(x, -1, 1) * scale).astype(dtype).tobytes())
    y, fs = analysis.read_wav(buf.getvalue())
    res = analysis.estimate_offset(analysis.detect_arrivals(y, fs, 1.0), 1.0)
    assert res.offset_ms == pytest.approx(55.0, abs=0.2)


def test_test_signal_layout():
    sig = analysis.make_test_signal(period=1.0, count=14, lead=0.5)
    arrivals = analysis.detect_arrivals(sig, FS, 1.0)
    assert len(arrivals) == 14
    assert np.allclose(np.diff(arrivals), 1.0, atol=1e-4)


def test_too_few_chirps():
    with pytest.raises(ValueError):
        analysis.estimate_offset(np.array([1.0, 2.0, 3.0]), 1.0)


def add_clicks(x: np.ndarray, rate_hz: float = 15.0, level: float = 0.02, seed: int = 1) -> np.ndarray:
    """Supply clicks like the real recorder's: a short step that decays within 0.4 ms."""
    rng = np.random.default_rng(seed)
    y = x.copy()
    shape = -level * np.linspace(1.0, 0.6, int(0.0004 * FS))
    for t in rng.uniform(0, len(x) / FS - 0.01, int(rate_hz * len(x) / FS)):
        n = int(t * FS)
        y[n:n + len(shape)] += shape
    return y


@pytest.mark.parametrize("offset_ms", [0.0, 3.2, -41.0, 410.0])
def test_split_analysis_recovers_offset(offset_ms):
    # Chirps 0..6 from the target, the switch lands between chirp 6 and 7
    x = synth_recording(offset_ms, start_s=2.3)
    res = analysis.estimate_offset_split(x, FS, 1.0, split=2.3 + 6.6)
    assert res.offset_ms == pytest.approx(offset_ms, abs=0.2)
    assert res.target_snr > analysis.MIN_SNR and res.reference_snr > analysis.MIN_SNR
    assert not res.warnings()


def test_split_analysis_survives_clicks_and_weak_chirps():
    # Chirps well below the clicks, as with a distant speaker
    x = add_clicks(synth_recording(12.5, noise=0.002) * 0.05)
    res = analysis.estimate_offset_split(x, FS, 1.0, split=2.3 + 6.6)
    assert res.offset_ms == pytest.approx(12.5, abs=0.3)


def test_split_analysis_flags_silent_part():
    x = synth_recording(0.0)
    x[int((2.3 + 7.5) * FS):] = np.random.default_rng(3).normal(0, 0.01, len(x) - int((2.3 + 7.5) * FS))
    res = analysis.estimate_offset_split(x, FS, 1.0, split=2.3 + 6.6)
    assert any("reference barely audible" in w for w in res.warnings())
