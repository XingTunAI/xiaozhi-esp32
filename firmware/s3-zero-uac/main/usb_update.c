#include "usb_update.h"

#include <stdatomic.h>
#include <stdio.h>
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "k01_public.h"
#include "management.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"
#include "tusb.h"

enum { BEGIN = 1, DATA, FINISH, CANCEL, SAVE };
enum { IDLE, RX, VERIFY, RESTART, FAILED, SAVED };
enum { OK, BUSY, FORMAT, SIGNATURE, VERSION, FLASH, DIGEST, TIMEOUT, STORAGE, CANCELLED };
enum { HEADER = 64, PREFIX = 128, CHUNK = 53, BLOCK = 4096 };

typedef struct {
    uint32_t session, offset, settings;
    k01_mix_t mix;
    uint8_t op, size, data[CHUNK];
} job_t;
typedef struct {
    uint32_t session, offset, saved;
    k01_mix_t mix;
    uint8_t state, error;
    bool storage;
} result_t;

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static result_t result;
static QueueHandle_t jobs;
static atomic_bool locked, queued;
static bool crypto_ready;
static nvs_handle_t nv;

// Only the worker accesses transfer state and calls flash/crypto routines.
static struct {
    uint8_t prefix[PREFIX], page[BLOCK];
    uint32_t received, length, used, release;
    const esp_partition_t* slot;
    esp_ota_handle_t handle;
    bool started;
} transfer;

static uint32_t load32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void put32(uint8_t* p, uint32_t x) { memcpy(p, &x, 4); }

static uint32_t pack(const k01_tuning_t* t) {
    return 0x01000000u | t->flags | ((uint32_t)(uint8_t)t->mic_db << 8) |
           ((uint32_t)(uint8_t)t->speaker_db << 16);
}

static bool restore(k01_tuning_t* t) {
    if (nvs_flash_init() != ESP_OK || nvs_open("k01audio", NVS_READWRITE, &nv) != ESP_OK)
        return false;
    uint32_t word;
    k01_mix_t mix = {0};
#ifdef K01_SCENES
    uint8_t buf[4 + sizeof(mix)];
    size_t size = sizeof(buf);
    esp_err_t err = nvs_get_blob(nv, "tune_v2", buf, &size);
    if (err == ESP_OK) {
        if (size != sizeof(buf))
            return false;
        word = load32(buf);
        memcpy(&mix, buf + 4, sizeof(mix));
        if (!k01_mix_valid(&mix))
            return false;
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_get_u32(nv, "tune_v1", &word);
    }
#else
    esp_err_t err = nvs_get_u32(nv, "tune_v1", &word);
#endif
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        result.saved = pack(t);
        return true;
    }
    if (err != ESP_OK || word >> 24 != 1)
        return false;
    k01_tuning_t value = {
        .flags = (uint8_t)word, .mic_db = (int8_t)(word >> 8), .speaker_db = (int8_t)(word >> 16)};
    if (value.flags > K01_FLAGS_MAX || value.mic_db < -24 || value.mic_db > 12 ||
        value.speaker_db < -60 || value.speaker_db > 0)
        return false;
    result.mix = value.mix = mix;
    *t = value;
    result.saved = word;
    return true;
}

static bool save_settings(const job_t* j, const result_t* r) {
    if (j->settings == r->saved && !memcmp(&j->mix, &r->mix, sizeof(r->mix)))
        return true;
#ifdef K01_SCENES
    // A single NVS key prevents pairing new gains with an old scene after power loss.
    uint8_t blob[4 + sizeof(j->mix)], check[sizeof(blob)];
    size_t size = sizeof(check);
    put32(blob, j->settings);
    memcpy(blob + 4, &j->mix, sizeof(j->mix));
    return nvs_set_blob(nv, "tune_v2", blob, sizeof(blob)) == ESP_OK && nvs_commit(nv) == ESP_OK &&
           nvs_get_blob(nv, "tune_v2", check, &size) == ESP_OK && size == sizeof(blob) &&
           !memcmp(blob, check, size);
#else
    uint32_t check;
    return nvs_set_u32(nv, "tune_v1", j->settings) == ESP_OK && nvs_commit(nv) == ESP_OK &&
           nvs_get_u32(nv, "tune_v1", &check) == ESP_OK && check == j->settings;
#endif
}

static result_t snapshot(void) {
    portENTER_CRITICAL(&mux);
    result_t r = result;
    portEXIT_CRITICAL(&mux);
    return r;
}

bool k01_update_busy(void) { return atomic_load(&locked); }

