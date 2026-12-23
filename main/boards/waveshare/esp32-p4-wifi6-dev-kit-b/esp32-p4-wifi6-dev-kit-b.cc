#include <atomic>
#include "application.h"
#include "audio/codecs/dummy_audio_codec.h"
#include "audio/codecs/es8311_audio_codec.h"
#include "board_peripherals.h"
#include "board_scale.h"
#include "config.h"
#include "counter_ble.h"
#include "counter_display.h"
#include "counter_quote_parser.h"
#include "display/lcd_display.h"
#include "lcd_init_cmds.h"
#include "net_diag.h"
#include "usb_capture_codec.h"
#include "voice_lab_client.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <esp_idf_version.h>
#include <esp_lcd_ili9881c.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_touch_gt911.h>
#include <esp_ldo_regulator.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <ssid_manager.h>
#include <cstdlib>

namespace {
constexpr char TAG[] = "DevKitBScreen";

class ScreenBacklight : public Backlight {
public:
    explicit ScreenBacklight(i2c_master_dev_handle_t control) : control_(control) {}

protected:
    void SetBrightnessImpl(uint8_t brightness) override {
        const uint8_t command[] = {0x96, static_cast<uint8_t>(brightness * 255 / 100)};
        const auto err = i2c_master_transmit(control_, command, sizeof(command), 50);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Backlight write failed: %s", esp_err_to_name(err));
        }
    }

private:
    i2c_master_dev_handle_t control_;
};
}  // namespace

// Dedicated P4 identity, reusing the Voice Lab application and transport.
class WaveshareDevKitBScreen : public WifiBoard {
public:
    WaveshareDevKitBScreen() {
        ESP_LOGI(TAG, "Boot reset reason=%d", static_cast<int>(esp_reset_reason()));
        InitializeI2c();
        // The 7-DSI-TOUCH-A is optional: lab capture (e.g. K01 in a meeting room) runs headless.
        // Without it the board keeps the base NoDisplay; recording is driven by the server.
        if (i2c_master_probe(i2c_bus_, DISPLAY_CONTROL_I2C_ADDRESS, 100) == ESP_OK) {
            InitializeScreenControl();
            InitializeDisplay();
            backlight_ = new ScreenBacklight(screen_control_);
            backlight_->SetBrightness(80);
            InitializeTouch();
        } else {
            ESP_LOGW(TAG, "Screen controller 0x%02x not found; running headless",
                     DISPLAY_CONTROL_I2C_ADDRESS);
        }
    }

    Display* GetDisplay() override { return display_ ? display_ : WifiBoard::GetDisplay(); }
    Backlight* GetBacklight() override { return backlight_; }

    AudioCodec* GetAudioCodec() override {
        if (codec_ == nullptr) {
#if CONFIG_P4_EXTERNAL_I2S
            // Temporarily disable onboard playback in the external I2S variant.
            // Keep I2S1 DMA free; capture still uses UsbCaptureCodec on I2S0.
            ESP_LOGI(TAG, "Onboard ES8311 disabled; external capture only");
            codec_ = new DummyAudioCodec(24000, 24000);
#else
            if (i2c_master_probe(i2c_bus_, 0x18, 100) == ESP_OK) {
                codec_ = new Es8311AudioCodec(
                    i2c_bus_, I2C_NUM_1, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                    AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                    AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN,
                    ES8311_CODEC_DEFAULT_ADDR, true, true, 1);
            } else {
                ESP_LOGW(TAG, "ES8311 absent; audio unavailable, keeping UI operational");
                codec_ = new DummyAudioCodec(24000, 24000);
            }
#endif
            codec_ = new UsbCaptureCodec(codec_);
        }
        return codec_;
    }

    void StartNetwork() override {
        if (display_) {
            CounterBleSetQuoteHandler([](const char* data, size_t size, uint32_t token) {
                static std::atomic<bool> pending{false};
                if (pending.exchange(true))
                    return false;
                std::string snapshot(data, size);
                Application::GetInstance().Schedule([snapshot, token]() {
                    CounterQuote quote;
                    bool valid =
                        ParseCounterQuote(snapshot.c_str(), quote) && CounterBleQuoteCurrent(token);
                    if (valid) {
                        auto* display = static_cast<CounterDisplay*>(Board::GetInstance().GetDisplay());
                        valid = display && display->ShowQuote(quote);
                    }
                    CounterBleQuoteComplete(token, valid);
                    ESP_LOGI(TAG, "Customer quote result=%s", valid ? "displayed" : "rejected");
                    pending.store(false);
                });
                return true;
            });
        }
        StartBoardPeripherals([this](bool connected) {
            if (network_event_callback_) {
                network_event_callback_(
                    connected ? NetworkEvent::Connected : NetworkEvent::Disconnected, "");
            }
        });
        StartCounterBle();
#if !CONFIG_P4_EXTERNAL_I2S
        k01tf::StartIfEnabled(BoardUsbLayoutForK01(), board_k01_gain.load());
#endif
    }

