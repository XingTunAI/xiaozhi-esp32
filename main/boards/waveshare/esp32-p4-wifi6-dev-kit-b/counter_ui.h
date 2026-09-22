#pragma once
#include <lvgl.h>
#include <atomic>
#include "counter_gallery.h"
#include "counter_quote.h"

class CounterUi {
public:
    void Show(lv_obj_t* parent);
    bool ShowQuote(const CounterQuote& quote);
    // Physical-console smoke test uses the same event as a touch, under LVGL lock.
    bool PressRecordingButton();
    void ShowAccountPage() { Render(7); }
    void ShowEmployeePage() { Render(8); }
    bool PressBindingButton() {
        if (!binding_button_)
            return false;
        lv_obj_send_event(binding_button_, LV_EVENT_CLICKED, nullptr);
        return true;
    }
    void SetDiagnosticFreeze(bool freeze) { diagnostic_freeze_ = freeze; }
    // Prototype hook: a physical-console event, not a real voice detector.
    void NotifyGalleryActivity() { gallery_activity_pending_.store(true); }
    void ShowHomePage() { Render(0); }
    void PrintGalleryStatus();

private:
    void UpdateGallery();
    void HideGallery();
    lv_obj_t* gallery_overlay_ = nullptr;
    lv_obj_t* gallery_image_ = nullptr;
    std::shared_ptr<const CounterGallery> gallery_;
    std::atomic<bool> gallery_activity_pending_{false};
    int64_t gallery_activity_ms_ = 0, gallery_slide_ms_ = 0;
    unsigned gallery_index_ = 0;
    bool gallery_touch_released_ = false;
    bool scale_zero_known_[2]{};
    int32_t scale_zero_raw_[2]{};
    lv_obj_t* root_ = nullptr;
    CounterQuote quote_;
    bool has_quote_ = false;
    void UpdateQuoteLabels();
    lv_obj_t* home_labels_[64]{};
    bool diagnostic_freeze_ = false;
    lv_obj_t* recording_button_ = nullptr;
    lv_obj_t* recording_label_ = nullptr;
    lv_obj_t* recording_status_ = nullptr;
    std::atomic<bool> recording_action_pending_{false};
    std::atomic<bool> recording_action_failed_{false};
    bool recording_action_stop_ = false;
    bool observed_recording_ = false;
    bool recording_completed_ = false;
    int64_t recording_started_us_ = 0;
    void RenderRecordingControls();
    void UpdateRecordingControls();
    static void RecordingAction(lv_event_t* event);
    int page_ = 0;
    lv_timer_t* settings_timer_ = nullptr;
    lv_obj_t* settings_status_ = nullptr;
    lv_obj_t* binding_button_ = nullptr;
    lv_obj_t* settings_hint_ = nullptr;
    lv_obj_t* ssid_ = nullptr;
    lv_obj_t* password_ = nullptr;
    lv_obj_t* networks_ = nullptr;
    lv_obj_t* keyboard_ = nullptr;
    unsigned scan_revision_ = 0;
    void RenderSettings(int page);
    void UpdateSettings();
    static void SettingsAction(lv_event_t* event);
    void Render(int page);
    static void OnAction(lv_event_t* event);
};
