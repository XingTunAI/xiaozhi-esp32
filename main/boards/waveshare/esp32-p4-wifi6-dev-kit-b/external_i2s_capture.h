#pragma once

#include <driver/i2s_std.h>
#include <esp_log.h>
#include <esp_afe_sr_iface.h>
#include <esp_afe_sr_models.h>
#include <vector>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

// Serialized by UsbCaptureCodec::capture_mutex_. Stereo bypasses mono AFE.
class ExternalI2sCapture {
public:
    ~ExternalI2sCapture() {
        Stop();
        if (rx_)
            i2s_del_channel(rx_);
    }

    void Stop() {
        if (rx_) {
            if (running_)
                i2s_channel_disable(rx_);
            if (!prepared_) {
                i2s_del_channel(rx_);
                rx_ = nullptr;
            }
        }
        if (afe_data_) {
            afe_->destroy(afe_data_);
            afe_data_ = nullptr;
        }
        feed_used_ = 0;
        running_ = failed_ = false;
        raw_bytes_ = pending_count_ = 0;
    }

    bool Fetch(int16_t* output, size_t count, int channel, bool enhance = false) {
        if (failed_ || count == 0 || count > (channel == 2 ? 640u : 320u) || channel < 0 || channel > 2 ||
            (channel == 2 && (count % 2 != 0 || enhance)))
            return false;
        if (!running_ && !Start(channel, enhance))
            return false;
        // At most one 20 ms block/read per call; partial reads survive timeouts.
        if (pending_count_ < count) {
            size_t got = 0;
            auto err = i2s_channel_read(rx_, reinterpret_cast<uint8_t*>(raw_.data()) + raw_bytes_,
                                        sizeof(raw_) - raw_bytes_, &got, 100);
            raw_bytes_ += got;
            if (overflows_.load() != 0)
                return Fail("DMA overflow; recording has a gap");
            if (err != ESP_OK && err != ESP_ERR_TIMEOUT)
                return Fail("I2S read failed");
            if (raw_bytes_ != sizeof(raw_)) {
                if (++timeouts_ % 10 == 1)
                    ESP_LOGW("P4ExtI2s", "Waiting for external clocks/data: %u/%u bytes",
                             unsigned(raw_bytes_), unsigned(sizeof(raw_)));
                return false;
            }
            raw_bytes_ = 0;
            for (size_t i = 0; i < mono_.size(); ++i) {
                for (int c = 0; c < 2; ++c) {
                    const int32_t sample = raw_[2 * i + c];
                    energy_[c] += int64_t(sample) * sample;
                    peak_[c] = std::max(peak_[c], sample < 0 ? -sample : sample);
                }
                mono_[i] = raw_[2 * i + (channel_ == 2 ? 0 : channel_)];
            }
            frames_ += mono_.size();
            if (frames_ >= 16000) {
                ESP_LOGI("P4ExtI2s",
                         "16k stereo: L ms=%llu peak=%ld R ms=%llu peak=%ld slot=%d ovf=%lu",
                         (unsigned long long)(energy_[0] / frames_), (long)peak_[0],
                         (unsigned long long)(energy_[1] / frames_), (long)peak_[1], channel_,
                         (unsigned long)overflows_.load());
                frames_ = 0;
                energy_ = {};
                peak_ = {};
            }
            if (channel_ == 2) {
                std::copy(raw_.begin(), raw_.end(), pending_.begin() + pending_count_);
                pending_count_ += raw_.size();
            } else if (afe_data_) {
                for (auto sample : mono_) {
                    feed_[feed_used_++] = sample;
                    if (feed_used_ == feed_.size()) {
                        const int fed = afe_->feed(afe_data_, feed_.data());
                        if (fed <= 0)
                            return Fail("AFE rejected input chunk");
                        afe_buffered_samples_ += feed_.size();
                        if (afe_feed_calls_++ == 0)
                            ESP_LOGI("P4ExtI2s", "AFE first feed: samples=%u returned=%d",
                                     unsigned(feed_.size()), fed);
                        feed_used_ = 0;
                    }
                }
                // sr_rb_read consumes a short read even when fetch reports failure.
                // Never fetch until a complete output chunk has been fed.
                const bool ready = afe_buffered_samples_ >= afe_fetch_samples_;
                auto* result = ready ? afe_->fetch_with_delay(afe_data_, 1) : nullptr;
                if (ready && (!result || result->ret_value != ESP_OK))
                    return Fail("AFE failed to fetch a fully fed chunk");
                if (result && result->ret_value == ESP_OK && result->data_size > 0) {
                    if (!result->data || result->data_size % sizeof(int16_t) != 0)
                        return Fail("Invalid AFE output buffer");
                    const size_t n = result->data_size / sizeof(int16_t);
                    if (n != afe_fetch_samples_ || n > afe_buffered_samples_)
                        return Fail("AFE output sample accounting mismatch");
                    afe_buffered_samples_ -= n;
                    if (afe_fetch_calls_++ == 0)
                        ESP_LOGI("P4ExtI2s", "AFE first output: samples=%u feeds=%lu",
                                 unsigned(n), (unsigned long)afe_feed_calls_);
                    if (n > pending_.size() - pending_count_)
                        return Fail("AFE output capacity exceeded");
                    std::copy_n(result->data, n, pending_.data() + pending_count_);
                    pending_count_ += n;
                }
            } else {
                std::copy(mono_.begin(), mono_.end(), pending_.begin() + pending_count_);
                pending_count_ += mono_.size();
            }
        }
        if (pending_count_ < count)
            return false;
        std::copy_n(pending_.data(), count, output);
        pending_count_ -= count;
        std::memmove(pending_.data(), pending_.data() + count, pending_count_ * sizeof(int16_t));
        return true;
    }

private:
    bool Fail(const char* reason) {
        ESP_LOGE("P4ExtI2s", "%s; no USB fallback, retry in next recording", reason);
        Stop();
        failed_ = true;
        return false;
    }

public:
    // Reserve DMA before network/storage allocations; leave RX disabled until recording.
    bool Prepare() {
        if (prepared_)
            return true;
        i2s_chan_config_t channel_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
        channel_cfg.dma_desc_num = 8;
        channel_cfg.dma_frame_num = 240;
        if (i2s_new_channel(&channel_cfg, nullptr, &rx_) != ESP_OK)
            return Fail("Cannot allocate I2S0 RX");
        i2s_event_callbacks_t callbacks{};
        callbacks.on_recv_q_ovf = [](i2s_chan_handle_t, i2s_event_data_t*, void* ctx) {
            static_cast<ExternalI2sCapture*>(ctx)->overflows_.fetch_add(1);
            return false;
        };
        if (i2s_channel_register_event_callback(rx_, &callbacks, this) != ESP_OK)
            return Fail("Cannot register DMA diagnostics");
        i2s_std_config_t cfg{};
        cfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000);
        cfg.slot_cfg =
            I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
        cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
        cfg.gpio_cfg.bclk = GPIO_NUM_2;
        cfg.gpio_cfg.ws = GPIO_NUM_6;
        cfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
        cfg.gpio_cfg.din = GPIO_NUM_3;
        if (i2s_channel_init_std_mode(rx_, &cfg) != ESP_OK)
            return Fail("Cannot configure I2S slave");
        prepared_ = true;
        ESP_LOGI("P4ExtI2s", "I2S0 RX DMA reserved; retained between recordings");
        return true;
    }

