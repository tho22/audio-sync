#include "recorder.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "recorder";

/* The INMP441 needs ~2^18 SCK cycles (~85 ms at 3.07 MHz) before its output is valid. */
#define STARTUP_DISCARD_MS 150
#define READ_CHUNK_BYTES 4096

static i2s_chan_handle_t s_rx;
static SemaphoreHandle_t s_lock;

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (v >> (8 * i)) & 0xff;
    }
}

static void write_wav_header(uint8_t *h, uint32_t data_len)
{
    memcpy(h, "RIFF", 4);
    put_u32(h + 4, 36 + data_len);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_u32(h + 16, 16);                                   /* fmt chunk size */
    put_u16(h + 20, 1);                                    /* PCM */
    put_u16(h + 22, 1);                                    /* mono */
    put_u32(h + 24, RECORDER_SAMPLE_RATE);
    put_u32(h + 28, RECORDER_SAMPLE_RATE * RECORDER_BYTES_PER_SAMPLE);
    put_u16(h + 32, RECORDER_BYTES_PER_SAMPLE);            /* block align */
    put_u16(h + 34, RECORDER_BYTES_PER_SAMPLE * 8);        /* bits per sample */
    memcpy(h + 36, "data", 4);
    put_u32(h + 40, data_len);
}

esp_err_t recorder_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex");

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 480;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx), TAG, "i2s_new_channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RECORDER_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_AUDIO_SYNC_I2S_SCK_GPIO,
            .ws = CONFIG_AUDIO_SYNC_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = CONFIG_AUDIO_SYNC_I2S_SD_GPIO,
        },
    };
    /* L/R of the INMP441 is tied to GND: it drives the left slot */
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std_cfg), TAG, "i2s init");

    ESP_LOGI(TAG, "I2S ready: SCK=%d WS=%d SD=%d, %d Hz",
             CONFIG_AUDIO_SYNC_I2S_SCK_GPIO, CONFIG_AUDIO_SYNC_I2S_WS_GPIO,
             CONFIG_AUDIO_SYNC_I2S_SD_GPIO, RECORDER_SAMPLE_RATE);
    return ESP_OK;
}

static esp_err_t read_exact(uint8_t *dst, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off < READ_CHUNK_BYTES ? len - off : READ_CHUNK_BYTES;
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_rx, dst + off, chunk, &got, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            return err;
        }
        off += got;
    }
    return ESP_OK;
}

esp_err_t recorder_record_wav(uint32_t ms, uint8_t **wav, size_t *wav_len)
{
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    const size_t samples = (size_t)RECORDER_SAMPLE_RATE * ms / 1000;
    const size_t data_len = samples * RECORDER_BYTES_PER_SAMPLE;
    uint8_t *buf = heap_caps_malloc(RECORDER_WAV_HEADER_LEN + data_len, MALLOC_CAP_SPIRAM);
    if (!buf) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "cannot allocate %u bytes", (unsigned)(RECORDER_WAV_HEADER_LEN + data_len));
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = i2s_channel_enable(s_rx);
    if (err == ESP_OK) {
        /* Discard the mic start-up phase; the sample buffer doubles as scratch space */
        size_t discard = (size_t)RECORDER_SAMPLE_RATE * STARTUP_DISCARD_MS / 1000 * RECORDER_BYTES_PER_SAMPLE;
        if (discard > data_len) {
            discard = data_len;
        }
        err = read_exact(buf + RECORDER_WAV_HEADER_LEN, discard);
        if (err == ESP_OK) {
            err = read_exact(buf + RECORDER_WAV_HEADER_LEN, data_len);
        }
        i2s_channel_disable(s_rx);
    }
    xSemaphoreGive(s_lock);

    if (err != ESP_OK) {
        free(buf);
        ESP_LOGE(TAG, "recording failed: %s", esp_err_to_name(err));
        return err;
    }

    write_wav_header(buf, data_len);
    *wav = buf;
    *wav_len = RECORDER_WAV_HEADER_LEN + data_len;
    ESP_LOGI(TAG, "recorded %u ms (%u bytes)", (unsigned)ms, (unsigned)*wav_len);
    return ESP_OK;
}
