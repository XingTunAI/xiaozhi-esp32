#include "counter_gallery.h"
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <mutex>
#include "counter_ble.h"
#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "voice_lab_client.h"

namespace {
using namespace counter_gallery;
std::mutex mutex;
std::shared_ptr<const CounterGallery> active;
uint8_t* incoming = nullptr;
size_t expected = 0, received = 0;
uint32_t checksum = 0, epoch = 0;
uint8_t state = 0;  // 0 receiving, 1 saving, 2 saved; 3..8 errors.
bool worker_busy = false;
TaskHandle_t worker = nullptr;
int64_t last_chunk_us = 0;
int bank = -1;
const char* paths[] = {"/sdcard/gallery0.bin", "/sdcard/gallery1.bin"};

bool DecodeJpeg(const uint8_t* source, size_t size, lv_image_dsc_t& image) {
    jpeg_decode_picture_info_t info{};
    if (jpeg_decoder_get_info(source, size, &info) != ESP_OK || info.width != 1280 ||
        info.height != 720 || info.sample_method == JPEG_DOWN_SAMPLING_GRAY)
        return false;
    jpeg_decode_engine_cfg_t engine_config{};
    engine_config.timeout_ms = 1000;
    jpeg_decoder_handle_t engine = nullptr;
    if (jpeg_new_decoder_engine(&engine_config, &engine) != ESP_OK)
        return false;
    jpeg_decode_memory_alloc_cfg_t tx_config{}, rx_config{};
    tx_config.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER;
    rx_config.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
    size_t input_size = 0, output_size = 0;
    constexpr size_t pixels_size = 1280 * 720 * 2;
    auto* input = static_cast<uint8_t*>(jpeg_alloc_decoder_mem(size, &tx_config, &input_size));
    auto* pixels =
        static_cast<uint8_t*>(jpeg_alloc_decoder_mem(pixels_size, &rx_config, &output_size));
    bool ok = false;
    if (input && pixels && input_size >= size && output_size >= pixels_size) {
        memcpy(input, source, size);
        jpeg_decode_cfg_t config{};
        config.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
        config.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
        uint32_t written = 0;
        ok = jpeg_decoder_process(engine, &config, input, size, pixels, output_size, &written) ==
                 ESP_OK &&
             written == pixels_size;
    }
    jpeg_del_decoder_engine(engine);
    heap_caps_free(input);
    if (!ok) {
        heap_caps_free(pixels);
        return false;
    }
    image.header.magic = LV_IMAGE_HEADER_MAGIC;
    image.header.cf = LV_COLOR_FORMAT_RGB565;
    image.header.w = 1280;
    image.header.h = 720;
    image.header.stride = 2560;
    image.data_size = pixels_size;
    image.data = pixels;
    return true;
}

std::shared_ptr<CounterGallery> Decode(const uint8_t* bytes, size_t size, uint32_t crc) {
    Manifest m;
    if (Crc(bytes, size) != crc || !Parse(bytes, size, m))
        return {};
    auto gallery = std::make_shared<CounterGallery>();
    gallery->manifest = m;
    for (unsigned i = 0; i < m.count; ++i) {
        if (!DecodeJpeg(bytes + m.offsets[i], m.lengths[i], gallery->images[i]))
            return {};
    }
    return gallery;
}

bool Restore() {
    bool attempted = false;
    VoiceLabClient::GetInstance().MaintainRecordingStorage(
        [&]() {
            struct stat info{};
            if (stat("/sdcard", &info) != 0)
                return false;
            attempted = true;
            nvs_handle_t handle;
            if (nvs_open("counter_gallery", NVS_READONLY, &handle) != ESP_OK)
                return true;
            uint32_t record[3]{};
            size_t length = sizeof(record);
            auto rc = nvs_get_blob(handle, "active_v1", record, &length);
            nvs_close(handle);
            if (rc != ESP_OK || length != sizeof(record) || record[0] > 1 || record[1] < 12 ||
                record[1] > kMaxBytes)
                return true;
            auto* bytes = static_cast<uint8_t*>(heap_caps_malloc(record[1], MALLOC_CAP_SPIRAM));
            if (!bytes)
                return false;
            FILE* file = fopen(paths[record[0]], "rb");
            bool read = file && fread(bytes, 1, record[1], file) == record[1] && fgetc(file) == EOF;
            if (file)
                fclose(file);
            auto gallery = read ? Decode(bytes, record[1], record[2]) : nullptr;
            heap_caps_free(bytes);
            // Preserve the selected bank even on corruption; next save uses the other file.
            std::lock_guard<std::mutex> lock(mutex);
            bank = record[0];
            active = gallery;
            return true;
        },
        false);
    return attempted;
}

uint8_t Persist(const uint8_t* bytes, size_t size, uint32_t crc, uint32_t token,
                const std::shared_ptr<CounterGallery>& gallery) {
    uint8_t result = 7;
    VoiceLabClient::GetInstance().MaintainRecordingStorage(
        [&]() {
            result = 4;
            const int next = bank == 0 ? 1 : 0;
            FILE* file = fopen(paths[next], "wb");
            if (!file)
                return false;
            bool ok = fwrite(bytes, 1, size, file) == size;
            if (fflush(file) != 0 || fsync(fileno(file)) != 0)
                ok = false;
            if (fclose(file) != 0)
                ok = false;
            if (!ok)
                return false;
            // Read-back CRC before activating a durable, complete bundle.
            file = fopen(paths[next], "rb");
            auto* verify = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
            ok = file && verify && fread(verify, 1, size, file) == size &&
                 Crc(verify, size) == crc && fgetc(file) == EOF;
            if (file)
                fclose(file);
            heap_caps_free(verify);
            if (!ok)
                return false;
            std::lock_guard<std::mutex> lock(mutex);
            if (token != epoch || CounterBleApprovalState() != 2) {
                result = 8;
                return false;
            }
            nvs_handle_t handle;
            if (nvs_open("counter_gallery", NVS_READWRITE, &handle) != ESP_OK)
                return false;
            const uint32_t record[] = {uint32_t(next), uint32_t(size), crc};
            auto rc = nvs_set_blob(handle, "active_v1", record, sizeof(record));
            if (rc == ESP_OK)
                rc = nvs_commit(handle);
            nvs_close(handle);
            if (rc != ESP_OK)
                return false;
            bank = next;
            active = gallery;
            // The committed manifest replaces the previous gallery, including an empty one.
            // Never remove the old bank before the new manifest is durable.
            unlink(paths[1 - next]);
            result = 2;
            return true;
        },
        false);
    return result;
}

void Run(void*) {
    bool restored = false;
    for (;;) {
        if (!restored)
            restored = Restore();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        uint8_t* bytes = nullptr;
        size_t size = 0;
        uint32_t crc = 0, token = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state == 1 && incoming) {
                bytes = incoming;
                incoming = nullptr;
                size = expected;
                crc = checksum;
                token = epoch;
            } else if (incoming && esp_timer_get_time() - last_chunk_us > 30000000) {
                heap_caps_free(incoming);
                incoming = nullptr;
                state = 3;
            }
        }
        if (!bytes)
            continue;
        auto gallery = Decode(bytes, size, crc);
        uint8_t result = gallery ? Persist(bytes, size, crc, token, gallery) : 3;
        heap_caps_free(bytes);
        {
            std::lock_guard<std::mutex> lock(mutex);
            worker_busy = false;
            if (token == epoch)
                state = result;
            if (result == 2)
                restored = true;
        }
    }
}
}  // namespace