void k01_update_status(uint8_t* out) {
    result_t r = snapshot();
    memset(out, 0, 63);
    memcpy(out, "K01U", 4);
    out[4] = 1;
    out[5] = r.state;
    out[6] = r.error;
    out[7] = r.storage;
    put32(out + 8, r.session);
    put32(out + 12, r.offset);
    put32(out + 16, K01_RELEASE);
    memcpy(out + 20, esp_app_get_description()->app_elf_sha256, 32);
    put32(out + 52, r.saved);
#ifdef K01_SCENES
    memcpy(out + 56, &r.mix, sizeof(r.mix));
#endif
}

// USB task serializes admission with SET_INTERFACE and tuning writes. No waiting on flash.
void k01_update_receive(const uint8_t* b, const char* serial, bool streaming,
                        const k01_tuning_t* t) {
    job_t j = {.op = b[0], .session = load32(b + 1), .offset = load32(b + 5), .size = b[9]};
    if (!j.session || j.size > CHUNK || atomic_load(&queued))
        return;
    memcpy(j.data, b + 10, j.size);
    const bool first = j.op == BEGIN || j.op == SAVE;
    if (first) {
        if (j.size != 12 || memcmp(j.data, serial, 12) || k01_update_busy())
            return;
        if (streaming || management_pending() || (j.op == SAVE && j.offset != t->revision) ||
            (j.op == BEGIN && j.offset)) {
            portENTER_CRITICAL(&mux);
            result.session = j.session;
            result.state = FAILED;
            result.error = BUSY;
            result.offset = 0;
            portEXIT_CRITICAL(&mux);
            return;
        }
        j.settings = pack(t);
        j.mix = t->mix;
        atomic_store(&locked, true);
    } else {
        result_t r = snapshot();
        if (r.session != j.session || r.state != RX || !k01_update_busy())
            return;
        if (j.op != CANCEL && j.offset != r.offset)
            return;  // stale/repeated data is acknowledged by returning the existing offset
        if ((j.op == DATA && !j.size) || (j.op != DATA && j.op != FINISH && j.op != CANCEL) ||
            (j.op != DATA && j.size))
            return;
    }
    atomic_store(&queued, true);
    if (xQueueSend(jobs, &j, 0) != pdTRUE) {
        atomic_store(&queued, false);
        if (first)
            atomic_store(&locked, false);
    }
}

static bool authenticate(void) {
    if (!crypto_ready)
        return false;
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attrs, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_set_key_type(&attrs, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attrs, 256);
    psa_key_id_t key;
    psa_status_t st = psa_import_key(&attrs, trusted_key, sizeof(trusted_key), &key);
    psa_reset_key_attributes(&attrs);
    if (st != PSA_SUCCESS)
        return false;
    st = psa_verify_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), transfer.prefix, HEADER,
                            transfer.prefix + HEADER, 64);
    psa_destroy_key(key);
    return st == PSA_SUCCESS;
}

static uint8_t start_image(void) {
    const uint8_t* p = transfer.prefix;
    if (memcmp(p, "K01OTA1", 8) || memcmp(p + 8, "S3-ZERO-K01", 12) || load32(p + 20) != 2)
        return FORMAT;
    transfer.release = load32(p + 24);
    transfer.length = load32(p + 28);
    if (transfer.release <= K01_RELEASE || transfer.release > 999)
        return VERSION;
    const esp_partition_t* running = esp_ota_get_running_partition();
    transfer.slot = esp_ota_get_next_update_partition(running);
    if (!running || !transfer.slot || transfer.slot->address == running->address ||
        transfer.slot->subtype != (running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0
                                       ? ESP_PARTITION_SUBTYPE_APP_OTA_1
                                       : ESP_PARTITION_SUBTYPE_APP_OTA_0) ||
        transfer.length < 1024 || transfer.length > transfer.slot->size)
        return FORMAT;
    if (!authenticate())
        return SIGNATURE;
    if (esp_ota_begin(transfer.slot, OTA_WITH_SEQUENTIAL_WRITES, &transfer.handle) != ESP_OK)
        return FLASH;
    transfer.started = true;
    return OK;
}

