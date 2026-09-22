#include "counter_ble.h"
#include "counter_gallery.h"
#include "sdkconfig.h"

#if CONFIG_COUNTER_BLE_LINK
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char* TAG = "CounterBle";
// 7b8e0001-6c4d-4b21-9f30-58a6d2e41000 (NimBLE stores UUIDs little endian).
#define COUNTER_UUID(n)                                                                         \
    BLE_UUID128_INIT(0x00, 0x10, 0xe4, 0xd2, 0xa6, 0x58, 0x30, 0x9f, 0x21, 0x4b, 0x4d, 0x6c, n, \
                     0x00, 0x8e, 0x7b)
static const ble_uuid128_t service_uuid = COUNTER_UUID(1);
static const ble_uuid128_t info_uuid = COUNTER_UUID(2);
static const ble_uuid128_t command_uuid = COUNTER_UUID(3);
static const ble_uuid128_t reply_uuid = COUNTER_UUID(4);
static uint8_t own_addr_type;
static uint8_t device_mac[6];
static char device_name[24];
static uint16_t reply_handle;
static uint16_t active_connection = BLE_HS_CONN_HANDLE_NONE;
static bool subscribed;
// 0: no request, 1: pending local approval, 2: approved for this connection only.
static atomic_int approval_state;
// Demo-only local bearer credentials; not employee identity or encrypted pairing.
static uint8_t trusted[8][16];
static uint8_t trust_count;
static SemaphoreHandle_t trust_mutex;
static atomic_bool physical_approval;
static int grant_slot = -1, auth_slot = -1;
static uint8_t auth_prefix[8];
static int64_t auth_started;
static bool save_trust(void) {
    nvs_handle_t handle;
    if (nvs_open("counter_demo", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    esp_err_t rc = nvs_set_blob(handle, "phones_v1", trusted, sizeof(trusted));
    if (rc == ESP_OK)
        rc = nvs_commit(handle);
    nvs_close(handle);
    return rc == ESP_OK;
}
static void load_trust(void) {
    nvs_handle_t handle;
    if (nvs_open("counter_demo", NVS_READONLY, &handle) == ESP_OK) {
        size_t size = sizeof(trusted);
        if (nvs_get_blob(handle, "phones_v1", trusted, &size) != ESP_OK || size != sizeof(trusted))
            memset(trusted, 0, sizeof(trusted));
        nvs_close(handle);
    }
    for (int i = 0; i < 8; ++i) {
        uint8_t any = 0;
        for (int j = 0; j < 16; ++j)
            any |= trusted[i][j];
        if (any)
            ++trust_count;
    }
}
int CounterBleTrustedCount(void) {
    if (!trust_mutex)
        return 0;
    xSemaphoreTake(trust_mutex, portMAX_DELAY);
    int count = trust_count;
    xSemaphoreGive(trust_mutex);
    return count;
}
bool CounterBleClearTrust(void) {
    if (!trust_mutex)
        return false;
    xSemaphoreTake(trust_mutex, portMAX_DELAY);
    uint8_t old[8][16];
    memcpy(old, trusted, sizeof(old));
    memset(trusted, 0, sizeof(trusted));
    bool ok = save_trust();
    if (ok) {
        trust_count = 0;
        grant_slot = auth_slot = -1;
        atomic_store(&physical_approval, false);
        atomic_store(&approval_state, 0);
    } else
        memcpy(trusted, old, sizeof(old));
    xSemaphoreGive(trust_mutex);
    return ok;
}
static void reset_trust_session(void) {
    xSemaphoreTake(trust_mutex, portMAX_DELAY);
    grant_slot = auth_slot = -1;
    memset(auth_prefix, 0, sizeof(auth_prefix));
    atomic_store(&physical_approval, false);
    xSemaphoreGive(trust_mutex);
}
// Commands 0x20/21 issue the two halves only after a physical approval.
// Commands 0x22/23 restore a session with an existing 128-bit credential.
static size_t trust_command(const uint8_t* packet, size_t length, uint8_t* response) {
    response[8] = 3;  // rejected; 4 full; 5 storage failure
    size_t reply_size = 9;
    xSemaphoreTake(trust_mutex, portMAX_DELAY);
    const int cmd = packet[3];
    if ((cmd == 0x20 || cmd == 0x21) && length == 8 && atomic_load(&physical_approval) &&
        atomic_load(&approval_state) == 2) {
        if (cmd == 0x20 && grant_slot < 0) {
            if (trust_count >= 8) {
                response[8] = 4;
                goto done;
            }
            const int slot = trust_count;
            esp_fill_random(trusted[slot], 16);
            if (!save_trust()) {
                memset(trusted[slot], 0, 16);
                response[8] = 5;
                goto done;
            }
            grant_slot = slot;
            ++trust_count;
        }
        if (grant_slot >= 0) {
            response[8] = 2;
            response[9] = grant_slot;
            memcpy(response + 10, trusted[grant_slot] + (cmd == 0x21 ? 8 : 0), 8);
            reply_size = 18;
        }
    } else if (cmd == 0x22 && length == 17) {
        auth_slot = -1;
        if (packet[8] < trust_count) {
            auth_slot = packet[8];
            memcpy(auth_prefix, packet + 9, 8);
            auth_started = esp_timer_get_time();
            response[8] = 0;
        }
    } else if (cmd == 0x23 && length == 16 && auth_slot >= 0) {
        uint8_t diff = 0;
        for (int i = 0; i < 8; ++i) {
            diff |= auth_prefix[i] ^ trusted[auth_slot][i];
            diff |= packet[8 + i] ^ trusted[auth_slot][8 + i];
        }
        if (!diff && esp_timer_get_time() - auth_started < 10000000) {
            atomic_store(&approval_state, 2);
            response[8] = 2;
        }
        auth_slot = -1;
        memset(auth_prefix, 0, sizeof(auth_prefix));
    }
done:
    xSemaphoreGive(trust_mutex);
    return reply_size;
}
static CounterQuoteHandler quote_handler;
static char quote_buffer[769];
static uint16_t quote_size, quote_received;
static int64_t quote_started;
static uint32_t quote_token;
static uint8_t quote_state;
static portMUX_TYPE quote_lock = portMUX_INITIALIZER_UNLOCKED;
void CounterBleSetQuoteHandler(CounterQuoteHandler handler) { quote_handler = handler; }
static void reset_quote(void) {
    portENTER_CRITICAL(&quote_lock);
    ++quote_token;
    quote_state = 0;
    portEXIT_CRITICAL(&quote_lock);
    quote_size = quote_received = 0;
}
bool CounterBleQuoteCurrent(uint32_t token) {
    portENTER_CRITICAL(&quote_lock);
    bool valid = token == quote_token && quote_state == 1 && atomic_load(&approval_state) == 2;
    portEXIT_CRITICAL(&quote_lock);
    return valid;
}
void CounterBleQuoteComplete(uint32_t token, bool displayed) {
    portENTER_CRITICAL(&quote_lock);
    if (token == quote_token)
        quote_state = displayed ? 2 : 3;
    portEXIT_CRITICAL(&quote_lock);
}
int CounterBleApprovalState(void) { return atomic_load(&approval_state); }
void CounterBleApprove(void) {
    if (!trust_mutex)
        return;
    xSemaphoreTake(trust_mutex, portMAX_DELAY);
    int pending = 1;
    if (atomic_compare_exchange_strong(&approval_state, &pending, 2))
        atomic_store(&physical_approval, true);
    xSemaphoreGive(trust_mutex);
}
static int gap_event(struct ble_gap_event* event, void* arg);

static int access_characteristic(uint16_t connection, uint16_t handle,
                                 struct ble_gatt_access_ctxt* ctxt, void* arg) {
    (void)handle;
    (void)arg;
    if (ble_uuid_cmp(ctxt->chr->uuid, &info_uuid.u) == 0 &&
        ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t packet[14] = {0x58, 0x54, 1, 0x80};
        memcpy(packet + 4, device_mac, sizeof(device_mac));
        uint32_t uptime = (uint32_t)(esp_timer_get_time() / 1000000);
        for (int i = 0; i < 4; ++i)
            packet[10 + i] = (uint8_t)(uptime >> (8 * i));
        return os_mbuf_append(ctxt->om, packet, sizeof(packet)) == 0 ? 0
                                                                     : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ble_uuid_cmp(ctxt->chr->uuid, &command_uuid.u) != 0 ||
        ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR)
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    uint8_t packet[244];
    const size_t length = OS_MBUF_PKTLEN(ctxt->om);
    if (length < 8 || length > sizeof(packet))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (os_mbuf_copydata(ctxt->om, 0, length, packet) != 0)
        return BLE_ATT_ERR_UNLIKELY;
    if (packet[0] != 0x58 || packet[1] != 0x54 || packet[2] != 1 ||
        (packet[3] != 1 && packet[3] != 2 && packet[3] != 3 &&
         (packet[3] < 0x10 || packet[3] > 0x13) && (packet[3] < 0x20 || packet[3] > 0x23) &&
         (packet[3] < 0x30 || packet[3] > 0x33)))
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (connection != active_connection || !subscribed)
        return BLE_ATT_ERR_UNLIKELY;
    if (packet[3] < 0x10 && length != 8)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (packet[3] < 0x30 && length > 20)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t response[18];
    memcpy(response, packet, 8);
    response[3] |= 0x80;
    if (packet[3] == 2) {
        int empty = 0;
        atomic_compare_exchange_strong(&approval_state, &empty, 1);
    }
    response[8] = CounterBleApprovalState();
    if (packet[3] >= 0x30) {
        if (CounterBleApprovalState() != 2)
            return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        CounterGalleryCommand(packet[3], packet + 8, length - 8, response + 8);
        struct os_mbuf* reply = ble_hs_mbuf_from_flat(response, 13);
        if (!reply)
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        return ble_gatts_notify_custom(connection, reply_handle, reply) == 0
                   ? 0
                   : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (packet[3] >= 0x20) {
        const size_t size = trust_command(packet, length, response);
        struct os_mbuf* reply = ble_hs_mbuf_from_flat(response, size);
        if (!reply)
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        return ble_gatts_notify_custom(connection, reply_handle, reply) == 0
                   ? 0
                   : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (packet[3] >= 0x10) {
        if (CounterBleApprovalState() != 2)
            return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        portENTER_CRITICAL(&quote_lock);
        uint8_t state = quote_state;
        portEXIT_CRITICAL(&quote_lock);
        if (packet[3] == 0x10) {
            if (length != 10 || state == 1)
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            const uint16_t size = packet[8] | ((uint16_t)packet[9] << 8);
            if (!size || size > 768)
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            reset_quote();
            quote_size = size;
            quote_started = esp_timer_get_time();
        } else if (packet[3] == 0x11) {
            if (length <= 10 || !quote_size || state != 0 ||
                esp_timer_get_time() - quote_started > 30000000)
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            const uint16_t offset = packet[8] | ((uint16_t)packet[9] << 8);
            if (offset != quote_received || quote_received + length - 10 > quote_size)
                return BLE_ATT_ERR_INVALID_OFFSET;
            memcpy(quote_buffer + quote_received, packet + 10, length - 10);
            quote_received += length - 10;
        } else if (packet[3] == 0x12) {
            if (length != 8 || state != 0 || !quote_size || quote_received != quote_size ||
                esp_timer_get_time() - quote_started > 30000000 || !quote_handler)
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            if (memchr(quote_buffer, 0, quote_size))
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            quote_buffer[quote_size] = 0;
            portENTER_CRITICAL(&quote_lock);
            quote_state = 1;
            const uint32_t token = quote_token;
            portEXIT_CRITICAL(&quote_lock);
            if (!quote_handler(quote_buffer, quote_size, token))
                CounterBleQuoteComplete(token, false);
        } else if (length != 8)
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        portENTER_CRITICAL(&quote_lock);
        response[8] = quote_state;
        portEXIT_CRITICAL(&quote_lock);
    }
    struct os_mbuf* reply = ble_hs_mbuf_from_flat(response, packet[3] == 1 ? 8 : 9);
    if (!reply)
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    // notify_custom consumes the mbuf, including on failure.
    return ble_gatts_notify_custom(connection, reply_handle, reply) == 0
               ? 0
               : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_chr_def characteristics[] = {
    {.uuid = &info_uuid.u, .access_cb = access_characteristic, .flags = BLE_GATT_CHR_F_READ},
    {.uuid = &command_uuid.u, .access_cb = access_characteristic, .flags = BLE_GATT_CHR_F_WRITE},
    {.uuid = &reply_uuid.u,
     .access_cb = access_characteristic,
     .flags = BLE_GATT_CHR_F_NOTIFY,
     .val_handle = &reply_handle},
    {0},
};
static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY,
     .uuid = &service_uuid.u,
     .characteristics = characteristics},
    {0},
};

static void advertise(void) {
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = (ble_uuid128_t*)&service_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    struct ble_hs_adv_fields response = {0};
    response.name = (uint8_t*)device_name;
    response.name_len = strlen(device_name);
    response.name_is_complete = 1;
    if (!rc)
        rc = ble_gap_adv_rsp_set_fields(&response);
    struct ble_gap_adv_params params = {0};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 320;
    params.itvl_max = 480;
    if (!rc)
        rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc)
        ESP_LOGE(TAG, "Advertising failed rc=%d", rc);
    else
        ESP_LOGI(TAG, "Advertising %s", device_name);
}

static int gap_event(struct ble_gap_event* event, void* arg) {
    (void)arg;
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                active_connection = event->connect.conn_handle;
                subscribed = false;
                atomic_store(&approval_state, 0);
                reset_trust_session();
                reset_quote();
                ESP_LOGI(TAG, "Connected handle=%u", active_connection);
            } else
                advertise();
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ResetCounterGalleryTransfer();
            active_connection = BLE_HS_CONN_HANDLE_NONE;
            subscribed = false;
            atomic_store(&approval_state, 0);
            reset_trust_session();
            reset_quote();
            ESP_LOGI(TAG, "Disconnected reason=%d", event->disconnect.reason);
            advertise();
            break;
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (event->subscribe.conn_handle == active_connection &&
                event->subscribe.attr_handle == reply_handle)
                subscribed = event->subscribe.cur_notify;
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            advertise();
            break;
        default:
            break;
    }
    return 0;
}

