#include "counter_ui.h"
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdio>
#include <string>
LV_FONT_DECLARE(counter_quote_font);
#include "counter_ui_layout.h"
#include "voice_lab_client.h"

namespace {
lv_obj_t* CreateBox(lv_obj_t* parent, const CounterUiItem& item) {
    auto obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, item.x, item.y);
    lv_obj_set_size(obj, item.w, item.h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(item.color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, item.radius, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}
}  // namespace

void CounterUi::Show(lv_obj_t* parent) {
    StartCounterGallery();
    gallery_activity_ms_ = esp_timer_get_time() / 1000;
    root_ = lv_obj_create(parent);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 1280, 720);
    lv_obj_set_style_bg_color(root_, lv_color_hex(0x101716), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
    Render(0);
    lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<CounterUi*>(lv_timer_get_user_data(timer))->UpdateRecordingControls();
            if (kCounterGalleryTaskEnabled)
                static_cast<CounterUi*>(lv_timer_get_user_data(timer))->UpdateGallery();
        },
        250, this);
}

void CounterUi::Render(int page) {
    HideGallery();
    gallery_activity_ms_ = esp_timer_get_time() / 1000;
    // Customer view is a single page; settings keep their existing page IDs.
    if (page < 4)
        page = 0;
    page_ = page;
    recording_button_ = recording_label_ = recording_status_ = nullptr;
    settings_status_ = settings_hint_ = ssid_ = password_ = networks_ = keyboard_ = nullptr;
    binding_button_ = nullptr;
    for (auto& label : home_labels_)
        label = nullptr;
    lv_obj_clean(root_);
    if (page >= 4) {
        RenderSettings(page);
        RenderRecordingControls();
        return;
    }
    {
        const auto& layout = kCounterPages[page];
        for (size_t i = 0; i < layout.count; ++i) {
            const auto& item = layout.items[i];
            if (item.text == nullptr) {
                CreateBox(root_, item);
                continue;
            }
            lv_obj_t* parent = root_;
            if (item.action >= 0) {
                parent = CreateBox(root_, item);
                lv_obj_add_flag(parent, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_user_data(parent, this);
                lv_obj_add_event_cb(parent, OnAction, LV_EVENT_CLICKED,
                                    const_cast<CounterUiItem*>(&item));
                lv_obj_set_style_bg_opa(parent, LV_OPA_80, LV_STATE_PRESSED);
            }
            auto label = lv_label_create(parent);
            if (i < 64)
                home_labels_[i] = label;
            lv_label_set_text(label, item.text);
            lv_obj_set_style_text_font(label, item.font, 0);
            lv_obj_set_style_text_color(label, lv_color_hex(item.ink), 0);
            if (item.action >= 0) {
                lv_obj_center(label);
            } else {
                lv_obj_set_pos(label, item.x, item.y);
                lv_obj_set_width(label, item.w);
                lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
                lv_obj_set_style_text_align(label, item.align, 0);
            }
        }
    }
    if (has_quote_)
        UpdateQuoteLabels();
    // Staff can long-press the brand area without adding a customer-facing button.
    auto* maintenance = lv_obj_create(root_);
    lv_obj_remove_style_all(maintenance);
    lv_obj_set_pos(maintenance, 32, 16);
    lv_obj_set_size(maintenance, 640, 64);
    lv_obj_remove_flag(maintenance, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(maintenance, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        maintenance,
        [](lv_event_t* event) {
            static_cast<CounterUi*>(lv_event_get_user_data(event))->Render(4);
        },
        LV_EVENT_LONG_PRESSED, this);
    RenderRecordingControls();
}

bool CounterUi::ShowQuote(const CounterQuote& quote) {
    if (!root_)
        return false;
    // Never acknowledge a quote whose dynamic text would silently lose glyphs.
    for (const char* text : {quote.name, quote.material, quote.category}) {
        const auto* p = reinterpret_cast<const unsigned char*>(text);
        while (*p) {
            uint32_t cp = *p++;
            int count = cp < 128 ? 0 : cp < 224 ? 1 : cp < 240 ? 2 : 3;
            if (count)
                cp &= (1U << (6 - count)) - 1;
            while (count--)
                cp = (cp << 6) | (*p++ & 63);
            lv_font_glyph_dsc_t glyph{};
            if (!lv_font_get_glyph_dsc(&counter_quote_font, &glyph, cp, 0))
                return false;
        }
    }
    HideGallery();
    gallery_activity_ms_ = esp_timer_get_time() / 1000;
    quote_ = quote;
    has_quote_ = true;
    if (page_ == 0)
        UpdateQuoteLabels();
    else
        Render(0);
    return true;
}

void CounterUi::UpdateQuoteLabels() {
    // Keep the generated home cards and update their existing labels in place.
    // Coordinates identify stable fields in the home layout, not a second page.
    auto set = [this](int x, int y, const char* text, const lv_font_t* font) {
        const auto& layout = kCounterPages[0];
        for (size_t i = 0; i < layout.count && i < 64; ++i) {
            if (home_labels_[i] && layout.items[i].x == x && layout.items[i].y == y) {
                lv_label_set_text(home_labels_[i], text);
                lv_obj_set_style_text_font(home_labels_[i], font, 0);
                lv_label_set_long_mode(home_labels_[i], LV_LABEL_LONG_DOT);
                return;
            }
        }
    };
    auto money = [](uint64_t fen) {
        char value[40];
        snprintf(value, sizeof(value), "¥%llu.%02llu", (unsigned long long)(fen / 100),
                 (unsigned long long)(fen % 100));
        return std::string(value);
    };
    set(60, 180, "门店报价", &counter_quote_font);
    set(490, 188, "员工已确认", &counter_quote_font);
    set(60, 243, quote_.material, &counter_quote_font);
    set(55, 275, money(quote_.price_fen).c_str(), &counter_font_44);
    set(60, 423, "工费合计", &counter_quote_font);
    set(60, 454, money(quote_.labor_fen).c_str(), &counter_font_24);
    set(359, 423, "优惠金额", &counter_quote_font);
    set(359, 454, money(quote_.discount_fen).c_str(), &counter_font_24);
    set(60, 522, "门店确认售价 · 元/克", &counter_quote_font);
    set(1060, 187, quote_.category, &counter_quote_font);
    set(724, 235, quote_.name, &counter_quote_font);
    char weight[40];
    snprintf(weight, sizeof(weight), "%lu.%03lu g", (unsigned long)(quote_.weight_mg / 1000),
             (unsigned long)(quote_.weight_mg % 1000));
    set(984, 283, weight, &counter_font_24);
    set(984, 336, money(quote_.metal_fen).c_str(), &counter_font_24);
    set(724, 385, "工费合计", &counter_quote_font);
    set(984, 381, money(quote_.labor_fen).c_str(), &counter_font_24);
    set(719, 478, money(quote_.total_fen).c_str(), &counter_font_44);
    set(724, 566, "合计已扣优惠 · 以门店报价为准", &counter_quote_font);
}

void CounterUi::RenderRecordingControls() {
    auto* bar = lv_obj_create(root_);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 32, 656);
    lv_obj_set_size(bar, 1216, 64);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x101716), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    recording_status_ = lv_label_create(bar);
    lv_obj_set_pos(recording_status_, 12, 20);
    lv_obj_set_width(recording_status_, 900);
    lv_obj_set_style_text_font(recording_status_, &counter_font_20, 0);
    lv_obj_set_style_text_color(recording_status_, lv_color_hex(0xF2F0E8), 0);
    if (page_ == 0) {
        UpdateRecordingControls();
        return;
    }
    recording_button_ = lv_button_create(bar);
    lv_obj_set_pos(recording_button_, 966, 6);
    lv_obj_set_size(recording_button_, 238, 52);
    lv_obj_set_style_bg_color(recording_button_, lv_color_hex(0xE4C58A), 0);
    lv_obj_set_style_bg_opa(recording_button_, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_add_event_cb(recording_button_, RecordingAction, LV_EVENT_CLICKED, this);
    recording_label_ = lv_label_create(recording_button_);
    lv_obj_set_style_text_font(recording_label_, &counter_font_20, 0);
    lv_obj_set_style_text_color(recording_label_, lv_color_hex(0x19221B), 0);
    UpdateRecordingControls();
}

void CounterUi::RecordingAction(lv_event_t* event) {
    auto* self = static_cast<CounterUi*>(lv_event_get_user_data(event));
    if (self->recording_action_pending_.exchange(true))
        return;
    self->recording_action_failed_.store(false);
    self->recording_action_stop_ = VoiceLabClient::GetInstance().IsRecording();
    // Neither a network send nor audio finalization may block the LVGL task.
    if (xTaskCreate(
            [](void* arg) {
                auto* ui = static_cast<CounterUi*>(arg);
                auto& client = VoiceLabClient::GetInstance();
                const bool ok = ui->recording_action_stop_ ? client.StopRecording()
                                                           : client.RequestStartRecording();
                ui->recording_action_failed_.store(!ok);
                ui->recording_action_pending_.store(false);
                vTaskDelete(nullptr);
            },
            "p4_record_ui", 8192, self, 2, nullptr) != pdPASS) {
        self->recording_action_failed_.store(true);
        self->recording_action_pending_.store(false);
    }
    self->UpdateRecordingControls();
}

bool CounterUi::PressRecordingButton() {
    if (!recording_button_ || lv_obj_has_state(recording_button_, LV_STATE_DISABLED))
        return false;
    lv_obj_send_event(recording_button_, LV_EVENT_CLICKED, nullptr);
    return true;
}

void CounterUi::UpdateRecordingControls() {
    if (diagnostic_freeze_)
        return;
    auto& client = VoiceLabClient::GetInstance();
    using State = VoiceLabClient::UserState;
    const auto state = client.GetUserState();
    const bool recording = client.IsRecording();
    if (recording && !observed_recording_) {
        recording_started_us_ = esp_timer_get_time();
        recording_completed_ = false;
        recording_action_failed_.store(false);
    }
    if (observed_recording_ && !recording)
        recording_completed_ = true;
    observed_recording_ = recording;
    if (!recording_status_)
        return;
    const char* action = "开始录音";
    const char* hint = recording_completed_ ? "录音已完成" : "服务已连接 · 等待录音";
    bool enabled = true;
    char elapsed[96];
    if (recording) {
        const auto seconds = (esp_timer_get_time() - recording_started_us_) / 1000000;
        snprintf(elapsed, sizeof(elapsed), "正在录音  %02lld:%02lld%s",
                 static_cast<long long>(seconds / 60), static_cast<long long>(seconds % 60),
                 client.IsLocallyRecording()
                     ? (!client.IsConnected()          ? " · 离线录音中"
                        : client.HasRealtimeAudioGap() ? " · 转写有缺口"
                                                       : " · TF 卡保存中")
                     : (client.IsConnected() ? " · 无本地保存" : " · 服务连接中"));
        action = "停止录音";
        hint = elapsed;
    } else if (state == State::Stopping) {
        action = "正在保存";
        hint = "正在确认剩余音频，请稍候";
        enabled = false;
    } else if (!client.IsConnected()) {
        hint = "服务未连接，请检查网络和设备配对";
        enabled = false;
    } else if (state == State::Requesting || state == State::Starting) {
        action = "正在申请";
        hint = "等待服务端授权录音";
        enabled = false;
    } else if (state == State::Error || recording_action_failed_.load()) {
        hint = client.LocalBackupUnavailable() ? "存储不可用 · 录音未完成，请查看服务端"
                                               : "录音未完成，请检查服务端授权或网络";
    }
    if (!recording && state != State::Error && state != State::Stopping &&
        !recording_action_failed_.load()) {
        if (client.HasLocalPendingAudio())
            hint = "录音已留存 · 在线后自动补传";
        else if (client.HasRealtimeAudioGap())
            hint = "本次录音已保存 · 转写不完整";
    }
    if (recording_action_pending_.load())
        enabled = false;
    if (page_ == 0) {
        // Show actual recording activity, but keep technical recovery advice in settings.
        if (!recording && state != State::Stopping && state != State::Error &&
            !recording_action_failed_.load())
            hint = client.HasLocalPendingAudio()  ? "录音已留存 · 在线后自动补传"
                   : client.HasRealtimeAudioGap() ? "本次录音已保存 · 转写不完整"
                   : recording_completed_         ? "录音已完成"
                                                  : "录音未开启";
        if (strcmp(lv_label_get_text(recording_status_), hint) != 0)
            lv_label_set_text(recording_status_, hint);
        return;
    }
    if (enabled)
        lv_obj_remove_state(recording_button_, LV_STATE_DISABLED);
    else
        lv_obj_add_state(recording_button_, LV_STATE_DISABLED);
    if (strcmp(lv_label_get_text(recording_label_), action) != 0) {
        lv_label_set_text(recording_label_, action);
        lv_obj_center(recording_label_);
    }
    if (strcmp(lv_label_get_text(recording_status_), hint) != 0)
        lv_label_set_text(recording_status_, hint);
}

void CounterUi::OnAction(lv_event_t* event) {
    auto target = lv_event_get_target_obj(event);
    auto self = static_cast<CounterUi*>(lv_obj_get_user_data(target));
    auto item = static_cast<const CounterUiItem*>(lv_event_get_user_data(event));
    const int page = item->action;
    self->Render(page);
}
