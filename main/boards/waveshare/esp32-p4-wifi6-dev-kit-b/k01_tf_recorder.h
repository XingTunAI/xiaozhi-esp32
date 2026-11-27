#pragma once

#include <dirent.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "board_peripherals.h"
#include "k01_capture.h"
#include "settings.h"

// Offline K01 four-mic recorder for field tests without a usable network (2026-11-20).
// NVS p4_audio/tf4 = 1 ("p4 tf4 on"): every power-on records MIC1..MIC4 (16 kHz, 16-bit,
// interleaved, same order as the Voice Lab four-mic evidence) to a new /sdcard/K01TF/K01_NNNN.WAV
// until the BOOT key (GPIO35, free because Ethernet is not started in this mode) is pressed: the
// file is then closed cleanly and power can be removed a few seconds later. The board has no user
// LED or speaker. Pulling power while recording corrupted the FAT entry on a cheap card twice
// (2026-11-20), so metadata is touched as little as possible: fsync every 2 s, header every 30 s
// (every commit during the first 30 s), status file every 30 s. While active, the Voice Lab capture
// path refuses K01 so the two never share the ES7210/I2S. "p4 tf4 off" closes the file and reboots.
inline std::atomic<bool> board_tf4_active{false};

namespace k01tf {
constexpr char kTag[] = "K01TF";
constexpr char kDir[] = "/sdcard/K01TF";
constexpr size_t kFrameBytes = k01::kFrame * k01::kSlots * sizeof(int16_t);  // 20 ms, 2560 B
constexpr size_t kBufferBytes = 400 * kFrameBytes;                            // 8 s in PSRAM
constexpr size_t kChunkBytes = 25 * kFrameBytes;                              // 0.5 s per write
constexpr uint32_t kBytesPerSecond = k01::kRate * k01::kSlots * sizeof(int16_t);
// Data written since the last successful fsync, kept so a transient card error can be
// repaired by reopening the file and rewriting it (this board shows sporadic CRC errors).
constexpr size_t kPendingBytes = 4 * kBytesPerSecond;

struct State {
    StreamBufferHandle_t buffer = nullptr;
    StaticStreamBuffer_t buffer_struct{};
    uint8_t* storage = nullptr;
    uint8_t* chunk = nullptr;
    uint8_t* pending = nullptr;
    int16_t frame[k01::kFrame * k01::kSlots] = {};
    int gain_tenths = k01::kDefaultGainTenths;
    K01Capture capture;
    std::atomic<bool> capturing{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> closed{false};
    std::atomic<uint32_t> captured_frames{0};
    std::atomic<uint32_t> dropped_frames{0};
    std::atomic<uint32_t> data_bytes{0};
    std::atomic<uint32_t> max_write_ms{0};
    std::atomic<uint32_t> recoveries{0};
    std::atomic<uint32_t> lost_bytes{0};
    std::string path;
    std::string error;
};
inline State* state = nullptr;

inline bool Enabled() {
    Settings settings("p4_audio");
    return settings.GetInt("tf4", 0) == 1;
}

inline void SetEnabled(bool enabled) {
    Settings settings("p4_audio", true);
    settings.SetInt("tf4", enabled ? 1 : 0);
}

inline void PutLe(uint8_t* p, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i)
        p[i] = static_cast<uint8_t>(v >> (8 * i));
}

inline bool WriteHeader(int fd, uint32_t data_bytes) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    PutLe(h + 4, 36 + data_bytes, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    PutLe(h + 16, 16, 4);
    PutLe(h + 20, 1, 2);  // PCM
    PutLe(h + 22, k01::kSlots, 2);
    PutLe(h + 24, k01::kRate, 4);
    PutLe(h + 28, kBytesPerSecond, 4);
    PutLe(h + 32, k01::kSlots * sizeof(int16_t), 2);
    PutLe(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    PutLe(h + 40, data_bytes, 4);
    return lseek(fd, 0, SEEK_SET) == 0 && write(fd, h, sizeof(h)) == static_cast<int>(sizeof(h));
}

inline bool WriteAll(int fd, const uint8_t* data, size_t n) {
    while (n > 0) {
        const int w = write(fd, data, n);
        if (w <= 0)
            return false;
        data += w;
        n -= w;
    }
    return true;
}

inline std::string NextPath() {
    int last = 0;
    if (DIR* dir = opendir(kDir)) {
        while (dirent* entry = readdir(dir)) {
            int n = 0;
            if (sscanf(entry->d_name, "K01_%4d.WAV", &n) == 1 && n > last)
                last = n;
        }
        closedir(dir);
    }
    char path[48];
    snprintf(path, sizeof(path), "%s/K01_%04d.WAV", kDir, last + 1);
    return path;
}

inline void WriteStatus(const char* note) {
    auto* s = state;
    if (s->path.empty())
        return;
    std::string txt = s->path.substr(0, s->path.size() - 4) + ".TXT";
    if (FILE* f = fopen(txt.c_str(), "w")) {
        fprintf(f,
                "file=%s\nformat=wav 16000 Hz 16-bit 4ch, channels MIC1 MIC2 MIC3 MIC4\n"
                "pga_db=%d.%d\nseconds=%.1f\nframes=%lu\ndropped_frames=%lu\nmax_write_ms=%lu\n"
                "card_error_recoveries=%lu\nlost_seconds=%.2f\nstate=%s\n",
                s->path.c_str(), s->gain_tenths / 10, s->gain_tenths % 10,
                s->data_bytes.load() / static_cast<double>(kBytesPerSecond),
                static_cast<unsigned long>(s->captured_frames.load()),
                static_cast<unsigned long>(s->dropped_frames.load()),
                static_cast<unsigned long>(s->max_write_ms.load()),
                static_cast<unsigned long>(s->recoveries.load()),
                s->lost_bytes.load() / static_cast<double>(kBytesPerSecond), note);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
}

inline void CaptureTask(void*) {
    auto* s = state;
    while (!s->capture.Start(1, s->gain_tenths)) {
        ESP_LOGE(kTag, "K01 capture start failed; retrying in 1 s");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s->capturing = true;
    while (!s->stop_requested.load()) {
        if (!s->capture.Fetch(s->frame, k01::kFrame, k01::kSlots))
            continue;  // partial frame or transient read error; Fetch keeps the remainder
        // Whole frames only: a partial send would shift the channel interleave.
        if (xStreamBufferSpacesAvailable(s->buffer) >= kFrameBytes &&
            xStreamBufferSend(s->buffer, s->frame, kFrameBytes, 0) == kFrameBytes)
            s->captured_frames.fetch_add(1);
        else
            s->dropped_frames.fetch_add(1);
    }
    s->capture.Stop();
    s->capturing = false;
    vTaskDelete(nullptr);
}

// Makes everything up to data_bytes durable: header + fsync, or on any card error reopen the
// file and rewrite the unsynced tail from `pending`. Returns false only if that also failed.
// The header is rewritten only when asked (every 30 s and at close): seeking from offset 0
// back to the end walks the whole FAT chain, which grows with the file. fsync alone already
// commits the file size in the directory entry, so a power cut keeps the data; a stale
// header length is fixed on the PC from the file size.
inline bool Commit(int& fd, uint32_t& synced, uint32_t& data_bytes, size_t& pending_len,
                   bool write_ok, bool header) {
    auto* s = state;
    if (write_ok && fd >= 0 && (!header || WriteHeader(fd, data_bytes)) && fsync(fd) == 0) {
        synced = data_bytes;
        pending_len = 0;
        return true;
    }
    ESP_LOGW(kTag, "TF card error at %.1f s (errno %d); reopening and rewriting %u bytes",
             data_bytes / static_cast<double>(kBytesPerSecond), errno,
             static_cast<unsigned>(pending_len));
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (fd >= 0)
            close(fd);
        vTaskDelay(pdMS_TO_TICKS(200 * (attempt + 1)));
        fd = open(s->path.c_str(), O_RDWR);
        if (fd < 0)
            continue;
        const off_t at = 44 + synced;
        if (lseek(fd, at, SEEK_SET) == at && WriteAll(fd, s->pending, pending_len) &&
            WriteHeader(fd, synced + pending_len) && fsync(fd) == 0) {
            synced += pending_len;
            data_bytes = synced;
            pending_len = 0;
            s->recoveries.fetch_add(1);
            ESP_LOGI(kTag, "TF card error recovered (attempt %d)", attempt + 1);
            return true;
        }
    }
    return false;
}

inline void WriterTask(void*) {
    auto* s = state;
    // The peripheral task mounts the card after Ethernet and USB init (a few seconds).
    for (int i = 0;; ++i) {
        if (GetBoardPeripheralStatus().storage.find("已挂载") == 0)
            break;
        if (i % 10 == 0)
            ESP_LOGW(kTag, "Waiting for TF card: %s", GetBoardPeripheralStatus().storage.c_str());
        if (i >= 60) {
            s->error = "no TF card";
            ESP_LOGE(kTag, "TF card not mounted after 60 s; offline recording not started");
            board_tf4_active = false;
            s->closed = true;
            vTaskDelete(nullptr);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    int fd = -1;
    for (int attempt = 0; attempt < 5 && fd < 0; ++attempt) {
        if (mkdir(kDir, 0775) != 0 && errno != EEXIST)
            ESP_LOGW(kTag, "mkdir %s failed: errno %d (%s)", kDir, errno, strerror(errno));
        s->path = NextPath();
        fd = open(s->path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0664);
        if (fd >= 0 && (!WriteHeader(fd, 0) || fsync(fd) != 0)) {
            close(fd);
            fd = -1;
        }
        if (fd < 0) {
            ESP_LOGW(kTag, "Cannot create %s: errno %d (%s); retrying", s->path.c_str(), errno,
                     strerror(errno));
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
    if (fd < 0 || xTaskCreate(CaptureTask, "k01tf_cap", 4096, nullptr, 8, nullptr) != pdPASS) {
        s->error = "cannot create file";
        ESP_LOGE(kTag, "Offline recording not started");
        if (fd >= 0)
            close(fd);
        board_tf4_active = false;
        s->closed = true;
        vTaskDelete(nullptr);
    }
    ESP_LOGI(kTag, "Offline four-mic recording to %s, PGA %d.%d dB", s->path.c_str(),
             s->gain_tenths / 10, s->gain_tenths % 10);
    uint32_t data_bytes = 0;
    uint32_t synced = 0;
    size_t pending_len = 0;
    bool write_ok = true;
    int64_t last_sync = esp_timer_get_time();
    int64_t last_log = last_sync;
    int64_t last_header = last_sync;
    int64_t last_status = 0;
    while (true) {
        const bool stopping = s->stop_requested.load() && !s->capturing.load();
        const size_t n = xStreamBufferReceive(s->buffer, s->chunk, kChunkBytes, pdMS_TO_TICKS(200));
        const int64_t t0 = esp_timer_get_time();
        if (n > 0) {
            if (pending_len + n > kPendingBytes) {
                // Only if the card stalls for seconds: give up the unsynced tail, keep recording.
                s->lost_bytes.fetch_add(pending_len);
                ESP_LOGE(kTag, "Unsynced tail overflow; %u bytes lost", static_cast<unsigned>(pending_len));
                data_bytes = synced;
                pending_len = 0;
            }
            memcpy(s->pending + pending_len, s->chunk, n);
            pending_len += n;
            const off_t at = 44 + data_bytes;
            if (write_ok)
                write_ok = fd >= 0 && lseek(fd, at, SEEK_SET) == at && WriteAll(fd, s->chunk, n);
            data_bytes += n;
        }
        const int64_t now = esp_timer_get_time();
        if (now - last_sync >= 2000000 || !write_ok || (stopping && n == 0)) {
            last_sync = now;
            const bool header = stopping || now - last_header >= 30000000 ||
                                data_bytes < 30 * kBytesPerSecond;
            if (header)
                last_header = now;
            if (!Commit(fd, synced, data_bytes, pending_len, write_ok, header)) {
                // Give up this stretch of audio; later audio continues in the same file.
                s->lost_bytes.fetch_add(pending_len);
                s->error = "card error";
                ESP_LOGE(kTag, "TF card error not recovered; %u bytes lost",
                         static_cast<unsigned>(pending_len));
                data_bytes = synced;
                pending_len = 0;
                if (fd < 0)
                    fd = open(s->path.c_str(), O_RDWR);
            }
            write_ok = fd >= 0;
            s->data_bytes = synced;
            if (stopping || last_status == 0 || now - last_status >= 30000000) {
                last_status = now;
                WriteStatus(stopping ? "closed (BOOT key)" : "recording");
            }
        }
        const uint32_t ms = static_cast<uint32_t>((esp_timer_get_time() - t0) / 1000);
        if (ms > s->max_write_ms.load())
            s->max_write_ms = ms;
        if (now - last_log >= 10000000) {
            last_log = now;
            ESP_LOGI(kTag,
                     "%s: %.1f s, dropped_frames=%lu, recoveries=%lu, lost=%.2f s, buffered=%u B, "
                     "max_write_ms=%lu",
                     s->path.c_str(), s->data_bytes.load() / static_cast<double>(kBytesPerSecond),
                     static_cast<unsigned long>(s->dropped_frames.load()),
                     static_cast<unsigned long>(s->recoveries.load()),
                     s->lost_bytes.load() / static_cast<double>(kBytesPerSecond),
                     static_cast<unsigned>(xStreamBufferBytesAvailable(s->buffer)),
                     static_cast<unsigned long>(s->max_write_ms.load()));
        }
        if (stopping && n == 0)
            break;
    }
    if (fd >= 0)
        close(fd);
    ESP_LOGI(kTag, "Closed %s: %.1f s, dropped_frames=%lu; safe to remove power", s->path.c_str(),
             s->data_bytes.load() / static_cast<double>(kBytesPerSecond),
             static_cast<unsigned long>(s->dropped_frames.load()));
    board_tf4_active = false;
    s->closed = true;
    vTaskDelete(nullptr);
}

// BOOT key (active low, external pull-up and ESD diode on the board): a press of at least
// 100 ms closes the recording. Polled, so no ISR service is needed.
inline void ButtonTask(void*) {
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << GPIO_NUM_35;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);
    int held_ms = 0;
    while (state && !state->closed.load()) {
        held_ms = gpio_get_level(GPIO_NUM_35) == 0 ? held_ms + 20 : 0;
        if (held_ms >= 100 && !state->stop_requested.load()) {
            ESP_LOGI(kTag, "BOOT key: closing the recording");
            state->stop_requested = true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelete(nullptr);
}

// Called once from the board after peripherals start. Needs the K01 USB layout (source = K01).
inline void StartIfEnabled(bool k01_layout, int gain_tenths) {
    if (state || !Enabled())
        return;
    if (!k01_layout) {
        ESP_LOGE(kTag, "tf4 is on but the audio source is not K01 ('p4 audio k01' first)");
        return;
    }
    auto* s = new State();
    s->gain_tenths = k01::ValidGain(gain_tenths) ? gain_tenths : k01::kDefaultGainTenths;
    s->storage = static_cast<uint8_t*>(
        heap_caps_malloc(kBufferBytes + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s->chunk = static_cast<uint8_t*>(heap_caps_malloc(kChunkBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s->pending = static_cast<uint8_t*>(heap_caps_malloc(kPendingBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s->storage && s->chunk && s->pending)
        s->buffer = xStreamBufferCreateStatic(kBufferBytes, 1, s->storage, &s->buffer_struct);
    if (!s->buffer) {
        ESP_LOGE(kTag, "Cannot allocate the 8 s PSRAM buffer");
        return;
    }
    state = s;
    board_tf4_active = true;  // set before any Voice Lab recording can start K01
    if (xTaskCreate(WriterTask, "k01tf_wr", 6144, nullptr, 5, nullptr) != pdPASS) {
        ESP_LOGE(kTag, "Cannot create writer task");
        board_tf4_active = false;
        return;
    }
    if (xTaskCreate(ButtonTask, "k01tf_key", 3072, nullptr, 4, nullptr) != pdPASS)
        ESP_LOGE(kTag, "Cannot create BOOT key task; stop by power only");
}

// "p4 tf4 on|off|status"
inline bool HandleCommand(const std::string& command) {
    if (command.compare(0, 6, "p4 tf4") != 0)
        return false;
    if (command == "p4 tf4 on") {
        SetEnabled(true);
        ESP_LOGI(kTag, "tf4 on: every power-on records four mics to TF; restarting in 1 s");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    } else if (command == "p4 tf4 off") {
        SetEnabled(false);
        if (state && !state->closed.load()) {
            state->stop_requested = true;
            for (int i = 0; i < 50 && !state->closed.load(); ++i)
                vTaskDelay(pdMS_TO_TICKS(100));
        }
        ESP_LOGI(kTag, "tf4 off: file closed; restarting in 1 s");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    } else if (command.compare(0, 10, "p4 tf4 sd ") == 0) {
        int khz = 0, width = 0;
        if (sscanf(command.c_str() + 10, "%d %d", &khz, &width) == 2 && khz >= 0 && khz <= 50000 &&
            (width == 1 || width == 4)) {
            {
                Settings settings("p4_audio", true);
                settings.SetInt("sd_khz", khz);
                settings.SetInt("sd_width", width);
            }
            ESP_LOGI(kTag, "TF bus set to %d kHz (0 = default), %d-bit; restarting in 1 s", khz, width);
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
        ESP_LOGW(kTag, "Usage: p4 tf4 sd <kHz 0-50000, 0 = default> <1|4>");
    } else if (command == "p4 tf4 status") {
        if (!state) {
            ESP_LOGI(kTag, "tf4 %s, not running", Enabled() ? "on" : "off");
        } else {
            ESP_LOGI(kTag, "tf4 %s: %s %.1f s, frames=%lu dropped=%lu max_write_ms=%lu error=%s",
                     Enabled() ? "on" : "off", state->path.c_str(),
                     state->data_bytes.load() / static_cast<double>(kBytesPerSecond),
                     static_cast<unsigned long>(state->captured_frames.load()),
                     static_cast<unsigned long>(state->dropped_frames.load()),
                     static_cast<unsigned long>(state->max_write_ms.load()),
                     state->error.empty() ? "-" : state->error.c_str());
        }
    } else {
        ESP_LOGW(kTag, "Usage: p4 tf4 on | off | status");
    }
    return true;
}
}  // namespace k01tf
