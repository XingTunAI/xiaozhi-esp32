#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_tdm.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "k01_pins.h"

#include "audio_io.h"
#ifdef K01_MANAGEMENT
#include "management.h"
#endif

static i2s_chan_handle_t init_capture(void) {
    gpio_config_t amp = {.pin_bit_mask = 1ULL << PIN_AMP_EN, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&amp));
    ESP_ERROR_CHECK(gpio_set_level(PIN_AMP_EN, 0));
    i2c_master_bus_config_t bc = {
        .i2c_port = K01_I2C_PORT,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bc, &bus));
    i2s_chan_handle_t rx;
    i2s_chan_config_t rc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    rc.dma_desc_num = 12;
    rc.dma_frame_num = 32;  // 2 ms
    ESP_ERROR_CHECK(i2s_new_channel(&rc, NULL, &rx));
    i2s_tdm_config_t tdm = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
            I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {.mclk = PIN_MCLK,
                     .bclk = PIN_MIC_BCLK,
                     .ws = PIN_MIC_LRCK,
                     .dout = I2S_GPIO_UNUSED,
                     .din = PIN_MIC_DATA},
    };
    tdm.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(rx, &tdm));
    ESP_ERROR_CHECK(gpio_pulldown_en(PIN_MIC_DATA));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));

    // Wait for the K01 ADC before enumerating the USB microphone.
    while (i2c_master_probe(bus, 0x40, 50) != ESP_OK)
        vTaskDelay(pdMS_TO_TICKS(500));
    audio_codec_i2c_cfg_t ic = {
        .port = K01_I2C_PORT, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = bus};
    const audio_codec_ctrl_if_t* ctrl = audio_codec_new_i2c_ctrl(&ic);
    es7210_codec_cfg_t cfg = {.ctrl_if = ctrl,
                              .master_mode = false,
                              .mic_selected = K01_MICS,
                              .mclk_src = ES7210_MCLK_FROM_PAD,
                              .mclk_div = 256};
    const audio_codec_if_t* adc = ctrl ? es7210_codec_new(&cfg) : NULL;
    ESP_ERROR_CHECK(adc ? ESP_OK : ESP_FAIL);
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 4,
        .channel_mask = 15,
        .sample_rate = 16000,
        .mclk_multiple = 256,
    };
    ESP_ERROR_CHECK(adc->set_fs(adc, &fs));
    ESP_ERROR_CHECK(adc->enable(adc, true));
    ESP_ERROR_CHECK(adc->set_mic_gain(adc, 30.0f));
    const uint8_t regs[] = {0x3d, 0x3e, 0x12, 0x43, 0x44, 0x45, 0x46};
    const uint8_t expected[] = {0x72, 0x10, 2, 0x1a, 0x1a, 0x1a, 0x1a};
    for (int i = 0; i < sizeof(regs); i++) {
        int value = 0;
        ESP_ERROR_CHECK(adc->get_reg(adc, regs[i], &value));
        ESP_ERROR_CHECK(value == expected[i] ? ESP_OK : ESP_FAIL);
    }
    playback_init(bus);
    return rx;
}

void app_main(void) {
#ifdef K01_MANAGEMENT
    management_init();
#endif
    i2s_chan_handle_t rx = init_capture();
    usb_start();
    vTaskPrioritySet(NULL, 8);
    int16_t block[32 * 4];
    while (1) {
        size_t got = 0;
        if (i2s_channel_read(rx, block, sizeof(block), &got, 100) == ESP_OK &&
            got == sizeof(block)) {
#ifdef K01_MANAGEMENT
            management_rx_ready();
#endif
            usb_push(block, 32);
        }
    }
}