CounterGallery::~CounterGallery() {
    for (auto& image : images)
        heap_caps_free(const_cast<uint8_t*>(image.data));
}
std::shared_ptr<const CounterGallery> GetCounterGallery() {
    std::lock_guard<std::mutex> lock(mutex);
    return active;
}
void StartCounterGallery() {
    if (!kCounterGalleryTaskEnabled)
        return;
    if (!worker)
        xTaskCreate(Run, "counter_gallery", 8192, nullptr, 1, &worker);
}
void ResetCounterGalleryTransfer() {
    std::lock_guard<std::mutex> lock(mutex);
    ++epoch;
    if (incoming)
        worker_busy = false;
    heap_caps_free(incoming);
    incoming = nullptr;
    expected = received = 0;
    state = 0;
}
void CounterGalleryCommand(uint8_t command, const uint8_t* payload, size_t length, uint8_t* reply) {
    std::lock_guard<std::mutex> lock(mutex);
    uint8_t result = state;
    if (!worker) {
        result = 5;
    } else if (command == 0x30) {
        if (worker_busy)
            result = 6;
        else if (VoiceLabClient::GetInstance().IsRecording())
            result = 7;
        else if (length != 8 || U32(payload) < 12 || U32(payload) > kMaxBytes)
            result = 3;
        else {
            ++epoch;
            heap_caps_free(incoming);
            expected = U32(payload);
            checksum = U32(payload + 4);
            received = 0;
            incoming = static_cast<uint8_t*>(heap_caps_malloc(expected, MALLOC_CAP_SPIRAM));
            state = result = incoming ? 0 : 5;
            last_chunk_us = esp_timer_get_time();
        }
    } else if (command == 0x31) {
        if (!incoming || state != 0 || length <= 4 || U32(payload) != received ||
            length - 4 > expected - received || esp_timer_get_time() - last_chunk_us > 30000000)
            result = 3;
        else {
            memcpy(incoming + received, payload + 4, length - 4);
            received += length - 4;
            last_chunk_us = esp_timer_get_time();
        }
    } else if (command == 0x32) {
        if (length || !incoming || state != 0 || received != expected)
            result = 3;
        else {
            state = result = 1;
            worker_busy = true;
            xTaskNotifyGive(worker);
        }
    } else if (command != 0x33 || length) {
        result = 3;
    }
    reply[0] = result;
    for (int i = 0; i < 4; ++i)
        reply[1 + i] = uint8_t(received >> (8 * i));
}
