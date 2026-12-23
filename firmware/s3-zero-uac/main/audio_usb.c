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
#ifdef K01_MANAGEMENT
#include "management.h"
#ifdef K01_USB_UPDATE
#include "usb_update.h"
#endif
#ifdef K01_TUNE
#include "tuning.h"
#ifdef K01_MEETING
#include "meeting.h"
static portMUX_TYPE gain_mux = portMUX_INITIALIZER_UNLOCKED;
static bool meeting;
static k01_mix_t mix;
static atomic_uint capture_epoch;
#endif
static k01_tuning_t tuning;
static void refresh_gain(void);
_Static_assert(K01_TUNE_SIZE == K01_STATUS_SIZE, "HID feature report length");
#endif
static const uint8_t report[] = {HID_USAGE_PAGE_N(0xff31, 2),
                                 HID_USAGE(1),
                                 HID_COLLECTION(HID_COLLECTION_APPLICATION),
                                 HID_REPORT_ID(K01_REPORT_ID) HID_LOGICAL_MIN(0),
                                 HID_LOGICAL_MAX_N(255, 2),
                                 HID_REPORT_SIZE(8),
                                 HID_REPORT_COUNT(K01_STATUS_SIZE),
                                 HID_USAGE(2),
                                 HID_FEATURE(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
#ifdef K01_TUNE
                                 HID_REPORT_ID(K01_TUNE_ID) HID_USAGE(3),
                                 HID_FEATURE(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
#ifdef K01_USB_UPDATE
                                 HID_REPORT_ID(K01_UPDATE_ID) HID_USAGE(4),
                                 HID_FEATURE(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
#endif
#endif
                                 HID_COLLECTION_END};
const uint8_t* tud_hid_descriptor_report_cb(uint8_t instance) { return instance ? NULL : report; }
#ifdef K01_USB_UPDATE
#define USB_VERSION K01_BCD
#elif defined(K01_TUNE)
#define USB_VERSION 0x0112
#else
#define USB_VERSION 0x0111
#endif
#define MGMT_LEN TUD_HID_DESC_LEN
#ifdef K01_DUPLEX
#define INTERFACES 4
#else
#define INTERFACES 5
#endif
#else
#define USB_VERSION 0x0110
#define MGMT_LEN 0
#define INTERFACES 4
#endif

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
    .bcdDevice = USB_VERSION,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};
#ifdef K01_DUPLEX
enum {
    CONFIG_LEN = TUD_CONFIG_DESC_LEN + CFG_TUD_AUDIO_FUNC_1_DESC_LEN + MGMT_LEN,
    ENTITIES_LEN = 2 * (TUD_AUDIO_DESC_CLK_SRC_LEN + TUD_AUDIO_DESC_INPUT_TERM_LEN +
                        TUD_AUDIO_DESC_OUTPUT_TERM_LEN) +
                   TUD_AUDIO_DESC_FEATURE_UNIT_FOUR_CHANNEL_LEN +
                   TUD_AUDIO_DESC_FEATURE_UNIT_ONE_CHANNEL_LEN,
    VOLUME_MUTE = (AUDIO_CTRL_RW << AUDIO_FEATURE_UNIT_CTRL_MUTE_POS) |
                  (AUDIO_CTRL_RW << AUDIO_FEATURE_UNIT_CTRL_VOLUME_POS),
    ASYNC_DATA = TUSB_XFER_ISOCHRONOUS | TUSB_ISO_EP_ATT_ASYNCHRONOUS | TUSB_ISO_EP_ATT_DATA,
    SPEAKER_ID_OFFSET = 4,
};
// One AC owns both AS interfaces so that hosts register both streams together.
// Physical clocks are fixed. Each path gets a separate, unambiguous rate query.
static const uint8_t config[] = {
    TUD_CONFIG_DESCRIPTOR(1, INTERFACES, 0, CONFIG_LEN, 0, 250),
    TUD_AUDIO_DESC_IAD(0, 3, 2),
    TUD_AUDIO_DESC_STD_AC(0, 0, 2),
    TUD_AUDIO_DESC_CS_AC(0x0200, AUDIO_FUNC_IO_BOX, ENTITIES_LEN, 0),
    TUD_AUDIO_DESC_CLK_SRC(4, AUDIO_CLOCK_SOURCE_ATT_INT_FIX_CLK,
                           AUDIO_CTRL_R << AUDIO_CLOCK_SOURCE_CTRL_CLK_FRQ_POS, 0, 0),
    TUD_AUDIO_DESC_CLK_SRC(8, AUDIO_CLOCK_SOURCE_ATT_INT_FIX_CLK,
                           AUDIO_CTRL_R << AUDIO_CLOCK_SOURCE_CTRL_CLK_FRQ_POS, 0, 0),
    // Mic 1 -> feature 2 -> USB 3, clock 4.
    TUD_AUDIO_DESC_INPUT_TERM(1, AUDIO_TERM_TYPE_IN_GENERIC_MIC, 0, 4, 4,
                              AUDIO_CHANNEL_CONFIG_NON_PREDEFINED, 0,
                              AUDIO_CTRL_R << AUDIO_IN_TERM_CTRL_CONNECTOR_POS, 4),
    TUD_AUDIO_DESC_FEATURE_UNIT_FOUR_CHANNEL(2, 1, VOLUME_MUTE, VOLUME_MUTE, VOLUME_MUTE,
                                             VOLUME_MUTE, VOLUME_MUTE, 0),
    TUD_AUDIO_DESC_OUTPUT_TERM(3, AUDIO_TERM_TYPE_USB_STREAMING, 0, 2, 4, 0, 4),
    // USB 5 -> feature 6 -> speaker 7, clock 8.
    TUD_AUDIO_DESC_INPUT_TERM(5, AUDIO_TERM_TYPE_USB_STREAMING, 0, 8, 1,
                              AUDIO_CHANNEL_CONFIG_NON_PREDEFINED, 0, 0, 5),
    TUD_AUDIO_DESC_FEATURE_UNIT_ONE_CHANNEL(6, 5, VOLUME_MUTE, VOLUME_MUTE, 0),
    TUD_AUDIO_DESC_OUTPUT_TERM(7, AUDIO_TERM_TYPE_OUT_GENERIC_SPEAKER, 0, 6, 8, 0, 5),
    TUD_AUDIO_DESC_STD_AS_INT(1, 0, 0, 4),
    TUD_AUDIO_DESC_STD_AS_INT(1, 1, 1, 4),
    TUD_AUDIO_DESC_CS_AS_INT(3, 0, AUDIO_FORMAT_TYPE_I, AUDIO_DATA_FORMAT_TYPE_I_PCM, 4,
                             AUDIO_CHANNEL_CONFIG_NON_PREDEFINED, 0),
    TUD_AUDIO_DESC_TYPE_I_FORMAT(2, 16),
    TUD_AUDIO_DESC_STD_AS_ISO_EP(0x81, ASYNC_DATA, CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX, 1),
    TUD_AUDIO_DESC_CS_AS_ISO_EP(0, 0, 0, 0),
    TUD_AUDIO_DESC_STD_AS_INT(PLAY_INTERFACE, 0, 0, 5),
    TUD_AUDIO_DESC_STD_AS_INT(PLAY_INTERFACE, 1, 2, 5),
    TUD_AUDIO_DESC_CS_AS_INT(5, 0, AUDIO_FORMAT_TYPE_I, AUDIO_DATA_FORMAT_TYPE_I_PCM, 1,
                             AUDIO_CHANNEL_CONFIG_NON_PREDEFINED, 0),
    TUD_AUDIO_DESC_TYPE_I_FORMAT(2, 16),
    TUD_AUDIO_DESC_STD_AS_ISO_EP(0x02, ASYNC_DATA, CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX, 1),
    TUD_AUDIO_DESC_CS_AS_ISO_EP(0, 0, 0, 0),
    TUD_AUDIO_DESC_STD_AS_ISO_FB_EP(0x82, 4, 1),
    TUD_HID_DESCRIPTOR(3, 6, HID_ITF_PROTOCOL_NONE, sizeof(report), 0x83, 64, 10),
};
#else
enum {
    CONFIG_LEN = TUD_CONFIG_DESC_LEN + TUD_AUDIO_MIC_FOUR_CH_DESC_LEN +
                 TUD_AUDIO_SPEAKER_MONO_FB_DESC_LEN + MGMT_LEN
};
static const uint8_t config[] = {
    TUD_CONFIG_DESCRIPTOR(1, INTERFACES, 0, CONFIG_LEN, 0, 250),
    TUD_AUDIO_MIC_FOUR_CH_DESCRIPTOR(0, 4, 2, 16, 0x81, CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX),
    TUD_AUDIO_SPEAKER_MONO_FB_DESCRIPTOR(2, 5, 2, 16, 0x02, CFG_TUD_AUDIO_FUNC_2_EP_OUT_SZ_MAX,
                                         0x82, 4),
#ifdef K01_MANAGEMENT
    TUD_HID_DESCRIPTOR(4, 6, HID_ITF_PROTOCOL_NONE, sizeof(report), 0x83, 64, 10),
#endif
};
#endif
_Static_assert(sizeof(config) == CONFIG_LEN, "UAC length");
static char serial[13];
static const char* const strings[] = {
    NULL,
    "XingTunAI",
    "XingTunAI Mic Array K01",
    serial,
    "XingTunAI 4-Mic Array",
    "XingTunAI K01 Speaker",
#ifdef K01_MANAGEMENT
    "XingTunAI K01 Control",
#endif
};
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
#ifdef K01_MANAGEMENT
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t* buf,
                               uint16_t len) {
    if (instance || type != HID_REPORT_TYPE_FEATURE || len < K01_STATUS_SIZE)
        return 0;
#ifdef K01_USB_UPDATE
    if (id == K01_UPDATE_ID) {
        k01_update_status(buf);
        return K01_STATUS_SIZE;
    }
#endif
#ifdef K01_TUNE
    if (id == K01_TUNE_ID) {
        k01_tuning_report(&tuning, serial, buf);
        return K01_TUNE_SIZE;
    }
#endif
    if (id != K01_REPORT_ID)
        return 0;
    management_status(buf, serial, atomic_load(&active));
    return K01_STATUS_SIZE;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, const uint8_t* buf,
                           uint16_t len) {
#ifdef K01_USB_UPDATE
    if (!instance && id == K01_UPDATE_ID && type == HID_REPORT_TYPE_FEATURE && len == 63)
        k01_update_receive(buf, serial, atomic_load(&active) || usb_playback_active(), &tuning);
    if (k01_update_busy() || management_pending())
        return;
#endif
#ifdef K01_TUNE
    if (!instance && id == K01_TUNE_ID && type == HID_REPORT_TYPE_FEATURE &&
        k01_tuning_set(&tuning, serial, buf, len))
        refresh_gain();
#endif
}
#endif
static atomic_int gains[4];
typedef struct {
    int16_t vol[5];
    uint8_t mute[5];
} controls_t;
static controls_t mic, speaker;
static int factor(const controls_t* ctl, unsigned ch) {
    int db256 = ctl->vol[0] + ctl->vol[ch];
#ifdef K01_TUNE
    // HID adjustments are relative to Windows. Neither control can override the other's mute.
    if (tuning.flags & (ctl == &mic ? 1 : 2))
        return 0;
    db256 += 256 * (ctl == &mic ? tuning.mic_db : tuning.speaker_db);
#ifdef K01_SCENES
    if (ctl == &mic)
        db256 += 256 * tuning.mix.trim[ch - 1];
#endif
#endif
    return ctl->mute[0] || ctl->mute[ch] ? 0 : lroundf(65536.f * powf(10.f, db256 / 5120.f));
}

static void refresh_gain(void) {
#ifdef K01_MEETING
    bool enabled = (tuning.flags & K01_MEETING) != 0;
    int next[4];
    for (int i = 0; i < 4; i++)
        next[i] = factor(&mic, i + 1);
    portENTER_CRITICAL(&gain_mux);
    bool reset = meeting != enabled;
    meeting = enabled;
    mix = tuning.mix;
    for (int i = 0; i < 4; ++i) {
        int q16 = next[i];
        int before = atomic_exchange(&gains[i], q16);
        reset |= (!before != !q16);
    }
    if (reset)
        atomic_fetch_add(&capture_epoch, 1);
    portEXIT_CRITICAL(&gain_mux);
#else
    for (int i = 0; i < 4; ++i)
        atomic_store(&gains[i], factor(&mic, i + 1));
#endif
    playback_gain(factor(&speaker, 1));
}

// Map both layouts to local terminal/feature/clock IDs 1..4.
static controls_t* control_bank(const tusb_control_request_t* r, unsigned* entity) {
    const uint8_t itf = r->wIndex & 255, ch = r->wValue & 255;
    *entity = r->wIndex >> 8;
#ifdef K01_DUPLEX
    if (itf || !*entity || *entity > 8)
        return NULL;
    if (*entity > SPEAKER_ID_OFFSET) {
        *entity -= SPEAKER_ID_OFFSET;
        return ch <= 1 ? &speaker : NULL;
    }
    return ch <= 4 ? &mic : NULL;
#else
    if (itf == 0 && ch <= 4)
        return &mic;
    if (itf == 2 && ch <= 1)
        return &speaker;
    return NULL;
#endif
}

bool tud_audio_get_req_entity_cb(uint8_t port, const tusb_control_request_t* r) {
    unsigned entity;
    const unsigned sel = r->wValue >> 8, ch = r->wValue & 255;
    const bool cur = r->bRequest == AUDIO_CS_REQ_CUR;
    controls_t* ctl = control_bank(r, &entity);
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
    unsigned entity;
    const unsigned sel = r->wValue >> 8, ch = r->wValue & 255;
    controls_t* ctl = control_bank(r, &entity);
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
    if (r->wIndex == PLAY_INTERFACE)
        playback_stream(false);
    return true;
}

bool tud_audio_set_itf_cb(uint8_t port, const tusb_control_request_t* r) {
#ifdef K01_USB_UPDATE
    if (r->wValue && k01_update_busy())
        return false;
#endif
    if (r->wIndex == PLAY_INTERFACE) {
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
#ifdef K01_MEETING
        atomic_fetch_add(&capture_epoch, 1);
#endif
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
    int16_t out[32 * 4];
    int32_t gain[4];
#ifdef K01_MEETING
    portENTER_CRITICAL(&gain_mux);
    unsigned epoch = atomic_load(&capture_epoch);
    bool enabled = meeting;
    k01_mix_t params = mix;
#endif
    for (int c = 0; c < 4; c++)
        gain[c] = atomic_load(&gains[c]);
#ifdef K01_MEETING
    portEXIT_CRITICAL(&gain_mux);
    if (enabled) {
        static unsigned seen;
        if (seen != epoch) {
            meeting_reset();
            seen = epoch;
        }
        meeting_configure(params.scene, params.presence);
        meeting_process(pcm, gain, out);
    } else
#endif
    {
        static const unsigned slot[4] = {0, 2, 1, 3};
        for (int c = 0; c < 4; c++) {
            int q16 = gain[c];
            for (unsigned i = 0; i < frames; i++) {
#ifdef K01_TUNE
                out[4 * i + c] = k01_scale_mic(pcm[4 * i + slot[c]], q16);
#else
                out[4 * i + c] = ((int32_t)pcm[4 * i + slot[c]] * q16) / 65536;
#endif
            }
        }
    }
#ifdef K01_MEETING
    if (epoch != atomic_load(&capture_epoch) || !atomic_load(&active))
        return;
#endif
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
#ifdef K01_USB_UPDATE
    k01_update_init(&tuning);
#ifdef K01_MEETING
    meeting_init();
#endif
#endif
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
