#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define RECORDER_SAMPLE_RATE 48000
#define RECORDER_BYTES_PER_SAMPLE 4
#define RECORDER_WAV_HEADER_LEN 44

/** Sets up the I2S RX channel for the INMP441 (mono, left slot, 32-bit frames). */
esp_err_t recorder_init(void);

/**
 * Records `ms` milliseconds into a newly allocated WAV image in PSRAM
 * (44-byte header + 32-bit signed mono PCM at RECORDER_SAMPLE_RATE).
 * The caller releases it with free().
 *
 * Returns ESP_ERR_INVALID_STATE if another recording is running,
 * ESP_ERR_NO_MEM if the buffer cannot be allocated.
 */
esp_err_t recorder_record_wav(uint32_t ms, uint8_t **wav, size_t *wav_len);