static void on_reset(int reason) {
    ResetCounterGalleryTransfer();
    reset_trust_session();
    reset_quote();
    atomic_store(&approval_state, 0);
    active_connection = BLE_HS_CONN_HANDLE_NONE;
    subscribed = false;
    ESP_LOGW(TAG, "Host reset reason=%d", reason);
}

static void on_sync(void) {
    int rc = ble_hs_util_ensure_addr(0);
    if (!rc)
        rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc)
        ESP_LOGE(TAG, "BLE address unavailable rc=%d", rc);
    else
        advertise();
}

static void host_task(void* arg) {
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void initialize(void* arg) {
    (void)arg;
    esp_err_t err = esp_read_mac(device_mac, ESP_MAC_BASE);
    if (err != ESP_OK)
        goto done;
    snprintf(device_name, sizeof(device_name), "XingTun-P4-%02X%02X%02X", device_mac[3],
             device_mac[4], device_mac[5]);
    esp_hosted_connect_to_slave();
    err = esp_hosted_bt_controller_init();
    if (err != ESP_OK)
        goto done;
    err = esp_hosted_bt_controller_enable();
    if (err != ESP_OK)
        goto done;
    err = nimble_port_init();
    if (err != ESP_OK)
        goto done;
    trust_mutex = xSemaphoreCreateMutex();
    if (!trust_mutex) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    load_trust();
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_svc_gap_device_name_set(device_name);
    if (!rc)
        rc = ble_gatts_count_cfg(services);
    if (!rc)
        rc = ble_gatts_add_svcs(services);
    if (rc) {
        ESP_LOGE(TAG, "Service registration failed rc=%d", rc);
        nimble_port_deinit();
        err = ESP_FAIL;
        goto done;
    }
    nimble_port_freertos_init(host_task);
done:
    if (err != ESP_OK)
        ESP_LOGE(TAG, "BLE initialization failed: %s", esp_err_to_name(err));
    vTaskDelete(NULL);
}

void StartCounterBle(void) {
    static bool started;
    if (started)
        return;
    started = xTaskCreate(initialize, "counter_ble_init", 4096, NULL, 3, NULL) == pdPASS;
    if (!started)
        ESP_LOGE(TAG, "Cannot allocate BLE initialization task");
}
#else
int CounterBleTrustedCount(void) { return 0; }
bool CounterBleClearTrust(void) { return false; }
void StartCounterBle(void) {}
int CounterBleApprovalState(void) { return 0; }
void CounterBleApprove(void) {}
void CounterBleSetQuoteHandler(CounterQuoteHandler handler) { (void)handler; }
bool CounterBleQuoteCurrent(uint32_t token) {
    (void)token;
    return false;
}
void CounterBleQuoteComplete(uint32_t token, bool displayed) {
    (void)token;
    (void)displayed;
}
#endif