    std::string GetRecordingStoragePath() const override {
        const auto status = GetBoardPeripheralStatus();
        return status.storage.find("已挂载") == 0 ? "/sdcard" : "";
    }
    bool IsNetworkConnected() const override { return IsBoardNetworkConnected(); }
    std::string GetAudioFrontendIdentity() const override {
#if CONFIG_P4_EXTERNAL_I2S
        return "p4-external-i2s-usb-selectable";
#else
        return "p4-usb-pdm-k01-selectable";
#endif
    }
    std::string GetAudioFrontendFirmwareIdentity() const override {
#if CONFIG_P4_EXTERNAL_I2S
        return "p4-i2s-slave-16k16-v2";
#else
        return "p4-mm-afe-usb-k01raw-v3-netdiag-tf4";
#endif
    }

#if !CONFIG_P4_EXTERNAL_I2S
    // Only the K01 source has four synchronised raw microphones to offer.
    int GetVoiceLabEvidenceChannels() const override {
        return board_audio_source.load() == kBoardSourceK01 ? 4 : 1;
    }
    bool SetVoiceLabCaptureChannels(int channels) override {
        if (channels != 1 && channels != GetVoiceLabEvidenceChannels())
            return false;
        board_capture_channels.store(channels);
        return true;
    }

#endif
    bool HandleConsoleCommand(const std::string& command) override {
        if (HandleBoardScaleCommand(command) || HandleBoardNetDiagCommand(command))
            return true;
#if !CONFIG_P4_EXTERNAL_I2S
        if (k01tf::HandleCommand(command))
            return true;
#endif
        if (!display_ && (command == "p4 gallery status" || command == "p4 home" ||
                          command == "p4 gallery voice"))
            return true;
        if (command == "p4 gallery status") {
            static_cast<CounterDisplay*>(display_)->PrintGalleryStatus();
            return true;
        }
        if (command == "p4 home") {
            static_cast<CounterDisplay*>(display_)->ShowHomePage();
            return true;
        }
        if (command == "p4 gallery voice") {
            static_cast<CounterDisplay*>(display_)->NotifyGalleryActivity();
            ESP_LOGI(TAG, "Gallery activity: simulated voice (no real VAD)");
            return true;
        }
        if (command == "p4 quote-selftest") {
            const std::string sample = R"({"v":1,"name":"足金手镯","material":"足金","category":"手镯","weight":12345,"price":70000,"labor":10000,"discount":0,"total":874150})";
            CounterQuote quote;
            bool ok = ParseCounterQuote(sample.c_str(), quote) && quote.metal_fen == 864150;
            for (const auto& pair : {std::pair<std::string, std::string>{"874150", "874151"},
                                    {"12345", "-1"}, {"12345", "1.5"}, {"70000", "10000001"},
                                    {"\"v\":1", "\"v\":2"}, {"足金手镯", "\\u0000"}}) {
                std::string invalid = sample;
                invalid.replace(invalid.find(pair.first), pair.first.size(), pair.second);
                ok = !ParseCounterQuote(invalid.c_str(), quote) && ok;
            }
            ok = !ParseCounterQuote((sample + " trailing").c_str(), quote) && ok;
            ESP_LOGI(TAG, "Quote parser selftest: %s", ok ? "PASS" : "FAIL");
            return true;
        }
        // "p4 wifi save <ssid> <password>": SSID without spaces; the password is never logged.
        if (command.rfind("p4 wifi save ", 0) == 0) {
            const auto rest = command.substr(13);
            const auto space = rest.find(' ');
            const auto ssid = rest.substr(0, space);
            const auto password = space == std::string::npos ? std::string() : rest.substr(space + 1);
            ESP_LOGI(TAG, "Wi-Fi save %s: %s", ssid.c_str(),
                     RequestBoardWifiSave(ssid, password) ? "queued" : "rejected");
            return true;
        }
        if (command == "p4 wifi list") {
            for (const auto& item : SsidManager::GetInstance().GetSsidList())
                ESP_LOGI(TAG, "Saved Wi-Fi: %s", item.ssid.c_str());
            return true;
        }
        // Page/button commands drive CounterDisplay and are unavailable when running headless.
        if (!display_) {
            for (const char* screen_command : {"p4 employee", "p4 ui-freeze", "p4 ui-resume",
                                               "p4 account-page", "p4 binding-button",
                                               "p4 record-button"}) {
                if (command == screen_command) {
                    ESP_LOGW(TAG, "No screen attached: '%s' unavailable", screen_command);
                    return true;
                }
            }
        }
        if (command == "p4 employee") {
            static_cast<CounterDisplay*>(display_)->ShowEmployeePage();
            ESP_LOGI(TAG, "Employee device page opened");
            return true;
        }
#if CONFIG_P4_EXTERNAL_I2S
        if (command == "p4 audio i2s" || command == "p4 audio i2s left" ||
            command == "p4 audio i2s right" || command == "p4 audio usb" || command == "p4 audio status") {
            if (command != "p4 audio status")
                SelectBoardI2s(command != "p4 audio usb", command == "p4 audio i2s right" ? 1 :
                              command == "p4 audio i2s left" ? 0 : -1);
            ESP_LOGI(TAG, "Next recording input: %s (latched at recording start)", BoardAudioInputName());
            return true;
        }
        if (command.rfind("p4 audio ", 0) == 0) {
            ESP_LOGW(TAG, "I2S wiring build: PDM/AFE/gain disabled. Use p4 audio i2s [left|right], usb, status");
            return true;
        }
#else
        if (command == "p4 audio gain 1" || command == "p4 audio gain 2" ||
            command == "p4 audio gain 4") {
            SelectBoardPdmGain(command.back() - '0');
            ESP_LOGI(TAG, "Next raw PDM gain: x%d", board_pdm_gain.load());
            return true;
        }
        if (command == "p4 audio left" || command == "p4 audio right" ||
            command == "p4 audio afe") {
            SelectBoardPdmMode(command == "p4 audio left"    ? 0
                               : command == "p4 audio right" ? 1
                                                             : 2);
            SelectBoardPdm(true);
            ESP_LOGI(TAG, "Next recording input: %s", BoardPdmModeName());
            return true;
        }
        if (HandleK01Command(command))
            return true;
        if (command == "p4 audio pdm" || command == "p4 audio usb" ||
            command == "p4 audio status") {
            if (command != "p4 audio status")
                SelectBoardPdm(command == "p4 audio pdm");
            LogAudioSelection();
            return true;
        }
#endif
        if (command == "p4 ui-freeze" || command == "p4 ui-resume") {
            static_cast<CounterDisplay*>(display_)->SetDiagnosticFreeze(command == "p4 ui-freeze");
            ESP_LOGI(TAG, "UI diagnostic freeze=%d", command == "p4 ui-freeze");
            return true;
        }
        if (command == "p4 tasks") {
            std::vector<TaskStatus_t> tasks(uxTaskGetNumberOfTasks() + 8);
            configRUN_TIME_COUNTER_TYPE total = 0;
            const auto count = uxTaskGetSystemState(tasks.data(), tasks.size(), &total);
            for (UBaseType_t i = 0; i < count; ++i) {
                ESP_LOGI(TAG, "Task %s priority=%u runtime=%llu stack=%u", tasks[i].pcTaskName,
                         static_cast<unsigned>(tasks[i].uxCurrentPriority),
                         static_cast<unsigned long long>(tasks[i].ulRunTimeCounter),
                         static_cast<unsigned>(tasks[i].usStackHighWaterMark));
            }
            return true;
        }
        if (command == "p4 account-page") {
            static_cast<CounterDisplay*>(display_)->ShowAccountPage();
            ESP_LOGI(TAG, "Account page opened");
            return true;
        }
        if (command == "p4 binding-button") {
            ESP_LOGI(TAG, "Binding button event: %s",
                     static_cast<CounterDisplay*>(display_)->PressBindingButton() ? "sent"
                                                                                  : "page closed");
            return true;
        }
        if (command == "p4 record-button") {
            ESP_LOGI(TAG, "Recording button event: %s",
                     static_cast<CounterDisplay*>(display_)->PressRecordingButton() ? "sent"
                                                                                    : "disabled");
            return true;
        }
        if (command == "p4 status") {
            ESP_LOGI(TAG, "Binding diagnostics: confirmed=%d active=%d",
                     VoiceLabClient::GetInstance().IsCustomerBound(),
                     VoiceLabClient::GetInstance().IsBindingActive());
            const auto state = GetBoardPeripheralStatus();
            ESP_LOGI(TAG, "Network diagnostics: reset_reason=%d eth_ip=%s wifi_ip=%s c6=%s",
                     static_cast<int>(esp_reset_reason()), state.ethernet_ip.c_str(),
                     state.wifi_ip.c_str(), state.c6_version.c_str());
            return true;
        }
        const std::string prefix = "p4 c6-update ";
        if (command.compare(0, prefix.size(), prefix) != 0)
            return false;
        ESP_LOGI(TAG, "C6 update request: %s",
                 RequestBoardC6Update(command.substr(prefix.size())) ? "queued" : "rejected");
        return true;
    }