static uint8_t append(const job_t* j) {
    size_t pos = 0;
    if (transfer.received < PREFIX) {
        size_t n = PREFIX - transfer.received;
        if (n > j->size)
            n = j->size;
        memcpy(transfer.prefix + transfer.received, j->data, n);
        transfer.received += n;
        pos = n;
        if (transfer.received == PREFIX) {
            uint8_t err = start_image();
            if (err)
                return err;
        }
    }
    if (transfer.received + j->size - pos > PREFIX + transfer.length)
        return FORMAT;
    while (pos < j->size) {
        size_t n = BLOCK - transfer.used;
        if (n > j->size - pos)
            n = j->size - pos;
        memcpy(transfer.page + transfer.used, j->data + pos, n);
        pos += n;
        transfer.received += n;
        transfer.used += n;
        if (transfer.used == BLOCK || transfer.received == PREFIX + transfer.length) {
            if (esp_ota_write(transfer.handle, transfer.page, transfer.used) != ESP_OK)
                return FLASH;
            transfer.used = 0;
        }
    }
    return OK;
}

static uint8_t finish_image(void) {
    if (!transfer.started || transfer.received != PREFIX + transfer.length || transfer.used)
        return FORMAT;
    transfer.started = false;
    if (esp_ota_end(transfer.handle) != ESP_OK)
        return FLASH;
    esp_app_desc_t desc;
    char version[16];
    snprintf(version, sizeof(version), "%u.%02u-usb", (unsigned)transfer.release / 100,
             (unsigned)transfer.release % 100);
    if (esp_ota_get_partition_description(transfer.slot, &desc) != ESP_OK ||
        strncmp(desc.project_name, "xingtun_k01_uac", sizeof(desc.project_name)) ||
        strncmp(desc.version, version, sizeof(desc.version)))
        return VERSION;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    uint8_t digest[32];
    size_t size;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS)
        return DIGEST;
    for (uint32_t off = 0; off < transfer.length; off += BLOCK) {
        size_t n = transfer.length - off;
        if (n > BLOCK)
            n = BLOCK;
        if (esp_partition_read(transfer.slot, off, transfer.page, n) != ESP_OK ||
            psa_hash_update(&op, transfer.page, n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return FLASH;
        }
    }
    if (psa_hash_finish(&op, digest, sizeof(digest), &size) != PSA_SUCCESS ||
        size != sizeof(digest) || memcmp(digest, transfer.prefix + 32, size)) {
        psa_hash_abort(&op);
        return DIGEST;
    }
    return esp_ota_set_boot_partition(transfer.slot) == ESP_OK ? OK : FLASH;
}

static void publish(result_t r) {
    portENTER_CRITICAL(&mux);
    result = r;
    portEXIT_CRITICAL(&mux);
}

static void worker(void* arg) {
    for (;;) {
        job_t j;
        const bool got = xQueueReceive(jobs, &j, pdMS_TO_TICKS(15000)) == pdTRUE;
        result_t r = snapshot();
        if (!got && r.state != RX)
            continue;
        // An old packet can cross the receive timeout on the other CPU.
        if (got && j.op != BEGIN && j.op != SAVE &&
            (r.state != RX || j.session != r.session || (j.op != CANCEL && j.offset != r.offset))) {
            atomic_store(&queued, false);
            continue;
        }
        if (!got) {
            r.error = TIMEOUT;
        } else if (j.op == BEGIN || j.op == SAVE) {
            r.session = j.session;
            r.offset = 0;
            r.error = OK;
            if (j.op == SAVE) {
                if (!r.storage || !save_settings(&j, &r)) {
                    r.error = STORAGE;
                } else {
                    r.saved = j.settings;
                    r.mix = j.mix;
                    r.state = SAVED;
                }
            } else {
                memset(&transfer, 0, sizeof(transfer));
                r.state = RX;
            }
        } else if (j.op == CANCEL) {
            r.error = CANCELLED;
        } else if (j.op == DATA) {
            r.error = append(&j);
            r.offset = transfer.received;
        } else {
            r.state = VERIFY;
            publish(r);
            r.error = finish_image();
            if (!r.error) {
                r.state = RESTART;
                publish(r);
                vTaskDelay(pdMS_TO_TICKS(700));
                tud_disconnect();
                vTaskDelay(pdMS_TO_TICKS(150));
                esp_restart();
            }
        }
        if (r.error) {
            if (transfer.started) {
                esp_ota_abort(transfer.handle);
                transfer.started = false;
            }
            r.state = FAILED;
        }
        publish(r);
        atomic_store(&queued, false);
        if (r.state != RX)
            atomic_store(&locked, false);
    }
}

void k01_update_init(k01_tuning_t* t) {
    crypto_ready = psa_crypto_init() == PSA_SUCCESS;
    result.storage = restore(t);
    jobs = xQueueCreate(1, sizeof(job_t));
    ESP_ERROR_CHECK(jobs ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(worker, "usb_update", 12288, NULL, 5, NULL) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