private:
    bool Start(int channel, bool enhance) {
        afe_feed_calls_ = afe_fetch_calls_ = 0;
        afe_buffered_samples_ = 0;
        if (enhance) {
            auto* cfg = afe_config_init("M", nullptr, AFE_TYPE_SR, AFE_MODE_LOW_COST);
            if (!cfg) return Fail("Cannot allocate AFE config");
            cfg->aec_init = false;
            cfg->se_init = false;
            cfg->ns_init = true;
            cfg->afe_ns_mode = AFE_NS_MODE_WEBRTC;
            cfg->vad_init = false;
            cfg->wakenet_init = false;
            cfg->agc_init = false;
            cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
            cfg->afe_ringbuf_size = 10;
            afe_ = esp_afe_handle_from_config(cfg);
            afe_data_ = afe_ ? afe_->create_from_config(cfg) : nullptr;
            afe_config_free(cfg);
            if (!afe_data_) return Fail("Cannot allocate AFE");
            const int chunk = afe_->get_feed_chunksize(afe_data_);
            if (chunk <= 0 || chunk > 2048 || afe_->get_feed_channel_num(afe_data_) != 1)
                return Fail("Unsupported AFE input shape");
            const int fetch_chunk = afe_->get_fetch_chunksize(afe_data_);
            if (fetch_chunk <= 0 || fetch_chunk > 1728)
                return Fail("Unsupported AFE output shape");
            ESP_LOGI("P4ExtI2s", "AFE chunks: feed=%d fetch=%d; bounded fetch wait=1 tick",
                     chunk, fetch_chunk);
            afe_fetch_samples_ = fetch_chunk;
            feed_.resize(chunk);
            feed_used_ = 0;
            ESP_LOGI("P4ExtI2s", "Experimental mono AFE: WebRTC NS, no AEC/AGC/dual-mic SE");
        }
        if (!Prepare())
            return false;
        channel_ = channel;
        overflows_ = 0;
        timeouts_ = frames_ = 0;
        energy_ = {};
        peak_ = {};
        if (i2s_channel_enable(rx_) != ESP_OK)
            return Fail("Cannot enable I2S RX");
        running_ = true;
        ESP_LOGI("P4ExtI2s",
                 "SLAVE BCLK=2 WS=6 DIN=3; expected 16000Hz stereo PCM16 Philips; output selected slot or interleaved L+R "
                 "slot=%d; no resampling/gain",
                 channel_);
        return true;
    }

    const esp_afe_sr_iface_t* afe_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    std::vector<int16_t> feed_;
    size_t feed_used_ = 0;
    size_t afe_buffered_samples_ = 0, afe_fetch_samples_ = 0;
    uint32_t afe_feed_calls_ = 0, afe_fetch_calls_ = 0;
    i2s_chan_handle_t rx_ = nullptr;
    bool running_ = false, failed_ = false, prepared_ = false;
    int channel_ = 0;
    std::atomic<uint32_t> overflows_{0};
    uint32_t timeouts_ = 0, frames_ = 0;
    std::array<uint64_t, 2> energy_{};
    std::array<int32_t, 2> peak_{};
    std::array<int16_t, 640> raw_{};
    std::array<int16_t, 320> mono_{};
    std::array<int16_t, 2048> pending_{};
    size_t raw_bytes_ = 0, pending_count_ = 0;
};
