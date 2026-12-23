#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "audio_io.h"
#include "esp_mac.h"
#include "esp_private/usb_phy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"

// Prototype identifiers from Espressif's UAC example. Allocate a product VID/PID before shipping.
static const tusb_desc_device_t device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64,
    .idVendor = 0x303a,
    .idProduct = 0x8000,
    .bcdDevice = 0x0110,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};
enum {
    CONFIG_LEN =
        TUD_CONFIG_DESC_LEN + TUD_AUDIO_MIC_FOUR_CH_DESC_LEN + TUD_AUDIO_SPEAKER_MONO_FB_DESC_LEN
};
static const uint8_t config[] = {
    TUD_CONFIG_DESCRIPTOR(1, 4, 0, CONFIG_LEN, 0, 250),
    TUD_AUDIO_MIC_FOUR_CH_DESCRIPTOR(0, 4, 2, 16, 0x81, CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX),
    TUD_AUDIO_SPEAKER_MONO_FB_DESCRIPTOR(2, 5, 2, 16, 0x02, CFG_TUD_AUDIO_FUNC_2_EP_OUT_SZ_MAX,
                                         0x82, 4)};
_Static_assert(sizeof(config) == CONFIG_LEN, "UAC length");
static char serial[13];
static const char* const strings[] = {NULL,
                                      "XingTunAI",
                                      "XingTunAI Mic Array K01",
                                      serial,
                                      "XingTunAI 4-Mic Array",
                                      "XingTunAI K01 Speaker"};
uint8_t const* tud_descriptor_device_cb(void) { return (const uint8_t*)&device; }
uint8_t const* tud_descriptor_configuration_cb(uint8_t index) { return index ? NULL : config; }
uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t lang) {
    static uint16_t desc[32];
    if (index >= sizeof(strings) / sizeof(strings[0]))
        return NULL;
    size_t n = 1;
    if (!index)
        desc[1] = 0x409;
    else {
        n = strnlen(strings[index], 31);
        for (size_t i = 0; i < n; i++)
            desc[i + 1] = strings[index][i];
    }
    desc[0] = (TUSB_DESC_STRING << 8) | (2 * n + 2);
    return desc;
}

static atomic_bool active;
static atomic_int gains[4];
typedef struct {
    int16_t vol[5];
    uint8_t mute[5];
} controls_t;
static controls_t mic, speaker;
static int factor(const controls_t* ctl, unsigned ch) {
    int db256 = ctl->vol[0] + ctl->vol[ch];
    return ctl->mute[0] || ctl->mute[ch] ? 0 : lroundf(65536.f * powf(10.f, db256 / 5120.f));
}

static void refresh_gain(void) {
    for (int i = 0; i < 4; ++i)
        atomic_store(&gains[i], factor(&mic, i + 1));
    playback_gain(factor(&speaker, 1));
}

// TinyUSB uses entity numbers 1..4 independently in each AudioControl interface.
static controls_t* control_bank(const tusb_control_request_t* r) {
    const uint8_t itf = r->wIndex & 255, ch = r->wValue & 255;
    if (itf == 0 && ch <= 4)
        return &mic;
    if (itf == 2 && ch <= 1)
        return &speaker;
    return NULL;
}

bool tud_audio_get_req_entity_cb(uint8_t port, const tusb_control_request_t* r) {
    const unsigned entity = r->wIndex >> 8, sel = r->wValue >> 8, ch = r->wValue & 255;
    const bool cur = r->bRequest == AUDIO_CS_REQ_CUR;
    controls_t* ctl = control_bank(r);
    if (!ctl || (!cur && r->bRequest != AUDIO_CS_REQ_RANGE))
        return false;
#define RESP(v) tud_audio_buffer_and_schedule_control_xfer(port, r, &(v), sizeof(v))
    if (entity == 4 && ch == 0) {
        if (sel == AUDIO_CS_CTRL_SAM_FREQ) {
            uint32_t rate = ctl == &mic ? 16000 : PLAY_RATE;
            audio_control_range_4_n_t(1) range = {1, {{rate, rate, 0}}};
            return cur ? RESP(rate) : RESP(range);
        }
        uint8_t valid = 1;
        if (cur && sel == AUDIO_CS_CTRL_CLK_VALID)
            return RESP(valid);
    }
    if (ctl == &mic && entity == 1 && sel == AUDIO_TE_CTRL_CONNECTOR && cur && !ch) {
        audio_desc_channel_cluster_t cluster = {4, AUDIO_CHANNEL_CONFIG_NON_PREDEFINED, 0};
        return RESP(cluster);
    }
    if (entity == 2) {
        if (sel == AUDIO_FU_CTRL_MUTE && cur)
            return RESP(ctl->mute[ch]);
        if (sel == AUDIO_FU_CTRL_VOLUME) {
            audio_control_range_2_n_t(1) limits = {1, {{-60 * 256, 0, 256}}};
            return cur ? RESP(ctl->vol[ch]) : RESP(limits);
        }
    }
#undef RESP
    return false;
}

