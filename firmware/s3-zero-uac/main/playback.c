#include <stdatomic.h>
#include <string.h>
#include "audio_io.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev_defaults.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "k01_pins.h"
#include "tusb.h"
#ifdef K01_MANAGEMENT
#include "management.h"
#endif

enum { BLOCK = PLAY_RATE / 500, PREFILL = PLAY_FIFO_BYTES / 2 };
static atomic_bool playing;
#ifdef K01_MANAGEMENT
bool usb_playback_active(void) { return atomic_load(&playing); }
#endif
static atomic_int gain;
static atomic_uint generation;

void playback_gain(int q16) { atomic_store(&gain, q16); }

void playback_stream(bool enabled) {
    atomic_store(&playing, false);
    atomic_fetch_add(&generation, 1);
    if (enabled) {
        tud_audio_n_clear_ep_out_ff(PLAY_FUNC);
        atomic_store(&playing, true);
    }
}

void tud_audio_feedback_params_cb(uint8_t func_id, uint8_t alt, audio_feedback_params_t* params) {
    *params = (audio_feedback_params_t){.method = AUDIO_FEEDBACK_METHOD_FIFO_COUNT,
                                        .sample_freq = PLAY_RATE};
}

// I2S1 clocks pace the consumer. TinyUSB adjusts the host rate around half FIFO depth.
static void speaker_task(void* arg) {
    i2s_chan_handle_t tx = arg;
    int16_t mono[BLOCK], stereo[2 * BLOCK];
    unsigned seen = 0;
    bool primed = false, amp = false;
    int tail = 0;
    for (;;) {
        unsigned epoch = atomic_load(&generation);
        bool streaming = atomic_load(&playing) && tud_ready();
        if (!streaming || epoch != seen) {
            seen = epoch;
            primed = false;
            tail = 0;
        }
        memset(stereo, 0, sizeof(stereo));
        int q16 = atomic_load(&gain);
        if (streaming) {
            uint16_t queued = tud_audio_n_available(PLAY_FUNC);
            if (queued >= PREFILL)
                primed = true;
            if (primed) {
                if (queued < sizeof(mono) ||
                    tud_audio_n_read(PLAY_FUNC, mono, sizeof(mono)) != sizeof(mono)) {
                    primed = false;
                } else if (epoch == atomic_load(&generation)) {
                    for (unsigned i = 0; i < BLOCK; ++i) {
                        int16_t value = ((int32_t)mono[i] * q16) / 65536;
                        stereo[2 * i] = stereo[2 * i + 1] = value;
                        if (value)
                            tail = 100;  // hold through short silences, including DMA drain
                    }
                }
            }
        }
        bool enable = streaming && q16 && tail > 0 && epoch == atomic_load(&generation);
        if (tail > 0)
            --tail;
        if (enable != amp) {
            gpio_set_level(PIN_AMP_EN, enable);
            amp = enable;
        }
        size_t sent = 0;
        if (i2s_channel_write(tx, stereo, sizeof(stereo), &sent, 50) != ESP_OK ||
            sent != sizeof(stereo)) {
            gpio_set_level(PIN_AMP_EN, 0);
            amp = primed = false;
            tail = 0;
            vTaskDelay(pdMS_TO_TICKS(5));
#ifdef K01_MANAGEMENT
        } else {
            management_tx_ready();
#endif
        }
    }
}

void playback_init(i2c_master_bus_handle_t bus) {
    i2s_chan_handle_t tx;
    i2s_chan_config_t cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    cfg.dma_desc_num = 6;
    cfg.dma_frame_num = BLOCK;
    cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&cfg, &tx, NULL));
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(PLAY_RATE),
        .slot_cfg =
            I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED,
                     .bclk = PIN_PLAY_BCLK,
                     .ws = PIN_PLAY_LRCK,
                     .dout = PIN_PLAY_DATA,
                     .din = I2S_GPIO_UNUSED},
    };
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_128;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));

    // GPIO4 is owned by I2S0: 16 kHz * 256 = 32 kHz * 128.
    _Static_assert(PLAY_RATE * 128 == 16000 * 256, "Shared MCLK mismatch");
    audio_codec_i2c_cfg_t ctrl = {
        .port = K01_I2C_PORT, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bus};
    es8311_codec_cfg_t codec = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&ctrl),
        .gpio_if = audio_codec_new_gpio(),
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,
        .master_mode = false,
        .use_mclk = true,
        .mclk_div = 128,
        .hw_gain = {.pa_voltage = 5.0f, .codec_dac_voltage = 3.3f},
    };
    const audio_codec_if_t* dac = codec.ctrl_if ? es8311_codec_new(&codec) : NULL;
    ESP_ERROR_CHECK(dac ? ESP_OK : ESP_FAIL);
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 3,
        .sample_rate = PLAY_RATE,
        .mclk_multiple = 128,
    };
    ESP_ERROR_CHECK(dac->set_fs(dac, &fs));
    ESP_ERROR_CHECK(dac->enable(dac, true));
    ESP_ERROR_CHECK(dac->set_vol(dac, -15.0f));
    int vol = 0, mute = 0;
    ESP_ERROR_CHECK(dac->get_reg(dac, 0x32, &vol));
    ESP_ERROR_CHECK(dac->get_reg(dac, 0x31, &mute));
    ESP_ERROR_CHECK((vol > 0 && vol < 191 && !(mute & 0x60)) ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(speaker_task, "play", 4096, tx, 8, NULL, 1) == pdPASS
                        ? ESP_OK
                        : ESP_FAIL);
}
