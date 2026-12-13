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