bool tud_audio_set_req_entity_cb(uint8_t port, const tusb_control_request_t* r, uint8_t* buf) {
    const unsigned entity = r->wIndex >> 8, sel = r->wValue >> 8, ch = r->wValue & 255;
    controls_t* ctl = control_bank(r);
    if (!ctl || r->bRequest != AUDIO_CS_REQ_CUR)
        return false;
    if (entity == 4 && sel == AUDIO_CS_CTRL_SAM_FREQ && !ch && r->wLength == 4)
        return tu_unaligned_read32(buf) == (ctl == &mic ? 16000 : PLAY_RATE);
    if (entity != 2)
        return false;
    if (sel == AUDIO_FU_CTRL_MUTE && r->wLength == 1)
        ctl->mute[ch] = !!buf[0];
    else if (sel == AUDIO_FU_CTRL_VOLUME && r->wLength == 2) {
        int16_t v = (int16_t)tu_unaligned_read16(buf);
        ctl->vol[ch] = v > 0 ? 0 : v < -60 * 256 ? -60 * 256 : v;
    } else
        return false;
    refresh_gain();
    return true;
}

bool tud_audio_set_itf_close_ep_cb(uint8_t port, const tusb_control_request_t* r) {
    if (r->wIndex == 1)
        atomic_store(&active, false);
    if (r->wIndex == 3)
        playback_stream(false);
    return true;
}

bool tud_audio_set_itf_cb(uint8_t port, const tusb_control_request_t* r) {
    if (r->wIndex == 3) {
        playback_stream(r->wValue == 1);
        return true;
    }
    if (r->wIndex != 1)
        return true;
    if (r->wValue == 1) {
        // Prime half the asynchronous FIFO before the first 1 ms IN transfers.
        static const uint8_t zeros[1024] = {0};
        tud_audio_clear_ep_in_ff();
        tud_audio_write(zeros, sizeof(zeros));
        atomic_store(&active, true);
    } else
        atomic_store(&active, false);
    return true;
}
void tud_umount_cb(void) {
    atomic_store(&active, false);
    playback_stream(false);
}

void usb_push(const int16_t* pcm, unsigned frames) {
    if (!atomic_load(&active) || !tud_ready() || frames != 32)
        return;
    static const unsigned slot[4] = {0, 2, 1, 3};
    int16_t out[32 * 4];
    for (int c = 0; c < 4; c++) {
        int q16 = atomic_load(&gains[c]);
        for (unsigned i = 0; i < frames; i++)
            out[4 * i + c] = ((int32_t)pcm[4 * i + slot[c]] * q16) / 65536;
    }
    tu_fifo_t* fifo = tud_audio_get_ep_in_ff();
    if (fifo && tu_fifo_remaining(fifo) >= sizeof(out))
        tud_audio_write(out, sizeof(out));
}

static void usb_task(void* arg) {
    while (true)
        tud_task();
}
void usb_start(void) {
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_efuse_mac_get_default(mac));
    for (int i = 0; i < 6; i++)
        snprintf(serial + 2 * i, 3, "%02X", mac[i]);
    refresh_gain();
    const usb_phy_config_t phy = {.controller = USB_PHY_CTRL_OTG,
                                  .target = USB_PHY_TARGET_INT,
                                  .otg_mode = USB_OTG_MODE_DEVICE,
                                  .otg_speed = USB_PHY_SPEED_FULL};
    static usb_phy_handle_t handle;
    ESP_ERROR_CHECK(usb_new_phy(&phy, &handle));
    ESP_ERROR_CHECK(tusb_init() ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(usb_task, "usb", 6144, NULL, 10, NULL, 0) == pdPASS
                        ? ESP_OK
                        : ESP_FAIL);
}
