#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define RECORDER_SAMPLE_RATE 48000
#define RECORDER_BYTES_PER_SAMPLE 2
#define RECORDER_WAV_HEADER_LEN 44

/** Receives the recording piece by piece; a non-ESP_OK result aborts it. */
typedef esp_err_t (*recorder_sink_t)(void *ctx, const uint8_t *data, size_t len);

/** Sets up the I2S RX channel for the INMP441 (mono, 32-bit frames). */
esp_err_t recorder_init(void);

/**
 * Records `ms` milliseconds and streams them as a WAV (44-byte header, then
 * 16-bit signed mono PCM at RECORDER_SAMPLE_RATE) to `sink` while recording.
 * No large buffer is needed, so this works without PSRAM.
 *
 * Any lost sample (I2S DMA overrun or ring buffer overrun because the network
 * is too slow) aborts the recording: a gap would corrupt the timing.
 *
 * Returns ESP_ERR_INVALID_STATE (before anything was sent) if another
 * recording is running.
 */
esp_err_t recorder_stream_wav(uint32_t ms, recorder_sink_t sink, void *ctx);

/** Measures the microphone level over `ms` milliseconds (dBFS of the 24-bit mic signal). */
esp_err_t recorder_measure_level(uint32_t ms, float *peak_dbfs, float *rms_dbfs);

/** Level (dBFS of the mic signal) at which the 16-bit stream clips. */
float recorder_clip_dbfs(void);