    BoardNetworkStatus GetBoardNetworkStatus() const override {
        const auto status = GetBoardPeripheralStatus();
        if (status.ethernet_ip != "--")
            return {status.ethernet_ip, 0, 0};
        wifi_ap_record_t ap{};
        if (status.wifi_ip != "--" && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
            return {status.wifi_ip, ap.rssi, ap.primary};
        return {};
    }

    const char* GetNetworkStateIcon() override { return ""; }
    void SetPowerSaveLevel(PowerSaveLevel level) override { (void)level; }

private:
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    i2c_master_dev_handle_t screen_control_ = nullptr;
    esp_ldo_channel_handle_t phy_power_ = nullptr;
    esp_lcd_dsi_bus_handle_t dsi_bus_ = nullptr;
    LcdDisplay* display_ = nullptr;
    ScreenBacklight* backlight_ = nullptr;
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    AudioCodec* codec_ = nullptr;

#if !CONFIG_P4_EXTERNAL_I2S
    static void LogAudioSelection() {
        ESP_LOGI(TAG, "Next recording input: %s", BoardAudioSourceName());
        ESP_LOGI(TAG, "Next raw PDM gain: x%d (USB/AFE unchanged)", board_pdm_gain.load());
        const int tenths = board_k01_gain.load();
        ESP_LOGI(TAG, "Next K01 channel: %s, PGA %d.%d dB", K01Capture::ModeName(board_k01_mode.load()),
                 tenths / 10, tenths % 10);
    }

    // p4 audio k01            select K01 for the next recording (channel/gain unchanged)
    // p4 audio k01 mic <1-4>  one raw microphone; also selects K01
    // p4 audio k01 mean       mean of the four raw microphones; also selects K01
    // p4 audio k01 gain <dB>  ES7210 PGA 0-37.5 dB, one decimal; does not change the source
    static bool HandleK01Command(const std::string& command) {
        const std::string prefix = "p4 audio k01";
        if (command.compare(0, prefix.size(), prefix) != 0)
            return false;
        const std::string rest = command.substr(prefix.size());
        bool ok = true;
        if (rest.empty()) {
            SelectBoardAudioSource(kBoardSourceK01);
        } else if (rest == " mean") {
            SelectBoardK01Mode(k01::kModeMean);
            SelectBoardAudioSource(kBoardSourceK01);
        } else if (rest.size() == 6 && rest.compare(0, 5, " mic ") == 0 && rest[5] >= '1' &&
                   rest[5] <= '4') {
            SelectBoardK01Mode(rest[5] - '0');
            SelectBoardAudioSource(kBoardSourceK01);
        } else if (rest.compare(0, 6, " gain ") == 0) {
            char* end = nullptr;
            const float db = strtof(rest.c_str() + 6, &end);
            const int tenths = static_cast<int>(db * 10.0f + (db >= 0 ? 0.5f : -0.5f));
            ok = end != rest.c_str() + 6 && *end == '\0' && k01::ValidGain(tenths);
            if (ok)
                SelectBoardK01Gain(tenths);
        } else {
            ok = false;
        }
        if (!ok) {
            ESP_LOGW(TAG, "Usage: p4 audio k01 [mic 1-4 | mean | gain 0-37.5]");
            return true;
        }
        LogAudioSelection();
        return true;
    }

#endif

    void InitializeI2c() {
        i2c_master_bus_config_t config = {};
        config.i2c_port = I2C_NUM_1;
        config.sda_io_num = AUDIO_CODEC_I2C_SDA_PIN;
        config.scl_io_num = AUDIO_CODEC_I2C_SCL_PIN;
        config.clk_source = I2C_CLK_SRC_DEFAULT;
        config.glitch_ignore_cnt = 7;
        config.flags.enable_internal_pullup = true;
        ESP_ERROR_CHECK(i2c_new_master_bus(&config, &i2c_bus_));
    }

    void InitializeScreenControl() {
        // 7-DSI-TOUCH-A uses its own I2C controller, not GPIO26/27 PWM/reset.
        ESP_ERROR_CHECK(i2c_master_probe(i2c_bus_, DISPLAY_CONTROL_I2C_ADDRESS, 100));
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = DISPLAY_CONTROL_I2C_ADDRESS;
        config.scl_speed_hz = 100000;
        ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus_, &config, &screen_control_));
        const uint8_t commands[][2] = {{0x95, 0x11}, {0x95, 0x17}, {0x96, 0x00}};
        for (const auto& command : commands) {
            ESP_ERROR_CHECK(i2c_master_transmit(screen_control_, command, sizeof(command), 50));
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_LOGI(TAG, "Screen power/reset controller detected at 0x45");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    void InitializeDisplay() {
        esp_ldo_channel_config_t power = {};
        power.chan_id = DISPLAY_PHY_LDO_CHANNEL;
        power.voltage_mv = DISPLAY_PHY_LDO_MV;
        ESP_ERROR_CHECK(esp_ldo_acquire_channel(&power, &phy_power_));

        esp_lcd_dsi_bus_config_t bus = {};
        bus.bus_id = 0;
        bus.num_data_lanes = 2;
        bus.lane_bit_rate_mbps = DISPLAY_DSI_LANE_BITRATE_MBPS;
        ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus, &dsi_bus_));

