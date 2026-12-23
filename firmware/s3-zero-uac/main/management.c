#include "management.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"

static atomic_bool pending, rx_ok, tx_ok;
static uint8_t layout, slot;
bool management_pending(void) { return atomic_load(&pending); }

void management_rx_ready(void) { atomic_store(&rx_ok, true); }
void management_tx_ready(void) { atomic_store(&tx_ok, true); }

#ifdef K01_AB
static bool matches(esp_partition_type_t type, esp_partition_subtype_t subtype, uint32_t address,
                    uint32_t size) {
    const esp_partition_t* p = esp_partition_find_first(type, subtype, NULL);
    return p && p->address == address && p->size == size;
}

// Run before probing either codec so that a missing chip cannot strand a trial image.
static void verify_trial(void* arg) {
    for (int i = 0; i < 300; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (atomic_load(&rx_ok) && atomic_load(&tx_ok) && tud_hid_ready()) {
            if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                atomic_store(&pending, false);
                vTaskDelete(NULL);
                return;
            }
            break;
        }
    }
    esp_ota_mark_app_invalid_rollback_and_reboot();
    esp_restart();
}
#endif

void management_init(void) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    ESP_ERROR_CHECK(running ? ESP_OK : ESP_FAIL);
#ifdef K01_AB
    const bool valid =
        matches(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, 0x10000, 0x1f0000) &&
        matches(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, 0x200000, 0x1f0000) &&
        matches(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, 0x3f0000, 0x2000);
    ESP_ERROR_CHECK(valid && (running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 ||
                              running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1)
                        ? ESP_OK
                        : ESP_ERR_INVALID_STATE);
    layout = 2;
    slot = running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 ? 1 : 2;
    esp_ota_img_states_t state;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    // otadata is blank on the initial wired installation.
    if (err != ESP_ERR_NOT_FOUND) {
        ESP_ERROR_CHECK(err);
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            atomic_store(&pending, true);
            ESP_ERROR_CHECK(xTaskCreate(verify_trial, "trial", 4096, NULL, 6, NULL) == pdPASS
                                ? ESP_OK
                                : ESP_FAIL);
        }
    }
#else
    ESP_ERROR_CHECK(running->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY &&
                            running->address == 0x10000 && running->size == 0x100000
                        ? ESP_OK
                        : ESP_ERR_INVALID_STATE);
    layout = 1;
#endif
}

// TinyUSB supplies the report ID separately. Only cached state is read on the USB task.
void management_status(uint8_t* out, const char* serial, bool capturing) {
    memset(out, 0, K01_STATUS_SIZE);
    memcpy(out, "K01S", 4);
    out[4] = 1;
    out[5] = capturing | (usb_playback_active() << 1) | (atomic_load(&pending) << 2) |
             (atomic_load(&rx_ok) << 3) | (atomic_load(&tx_ok) << 4);
    out[6] = layout;
    out[7] = slot;
    memcpy(out + 8, serial, 12);
    const char* version = esp_app_get_description()->version;
    memcpy(out + 20, version, strnlen(version, 15));
    memcpy(out + 36, "S3-ZERO-K01", 11);
    out[52] = (uint8_t)esp_reset_reason();
#ifdef K01_USB_UPDATE
    out[53] = 3;  // Signed USB update and explicit NVS save.
#endif
}
