#include <cmath>
#include "board_scale.h"
#include "counter_ble.h"
#include "counter_ui.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "src/misc/cache/instance/lv_image_cache.h"

void CounterUi::HideGallery() {
    if (gallery_overlay_) {
        ESP_LOGI("CounterGallery", "Hidden; business page=%d", page_);
        lv_obj_delete(gallery_overlay_);
    }
    gallery_overlay_ = gallery_image_ = nullptr;
    if (gallery_) {
        for (unsigned i = 0; i < gallery_->manifest.count; ++i)
            lv_image_cache_drop(&gallery_->images[i]);
        gallery_.reset();
    }
    gallery_touch_released_ = false;
}

void CounterUi::PrintGalleryStatus() {
    if (!kCounterGalleryTaskEnabled) {
        ESP_LOGI("CounterGallery", "Task disabled; stored gallery not loaded; playback disabled");
        return;
    }
    const auto saved = GetCounterGallery();
    ESP_LOGI("CounterGallery", "Status: saved=%d count=%u enabled=%d idle=%u interval=%u visible=%d slide=%u page=%d quote=%d",
             bool(saved), saved ? saved->manifest.count : 0,
             saved && saved->manifest.enabled, saved ? saved->manifest.idle_seconds : 0,
             saved ? saved->manifest.interval_seconds : 0, gallery_overlay_ != nullptr,
             gallery_index_, page_, has_quote_);
}

void CounterUi::UpdateGallery() {
    if (!kCounterGalleryTaskEnabled || !root_ || diagnostic_freeze_)
        return;
    const int64_t now = esp_timer_get_time() / 1000;
    auto next = GetCounterGallery();
    bool blocked = page_ != 0 || has_quote_ || CounterBleApprovalState() == 1;
    bool activity = gallery_activity_pending_.exchange(false);
    for (unsigned i = 0; i < 2; ++i) {
        const auto scale = GetBoardScaleStatus(i);
        if (scale.mode == BoardScaleMode::Off) {
            scale_zero_known_[i] = false;
            continue;
        }
        const auto& s = scale.measurement;
        if (!s.connected || !s.calibrated || !s.stable || s.overload || s.present ||
            std::abs(s.grams) > 2 || now - s.timestamp_ms > 1500) {
            blocked = true;
            continue;
        }
        if (!scale_zero_known_[i]) {
            scale_zero_known_[i] = true;
            scale_zero_raw_[i] = s.raw;
        }
        // Retain the physical zero across a tare, so a tared object blocks idle.
        if (std::abs(double(s.raw) - scale_zero_raw_[i]) > 1000)
            blocked = true;
    }
    bool touching = false;
    for (auto* input = lv_indev_get_next(nullptr); input; input = lv_indev_get_next(input))
        if (lv_indev_get_type(input) == LV_INDEV_TYPE_POINTER &&
            lv_indev_get_state(input) == LV_INDEV_STATE_PRESSED)
            touching = true;
    if (lv_display_get_inactive_time(lv_obj_get_display(root_)) < 500)
        activity = true;
    if (blocked || activity || !next || !next->manifest.enabled || (gallery_ && next != gallery_) ||
        gallery_touch_released_) {
        gallery_activity_ms_ = now;
        // Consume an overlay press until release; don't expose buttons mid-gesture.
        if (!touching)
            HideGallery();
        return;
    }
    if (!gallery_overlay_) {
        if (now - gallery_activity_ms_ < next->manifest.idle_seconds * 1000LL)
            return;
        gallery_ = next;
        gallery_index_ = 0;
        gallery_slide_ms_ = now;
        gallery_overlay_ = lv_obj_create(root_);
        lv_obj_remove_style_all(gallery_overlay_);
        // Gallery images match the full 1280 x 720 display, including the footer.
        lv_obj_set_size(gallery_overlay_, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(gallery_overlay_, lv_color_hex(0x101716), 0);
        lv_obj_set_style_bg_opa(gallery_overlay_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(gallery_overlay_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(gallery_overlay_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(
            gallery_overlay_,
            [](lv_event_t* event) {
                auto* ui = static_cast<CounterUi*>(lv_event_get_user_data(event));
                ui->gallery_touch_released_ = true;
            },
            LV_EVENT_RELEASED, this);
        gallery_image_ = lv_image_create(gallery_overlay_);
        lv_obj_remove_flag(gallery_image_, LV_OBJ_FLAG_CLICKABLE);
        lv_image_set_src(gallery_image_, &gallery_->images[0]);
        lv_obj_center(gallery_image_);
        ESP_LOGI("CounterGallery", "Shown slide=0 count=%u", gallery_->manifest.count);
    } else if (now - gallery_slide_ms_ >= gallery_->manifest.interval_seconds * 1000LL) {
        gallery_index_ = (gallery_index_ + 1) % gallery_->manifest.count;
        gallery_slide_ms_ = now;
        lv_image_set_src(gallery_image_, &gallery_->images[gallery_index_]);
        lv_obj_center(gallery_image_);
        ESP_LOGI("CounterGallery", "Slide=%u", gallery_index_);
    }
}
