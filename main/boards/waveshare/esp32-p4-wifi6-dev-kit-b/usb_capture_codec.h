#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include "audio/audio_codec.h"
#include "board_peripherals.h"
#if CONFIG_P4_EXTERNAL_I2S
#include "external_i2s_capture.h"
#else
#include "pdm_capture.h"
#endif
#include "pdm_pcm_gain.h"
#include "settings.h"

#if CONFIG_P4_EXTERNAL_I2S
inline std::atomic<bool> board_i2s_afe{false};
inline void SelectBoardI2sAfe(bool enabled) {
    Settings settings("p4_audio", true);
    settings.SetBool("i2s_afe", enabled);
    board_i2s_afe.store(enabled);
}
inline std::atomic<bool> board_i2s_selected{true};
inline std::atomic<int> board_i2s_channel{0};
inline void SelectBoardI2s(bool selected, int channel = -1) {
    Settings settings("p4_audio", true);
    if (channel >= 0 && channel <= 2) {
        settings.SetInt("i2s_ch", channel);
        board_i2s_channel.store(channel);
    }
    settings.SetBool("ext_i2s", selected);
    board_i2s_selected.store(selected);
}
#endif

// Preference is latched at the next recording boundary, never mid-stream.
inline std::atomic<bool> board_pdm_selected{false};
inline std::atomic<int> board_pdm_mode{0};
inline std::atomic<int> board_pdm_gain{1};
inline void SelectBoardPdmGain(int gain) {
    if (!PdmPcmGain::Valid(gain))
        return;
    Settings settings("p4_audio", true);
    settings.SetInt("pdm_gain", gain);
    board_pdm_gain.store(gain);
}
inline void SelectBoardPdmMode(int mode) {
    if (mode < 0 || mode > 2)
        return;
    Settings settings("p4_audio", true);
    settings.SetInt("pdm_mode", mode);
    board_pdm_mode.store(mode);
}
inline const char* BoardPdmModeName() {
    const int mode = board_pdm_mode.load();
    return mode == 0 ? "PDM L" : mode == 1 ? "PDM R" : "PDM AFE";
}
inline bool BoardPdmSelected() { return board_pdm_selected.load(); }
inline void SelectBoardPdm(bool pdm) {
#if CONFIG_P4_EXTERNAL_I2S
    // This build must never drive GPIO2 into the external module's BCLK output.
    if (pdm)
        return;
    SelectBoardI2s(false);
#endif
    Settings settings("p4_audio", true);
    settings.SetBool("pdm", pdm);
    board_pdm_selected.store(pdm);
}

inline const char* BoardAudioInputName() {
#if CONFIG_P4_EXTERNAL_I2S
    if (board_i2s_selected.load())
        return board_i2s_channel.load() == 2 ? "I2S L+R" :
               board_i2s_channel.load() == 0 ? "I2S L" : "I2S R";
#endif
    return BoardPdmSelected() ? BoardPdmModeName() : "USB";
}

// Keep onboard prompt playback with session-scoped PDM/USB capture selection.
class UsbCaptureCodec : public AudioCodec {
public:
    explicit UsbCaptureCodec(AudioCodec* playback) : playback_(playback) {
        input_sample_rate_ = 16000;
        output_sample_rate_ = playback_->output_sample_rate();
        duplex_ = true;
        Settings settings("p4_audio");
#if CONFIG_P4_EXTERNAL_I2S
        board_pdm_selected.store(false);
        board_i2s_afe.store(settings.GetBool("i2s_afe", false));
        board_i2s_selected.store(settings.GetBool("ext_i2s", true));
        const int channel = settings.GetInt("i2s_ch", 0);
        board_i2s_channel.store(channel >= 0 && channel <= 2 ? channel : 0);
#else
        board_pdm_selected.store(settings.GetBool("pdm", false));
#endif
        const int mode = settings.GetInt("pdm_mode", 0);
        board_pdm_mode.store(mode >= 0 && mode <= 2 ? mode : 0);
        const int gain = settings.GetInt("pdm_gain", 1);
        board_pdm_gain.store(PdmPcmGain::Valid(gain) ? gain : 1);
    }
    void Start() override {
        playback_->Start();
#if CONFIG_P4_EXTERNAL_I2S
        i2s_.Prepare();
#endif
        output_volume_ = playback_->output_volume();
    }
    bool InputData(std::vector<int16_t>& data) override {
        std::lock_guard<std::mutex> lock(capture_mutex_);
        if (!input_enabled_)
            return false;
#if CONFIG_P4_EXTERNAL_I2S
        if (use_i2s_)
            return i2s_.Fetch(data.data(), data.size(), i2s_channel_, use_afe_);
        return ReadBoardUsbAudio(data.data(), data.size());
#else
        if (!use_pdm_)
            return ReadBoardUsbAudio(data.data(), data.size());
        if (!pdm_.Start(pdm_mode_, pdm_gain_)) {
            vTaskDelay(pdMS_TO_TICKS(100));
            return false;
        }
        return pdm_.Fetch(data.data(), data.size());
#endif
    }
    int PrepareExternalCapture() override {
#if CONFIG_P4_EXTERNAL_I2S
        std::lock_guard<std::mutex> lock(capture_mutex_);
        use_i2s_ = board_i2s_selected.load();
        i2s_channel_ = board_i2s_channel.load();
        use_afe_ = board_i2s_afe.load() && i2s_channel_ != 2;
#endif
        return ExternalCaptureChannels();
    }
    int ExternalCaptureChannels() const override {
#if CONFIG_P4_EXTERNAL_I2S
        return use_i2s_ && i2s_channel_ == 2 ? 2 : 1;
#else
        return 1;
#endif
    }
    void ResetInputCapture() override {
        std::lock_guard<std::mutex> lock(capture_mutex_);
        StopBoardUsbAudio();
#if CONFIG_P4_EXTERNAL_I2S
        i2s_.Stop();
        // Preferences were latched before stream negotiation.
#else
        pdm_.Stop();
        use_pdm_ = BoardPdmSelected();
        pdm_mode_ = board_pdm_mode.load();
        pdm_gain_ = board_pdm_gain.load();
#endif
    }
    void EnableInput(bool enable) override {
        std::lock_guard<std::mutex> lock(capture_mutex_);
        if (!enable) {
            StopBoardUsbAudio();
#if CONFIG_P4_EXTERNAL_I2S
            i2s_.Stop();
#else
            pdm_.Stop();
#endif
        }
        AudioCodec::EnableInput(enable);
    }
    void EnableOutput(bool enable) override {
        playback_->EnableOutput(enable);
        AudioCodec::EnableOutput(enable);
    }
    void OutputData(std::vector<int16_t>& data) override { playback_->OutputData(data); }
    void SetOutputVolume(int volume) override {
        playback_->SetOutputVolume(volume);
        output_volume_ = playback_->output_volume();
    }

protected:
    int Read(int16_t* samples, int count) override {
        return ReadBoardUsbAudio(samples, count) ? count : 0;
    }
    int Write(const int16_t*, int) override { return 0; }

private:
    std::mutex capture_mutex_;
#if CONFIG_P4_EXTERNAL_I2S
    ExternalI2sCapture i2s_;
    bool use_i2s_ = true;
    bool use_afe_ = false;
    int i2s_channel_ = 0;
#else
    PdmCapture pdm_;
    bool use_pdm_ = false;
    int pdm_mode_ = 0;
    int pdm_gain_ = 1;
#endif
    std::unique_ptr<AudioCodec> playback_;
};