        esp_lcd_dbi_io_config_t dbi = {};
        dbi.virtual_channel = 0;
        dbi.lcd_cmd_bits = 8;
        dbi.lcd_param_bits = 8;
        esp_lcd_panel_io_handle_t io = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(dsi_bus_, &dbi, &io));

        esp_lcd_dpi_panel_config_t dpi = {};
        dpi.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
        dpi.dpi_clock_freq_mhz = 80;
        dpi.in_color_format = LCD_COLOR_FMT_RGB565;
        dpi.out_color_format = LCD_COLOR_FMT_RGB565;
        dpi.num_fbs = 1;
        dpi.video_timing.h_size = DISPLAY_WIDTH;
        dpi.video_timing.v_size = DISPLAY_HEIGHT;
        dpi.video_timing.hsync_pulse_width = 50;
        dpi.video_timing.hsync_back_porch = 239;
        dpi.video_timing.hsync_front_porch = 33;
        dpi.video_timing.vsync_pulse_width = 30;
        dpi.video_timing.vsync_back_porch = 20;
        dpi.video_timing.vsync_front_porch = 2;
        // Use the synchronous CPU copy path while validating dynamic UI + UAC2.
        // DMA2D is optional; do not enable its asynchronous draw hook here.

        ili9881c_vendor_config_t vendor = {};
        vendor.init_cmds = lcd_init_cmds;
        vendor.init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]);
        vendor.mipi_config.dsi_bus = dsi_bus_;
        vendor.mipi_config.dpi_config = &dpi;
        vendor.mipi_config.lane_num = 2;

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = &vendor;
        esp_lcd_panel_handle_t panel = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9881c(io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
        display_ = new CounterDisplay(io, panel);
        ESP_LOGI(TAG, "7-DSI-TOUCH-A initialized: 720x1280 RGB565");
    }
    void InitializeTouch() {
        uint8_t address = 0;
        for (uint8_t candidate : {0x5d, 0x14}) {
            if (i2c_master_probe(i2c_bus_, candidate, 100) == ESP_OK) {
                address = candidate;
                break;
            }
        }
        if (!address) {
            ESP_LOGW(TAG, "Touch not detected; keeping the display operational");
            return;
        }
        esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
        io_config.dev_addr = address;
        io_config.scl_speed_hz = 400000;
        esp_err_t err = esp_lcd_new_panel_io_i2c(i2c_bus_, &io_config, &touch_io_);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Touch IO unavailable: %s", esp_err_to_name(err));
            return;
        }
        esp_lcd_touch_config_t config = {};
        config.x_max = DISPLAY_WIDTH;
        config.y_max = DISPLAY_HEIGHT;
        config.rst_gpio_num = GPIO_NUM_NC;
        config.int_gpio_num = GPIO_NUM_NC;
        err = esp_lcd_touch_new_i2c_gt911(touch_io_, &config, &touch_);
        if (err != ESP_OK) {
            esp_lcd_panel_io_del(touch_io_);
            touch_io_ = nullptr;
            ESP_LOGW(TAG, "Touch initialization unavailable: %s", esp_err_to_name(err));
            return;
        }
        lvgl_port_touch_cfg_t touch_config = {};
        touch_config.disp = lv_display_get_default();
        touch_config.handle = touch_;
        if (lvgl_port_add_touch(&touch_config) == nullptr) {
            ESP_LOGW(TAG, "Touch input registration failed");
        } else {
            ESP_LOGI(TAG, "GT911 touch input registered at 0x%02x", address);
        }
    }
};

DECLARE_BOARD(WaveshareDevKitBScreen);
