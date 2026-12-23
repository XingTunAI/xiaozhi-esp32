#include "voice_lab_pcm_layout.h"
#include "voice_lab_client.h"
#include "voice_lab_prompts.h"

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "led/led.h"
#include "mcp_server.h"
#include "settings.h"
#include "system_info.h"

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_rom_sys.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <http.h>
#include <ssid_manager.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "VoiceLab"

#ifndef CONFIG_VOICE_LAB_AUTO_CONNECT
#define CONFIG_VOICE_LAB_AUTO_CONNECT 1
#endif

#ifndef CONFIG_VOICE_LAB_SERVER_HOST
#define CONFIG_VOICE_LAB_SERVER_HOST "voice-lab.cloud"
#endif

#ifndef CONFIG_VOICE_LAB_SERVER_PORT
#define CONFIG_VOICE_LAB_SERVER_PORT 1883
#endif

#ifndef CONFIG_VOICE_LAB_SERVER_TLS
#define CONFIG_VOICE_LAB_SERVER_TLS 1
#endif

#ifndef CONFIG_VOICE_LAB_SERVER_URL
#define CONFIG_VOICE_LAB_SERVER_URL ""
#endif

#ifndef CONFIG_VOICE_LAB_DEVICE_KEY
#define CONFIG_VOICE_LAB_DEVICE_KEY ""
#endif

#ifndef CONFIG_VOICE_LAB_DEVICE_TOKEN
#ifdef CONFIG_VOICE_LAB_TOKEN
#define CONFIG_VOICE_LAB_DEVICE_TOKEN CONFIG_VOICE_LAB_TOKEN
#else
#define CONFIG_VOICE_LAB_DEVICE_TOKEN ""
#endif
#endif

#ifndef CONFIG_VOICE_LAB_HARDWARE_PROFILE
#define CONFIG_VOICE_LAB_HARDWARE_PROFILE "waveshare-esp32s3-audio-board"
#endif

#ifndef CONFIG_VOICE_LAB_AUDIO_FRONTEND
#define CONFIG_VOICE_LAB_AUDIO_FRONTEND "waveshare-es7210"
#endif

namespace {

constexpr const char* kControlSchemaVersion = "voice-lab-device-control-v1";
constexpr const char* kAudioProtocol = "device-audio-v2";
constexpr const char* kCapabilitySchemaVersion = "1";
constexpr const char* kAudioFrontendFirmware = CONFIG_VOICE_LAB_AUDIO_FRONTEND_FIRMWARE;
constexpr size_t kPcmPacketHeaderSize = 40;
constexpr int kControlHeartbeatIntervalMs = 5000;
constexpr int kEnrollmentHttpTimeoutMs = 10000;
constexpr int kTlsTimeWaitMs = 15000;
// Administrator capture continues until stopped. Leased sessions still require
// timely renewals and enforce any positive total duration granted by the server.
constexpr int64_t kControlSilenceLimitUs = 15LL * 1000000;
constexpr int kAudioAcceptTimeoutMs = 5000;
constexpr int kAudioDrainTimeoutMs = 10000;
std::atomic<bool> g_usb_provisioning_task_started{false};
std::atomic<bool> g_sntp_started{false};

bool JsonInteger(const cJSON* value, int64_t minimum, int64_t maximum) {
    return cJSON_IsNumber(value) && std::isfinite(value->valuedouble) &&
           value->valuedouble >= minimum && value->valuedouble <= maximum &&
           value->valuedouble == std::floor(value->valuedouble);
}

bool JsonText(const cJSON* value, const char* expected) {
    return cJSON_IsString(value) && strcmp(value->valuestring, expected) == 0;
}

std::string TrimTrailingSlash(std::string value) {
    while (!value.empty() && value.back() == '/') {
        value.pop_back();
    }
    return value;
}

std::string DeriveDeviceKeyFromMac() {
#if CONFIG_VOICE_LAB_DEVICE_KEY_USE_BASE_MAC
    uint8_t address[6] = {};
    ESP_ERROR_CHECK(esp_efuse_mac_get_default(address));
    char formatted[13];
    snprintf(formatted, sizeof(formatted), "%02x%02x%02x%02x%02x%02x", address[0], address[1],
             address[2], address[3], address[4], address[5]);
    std::string mac = formatted;
#else
    std::string mac = SystemInfo::GetMacAddress();
#endif
    std::string key = CONFIG_VOICE_LAB_DEVICE_KEY_PREFIX;
    for (char ch : mac) {
        if (std::isxdigit(static_cast<unsigned char>(ch))) {
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    return key;
}

void AppendLe32(std::string& out, uint32_t value) {
    out.push_back(static_cast<char>(value & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>((value >> 16) & 0xff));
    out.push_back(static_cast<char>((value >> 24) & 0xff));
}

void AppendLe64(std::string& out, uint64_t value) {
    AppendLe32(out, static_cast<uint32_t>(value & 0xffffffffULL));
    AppendLe32(out, static_cast<uint32_t>((value >> 32) & 0xffffffffULL));
}

bool IsHttpUrl(const std::string& url) {
    return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}

std::string NormalizeEnrollmentCode(std::string code) {
    std::string normalized;
    for (char ch : code) {
        if (std::isalnum(static_cast<unsigned char>(ch))) {
            normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
        }
    }
    if (normalized.size() == 8) {
        normalized.insert(4, "-");
    }
    return normalized;
}

std::string TrimAsciiWhitespace(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

bool ConsumePrefix(std::string& value, const char* prefix) {
    const size_t len = strlen(prefix);
    if (value.compare(0, len, prefix) != 0) {
        return false;
    }
    value = TrimAsciiWhitespace(value.substr(len));
    return true;
}

bool IsSystemTimeValidForTls() {
    time_t now = 0;
    time(&now);
    return now >= 1704067200;  // 2024-01-01 UTC.
}

bool EnsureSystemTimeForTls(bool tls_enabled) {
    if (!tls_enabled || IsSystemTimeValidForTls()) {
        return true;
    }

    bool expected = false;
    if (g_sntp_started.compare_exchange_strong(expected, true)) {
        ESP_LOGI(TAG, "System time is not set; starting SNTP before Voice Lab TLS");
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_init();
    } else if (esp_sntp_enabled()) {
        ESP_LOGI(TAG, "System time is not set; waiting for existing SNTP sync");
    }

    const int step_ms = 500;
    for (int elapsed_ms = 0; elapsed_ms < kTlsTimeWaitMs; elapsed_ms += step_ms) {
        if (IsSystemTimeValidForTls()) {
            time_t now = 0;
            time(&now);
            ESP_LOGI(TAG, "System time synchronized for Voice Lab TLS: %lld",
                     static_cast<long long>(now));
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }

    ESP_LOGW(TAG, "System time is still not valid after SNTP wait; postpone Voice Lab TLS connect");
    return false;
}

}  // namespace

VoiceLabClient::~VoiceLabClient() { Disconnect(); }

bool VoiceLabClient::IsAutoConnectEnabled() const {
    Settings settings("voice_lab", false);
    return settings.GetBool("auto_connect", CONFIG_VOICE_LAB_AUTO_CONNECT);
}

std::string VoiceLabClient::GetConfiguredHost() const {
    Settings settings("voice_lab", false);
    auto host = settings.GetString("server_host", "");
    if (host.empty()) {
        host = CONFIG_VOICE_LAB_SERVER_HOST;
    }
    return host;
}

int VoiceLabClient::GetConfiguredPort() const {
    Settings settings("voice_lab", false);
    int port = settings.GetInt("server_port", 0);
    return port > 0 ? port : CONFIG_VOICE_LAB_SERVER_PORT;
}

bool VoiceLabClient::IsTlsEnabled() const {
    Settings settings("voice_lab", false);
    return settings.GetBool("server_tls", CONFIG_VOICE_LAB_SERVER_TLS);
}

std::string VoiceLabClient::GetConfiguredServerUrl() const {
    auto scheme = IsTlsEnabled() ? "https://" : "http://";
    return std::string(scheme) + GetConfiguredHost() + ":" + std::to_string(GetConfiguredPort());
}

std::string VoiceLabClient::GetDeviceKey() const {
    Settings settings("voice_lab", false);
    auto device_key = settings.GetString("device_key", CONFIG_VOICE_LAB_DEVICE_KEY);
    if (device_key.empty()) {
        device_key = DeriveDeviceKeyFromMac();
    }
    return device_key;
}

std::string VoiceLabClient::GetDeviceToken() const {
    Settings settings("voice_lab", false);
    auto token = settings.GetString("device_token", "");
    if (token.empty()) {
        token = settings.GetString("token", CONFIG_VOICE_LAB_DEVICE_TOKEN);
    }
    return token;
}

std::string VoiceLabClient::GetEnrollmentCode() const {
    Settings settings("voice_lab", false);
    return settings.GetString("enrollment_code", "");
}

std::string VoiceLabClient::GetHardwareProfile() const {
    Settings settings("voice_lab", false);
    auto value = settings.GetString("hw_profile", CONFIG_VOICE_LAB_HARDWARE_PROFILE);
    return value.empty() ? CONFIG_VOICE_LAB_HARDWARE_PROFILE : value;
}

std::string VoiceLabClient::GetAudioFrontend() const {
    auto board_identity = Board::GetInstance().GetAudioFrontendIdentity();
    if (!board_identity.empty()) return board_identity;
    Settings settings("voice_lab", false);
    auto value = settings.GetString("audio_frontend", CONFIG_VOICE_LAB_AUDIO_FRONTEND);
    return value.empty() ? CONFIG_VOICE_LAB_AUDIO_FRONTEND : value;
}

std::string VoiceLabClient::BuildHttpUrl(const std::string& path) const {
    return std::string(IsTlsEnabled() ? "https://" : "http://") + GetConfiguredHost() + ":" +
           std::to_string(GetConfiguredPort()) + path;
}

std::string VoiceLabClient::BuildWebsocketUrl(const std::string& path) const {
    return std::string(IsTlsEnabled() ? "wss://" : "ws://") + GetConfiguredHost() + ":" +
           std::to_string(GetConfiguredPort()) + path;
}

bool VoiceLabClient::PairWithEnrollmentCode(const std::string& enrollment_code) {
    auto normalized_code = NormalizeEnrollmentCode(enrollment_code);
    if (normalized_code.empty()) {
        ESP_LOGW(TAG, "Voice Lab enrollment code is empty");
        return false;
    }

    {
        Settings settings("voice_lab", true);
        settings.SetString("enrollment_code", normalized_code);
        settings.EraseKey("device_token");
        settings.EraseKey("token");
    }
    return EnrollIfNeeded();
}

void VoiceLabClient::ClearPairing() {
    Disconnect();
    customer_bound_.store(false);
    {
        std::lock_guard<std::mutex> lock(binding_mutex_);
        binding_code_.clear();
        binding_code_deadline_us_ = 0;
    }
    Settings settings("voice_lab", true);
    settings.EraseKey("device_token");
    settings.EraseKey("token");
    settings.EraseKey("enrollment_code");
    settings.EraseKey("claim_pending");
    settings.EraseKey("claim_proof");
    ESP_LOGI(TAG, "Voice Lab pairing state cleared from NVS");
}

void VoiceLabClient::ResetVoiceLabSettings() {
    ClearPairing();
    SsidManager::GetInstance().Clear();

    Settings settings("voice_lab", true);
    settings.EraseKey("server_url");
    settings.EraseKey("server_host");
    settings.EraseKey("server_port");
    settings.EraseKey("server_tls");
    settings.EraseKey("device_key");
    settings.EraseKey("device_token");
    settings.EraseKey("token");
    settings.EraseKey("enrollment_code");
    settings.EraseKey("hw_profile");
    settings.EraseKey("audio_frontend");
    settings.EraseKey("auto_connect");
    ESP_LOGI(TAG, "Voice Lab settings and saved Wi-Fi credentials reset from NVS");
}

bool VoiceLabClient::RestoreFactorySettings() {
    bool expected = false;
    if (!factory_reset_active_.compare_exchange_strong(expected, true))
        return false;
    const auto state = GetUserState();
    if (IsRecording() || state == UserState::Starting || state == UserState::Requesting ||
        state == UserState::Stopping || tail_pending_.load()) {
        factory_reset_active_.store(false);
        return false;
    }
    // Drain the existing claim/connect worker before changing persistent
    // identity: it must not write an old credential after reset.
    Disconnect();
    const auto deadline = esp_timer_get_time() + 15000000;
    while ((connecting_.load() || binding_active_.load()) && esp_timer_get_time() < deadline)
        vTaskDelay(pdMS_TO_TICKS(50));
    bool ok = !connecting_.load() && !binding_active_.load();
    const auto token = GetDeviceToken();
    if (ok && !token.empty()) {
        ok = Board::GetInstance().IsNetworkConnected() && EnsureSystemTimeForTls(IsTlsEnabled());
        if (ok) {
            int status = 0;
            auto* reply = BindingHttp("release", "", token, status);
            auto* result = cJSON_GetObjectItem(reply, "state");
            ok = status == 200 && cJSON_IsString(result) &&
                 strcmp(result->valuestring, "released") == 0;
            cJSON_Delete(reply);
        }
    } else if (ok) {
        const auto proof = Settings("voice_lab", false).GetString("claim_proof");
        if (!proof.empty()) {
            ok =
                Board::GetInstance().IsNetworkConnected() && EnsureSystemTimeForTls(IsTlsEnabled());
            if (ok) {
                int status = 0;
                auto* reply = BindingHttp("cancel", proof, "", status);
                auto* result = cJSON_GetObjectItem(reply, "state");
                ok = status == 200 && cJSON_IsString(result) &&
                     strcmp(result->valuestring, "cancelled") == 0;
                cJSON_Delete(reply);
            }
        }
    }
    if (ok) {
        ResetVoiceLabSettings();
        return true;
    }
    factory_reset_active_.store(false);
    ConnectAsync();
    return false;
}

bool VoiceLabClient::EnrollIfNeeded() {
    auto existing_token = GetDeviceToken();
    if (!existing_token.empty()) {
        return ConfirmPendingBinding();
    }

    auto enrollment_code = NormalizeEnrollmentCode(GetEnrollmentCode());
    if (enrollment_code.empty()) {
        bool expected = false;
        if (!binding_active_.compare_exchange_strong(expected, true))
            return false;
        const bool result = RunCustomerBinding("");
        binding_active_.store(false);
        return result;
    }
    if (!EnsureSystemTimeForTls(IsTlsEnabled())) {
        return false;
    }

    auto device_key = GetDeviceKey();
    auto host = GetConfiguredHost();
    auto port = GetConfiguredPort();
    auto tls = IsTlsEnabled();
    if (!tls && (port == 443 || port == 1883)) {
        ESP_LOGE(TAG,
                 "Invalid Voice Lab config: NoTls is set on a TLS port. Use voice-lab.cloud:1883 "
                 "tls=true or 106.55.21.5:18100 tls=false");
        return false;
    }
    auto url = BuildHttpUrl("/api/v1/devices/" + device_key + "/enroll");
    ESP_LOGI(TAG, "Pairing Voice Lab device %s with enrollment code", device_key.c_str());

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "code", enrollment_code.c_str());
    auto body = PrintJson(root);
    cJSON_Delete(root);

    auto http = Board::GetInstance().GetNetwork()->CreateHttp(2);
    http->SetTimeout(kEnrollmentHttpTimeoutMs);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Cache-Control", "no-store");
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid());
    http->SetContent(std::move(body));

    if (!http->Open("POST", url)) {
        ESP_LOGE(TAG, "Voice Lab enrollment HTTP open failed, code=%d", http->GetLastError());
        return false;
    }

    int status_code = http->GetStatusCode();
    auto response = http->ReadAll();
    http->Close();
    if (status_code != 200) {
        ESP_LOGE(TAG, "Voice Lab enrollment failed, status=%d", status_code);
        if (!response.empty()) {
            ESP_LOGW(TAG, "Voice Lab enrollment error response: %.*s",
                     static_cast<int>(std::min<size_t>(response.size(), 160)), response.c_str());
        }
        return false;
    }

    cJSON* response_root = cJSON_Parse(response.c_str());
    if (response_root == nullptr) {
        ESP_LOGE(TAG, "Voice Lab enrollment response is not JSON");
        return false;
    }
    auto response_device_key = cJSON_GetObjectItem(response_root, "deviceKey");
    auto response_token = cJSON_GetObjectItem(response_root, "deviceToken");
    bool ok = cJSON_IsString(response_device_key) &&
              device_key == response_device_key->valuestring && cJSON_IsString(response_token) &&
              strncmp(response_token->valuestring, "vld_", 4) == 0;
    std::string device_token = ok ? response_token->valuestring : "";
    cJSON_Delete(response_root);

    if (!ok) {
        ESP_LOGE(TAG, "Voice Lab enrollment response did not contain a valid device credential");
        return false;
    }

    {
        Settings settings("voice_lab", true);
        settings.SetString("device_token", device_token);
        settings.EraseKey("enrollment_code");
    }
    ESP_LOGI(TAG, "Voice Lab device paired successfully; credential stored in NVS");
    return true;
}

cJSON* VoiceLabClient::BindingHttp(const char* action, const std::string& proof,
                                   const std::string& existing_token, int& status) {
    status = 0;
    if (!IsTlsEnabled() || !Board::GetInstance().IsNetworkConnected())
        return nullptr;
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "deviceKey", GetDeviceKey().c_str());
    cJSON_AddStringToObject(body, "proof", proof.c_str());
    if (strcmp(action, "start") == 0)
        cJSON_AddStringToObject(body, "hardwareProfile", GetHardwareProfile().c_str());
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(2);
    http->SetTimeout(kEnrollmentHttpTimeoutMs);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Cache-Control", "no-store");
    if (!existing_token.empty())
        http->SetHeader("X-Device-Token", existing_token);
    http->SetContent(PrintJson(body));
    cJSON_Delete(body);
    if (!http->Open("POST", BuildHttpUrl(std::string("/api/v1/device-claims/") + action)))
        return nullptr;
    status = http->GetStatusCode();
    auto response = http->ReadAll();
    http->Close();
    // No response body, code, proof or credential is written to logs/status.
    if (response.size() > 4096)
        return nullptr;
    return cJSON_Parse(response.c_str());
}

bool VoiceLabClient::ConfirmPendingBinding() {
    Settings settings("voice_lab", false);
    if (!settings.GetBool("claim_pending", false))
        return true;
    const auto token = GetDeviceToken();
    if (token.size() != 68 || token.compare(0, 4, "vld_") != 0)
        return false;
    int status = 0;
    auto* reply = BindingHttp("confirm", token.substr(4), "", status);
    auto* state = cJSON_GetObjectItem(reply, "state");
    const bool ok =
        status == 200 && cJSON_IsString(state) && strcmp(state->valuestring, "confirmed") == 0;
    cJSON_Delete(reply);
    if (ok) {
        Settings saved("voice_lab", true);
        saved.EraseKey("claim_pending");
        saved.EraseKey("claim_proof");
        saved.EraseKey("enrollment_code");
        customer_bound_.store(true);
    }
    return ok;
}

std::string VoiceLabClient::GetBindingCode() const {
    std::lock_guard<std::mutex> lock(binding_mutex_);
    return esp_timer_get_time() < binding_code_deadline_us_ ? binding_code_ : "";
}

void VoiceLabClient::BeginCustomerBinding(bool announce) {
    if (factory_reset_active_.load())
        return;
    std::unique_lock<std::mutex> operation(recording_mutex_, std::try_to_lock);
    if (!operation.owns_lock())
        return;
    if (IsRecording() || customer_bound_.load() || GetUserState() == UserState::Requesting ||
        GetUserState() == UserState::Starting || GetUserState() == UserState::Stopping ||
        !Board::GetInstance().IsNetworkConnected())
        return;
    if (!GetBindingCode().empty()) {
        if (announce)
            QueueVoiceLabPrompt(VoiceLabPrompt::BindingCode);
        return;
    }
    bool expected = false;
    if (!binding_active_.compare_exchange_strong(expected, true))
        return;
    binding_announce_ = announce;
    if (xTaskCreate(
            [](void* arg) {
                auto* client = static_cast<VoiceLabClient*>(arg);
                const bool ok =
                    client->RunCustomerBinding(client->GetDeviceToken(), client->binding_announce_);
                client->binding_active_.store(false);
                if (ok && !client->IsConnected())
                    client->ConnectAsync();
                else
                    client->SetUserState(client->IsConnected() ? UserState::Ready
                                                               : UserState::Error);
                vTaskDelete(nullptr);
            },
            "vl_binding", 8192, this, 2, nullptr) != pdPASS) {
        binding_active_.store(false);
    }
}

bool VoiceLabClient::RunCustomerBinding(const std::string& existing_token, bool announce) {
    if (!EnsureSystemTimeForTls(IsTlsEnabled()))
        return false;
    const auto generation = connection_generation_.load();
    auto proof = Settings("voice_lab", false).GetString("claim_proof");
    if (proof.empty()) {
        uint8_t random[32];
        esp_fill_random(random, sizeof(random));
        const char hex[] = "0123456789abcdef";
        proof.reserve(64);
        for (auto value : random) {
            proof.push_back(hex[value >> 4]);
            proof.push_back(hex[value & 15]);
        }
        // Persist before sending: a lost response or reboot must reuse this
        // exact pending request, and factory reset needs its cancellation proof.
        nvs_handle_t nvs = 0;
        esp_err_t saved = nvs_open("voice_lab", NVS_READWRITE, &nvs);
        if (saved == ESP_OK) {
            saved = nvs_set_str(nvs, "claim_proof", proof.c_str());
            if (saved == ESP_OK)
                saved = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (saved != ESP_OK)
            return false;
    }
    if (proof.size() != 64 || proof.find_first_not_of("0123456789abcdef") != std::string::npos)
        return false;
    int status = 0;
    auto* reply = BindingHttp("start", proof, existing_token, status);
    auto* state = cJSON_GetObjectItem(reply, "state");
    if (status == 200 && cJSON_IsString(state) &&
        strcmp(state->valuestring, "already_bound") == 0) {
        customer_bound_.store(true);
        cJSON_Delete(reply);
        return true;
    }
    auto* code = cJSON_GetObjectItem(reply, "code");
    auto* expires = cJSON_GetObjectItem(reply, "expiresInSeconds");
    const bool resume_claimed =
        status == 200 && cJSON_IsString(state) && strcmp(state->valuestring, "claimed") == 0;
    if (!resume_claimed &&
        (status != 200 || !cJSON_IsString(code) || strlen(code->valuestring) != 8 ||
         strspn(code->valuestring, "0123456789") != 8 || !cJSON_IsNumber(expires) ||
         expires->valueint <= 0 || expires->valueint > 300)) {
        cJSON_Delete(reply);
        ESP_LOGW(TAG, "Customer binding unavailable, HTTP status=%d", status);
        return false;
    }
    const auto deadline =
        esp_timer_get_time() + int64_t(resume_claimed ? 300 : expires->valueint) * 1000000;
    if (!resume_claimed) {
        std::lock_guard<std::mutex> lock(binding_mutex_);
        binding_code_ = code->valuestring;
        binding_code_deadline_us_ = deadline;
    }
    cJSON_Delete(reply);
    SetUserState(UserState::Connecting);
    if (!resume_claimed && announce)
        QueueVoiceLabPrompt(VoiceLabPrompt::BindingCode);
    bool confirmed = false;
    while (esp_timer_get_time() < deadline && generation == connection_generation_.load() &&
           !manual_disconnect_.load() && Board::GetInstance().IsNetworkConnected()) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        reply = BindingHttp("poll", proof, "", status);
        state = cJSON_GetObjectItem(reply, "state");
        const bool claimed = status == 200 && cJSON_IsString(state) &&
                             (strcmp(state->valuestring, "claimed") == 0 ||
                              strcmp(state->valuestring, "confirmed") == 0);
        cJSON_Delete(reply);
        if (!claimed) {
            if (status == 403 || status == 409)
                break;
            continue;
        }
        if (generation != connection_generation_.load() || manual_disconnect_.load() ||
            !Board::GetInstance().IsNetworkConnected())
            break;
        // Customer authorization has succeeded. Persist the candidate and a
        // receipt marker atomically before confirming credential delivery, so a
        // power loss here can finish registration at the next boot.
        if (existing_token.empty()) {
            nvs_handle_t nvs = 0;
            esp_err_t saved = nvs_open("voice_lab", NVS_READWRITE, &nvs);
            if (saved == ESP_OK) {
                saved = nvs_set_str(nvs, "device_token", ("vld_" + proof).c_str());
                if (saved == ESP_OK)
                    saved = nvs_set_u8(nvs, "claim_pending", 1);
                if (saved == ESP_OK)
                    saved = nvs_commit(nvs);
                nvs_close(nvs);
            }
            if (saved != ESP_OK) {
                ESP_LOGE(TAG, "Could not persist authorized registration receipt");
                break;
            }
            confirmed = ConfirmPendingBinding();
        } else {
            reply = BindingHttp("confirm", proof, "", status);
            state = cJSON_GetObjectItem(reply, "state");
            confirmed = status == 200 && cJSON_IsString(state) &&
                        strcmp(state->valuestring, "confirmed") == 0;
            cJSON_Delete(reply);
        }
        if (confirmed) {
            customer_bound_.store(true);
            if (announce)
                QueueVoiceLabPrompt(VoiceLabPrompt::BindingDone);
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(binding_mutex_);
        binding_code_.clear();
        binding_code_deadline_us_ = 0;
    }
    return confirmed;
}

bool VoiceLabClient::IsConnected() const { return connected_.load(); }

void VoiceLabClient::ConnectAsync() {
    if (factory_reset_active_.load())
        return;
    if (!IsAutoConnectEnabled() || GetConfiguredHost().empty()) {
        return;
    }
    if (!EnsureControlTask())
        return;
    manual_disconnect_.store(false);
    EnsureHeartbeatTask();
    EnsureUsbProvisioningTask();

    bool expected = false;
    if (!connecting_.compare_exchange_strong(expected, true)) {
        return;
    }
    int64_t unset = 0;
    connection_wait_started_us_.compare_exchange_strong(unset, esp_timer_get_time());
    if (esp_timer_get_time() - connection_wait_started_us_.load() < 60000000)
        SetUserState(UserState::Connecting);

    xTaskCreate(
        [](void* arg) {
            auto* client = static_cast<VoiceLabClient*>(arg);
            bool connected = client->Connect();
            if (connected) {
                client->connection_wait_started_us_.store(0);
            } else if (!client->manual_disconnect_.load()) {
                const bool timed_out =
                    esp_timer_get_time() - client->connection_wait_started_us_.load() >= 60000000;
                const bool announce_failure =
                    timed_out && client->GetUserState() != UserState::Error;
                client->SetUserState(timed_out ? UserState::Error : UserState::Connecting);
                if (announce_failure)
                    QueueVoiceLabPrompt(VoiceLabPrompt::ConnectionFailed);
            }
            client->connecting_.store(false);
            if (!connected && !client->manual_disconnect_.load()) {
                client->ScheduleReconnect();
            }
            vTaskDelete(nullptr);
        },
        "voice_lab_conn", 4096 * 2, this, 2, nullptr);
}

bool VoiceLabClient::Connect() {
    if (!EnsureControlTask())
        return false;
    const auto generation = connection_generation_.load();
    if (GetConfiguredHost().empty()) {
        ESP_LOGI(TAG, "Voice Lab server host is empty, skip connect");
        return false;
    }
    if (!EnsureSystemTimeForTls(IsTlsEnabled())) {
        return false;
    }
    if (generation != connection_generation_.load() || manual_disconnect_.load())
        return false;
    const auto existing_token = GetDeviceToken();
    if (!existing_token.empty()) {
        int status = 0;
        auto* reply = BindingHttp("status", "", existing_token, status);
        auto* state = cJSON_GetObjectItem(reply, "state");
        const bool released =
            status == 200 && cJSON_IsString(state) && strcmp(state->valuestring, "released") == 0;
        cJSON_Delete(reply);
        if (generation != connection_generation_.load() || manual_disconnect_.load())
            return false;
        if (released) {
            ClearPairing();
            // Reboot also clears all in-memory lease/revision/binding state.
            // Wi-Fi stays intact, so the next boot enters fresh claiming.
            esp_restart();
            return false;
        }
    }
    if (!EnrollIfNeeded()) {
        return false;
    }
    if (generation != connection_generation_.load() || manual_disconnect_.load())
        return false;
    EnsureHeartbeatTask();

    auto device_key = GetDeviceKey();
    auto token = GetDeviceToken();
    auto control_url = BuildWebsocketUrl("/api/v1/devices/" + device_key + "/control");

    std::lock_guard<std::mutex> lock(mutex_);
    if (generation != connection_generation_.load() || manual_disconnect_.load())
        return false;
    if (connected_.load() && control_websocket_ != nullptr && control_websocket_->IsConnected() &&
        esp_timer_get_time() - last_control_rx_us_.load() < kControlSilenceLimitUs) {
        return true;
    }
    if (control_websocket_ != nullptr) {
        // A socket may still report connected after its peer becomes unreachable.
        // Dispose of it locally; sending a close frame can block on the dead link.
        connected_.store(false);
        control_websocket_.reset();
    }

    ESP_LOGI(TAG, "Connecting to Voice Lab control: %s", control_url.c_str());
    const bool result = ConnectControlLocked(control_url, token);
    if (generation != connection_generation_.load() || manual_disconnect_.load()) {
        connected_.store(false);
        if (control_websocket_)
            control_websocket_->Close();
        return false;
    }
    return result;
}

bool VoiceLabClient::ConnectControlLocked(const std::string& url, const std::string& token) {
    auto network = Board::GetInstance().GetNetwork();
    control_websocket_ = network->CreateWebSocket(3);
    // Assignment has disposed of the preceding socket and its callbacks.
    if (!tail_pending_.load()) {
        latest_idle_revision_.store(-1);
        active_revision_.store(-1);
    }
    if (control_websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create Voice Lab control websocket");
        connected_.store(false);
        return false;
    }

    if (!token.empty()) {
        control_websocket_->SetHeader("X-Device-Token", token.c_str());
    }
    control_websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    control_websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    control_websocket_->SetHeader("Voice-Lab-Protocol", kControlSchemaVersion);
    if (archive_recording_.load()) {
        control_websocket_->SetHeader("Voice-Lab-Archive-Run", recording_id_.c_str());
        control_websocket_->SetHeader("Voice-Lab-Archive-Boot", std::to_string(boot_id_).c_str());
    }
    control_websocket_->SetReceiveBufferSize(4096);

    control_websocket_->OnData([this](const char* data, size_t len, bool binary) {
        if (binary) {
            ESP_LOGW(TAG, "Ignoring unexpected binary control message, len=%u",
                     static_cast<unsigned>(len));
            return;
        }

        cJSON* root = cJSON_ParseWithLength(data, len);
        if (root == nullptr) {
            ESP_LOGW(TAG, "Invalid Voice Lab control JSON: %.*s", static_cast<int>(len), data);
            return;
        }
        HandleJson(root);
        cJSON_Delete(root);
    });

    control_websocket_->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Voice Lab control disconnected");
        connected_.store(false);
        control_epoch_.fetch_add(1);
        if (!recording_.load() && !tail_pending_.load())
            AbortRecording();
        if (!manual_disconnect_.load()) {
            ScheduleReconnect();
        }
    });

    if (!control_websocket_->Connect(url.c_str())) {
        ESP_LOGE(TAG, "Failed to connect Voice Lab control, code=%d",
                 control_websocket_->GetLastError());
        control_websocket_.reset();
        connected_.store(false);
        return false;
    }

    last_control_rx_us_.store(esp_timer_get_time());
    connected_.store(true);
    if (boot_id_ == 0) {
        // Keep stream sequence numbers monotonic for the entire boot. The
        // server deduplicates on (deviceKey, bootId), including separate tests.
        boot_id_ = (static_cast<uint64_t>(esp_random()) << 20) |
                   (static_cast<uint64_t>(esp_timer_get_time()) & 0xfffff);
    }
    if (!tail_pending_.load())
        SetUserState(UserState::Ready);
    SendHelloLocked();
    return true;
}

bool VoiceLabClient::ConnectAudioLocked(const std::string& url, const std::string& token) {
    if (audio_websocket_ != nullptr && audio_websocket_->IsConnected()) {
        audio_connected_.store(true);
        return true;
    }

    auto network = Board::GetInstance().GetNetwork();
    audio_websocket_ = network->CreateWebSocket(4);
    if (audio_websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create Voice Lab audio websocket");
        audio_connected_.store(false);
        return false;
    }

    if (!token.empty()) {
        audio_websocket_->SetHeader("X-Device-Token", token.c_str());
    }
    audio_websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    audio_websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    audio_websocket_->SetHeader("Voice-Lab-Audio-Protocol", kAudioProtocol);
    if (recording_revision_ >= 0) {
        audio_websocket_->SetHeader("Voice-Lab-Capture-Ready", "1");
        audio_websocket_->SetHeader("Voice-Lab-Recording-Id", recording_id_.c_str());
        audio_websocket_->SetHeader("Voice-Lab-Revision",
                                    std::to_string(recording_revision_).c_str());
        audio_websocket_->SetHeader("Voice-Lab-Boot-Id", std::to_string(boot_id_).c_str());
    }
    audio_websocket_->SetReceiveBufferSize(2048);

    audio_websocket_->OnData([this](const char* data, size_t len, bool binary) {
        if (binary) {
            ESP_LOGW(TAG, "Ignoring unexpected binary audio message, len=%u",
                     static_cast<unsigned>(len));
            return;
        }

        cJSON* root = cJSON_ParseWithLength(data, len);
        if (root == nullptr) {
            ESP_LOGW(TAG, "Invalid Voice Lab audio JSON: %.*s", static_cast<int>(len), data);
            return;
        }
        HandleAudioJson(root);
        cJSON_Delete(root);
    });

    audio_websocket_->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Voice Lab audio disconnected");
        audio_connected_.store(false);
        // The media worker reconnects and replays the bounded unacknowledged
        // prefix. A disconnect alone must not discard already captured audio.
    });

    if (!audio_websocket_->Connect(url.c_str())) {
        ESP_LOGE(TAG, "Failed to connect Voice Lab audio, code=%d",
                 audio_websocket_->GetLastError());
        audio_websocket_.reset();
        audio_connected_.store(false);
        return false;
    }

    audio_connected_.store(true);
    return true;
}

void VoiceLabClient::CloseAudioLocked() {
    if (audio_websocket_ != nullptr) {
        audio_websocket_->Close();
        audio_websocket_.reset();
    }
    audio_connected_.store(false);
}

void VoiceLabClient::Disconnect() {
    manual_disconnect_.store(true);
    connection_wait_started_us_.store(0);
    connection_generation_.fetch_add(1);
    control_epoch_.fetch_add(1);
    AbortRecording();

    {
        std::lock_guard<std::mutex> media(media_mutex_);
        CloseAudioLocked();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (control_websocket_ != nullptr) {
        control_websocket_->Close();
        control_websocket_.reset();
    }
    connected_.store(false);
}

void VoiceLabClient::SetUserState(UserState state) {
    if (user_state_.exchange(state) == state)
        return;
    Application::GetInstance().Schedule([this]() {
        auto& board = Board::GetInstance();
        if (auto* led = board.GetLed())
            led->OnStateChanged();
#if CONFIG_VOICE_LAB_STANDALONE_MODE
        if (Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring)
            return;
        // Standalone capture does not open the Xiaozhi protocol's audio channel,
        // so it must own the Wi-Fi performance lifecycle itself. Keep the link
        // awake through pause and final audio confirmation as well.
        const auto current_state = user_state_.load();
        const bool idle = !tail_pending_.load() &&
                          (current_state == UserState::Ready || current_state == UserState::Error);
        board.SetPowerSaveLevel(idle ? PowerSaveLevel::LOW_POWER : PowerSaveLevel::PERFORMANCE);
        auto* display = board.GetDisplay();
        if (!display)
            return;
        switch (user_state_.load()) {
            case UserState::Ready:
                display->SetStatus("待机，请在网页开始测试");
                break;
            case UserState::Starting:
                display->SetStatus("正在连接录音");
                break;
            case UserState::Requesting:
                display->SetStatus("已请求开始，请等待授权");
                break;
            case UserState::Recording:
                display->SetStatus("正在录音");
                break;
            case UserState::Stopping:
                display->SetStatus("已停止采集，正在整理");
                break;
            case UserState::Connecting:
                display->SetStatus("正在连接服务");
                break;
            case UserState::Error:
                display->SetStatus("录音已停止，请查看网页");
                break;
        }
#endif
    });
}

void VoiceLabClient::AbortRecording() {
    // No network calls or network mutex: this also runs from the safety timer.
    abort_generation_.fetch_add(1);
    recording_.store(false);
    start_request_deadline_us_.store(0);
    interrupted_.store(true);
    Application::GetInstance().GetAudioService().EnableExternalCapture(false);
    SetUserState(UserState::Error);
}

void VoiceLabClient::NotifyNetworkDisconnected() {
    manual_disconnect_.store(true);
    connected_.store(false);
    connection_generation_.fetch_add(1);
    control_epoch_.fetch_add(1);
    if (!recording_.load() && !tail_pending_.load())
        AbortRecording();
}

bool VoiceLabClient::EnsureControlTask() {
    static const bool ready = [this]() {
#if CONFIG_VOICE_LAB_STANDALONE_MODE
        // The failure hook must not allocate memory or use buffered logging.
        ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback([](size_t bytes, uint32_t caps,
                                                                    const char* function) {
            esp_rom_printf(
                "VoiceLab allocation failed: bytes=%u caps=0x%x dma_free=%u "
                "dma_largest=%u function=%s\n",
                static_cast<unsigned>(bytes), static_cast<unsigned>(caps),
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)), function);
        }));
#endif
        control_queue_ = xQueueCreate(8, sizeof(ControlMessage));
        session_queue_ = xQueueCreate(8, sizeof(ControlMessage));
        if (!control_queue_ || !session_queue_)
            return false;
        if (xTaskCreate(
                [](void* arg) {
                    auto* client = static_cast<VoiceLabClient*>(arg);
                    while (true) {
                        ControlMessage message{};
                        if (xQueueReceive(client->session_queue_, &message, pdMS_TO_TICKS(50)) ==
                            pdTRUE) {
                            auto* type = cJSON_GetObjectItem(message.json, "type");
                            if (message.epoch == client->control_epoch_.load()) {
                                if (client->handled_control_epoch_ != message.epoch) {
                                    if (!client->recording_.load() && !client->tail_pending_.load())
                                        client->recording_guard_.Reset();
                                    client->handled_control_epoch_ = message.epoch;
                                }
                                if (strcmp(type->valuestring, "desired_config") == 0) {
                                    client->ApplyDesiredConfig(message.json, message.epoch,
                                                               message.received_at_us);
                                } else if (strcmp(type->valuestring, "recording_request_result") ==
                                               0 ||
                                           strcmp(type->valuestring, "recording_lease") == 0 ||
                                           strcmp(type->valuestring, "recording_stop") == 0) {
                                    client->HandleRecordingResponse(message.json);
                                } else if (strcmp(type->valuestring, "ping") == 0) {
                                    client->SendJson("{\"type\":\"pong\"}");
                                } else if (strcmp(type->valuestring, "playback") == 0) {
                                    auto* action = cJSON_GetObjectItem(message.json, "action");
                                    auto* url = cJSON_GetObjectItem(message.json, "url");
                                    if (cJSON_IsString(action) &&
                                        strcmp(action->valuestring, "play_url") == 0 &&
                                        cJSON_IsString(url)) {
                                        client->RequestPlayback(url->valuestring);
                                    } else if (cJSON_IsString(action) &&
                                               strcmp(action->valuestring, "stop") == 0) {
                                        client->StopPlayback();
                                    }
                                }
                            }
                            cJSON_Delete(message.json);
                        }
                        if (client->tail_pending_.load() && !client->recording_.load()) {
                            client->StopRecording();
                        }
                    }
                },
                "voice_lab_session", 8192, this, 2, nullptr) != pdPASS) {
            vQueueDelete(control_queue_);
            control_queue_ = nullptr;
            return false;
        }
        if (xTaskCreate(
                [](void* arg) {
                    auto* client = static_cast<VoiceLabClient*>(arg);
                    while (true) {
                        ControlMessage message{};
                        if (xQueueReceive(client->control_queue_, &message, pdMS_TO_TICKS(50)) ==
                            pdTRUE) {
                            const auto* type = cJSON_GetObjectItem(message.json, "type");
                            if (message.epoch != client->control_epoch_.load()) {
                                cJSON_Delete(message.json);
                            } else if (JsonText(type, "ping")) {
                                cJSON_Delete(message.json);
                                client->SendJson("{\"type\":\"pong\"}", message.epoch);
                            } else if (JsonText(type, "recording_lease") ||
                                       JsonText(type, "recording_request_result")) {
                                client->HandleRecordingResponse(message.json);
                                cJSON_Delete(message.json);
                            } else if (xQueueSend(client->session_queue_, &message, 0) != pdTRUE) {
                                cJSON_Delete(message.json);
                                client->AbortRecording();
                            }
                        }
                        if (client->recording_.load() && client->IsConnected())
                            client->MaybeRenewRecordingLease();
                    }
                },
                "voice_lab_control", 4096, this, 2, nullptr) != pdPASS)
            return false;
        if (xTaskCreate(
                [](void* arg) {
                    auto* client = static_cast<VoiceLabClient*>(arg);
                    while (true) {
                        client->PumpMedia();
                        vTaskDelay(pdMS_TO_TICKS(10));
                    }
                },
                "voice_lab_media", 8192, this, 2, nullptr) != pdPASS)
            return false;
        esp_timer_create_args_t args{};
        args.callback = [](void* arg) {
            auto* client = static_cast<VoiceLabClient*>(arg);
            const auto now = esp_timer_get_time();
            auto requested_until = client->start_request_deadline_us_.load();
            if (requested_until > 0 && now >= requested_until &&
                client->start_request_deadline_us_.compare_exchange_strong(requested_until, 0)) {
                // Socket writes/control work can be blocked; customer feedback
                // must still time out independently of either worker.
                if (client->GetUserState() == UserState::Requesting)
                    client->SetUserState(UserState::Error);
                QueueVoiceLabPrompt(VoiceLabPrompt::StartFailed);
            }
            // Check liveness even in standby and independently of a blocked
            // heartbeat writer. The heartbeat task schedules the reconnect;
            // this timer must never join a socket or acquire its send mutex.
            if (client->connected_.load() &&
                now - client->last_control_rx_us_.load() >= kControlSilenceLimitUs &&
                client->connected_.exchange(false)) {
                ESP_LOGW(TAG, "Control heartbeat expired: rx_age_ms=%lld; reconnect required",
                         static_cast<long long>((now - client->last_control_rx_us_.load()) / 1000));
                client->control_epoch_.fetch_add(1);
                if (!client->archive_recording_.load())
                    client->AbortRecording();
            }
            if (!client->recording_.load())
                return;
            const auto lease_deadline = client->lease_deadline_us_.load();
            if (VoiceLabRecordingLease::DeadlineExpired(client->recording_deadline_us_.load(),
                                                        now) ||
                VoiceLabRecordingLease::DeadlineExpired(lease_deadline, now) ||
                (!client->archive_recording_.load() &&
                 now - client->last_control_rx_us_.load() >= kControlSilenceLimitUs)) {
                client->AbortRecording();
            }
        };
        args.arg = this;
        args.name = "voice_lab_safety";
        if (esp_timer_create(&args, &safety_timer_) != ESP_OK ||
            esp_timer_start_periodic(safety_timer_, 250000) != ESP_OK)
            return false;
        return true;
    }();
    return ready;
}

void VoiceLabClient::EnsureHeartbeatTask() {
    bool expected = false;
    if (!heartbeat_started_.compare_exchange_strong(expected, true)) {
        return;
    }

    xTaskCreate(
        [](void* arg) {
            auto* client = static_cast<VoiceLabClient*>(arg);
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(kControlHeartbeatIntervalMs));
                if (!client->IsAutoConnectEnabled() || client->GetConfiguredHost().empty()) {
                    continue;
                }
                if (client->manual_disconnect_.load() || client->connecting_.load() ||
                    client->binding_active_.load()) {
                    continue;
                }
                if (client->IsConnected()) {
                    // A spoken cue or capture-transition ACK can occupy the
                    // control worker. Lease requests must remain independent.
                    client->MaybeRenewRecordingLease();
                    if (!client->SendJson("{\"type\":\"ping\"}")) {
                        ESP_LOGW(TAG, "Voice Lab heartbeat ping failed");
                        client->connected_.store(false);
                        client->ScheduleReconnect();
                    }
                } else {
                    ESP_LOGI(TAG, "Voice Lab heartbeat detected disconnected control channel");
                    client->ScheduleReconnect();
                }
            }
        },
        "voice_lab_heartbeat", 4096, this, 2, nullptr);
}

void VoiceLabClient::EnsureUsbProvisioningTask() {
    bool expected = false;
    if (!g_usb_provisioning_task_started.compare_exchange_strong(expected, true)) {
        return;
    }

    xTaskCreate(
        [](void*) {
            ESP_LOGI(TAG, "Voice Lab USB provisioning ready. Type: vl pair XXXX-XXXX");
            char line[128];
            while (true) {
                if (fgets(line, sizeof(line), stdin) == nullptr) {
                    vTaskDelay(pdMS_TO_TICKS(200));
                    continue;
                }

                std::string command = TrimAsciiWhitespace(line);
                if (command.empty()) {
                    continue;
                }
                if (Board::GetInstance().HandleConsoleCommand(command)) {
                    continue;
                }
                // Physical-console diagnostics affect only this device. The
                // owning worker performs teardown; never destroy a live socket here.
                if (command == "vl reconnect audio") {
                    auto& client = VoiceLabClient::GetInstance();
                    if (client.recording_.load()) {
                        client.audio_connected_.store(false);
                        ESP_LOGI(TAG, "Physical console requested media reconnect");
                    }
                    continue;
                }
                if (command == "vl reconnect control") {
                    auto& client = VoiceLabClient::GetInstance();
                    client.connected_.store(false);
                    client.ConnectAsync();
                    ESP_LOGI(TAG, "Physical console requested control reconnect");
                    continue;
                }

                std::string code;
                if (command == "vl reset" || command == "voice_lab reset") {
                    VoiceLabClient::GetInstance().ResetVoiceLabSettings();
                    continue;
                }
                if (command == "vl unpair" || command == "voice_lab unpair") {
                    VoiceLabClient::GetInstance().ClearPairing();
                    continue;
                }
                if (command == "vl status" || command == "voice_lab status") {
                    ESP_LOGI(TAG, "Voice Lab status: %s",
                             VoiceLabClient::GetInstance().GetStatusJson().c_str());
                    continue;
                }

                if (ConsumePrefix(command, "vl pair ")) {
                    code = command;
                } else if (ConsumePrefix(command, "voice_lab pair ")) {
                    code = command;
                } else if (ConsumePrefix(command, "pair ")) {
                    code = command;
                } else {
                    auto normalized = NormalizeEnrollmentCode(command);
                    if (normalized.size() == 9) {
                        code = normalized;
                    }
                }

                if (code.empty()) {
                    continue;
                }

                ESP_LOGI(TAG, "Voice Lab pairing command received from USB");
                bool paired = VoiceLabClient::GetInstance().PairWithEnrollmentCode(code);
                if (paired) {
                    ESP_LOGI(TAG, "Voice Lab USB pairing succeeded; connecting control channel");
                    VoiceLabClient::GetInstance().ConnectAsync();
                } else {
                    ESP_LOGW(
                        TAG,
                        "Voice Lab USB pairing failed; generate a fresh enrollment code and retry");
                }
            }
        },
        "voice_lab_usb", 4096, nullptr, 2, nullptr);
}

void VoiceLabClient::ScheduleReconnect() {
    if (!IsAutoConnectEnabled() || GetConfiguredHost().empty() || manual_disconnect_.load()) {
        return;
    }

    bool expected = false;
    if (!reconnect_scheduled_.compare_exchange_strong(expected, true)) {
        return;
    }

    ESP_LOGI(TAG, "Voice Lab reconnect scheduled");
    xTaskCreate(
        [](void* arg) {
            auto* client = static_cast<VoiceLabClient*>(arg);
            vTaskDelay(pdMS_TO_TICKS(3000));
            client->reconnect_scheduled_.store(false);
            if (!client->manual_disconnect_.load()) {
                client->ConnectAsync();
            }
            vTaskDelete(nullptr);
        },
        "voice_lab_reconn", 4096, this, 2, nullptr);
}

void VoiceLabClient::SendHelloLocked() {
    auto app_desc = esp_app_get_description();
    auto device_key = GetDeviceKey();
    auto boot_id = std::to_string(boot_id_);
    std::string firmware_build = std::string(app_desc->date) + " " + app_desc->time;
    const auto network_status = Board::GetInstance().GetBoardNetworkStatus();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddStringToObject(root, "controlSchemaVersion", kControlSchemaVersion);
    cJSON_AddNumberToObject(root, "recordingControlVersion", 1);
    cJSON_AddNumberToObject(root, "recordingFinalizationVersion", 1);
    cJSON_AddStringToObject(root, "deviceKey", device_key.c_str());
    cJSON_AddStringToObject(root, "deviceId", SystemInfo::GetMacAddress().c_str());
    cJSON_AddStringToObject(root, "clientId", Board::GetInstance().GetUuid().c_str());
    cJSON_AddStringToObject(root, "firmware", app_desc->version);
    cJSON_AddStringToObject(root, "firmwareVersion", app_desc->version);
    cJSON_AddStringToObject(root, "firmwareBuild", firmware_build.c_str());
    cJSON_AddStringToObject(root, "firmwareSha256", "unknown");
    cJSON_AddStringToObject(root, "sourceCommit", "unknown");
    cJSON_AddStringToObject(root, "hardwareProfile", GetHardwareProfile().c_str());
    cJSON_AddStringToObject(root, "boardName", BOARD_NAME);
    cJSON_AddStringToObject(root, "bootId", boot_id.c_str());
    cJSON_AddStringToObject(root, "capabilitySchemaVersion", kCapabilitySchemaVersion);
    cJSON_AddStringToObject(root, "audioFrontend", GetAudioFrontend().c_str());
    auto frontend_firmware = Board::GetInstance().GetAudioFrontendFirmwareIdentity();
    cJSON_AddStringToObject(root, "audioFrontendFirmware",
                           frontend_firmware.empty() ? kAudioFrontendFirmware : frontend_firmware.c_str());
    cJSON_AddNumberToObject(root, "rssi", network_status.rssi);
    cJSON_AddNumberToObject(root, "wifiChannel", network_status.channel);
    cJSON_AddStringToObject(root, "localIp", network_status.ip.c_str());
    cJSON_AddStringToObject(root, "serverHost", GetConfiguredHost().c_str());
    cJSON_AddNumberToObject(root, "serverPort", GetConfiguredPort());
    cJSON_AddBoolToObject(root, "serverTls", IsTlsEnabled());
    cJSON_AddStringToObject(root, "serverSource", "voice_lab_nvs_or_kconfig");
    cJSON_AddNumberToObject(root, "freeHeapBytes", esp_get_free_heap_size());
    cJSON_AddBoolToObject(root, "psramFound", heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0);
    cJSON_AddNumberToObject(root, "psramTotalBytes", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root, "freePsramBytes", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    cJSON* control_capabilities = cJSON_CreateArray();
    cJSON_AddItemToArray(control_capabilities, cJSON_CreateString("recording"));
    cJSON_AddItemToArray(control_capabilities, cJSON_CreateString("playback-url"));
    cJSON_AddItemToArray(control_capabilities, cJSON_CreateString(kAudioProtocol));
    if (Board::GetInstance().GetVoiceLabEvidenceChannels() >= 4)
        cJSON_AddItemToArray(control_capabilities, cJSON_CreateString("four-mic-evidence"));
    cJSON_AddItemToObject(root, "controlCapabilities", control_capabilities);

    cJSON* capabilities = cJSON_CreateObject();
    cJSON_AddBoolToObject(capabilities, "recording", true);
    cJSON_AddBoolToObject(capabilities, "playbackUrl", true);
    cJSON_AddStringToObject(capabilities, "audioProtocol", kAudioProtocol);
    cJSON_AddNumberToObject(capabilities, "recordingControlVersion", 1);
    cJSON_AddNumberToObject(capabilities, "recordingFinalizationVersion", 1);
    cJSON_AddItemToObject(root, "capabilities", capabilities);

    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "encoding", "pcm_s16le");
    cJSON_AddNumberToObject(audio, "sampleRate", kAudioSampleRate);
    cJSON_AddNumberToObject(audio, "channels", recording_channels_.load());
    cJSON_AddNumberToObject(audio, "frameDurationMs", kAudioFrameDurationMs);
    cJSON_AddStringToObject(audio, "inputSemantics",
                            "mono mixdown from Waveshare ESP32-S3 Audio Board ES7210 input");
    cJSON_AddItemToObject(root, "audioFormat", audio);

    control_websocket_->Send(PrintJson(root));
    cJSON_Delete(root);
}

std::string VoiceLabClient::PrintJson(cJSON* root) {
    char* text = cJSON_PrintUnformatted(root);
    std::string result = text != nullptr ? text : "{}";
    if (text != nullptr) {
        cJSON_free(text);
    }
    return result;
}

bool VoiceLabClient::SendJson(const std::string& json) {
    return SendJson(json, control_epoch_.load());
}

bool VoiceLabClient::SendJson(const std::string& json, uint32_t expected_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (expected_epoch != control_epoch_.load() || control_websocket_ == nullptr ||
        !control_websocket_->IsConnected()) {
        return false;
    }
    return control_websocket_->Send(json);
}

bool VoiceLabClient::SendAudioJson(const std::string& json) {
    std::lock_guard<std::mutex> lock(media_mutex_);
    if (audio_websocket_ == nullptr || !audio_websocket_->IsConnected()) {
        return false;
    }
    return audio_websocket_->Send(json);
}

bool VoiceLabClient::StartRecording(const std::string& recording_id, const std::string& mode) {
#if CONFIG_VOICE_LAB_STANDALONE_MODE
    // Local/MCP commands cannot grant customer capture authorization. Only a
    // fresh desired_config on the authenticated control channel starts capture.
    ESP_LOGW(TAG, "Start recording through the Voice Lab console");
    return false;
#else
    return StartAuthorizedRecording(recording_id, mode, -1, control_epoch_.load());
#endif
}

bool VoiceLabClient::RequestStartRecording() {
    if (factory_reset_active_.load() || binding_active_.load() || !IsConnected() ||
        recording_.load() || tail_pending_.load() || GetUserState() == UserState::Starting) {
        QueueVoiceLabPrompt(VoiceLabPrompt::StartFailed);
        return false;
    }
    const auto deadline = esp_timer_get_time() + 10000000;
    int64_t expected = 0;
    if (!start_request_deadline_us_.compare_exchange_strong(expected, deadline)) {
        return true;  // Debounce across keys and repeated clicks.
    }
    const auto epoch = control_epoch_.load();
    const auto request_id = std::to_string(boot_id_) + "-" + std::to_string(esp_timer_get_time());
    {
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        pending_request_id_ = request_id;
    }
    SetUserState(UserState::Requesting);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "eventType", "recording_start_requested");
    cJSON_AddStringToObject(root, "requestId", request_id.c_str());
    cJSON_AddStringToObject(root, "mode", "meeting_live");
    cJSON_AddNumberToObject(root, "expiresAfterMs", 10000);
    cJSON_AddStringToObject(root, "bootId", std::to_string(boot_id_).c_str());
    const auto json = PrintJson(root);
    cJSON_Delete(root);
    bool sent = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (epoch != control_epoch_.load() || start_request_deadline_us_.load() != deadline ||
            esp_timer_get_time() >= deadline)
            return false;
        if (control_websocket_ && control_websocket_->IsConnected())
            sent = control_websocket_->Send(json);
    }
    // Do not resurrect a timed-out request or speak over a server-authorized
    // start that arrived while Send was blocked.
    if (start_request_deadline_us_.load() != deadline || esp_timer_get_time() >= deadline)
        return false;
    if (sent) {
        QueueVoiceLabPrompt(VoiceLabPrompt::StartRequested);
    } else {
        auto pending = deadline;
        if (start_request_deadline_us_.compare_exchange_strong(pending, 0)) {
            SetUserState(UserState::Error);
            QueueVoiceLabPrompt(VoiceLabPrompt::StartFailed);
        }
    }
    return sent;
}

bool VoiceLabClient::ApplyRecordingAuthorization(const cJSON* authorization,
                                                 int64_t received_at_us) {
    std::lock_guard<std::mutex> lock(authorization_mutex_);
    if (!authorization) {
        recording_lease_.Clear();
        active_session_id_.clear();
        lease_deadline_us_.store(0);
        recording_deadline_us_.store(0);
        session_stop_requested_.store(false);
        return true;
    }
    const auto* schema = cJSON_GetObjectItem(authorization, "schemaVersion");
    const auto* session = cJSON_GetObjectItem(authorization, "sessionId");
    const auto* request = cJSON_GetObjectItem(authorization, "requestId");
    const auto* source = cJSON_GetObjectItem(authorization, "source");
    const auto* boot = cJSON_GetObjectItem(authorization, "bootId");
    const auto* lease = cJSON_GetObjectItem(authorization, "leaseDurationMs");
    const auto* maximum = cJSON_GetObjectItem(authorization, "maxDurationMs");
    const bool from_device = JsonText(source, "device");
    if (!cJSON_IsObject(authorization) || !JsonText(schema, "voice-lab-recording-lease-v1") ||
        !cJSON_IsString(session) || !session->valuestring[0] ||
        strlen(session->valuestring) > 128 || (!from_device && !JsonText(source, "web")) ||
        !JsonText(boot, std::to_string(boot_id_).c_str()) || !JsonInteger(lease, 1000, 30000) ||
        !(JsonInteger(maximum, 0, 0) || JsonInteger(maximum, 60000, 3600000)))
        return false;
    const auto now = esp_timer_get_time();
    auto deadline = start_request_deadline_us_.load();
    if (from_device &&
        !VoiceLabRecordingLease::MatchesRequest(
            cJSON_IsString(request) && pending_request_id_ == request->valuestring, deadline, now))
        return false;
    // Validate before consuming the one pending local request. A timeout or
    // disconnect that wins this compare/exchange cannot be undone by a reply.
    if (!recording_lease_.Begin(received_at_us, now, lease->valueint, maximum->valueint))
        return false;
    if (from_device && !start_request_deadline_us_.compare_exchange_strong(deadline, 0)) {
        recording_lease_.Clear();
        return false;
    }
    active_session_id_ = session->valuestring;
    session_stop_requested_.store(false);
    lease_deadline_us_.store(recording_lease_.Deadline());
    recording_deadline_us_.store(recording_lease_.MaximumDeadline());
    return true;
}

uint64_t VoiceLabClient::CaptureSampleEnd() {
    std::lock_guard<std::mutex> lock(media_mutex_);
    std::lock_guard<std::mutex> pcm_lock(pcm_mutex_);
    return sample_start_ + pending_audio_pcm_.size() / recording_channels_.load();
}

void VoiceLabClient::AppendRecordingIdentity(cJSON* root) const {
    std::lock_guard<std::mutex> authorization(authorization_mutex_);
    cJSON_AddStringToObject(root, "bootId", std::to_string(boot_id_).c_str());
    if (!active_session_id_.empty())
        cJSON_AddStringToObject(root, "sessionId", active_session_id_.c_str());
}

void VoiceLabClient::AppendCaptureIdentity(cJSON* root) const {
    AppendRecordingIdentity(root);
    if (!recording_id_.empty())
        cJSON_AddStringToObject(root, "recordingId", recording_id_.c_str());
    if (recording_revision_ >= 0)
        cJSON_AddNumberToObject(root, "recordingRevision", recording_revision_);
}

void VoiceLabClient::HandleRecordingResponse(const cJSON* root) {
    const auto* type = cJSON_GetObjectItem(root, "type");
    if (JsonText(type, "recording_request_result")) {
        const auto* request = cJSON_GetObjectItem(root, "requestId");
        const auto* accepted = cJSON_GetObjectItem(root, "accepted");
        if (!cJSON_IsString(request) || !cJSON_IsFalse(accepted))
            return;  // An acceptance receipt alone never authorizes capture.
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        auto deadline = start_request_deadline_us_.load();
        if (VoiceLabRecordingLease::MatchesRequest(pending_request_id_ == request->valuestring,
                                                   deadline, esp_timer_get_time()) &&
            start_request_deadline_us_.compare_exchange_strong(deadline, 0)) {
            SetUserState(UserState::Error);
            QueueVoiceLabPrompt(VoiceLabPrompt::StartFailed);
        }
        return;
    }
    bool stop = false;
    {
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        const auto* session = cJSON_GetObjectItem(root, "sessionId");
        const auto* boot = cJSON_GetObjectItem(root, "bootId");
        if (active_session_id_.empty() || !JsonText(session, active_session_id_.c_str()) ||
            !JsonText(boot, std::to_string(boot_id_).c_str()))
            return;
        if (JsonText(type, "recording_stop")) {
            stop = true;
        } else if (JsonText(type, "recording_lease") && recording_.load()) {
            const auto* id = cJSON_GetObjectItem(root, "renewalId");
            const auto* duration = cJSON_GetObjectItem(root, "leaseDurationMs");
            if (JsonInteger(id, 1, 9007199254740991LL) && JsonInteger(duration, 1000, 30000) &&
                recording_lease_.Renew(esp_timer_get_time(), static_cast<uint64_t>(id->valuedouble),
                                       duration->valueint))
                lease_deadline_us_.store(recording_lease_.Deadline());
        }
    }
    if (stop)
        StopRecording();
}

void VoiceLabClient::MaybeRenewRecordingLease() {
    const auto epoch = control_epoch_.load();
    cJSON* root = nullptr;
    {
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        if (!recording_.load() || active_session_id_.empty())
            return;
        const auto id = recording_lease_.RequestRenewal(esp_timer_get_time());
        if (!id)
            return;
        root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "event");
        cJSON_AddStringToObject(root, "eventType", "recording_lease_renew_requested");
        cJSON_AddStringToObject(root, "sessionId", active_session_id_.c_str());
        cJSON_AddStringToObject(root, "bootId", std::to_string(boot_id_).c_str());
        cJSON_AddNumberToObject(root, "renewalId", static_cast<double>(id));
    }
    const auto json = PrintJson(root);
    cJSON_Delete(root);
    SendJson(json, epoch);
}

bool VoiceLabClient::InitializeArchive() {
    const auto storage_path = Board::GetInstance().GetRecordingStoragePath();
    if (storage_path.empty())
        return false;
    return archive_.Initialize(storage_path, [this](const std::string& method,
                                                    const std::string& path,
                                                    const std::string& body, bool binary) {
        std::unique_lock<std::mutex> http_lock(archive_http_mutex_, std::try_to_lock);
        if (!http_lock.owns_lock())
            return std::string{};
        if (!IsConnected() || !Board::GetInstance().IsNetworkConnected()) {
            archive_http_.reset();
            return std::string{};
        }
        // Check every request, including every chunk of an old recording.
        // Never wait for archive HTTP while holding capture/media locks.
        if (!VoiceLabMediaPolicy::CanUploadArchive(recording_.load(), tail_pending_.load()))
            return std::string{};
        // Startup still needs its small manifest registration before capture.
        const auto state = user_state_.load();
        if ((state == UserState::Starting || state == UserState::Requesting) &&
            (binary || method != "PUT"))
            return std::string{};
        const auto endpoint = BuildHttpUrl("/api/v1/devices/" + GetDeviceKey() + "/offline-audio");
        if (!archive_http_ || archive_http_endpoint_ != endpoint) {
            archive_http_.reset();
            archive_http_ = Board::GetInstance().GetNetwork()->CreateHttp(4);
            archive_http_endpoint_ = endpoint;
        }
        auto* http = archive_http_.get();
        if (!http)
            return std::string{};
        http->SetKeepAlive(true);
        http->SetTimeout(3000);
        http->SetHeader("X-Device-Token", GetDeviceToken());
        http->SetHeader("Content-Type", binary ? "application/octet-stream" : "application/json");
        http->SetContent(std::string(body));
        const auto url = endpoint + path;
        if (!http->Open(method, url)) {
            archive_http_.reset();
            ESP_LOGW(TAG, "Archive HTTP open failed: %s %s", method.c_str(), path.c_str());
            return std::string{};
        }
        const auto code = http->GetStatusCode();
        auto result = code > 0 ? http->ReadAll() : std::string{};
        if (code != 200 || result.empty())
            archive_http_.reset();
        if (code != 200)
            ESP_LOGW(TAG, "Archive HTTP failed: status=%d path=%s response=%.200s", code,
                     path.c_str(), result.c_str());
        return code == 200 ? result : std::string{};
    });
}

bool VoiceLabClient::MaintainRecordingStorage(const std::function<bool()>& maintenance,
                                              bool update_availability) {
    bool result = false;
    archive_.MaintainStorage([this, &maintenance, update_availability, &result]() -> int {
        const auto state = user_state_.load();
        if (recording_ || tail_pending_ || state == UserState::Starting ||
            state == UserState::Requesting || state == UserState::Stopping)
            return -1;
        result = maintenance();
        return update_availability ? (result ? 1 : 0) : -1;
    });
    return result;
}

bool VoiceLabClient::StartAuthorizedRecording(const std::string& recording_id,
                                              const std::string& mode, int revision,
                                              uint32_t authorized_epoch, const cJSON* authorization,
                                              int64_t received_at_us, const cJSON* capture_plan) {
    std::lock_guard<std::mutex> operation(recording_mutex_);
    if (binding_active_.load() || authorized_epoch != control_epoch_.load() || !IsConnected() ||
        recording_.load() || tail_pending_.load())
        return false;
    if (!ApplyRecordingAuthorization(authorization, received_at_us))
        return false;
    // Keep the command's source connection even if waiting for a preceding
    // stop held recording_mutex_ across a disconnect/reconnect.
    const auto epoch = authorized_epoch;
    recording_control_epoch_ = epoch;
    capture_generation_.fetch_add(1);
    active_revision_.store(revision);
    SetUserState(UserState::Starting);
    auto& audio_service = Application::GetInstance().GetAudioService();
    if (!audio_service.StopExternalCaptureAndWait(1000)) {
        capture_stop_failed_.store(true);
        SetUserState(UserState::Error);
        return false;
    }
    capture_stop_failed_.store(false);
    start_request_deadline_us_.store(0);
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
    }
    // Previous stream close callbacks have now finished. A new abort during
    // preparation must survive every following wait and state reset.
    recording_id_ = recording_id;
    recording_revision_ = revision;
    const auto abort_generation = abort_generation_.load();
    auto cancelled = [this, epoch, revision, abort_generation]() {
        const auto lease_deadline = lease_deadline_us_.load();
        return interrupted_.load() || abort_generation != abort_generation_.load() ||
               epoch != control_epoch_.load() || !IsConnected() || session_stop_requested_.load() ||
               (lease_deadline > 0 && esp_timer_get_time() >= lease_deadline) ||
               VoiceLabRecordingGuard::StartSuperseded(revision, latest_idle_revision_.load());
    };
    interrupted_.store(false);
    SetUserState(UserState::Starting);
    // Capture is stopped here, so the channel count cannot change under a running stream.
    const int channels = CapturePlanChannels(capture_plan);
    if (channels < 0 || !Board::GetInstance().SetVoiceLabCaptureChannels(channels)) {
        ESP_LOGW(TAG, "Capture plan rejected: channels=%d", channels);
        SetUserState(UserState::Error);
        return false;
    }
    if (channels != kAudioChannels)
        ESP_LOGI(TAG, "Recording uploads %d raw channels (k01_mic_1_4)", channels);
    if (cancelled() || !Application::GetInstance().PrepareVoiceLabCapture(6000) || cancelled()) {
        SetUserState(UserState::Error);
        return false;
    }

    const int external_channels = Board::GetInstance().GetAudioCodec()->PrepareExternalCapture();
    capture_channels_ = channels == 4 ? 4 : external_channels;
    recording_channels_.store(capture_channels_ == 2 && mode == "counter_file" ? 1 : capture_channels_);

    // Confirm the prepared capture configuration while the microphone is still
    // closed. The media socket must then echo server readiness for this command.
    if (revision >= 0)
        SendConfigAck(epoch, revision, mode, capture_plan, true);
    auto device_key = GetDeviceKey();
    auto token = GetDeviceToken();
    auto audio_url = BuildWebsocketUrl("/api/v1/devices/" + device_key + "/audio");

    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        if (cancelled()) {
            SetUserState(UserState::Error);
            return false;
        }
        audio_accepted_.store(false);
        audio_completed_.store(false);
        audio_url_ = audio_url;
        audio_token_ = token;
        next_media_reconnect_us_ = 0;
        last_ack_progress_us_.store(esp_timer_get_time());
        if (!ConnectAudioLocked(audio_url_, audio_token_)) {
            SetUserState(UserState::Error);
            return false;
        }
        recording_mode_ = mode == "counter_file" ? "counter_file" : "meeting_live";
        {
            std::lock_guard<std::mutex> pcm_lock(pcm_mutex_);
            pending_audio_pcm_.clear();
            // Allocate before microphone capture, avoiding reallocations in
            // the producer when a socket write briefly falls behind.
#if CONFIG_SPIRAM
            constexpr uint32_t pcm_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
            constexpr uint32_t pcm_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#endif
            // Same duration budget per channel; channels only scale the bytes.
            int budget_seconds = 0;
            for (int seconds : kPendingPcmBudgetSeconds) {
                if (pending_audio_pcm_.Allocate(static_cast<size_t>(seconds) * kAudioSampleRate *
                                                    recording_channels_.load(),
                                                pcm_caps)) {
                    budget_seconds = seconds;
                    break;
                }
            }
            if (budget_seconds > 0)
                ESP_LOGI(TAG, "Voice Lab PCM backlog budget: %d s x %d ch (%u bytes)",
                         budget_seconds, recording_channels_.load(),
                         static_cast<unsigned>(pending_audio_pcm_.capacity() * sizeof(int16_t)));
            if (budget_seconds == 0) {
                ESP_LOGE(TAG, "Unable to allocate bounded PCM buffer; capture remains disabled");
                CloseAudioLocked();
                SetUserState(UserState::Error);
                return false;
            }
        }
        unacknowledged_audio_.clear();
        acknowledged_sample_end_.store(sample_start_);
        sent_sample_end_.store(sample_start_);
        realtime_window_start_ = sample_start_;
        archive_captured_samples_ = 0;
        audio_frames_sent_ = 0;
        audio_bytes_sent_ = 0;
        last_audio_stats_us_ = 0;
    }

    const auto accept_deadline = esp_timer_get_time() + kAudioAcceptTimeoutMs * 1000LL;
    while (!audio_accepted_.load() && audio_connected_.load() && !cancelled() &&
           esp_timer_get_time() < accept_deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!audio_accepted_.load() || !audio_connected_.load() || cancelled()) {
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
        SetUserState(UserState::Error);
        return false;
    }
    audio_service.EnableVoiceProcessing(false);
    audio_service.EnableWakeWordDetection(false);
#if CONFIG_VOICE_LAB_STANDALONE_MODE
    if (!SpeakVoiceLabPrompt(VoiceLabPrompt::RecordingStarted)) {
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
        SetUserState(UserState::Error);
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(150));  // Let the speaker tail settle before capture.
#endif
    if (!audio_connected_.load() || cancelled()) {
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
        SetUserState(UserState::Error);
        return false;
    }
    // A leased session's deadlines are anchored to command receipt. An absent
    // absolute deadline keeps administrator capture running until a stop or fault.
    audio_service.EnableVoiceProcessing(false);
    audio_service.EnableWakeWordDetection(false);
    archive_recording_.store(false);
    archive_live_suspended_.store(false);
    archive_realtime_mode_.store(mode == "meeting_live");
    archive_realtime_gap_.store(false);
    const auto storage_path = Board::GetInstance().GetRecordingStoragePath();
    // The TF archive and its upload contract are mono. Multi-mic evidence is a lab
    // capture: it relies on the bounded realtime buffer and fails explicitly when full.
    if (!storage_path.empty() && capture_channels_ == 4)
        ESP_LOGW(TAG, "Multi-channel evidence recording: TF archive not used");
    if (!storage_path.empty() && capture_channels_ != 4) {
        const bool initialized = InitializeArchive();
        archive_sample_start_ = sample_start_;
        const bool started = initialized && archive_.Begin(recording_id_, boot_id_, sample_start_, capture_channels_);
        if (!started)
            ESP_LOGW(TAG, "Optional local backup unavailable; admitted realtime capture continues");
        archive_recording_.store(started);
    }
    local_backup_unavailable_.store(!archive_recording_.load());
    if (local_backup_unavailable_.load())
        ESP_LOGW(TAG, "Local storage unavailable; realtime recording without local backup");
    first_pcm_received_.store(false);
    bool opened = false;
    {
        std::lock_guard<std::mutex> gate(capture_gate_mutex_);
        if (!cancelled()) {
            tail_pending_.store(true);
            recording_.store(true);
            audio_service.EnableExternalCapture(true);
            opened = true;
        }
    }
    if (!opened) {
        if (archive_recording_.exchange(false))
            archive_.Finish(true);
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
        SetUserState(UserState::Error);
        return false;
    }
    // A disconnect can race with enabling the capture event bit.
    if (cancelled()) {
        AbortRecording();
        return false;
    }
    SetUserState(UserState::Recording);
    const auto capture_deadline = esp_timer_get_time() + 1000000;
    while (!first_pcm_received_.load() && recording_.load() && !cancelled() &&
           esp_timer_get_time() < capture_deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!first_pcm_received_.load() || !recording_.load() || cancelled()) {
        AbortRecording();
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "status");
    cJSON_AddStringToObject(root, "mode", recording_mode_.c_str());
    cJSON_AddBoolToObject(root, "recording", true);
    cJSON_AddBoolToObject(root, "paused", false);
    cJSON_AddStringToObject(root, "captureState", "recording");
    AppendCaptureIdentity(root);
    auto json = PrintJson(root);
    cJSON_Delete(root);
    SendJson(json, epoch);
    return recording_.load() && !cancelled();
}

bool VoiceLabClient::StopRecording() {
    std::lock_guard<std::mutex> operation(recording_mutex_);
    if (!tail_pending_.load())
        return !interrupted_.load();
    auto& audio_service = Application::GetInstance().GetAudioService();
    // Keep accepting the final in-flight capture callback until the input task
    // acknowledges the cutoff. Never hold the PCM/network mutex while waiting.
    const bool capture_stopped = audio_service.StopExternalCaptureAndWait(1000);
    capture_stop_failed_.store(!capture_stopped);
    recording_.store(false);
    recording_deadline_us_.store(0);
    recording_mode_ = "idle";
    if (!capture_stopped)
        interrupted_.store(true);
    const bool archived = archive_recording_.load();
    const bool disk_complete = archived && archive_.Finish(interrupted_.load() || !capture_stopped);
    if (archived && !disk_complete) {
        local_backup_unavailable_.store(true);
        if (archive_realtime_gap_.load()) interrupted_.store(true);
    }
    const uint64_t capture_sample_end =
        disk_complete ? archive_sample_start_ + archive_.Samples() : CaptureSampleEnd();
    SetUserState(UserState::Stopping);
    cJSON* stopped = cJSON_CreateObject();
    cJSON_AddStringToObject(stopped, "type", "status");
    cJSON_AddStringToObject(stopped, "mode", "idle");
    cJSON_AddBoolToObject(stopped, "recording", false);
    cJSON_AddBoolToObject(stopped, "paused", false);
    cJSON_AddStringToObject(stopped, "captureState", capture_stopped ? "stopped" : "stop_failed");
    if (capture_stopped)
        cJSON_AddNumberToObject(stopped, "captureSampleEnd",
                                static_cast<double>(capture_sample_end));
    cJSON_AddStringToObject(stopped, "finalizationState", "pending");
    AppendCaptureIdentity(stopped);
    const auto stopped_json = PrintJson(stopped);
    cJSON_Delete(stopped);
    SendJson(stopped_json, recording_control_epoch_);
    bool end_sent = false;
    const uint64_t cutoff = capture_sample_end;
    bool tail_sent = false;
    const auto tail_deadline = esp_timer_get_time() + kAudioDrainTimeoutMs * 1000LL;
    // Stop capture immediately, but retain the same media recovery path until
    // the captured cutoff is acknowledged. A transient disconnect is retryable.
    while (!archive_live_suspended_.load() && !interrupted_.load() &&
           esp_timer_get_time() < tail_deadline) {
        {
            std::lock_guard<std::mutex> lock(media_mutex_);
            PumpMediaLocked(true);
            {
                std::lock_guard<std::mutex> pcm_lock(pcm_mutex_);
                if (VoiceLabMediaPolicy::TailConfirmed(
                        pending_audio_pcm_.size(), audio_connected_.load(), audio_accepted_.load(),
                        acknowledged_sample_end_.load(), cutoff)) {
                    tail_sent = true;
                    break;
                }
            }
        }
        // Yield the transport lock and CPU between bounded recovery batches.
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        if (tail_sent && !interrupted_.load() && audio_websocket_ &&
            audio_websocket_->IsConnected()) {
            end_sent = audio_websocket_->Send("{\"type\":\"end\"}");
        }
    }
    const auto deadline = esp_timer_get_time() + kAudioDrainTimeoutMs * 1000LL;
    while (end_sent && !audio_completed_.load() && audio_connected_.load() &&
           esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    const bool complete = capture_stopped && end_sent && audio_completed_.load() &&
                          acknowledged_sample_end_.load() >= cutoff && !interrupted_.load();
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        CloseAudioLocked();
        {
            std::lock_guard<std::mutex> pcm_lock(pcm_mutex_);
            pending_audio_pcm_.clear();
        }
        unacknowledged_audio_.clear();
    }
    if (archived) {
        if (capture_sample_end > sample_start_) {
            audio_sequence_ += (capture_sample_end - sample_start_) / kPcmSamplesPerFrame;
            sample_start_ = capture_sample_end;
        }
        archive_recording_.store(false);
    }
    const bool locally_saved = disk_complete && !interrupted_.load();
    tail_pending_.store(false);
    interrupted_.store(!complete && !locally_saved);
    SetUserState((complete || locally_saved) ? UserState::Ready : UserState::Error);
    QueueVoiceLabPrompt((complete || locally_saved) ? VoiceLabPrompt::RecordingStopped
                                                    : VoiceLabPrompt::Interrupted);
    cJSON* final = cJSON_CreateObject();
    cJSON_AddStringToObject(final, "type", "status");
    cJSON_AddStringToObject(final, "mode", "idle");
    cJSON_AddBoolToObject(final, "recording", false);
    cJSON_AddBoolToObject(final, "paused", false);
    cJSON_AddStringToObject(final, "finalizationState",
                            complete && !archive_.ManualRecovery() ? "audio_confirmed"
                            : locally_saved                        ? "local_pending"
                                                                   : "interrupted");
    if (!complete && !locally_saved)
        cJSON_AddStringToObject(final, "error", "audio_not_fully_confirmed");
    AppendCaptureIdentity(final);
    const auto final_json = PrintJson(final);
    cJSON_Delete(final);
    SendJson(final_json, recording_control_epoch_);
    {
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        recording_lease_.Clear();
        active_session_id_.clear();
        lease_deadline_us_.store(0);
    }
    return complete || locally_saved;
}

bool VoiceLabClient::RequestPlayback(const std::string& url) {
#if CONFIG_VOICE_LAB_STANDALONE_MODE
    if (recording_.load() || tail_pending_.load() || GetUserState() == UserState::Starting)
        return false;
#endif
    if (!IsHttpUrl(url)) {
        ESP_LOGW(TAG, "Voice Lab playback URL must be http or https");
        return false;
    }

    bool started = Application::GetInstance().StartVoiceLabPlayback(url);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "name", started ? "playback_requested" : "playback_rejected");
    cJSON_AddStringToObject(root, "url", url.c_str());
    auto json = PrintJson(root);
    cJSON_Delete(root);
    SendJson(json);
    return started;
}

void VoiceLabClient::StopPlayback() {
    Application::GetInstance().StopVoiceLabPlayback();
    SendJson("{\"type\":\"event\",\"name\":\"playback_stopped\"}");
}

void VoiceLabClient::SetRecordingIndicator(bool recording) {
    Application::GetInstance().Schedule([]() {
        if (auto* led = Board::GetInstance().GetLed())
            led->OnStateChanged();
    });
}

void VoiceLabClient::NotifyRecordingStarted() {
    Application::GetInstance().Schedule(
        []() { Application::GetInstance().Alert("Voice Lab", "正在录音", "recording"); });
}

int VoiceLabClient::CapturePlanChannels(const cJSON* capture_plan) {
    if (capture_plan == nullptr)
        return kAudioChannels;
    const auto* transport = cJSON_GetObjectItem(capture_plan, "transport");
    const auto* channels = cJSON_GetObjectItem(transport, "channels");
    if (!cJSON_IsNumber(channels) || channels->valueint == 1)
        return kAudioChannels;
    if (channels->valueint == 4 &&
        JsonText(cJSON_GetObjectItem(capture_plan, "strategy"), "four_mic_evidence") &&
        JsonText(cJSON_GetObjectItem(transport, "layout"), "k01_mic_1_4"))
        return 4;
    return -1;
}

bool VoiceLabClient::SendPcmAudio(std::vector<int16_t>&& pcm, int channels) {
    if (!recording_.load()) {
        return false;
    }
    const int recording_channels = recording_channels_.load();
    if (channels < 1 || pcm.empty() || pcm.size() % (kPcmSamplesPerFrame * channels) != 0)
        return false;
    if (channels != capture_channels_) {
        if (capture_channels_ != 1) {
            ESP_LOGE(TAG, "Capture delivered %d channels; expected %d", channels, capture_channels_);
            AbortRecording();
            return false;
        }
        for (size_t i = 0; i < pcm.size() / channels; ++i)
            pcm[i] = pcm[i * channels];
        pcm.resize(pcm.size() / channels);
    }
    if (pcm.size() % (kPcmSamplesPerFrame * capture_channels_) != 0) {
        ESP_LOGW(TAG, "Drop invalid PCM frame: samples=%u", static_cast<unsigned>(pcm.size()));
        return false;
    }

    std::lock_guard<std::mutex> lock(pcm_mutex_);
    if (!recording_.load())
        return false;
    if (archive_recording_.load()) {
        if (!archive_.Push(pcm)) {
            DisableFailedBackup();
            if (!recording_.load()) return false;
        } else {
            archive_captured_samples_ += pcm.size() / capture_channels_;
            first_pcm_received_.store(true);
            if (archive_live_suspended_.load()) return true;
        }
    }
    if (capture_channels_ == 2 && recording_channels == 1) {
        VoiceLabPcmLayout::SelectLeft(pcm.data(), pcm.size());
        pcm.resize(pcm.size() / 2);
    }
    if (pending_audio_pcm_.size() + pcm.size() > pending_audio_pcm_.capacity()) {
        if (archive_recording_.load()) {
            archive_.RequireManualRecovery();
            archive_realtime_gap_.store(true);
            archive_live_suspended_.store(true);
            // Require a fresh server admission before starting another live span.
            audio_accepted_.store(false);
            audio_connected_.store(false);
            ESP_LOGW(
                TAG,
                "Realtime buffer full; capture continues on TF card, manual recovery required");
            return true;
        }
        ESP_LOGW(TAG, "Voice Lab PCM buffer full; rejecting capture chunk");
        AbortRecording();
        return false;
    }
    if (pending_audio_pcm_.empty())
        pending_capture_start_us_ =
            esp_timer_get_time() -
            static_cast<int64_t>(pcm.size() / recording_channels) * 1000000 / kAudioSampleRate;
    if (!pending_audio_pcm_.Push(pcm.data(), pcm.size())) {
        AbortRecording();
        return false;
    }
    first_pcm_received_.store(true);
    // The independent media worker batches the fixed queue. Capture never
    // waits for network writes or ACKs.
    return true;
}

void VoiceLabClient::DisableFailedBackup() {
    if (!archive_recording_.exchange(false)) return;
    local_backup_unavailable_.store(true);
    archive_.RequestFinish(true);
    ESP_LOGW(TAG, "Local backup failed; realtime capture continues without SD backup");
    // An earlier realtime overflow discarded a span that only the archive held.
    // Do not label a discontinuous stream complete after that backup also fails.
    if (archive_live_suspended_.exchange(false) || archive_realtime_gap_.load()) {
        ESP_LOGE(TAG, "Both realtime continuity and local backup lost; stopping capture");
        AbortRecording();
    }
}

void VoiceLabClient::PumpMedia() {
    if (!recording_.load()) {
        static int64_t next_storage_check = 0;
        const auto now = esp_timer_get_time();
        if (now >= next_storage_check) {
            next_storage_check = now + 5000000;
            InitializeArchive();
        }
    }
    if (archive_recording_.load() && archive_.Failed()) {
        std::lock_guard<std::mutex> pcm(pcm_mutex_);
        DisableFailedBackup();
    }
    if (!recording_.load())
        return;
    std::lock_guard<std::mutex> media(media_mutex_);
    if (archive_live_suspended_.load()) {
        if (!archive_realtime_mode_.load() || !IsConnected())
            return;
        if (!audio_connected_.load() || !audio_accepted_.load()) {
            PumpMediaLocked(false);
            return;
        }
        std::lock_guard<std::mutex> pcm(pcm_mutex_);
        if (!recording_.load() || interrupted_.load() || archive_.Failed())
            return;
        const auto live_start = archive_sample_start_ + archive_captured_samples_;
        if (live_start < sample_start_ || (live_start - sample_start_) % kPcmSamplesPerFrame != 0) {
            AbortRecording();
            return;
        }
        // Old queued/unacknowledged PCM remains in the TF archive. Resume at the
        // current capture position; never compress the offline sample interval.
        pending_audio_pcm_.clear();
        unacknowledged_audio_.clear();
        audio_sequence_ += (live_start - sample_start_) / kPcmSamplesPerFrame;
        sample_start_ = live_start;
        realtime_window_start_ = live_start;
        archive_live_suspended_.store(false);
        ESP_LOGW(TAG,
                 "Realtime resumed after TF fallback: last_ack=%llu live_start=%llu; "
                 "offline interval retained for manual archive upload",
                 static_cast<unsigned long long>(acknowledged_sample_end_.load()),
                 static_cast<unsigned long long>(live_start));
    }
    PumpMediaLocked(false);
}

void VoiceLabClient::PumpMediaLocked(bool draining) {
    if (!VoiceLabMediaPolicy::CanPump(draining, recording_.load(), tail_pending_.load(),
                                      interrupted_.load()) ||
        !Board::GetInstance().IsNetworkConnected())
        return;
    const auto now = esp_timer_get_time();
    while (!unacknowledged_audio_.empty() &&
           unacknowledged_audio_.front().sample_end <= acknowledged_sample_end_.load())
        unacknowledged_audio_.pop_front();
    const bool stalled =
        !unacknowledged_audio_.empty() && now - last_ack_progress_us_.load() >= 4000000;
    if (!audio_connected_.load() || stalled) {
        if (now < next_media_reconnect_us_)
            return;
        ESP_LOGW(TAG, "Media reconnect: reason=%s ack=%llu sent=%llu; retaining bounded PCM",
                 stalled ? "ack_timeout" : "disconnected",
                 static_cast<unsigned long long>(acknowledged_sample_end_.load()),
                 static_cast<unsigned long long>(sent_sample_end_.load()));
        ESP_LOGW(TAG, "Media reconnect evidence: ack_age_ms=%lld retained_packets=%u accepted=%d",
                 static_cast<long long>((esp_timer_get_time() - last_ack_progress_us_.load()) / 1000),
                 static_cast<unsigned>(unacknowledged_audio_.size()), audio_accepted_.load());
        audio_connected_.store(false);
        audio_accepted_.store(false);
        // Dispose locally, without a blocking graceful close on a broken link.
        audio_websocket_.reset();
        next_media_reconnect_us_ = esp_timer_get_time() + 1000000;
        if ((draining ? interrupted_.load() : !recording_.load()) ||
            !ConnectAudioLocked(audio_url_, audio_token_))
            return;
        for (auto& packet : unacknowledged_audio_) {
            packet.last_sent_us = 0;
            packet.retries = 0;
        }
        last_ack_progress_us_.store(esp_timer_get_time());
        return;
    }
    if (!audio_accepted_.load()) {
        if (now - last_ack_progress_us_.load() >= kAudioAcceptTimeoutMs * 1000LL)
            audio_connected_.store(false);
        return;
    }
    // Replay in original order and with original IDs before sending new PCM.
    // ACK can commit the prefix during Send; only this worker mutates the deque.
    for (auto& packet : unacknowledged_audio_) {
        if (packet.last_sent_us != 0 || packet.sample_end <= acknowledged_sample_end_.load())
            continue;
        packet.last_sent_us = now;
        if (!audio_websocket_->Send(packet.bytes.data(), packet.bytes.size(), true))
            audio_connected_.store(false);
        return;
    }
    if (!FlushPendingAudioLocked() || (draining && !RetransmitAudioLocked()))
        audio_connected_.store(false);
}

bool VoiceLabClient::FlushPendingAudioLocked() {
    std::unique_lock<std::mutex> pcm_lock(pcm_mutex_);
    if (pending_audio_pcm_.empty()) {
        return true;
    }
    const int channels = recording_channels_.load();
    const size_t frame_values = static_cast<size_t>(kPcmSamplesPerFrame) * channels;
    const size_t pending_frames = pending_audio_pcm_.size() / frame_values;
    if (audio_websocket_ == nullptr || !audio_websocket_->IsConnected()) {
        audio_connected_.store(false);
        return false;
    }
    while (!unacknowledged_audio_.empty() &&
           unacknowledged_audio_.front().sample_end <= acknowledged_sample_end_.load()) {
        unacknowledged_audio_.pop_front();
    }
    const auto acknowledged = acknowledged_sample_end_.load();
    const auto outstanding = VoiceLabMediaPolicy::OutstandingSamples(sample_start_, acknowledged,
                                                                     realtime_window_start_);
    const size_t frames_to_send =
        VoiceLabMediaPolicy::BatchFrames(pending_frames, outstanding, !recording_.load());
    if (!frames_to_send)
        return true;
    const size_t samples_to_send = frames_to_send * kPcmSamplesPerFrame;  // per channel

    std::vector<int16_t> batch(frames_to_send * frame_values);
    if (!pending_audio_pcm_.Pop(batch.data(), batch.size())) {
        AbortRecording();
        return false;
    }
    const size_t remaining_frames = pending_audio_pcm_.size() / frame_values;
    const uint32_t captured_at_ms = static_cast<uint32_t>(pending_capture_start_us_ / 1000);
    pending_capture_start_us_ += frames_to_send * kAudioFrameDurationMs * 1000;
    pcm_lock.unlock();
    auto packet = BuildPcmPacket(batch, audio_sequence_, sample_start_, captured_at_ms);
    if (unacknowledged_audio_.empty())
        last_ack_progress_us_.store(esp_timer_get_time());
    unacknowledged_audio_.push_back(
        {packet, sample_start_ + samples_to_send, esp_timer_get_time(), 0});
    sent_sample_end_.store(sample_start_ + samples_to_send);
    // Reserve IDs even on a failed socket write: a partially successful write
    // must not make the next test reuse IDs the server may have already seen.
    audio_sequence_ += frames_to_send;
    sample_start_ += samples_to_send;
    if (audio_frames_sent_ == 0) {
        ESP_LOGI(TAG, "Voice Lab PCM first batch ready: frames=%u packet_bytes=%u",
                 static_cast<unsigned>(frames_to_send), static_cast<unsigned>(packet.size()));
    }
    const auto send_started_us = esp_timer_get_time();
    bool sent = audio_websocket_->Send(packet.data(), packet.size(), true);
    const auto send_elapsed_us = esp_timer_get_time() - send_started_us;
    if (send_elapsed_us >= 500000) {
        size_t queued_after_send;
        {
            std::lock_guard<std::mutex> lock(pcm_mutex_);
            queued_after_send = pending_audio_pcm_.size() / frame_values;
        }
        ESP_LOGW(TAG,
                 "Voice Lab PCM socket send delayed: elapsed_ms=%lld bytes=%u "
                 "pending_before=%u pending_after=%u unacked_samples=%llu",
                 static_cast<long long>(send_elapsed_us / 1000),
                 static_cast<unsigned>(packet.size()), static_cast<unsigned>(remaining_frames),
                 static_cast<unsigned>(queued_after_send),
                 static_cast<unsigned long long>(sample_start_ - acknowledged_sample_end_.load()));
    }
    if (!sent) {
        ESP_LOGW(TAG, "Failed to send Voice Lab PCM batch: frames=%u samples=%u",
                 static_cast<unsigned>(frames_to_send), static_cast<unsigned>(samples_to_send));
        audio_connected_.store(false);
        return false;
    }

    audio_frames_sent_ += frames_to_send;
    audio_bytes_sent_ += batch.size() * sizeof(int16_t);
    auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (now - last_audio_stats_us_ >= 1000000) {
        ESP_LOGI(TAG,
                 "Voice Lab PCM sent: frames=%llu bytes=%llu sample_start=%llu pending_frames=%u "
                 "dma_free=%u dma_min=%u dma_largest=%u",
                 static_cast<unsigned long long>(audio_frames_sent_),
                 static_cast<unsigned long long>(audio_bytes_sent_),
                 static_cast<unsigned long long>(sample_start_),
                 static_cast<unsigned>(remaining_frames),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
                 static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_DMA)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)));
        last_audio_stats_us_ = now;
    }
    return true;
}

bool VoiceLabClient::RetransmitAudioLocked() {
    while (!unacknowledged_audio_.empty() &&
           unacknowledged_audio_.front().sample_end <= acknowledged_sample_end_.load()) {
        unacknowledged_audio_.pop_front();
    }
    if (unacknowledged_audio_.empty())
        return true;
    if (!audio_websocket_ || !audio_websocket_->IsConnected())
        return false;
    {
        std::lock_guard<std::mutex> pcm_lock(pcm_mutex_);
        // A blocked TCP write can accumulate fresh microphone frames. Drain
        // those first: replaying an entire old window amplifies the same stall.
        if (!pending_audio_pcm_.empty())
            return true;
    }
    const auto now = esp_timer_get_time();
    // One oldest packet per worker pass is sufficient to solicit a cumulative
    // ACK. TCP already preserves ordering/retransmits transport loss. Never
    // synchronously replay the whole window while fresh capture continues.
    auto& packet = unacknowledged_audio_.front();
    if (now - packet.last_sent_us < 1500000 || packet.sample_end <= acknowledged_sample_end_.load())
        return true;
    if (packet.retries >= 2)
        return false;
    if (!audio_websocket_->Send(packet.bytes.data(), packet.bytes.size(), true))
        return false;
    packet.last_sent_us = esp_timer_get_time();
    ++packet.retries;
    ESP_LOGI(TAG, "Voice Lab bounded audio retry: sample_end=%llu elapsed_ms=%lld",
             static_cast<unsigned long long>(packet.sample_end),
             static_cast<long long>((packet.last_sent_us - now) / 1000));
    return true;
}

std::string VoiceLabClient::BuildPcmPacket(const std::vector<int16_t>& pcm, uint64_t first_sequence,
                                           uint64_t first_sample_start,
                                           uint32_t captured_at_ms) const {
    const int channels = recording_channels_.load();
    const uint32_t samples_per_channel = static_cast<uint32_t>(VoiceLabPcmLayout::SamplesPerChannel(pcm.size(), channels));
    const uint8_t frame_count = static_cast<uint8_t>(samples_per_channel / kPcmSamplesPerFrame);

    std::string packet;
    packet.reserve(kPcmPacketHeaderSize + pcm.size() * sizeof(int16_t));
    packet.append("VLA2", 4);
    packet.push_back(2);
    // 0x01 = external I2S L+R, 0x04 = K01 MIC1..MIC4.
    packet.push_back(static_cast<char>(VoiceLabPcmLayout::PacketFlags(channels)));
    packet.push_back(static_cast<char>(channels));
    packet.push_back(static_cast<char>(frame_count));
    AppendLe64(packet, boot_id_);
    AppendLe64(packet, first_sequence);
    AppendLe64(packet, first_sample_start);
    AppendLe32(packet, captured_at_ms);
    AppendLe32(packet, samples_per_channel);

    for (int16_t sample : pcm) {
        uint16_t value = static_cast<uint16_t>(sample);
        packet.push_back(static_cast<char>(value & 0xff));
        packet.push_back(static_cast<char>((value >> 8) & 0xff));
    }

    return packet;
}

void VoiceLabClient::SendConfigAck(uint32_t authorized_epoch, int revision, const std::string& mode,
                                   const cJSON* capture_plan, bool success,
                                   const std::string& error) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "config_ack");
    cJSON_AddNumberToObject(root, "revision", revision);
    cJSON_AddBoolToObject(root, "success", success);
    cJSON_AddStringToObject(root, "mode", mode.c_str());
    if (capture_plan != nullptr) {
        cJSON* copy = cJSON_Duplicate(capture_plan, true);
        if (copy != nullptr) {
            cJSON_AddItemToObject(root, "appliedCapturePlan", copy);
        }
    }
    if (!error.empty()) {
        cJSON_AddStringToObject(root, "error", error.c_str());
    }

    auto json = PrintJson(root);
    cJSON_Delete(root);
    SendJson(json, authorized_epoch);
}

void VoiceLabClient::ApplyDesiredConfig(const cJSON* root, uint32_t authorized_epoch,
                                        int64_t received_at_us) {
    if (authorized_epoch != control_epoch_.load())
        return;
    auto revision_item = cJSON_GetObjectItem(root, "revision");
    auto mode_item = cJSON_GetObjectItem(root, "mode");
    auto capture_plan = cJSON_GetObjectItem(root, "capturePlan");

    if (!cJSON_IsNumber(revision_item) || !std::isfinite(revision_item->valuedouble) ||
        revision_item->valuedouble < 0 || revision_item->valuedouble > INT_MAX ||
        revision_item->valuedouble != std::floor(revision_item->valuedouble)) {
        SendConfigAck(authorized_epoch, 0, "idle", nullptr, false, "invalid_revision");
        return;
    }
    int revision = revision_item->valueint;
    std::string mode = cJSON_IsString(mode_item) ? mode_item->valuestring : "";
    const bool active = mode == "meeting_live" || mode == "counter_file" || mode == "recording" ||
                        mode == "capture";
    const bool idle = mode == "idle" || mode == "standby" || mode == "off";
    if (!active && !idle) {
        SendConfigAck(authorized_epoch, revision, mode, capture_plan, false, "unsupported_mode");
        return;
    }
    const auto decision = recording_guard_.Apply(revision, active, recording_.load());
    using Decision = VoiceLabRecordingGuard::Decision;
    const std::string applied_mode =
        active ? (mode == "counter_file" ? "counter_file" : "meeting_live") : "idle";
    if (decision == Decision::NeedIdle || decision == Decision::Stale ||
        decision == Decision::Busy) {
        const char* error = decision == Decision::NeedIdle ? "idle_required_after_connect"
                            : decision == Decision::Busy   ? "recording_already_active"
                                                           : "stale_revision";
        SendConfigAck(authorized_epoch, revision, "idle", nullptr, false, error);
    } else if (decision == Decision::Duplicate) {
        bool compatible = true;
        if (active) {
            std::lock_guard<std::mutex> operation(recording_mutex_);
            compatible = recording_.load() && recording_mode_ == applied_mode;
            const auto* authorization = cJSON_GetObjectItem(root, "recordingAuthorization");
            std::lock_guard<std::mutex> lease_lock(authorization_mutex_);
            // Reusing a revision for a different customer session must never
            // acknowledge that new session as if it had started.
            if (authorization) {
                compatible = compatible && !active_session_id_.empty() &&
                             JsonText(cJSON_GetObjectItem(authorization, "sessionId"),
                                      active_session_id_.c_str()) &&
                             JsonText(cJSON_GetObjectItem(authorization, "bootId"),
                                      std::to_string(boot_id_).c_str());
            } else {
                compatible = compatible && active_session_id_.empty();
            }
            if (compatible)
                recording_control_epoch_ = authorized_epoch;
        }
        SendConfigAck(authorized_epoch, revision, applied_mode, capture_plan, compatible,
                      compatible ? "" : "revision_conflict");
    } else if (decision == Decision::Start) {
        auto* test = cJSON_GetObjectItem(root, "test");
        auto* id = cJSON_GetObjectItem(test, "correlationId");
        std::string recording_id = cJSON_IsString(id) ? id->valuestring : "";
        if (recording_id.size() > 128) {
            SendConfigAck(authorized_epoch, revision, "idle", nullptr, false,
                          "invalid_recording_id");
            return;
        }
        const int plan_channels = CapturePlanChannels(capture_plan);
        if (plan_channels < 0 ||
            plan_channels > Board::GetInstance().GetVoiceLabEvidenceChannels()) {
            // Refuse rather than acknowledge a plan the capture source cannot honour.
            SendConfigAck(authorized_epoch, revision, "idle", capture_plan, false,
                          "unsupported_capture_plan");
            return;
        }
        bool started = StartAuthorizedRecording(
            recording_id, applied_mode, revision, authorized_epoch,
            cJSON_GetObjectItem(root, "recordingAuthorization"), received_at_us, capture_plan);
        if (authorized_epoch != control_epoch_.load())
            return;  // Never acknowledge an old command on a new connection.
        SendConfigAck(authorized_epoch, revision, started ? applied_mode : "idle", capture_plan,
                      started, started ? "" : "failed_to_start_recording");
    } else {
        const bool finalized = StopRecording();
        // config_ack confirms capture is stopped; finalizationState separately
        // reports whether the server confirmed the complete audio cutoff.
        SendConfigAck(authorized_epoch, revision, "idle", capture_plan,
                      !recording_.load() && !capture_stop_failed_.load(),
                      capture_stop_failed_.load() ? "capture_stop_timeout" : "");
        if (finalized && !tail_pending_.load() && !capture_stop_failed_.load())
            SetUserState(UserState::Ready);
    }
}

void VoiceLabClient::HandleJson(const cJSON* root) {
    auto type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        return;
    }
    last_control_rx_us_.store(esp_timer_get_time());
    if (strcmp(type->valuestring, "recording_lease") == 0) {
        HandleRecordingResponse(root);
        return;
    }
    if (strcmp(type->valuestring, "desired_config") != 0 &&
        strcmp(type->valuestring, "ping") != 0 && strcmp(type->valuestring, "playback") != 0 &&
        strcmp(type->valuestring, "recording_request_result") != 0 &&
        strcmp(type->valuestring, "recording_lease") != 0 &&
        strcmp(type->valuestring, "recording_stop") != 0)
        return;
    if (JsonText(type, "recording_stop")) {
        std::lock_guard<std::mutex> authorization(authorization_mutex_);
        if (!active_session_id_.empty() &&
            JsonText(cJSON_GetObjectItem(root, "sessionId"), active_session_id_.c_str()) &&
            JsonText(cJSON_GetObjectItem(root, "bootId"), std::to_string(boot_id_).c_str())) {
            // Close capture immediately, even during the spoken start prompt;
            // the worker still performs the normal cutoff and tail handshake.
            std::lock_guard<std::mutex> gate(capture_gate_mutex_);
            session_stop_requested_.store(true);
            abort_generation_.fetch_add(1);
            Application::GetInstance().GetAudioService().EnableExternalCapture(false);
            if (recording_.load() || GetUserState() == UserState::Starting)
                SetUserState(UserState::Stopping);
        }
    }
    if (strcmp(type->valuestring, "desired_config") == 0) {
        const auto* revision = cJSON_GetObjectItem(root, "revision");
        const auto* mode = cJSON_GetObjectItem(root, "mode");
        const bool idle = cJSON_IsString(mode) && (strcmp(mode->valuestring, "idle") == 0 ||
                                                   strcmp(mode->valuestring, "standby") == 0 ||
                                                   strcmp(mode->valuestring, "off") == 0);
        if (idle && cJSON_IsNumber(revision) && std::isfinite(revision->valuedouble) &&
            revision->valuedouble >= 0 && revision->valuedouble <= INT_MAX &&
            revision->valuedouble == std::floor(revision->valuedouble)) {
            // An idle must close the gate even while the serialized worker is
            // waiting for the start announcement or a network write. Stale
            // idle revisions cannot cancel a newer authorized recording.
            std::lock_guard<std::mutex> gate(capture_gate_mutex_);
            if (revision->valueint > latest_idle_revision_.load())
                latest_idle_revision_.store(revision->valueint);
            if (revision->valueint > active_revision_.load()) {
                Application::GetInstance().GetAudioService().EnableExternalCapture(false);
                if (GetUserState() == UserState::Starting)
                    SetUserState(UserState::Stopping);
            }
        }
    }
    ControlMessage message{cJSON_Duplicate(root, true), control_epoch_.load(),
                           esp_timer_get_time()};
    if (!message.json || !control_queue_ || xQueueSend(control_queue_, &message, 0) != pdTRUE) {
        cJSON_Delete(message.json);
        ESP_LOGW(TAG, "Voice Lab control queue full; stopping capture");
        AbortRecording();
    }
}

void VoiceLabClient::HandleAudioJson(const cJSON* root) {
    auto type = cJSON_GetObjectItem(root, "type");
    if (cJSON_IsString(type) && strcmp(type->valuestring, "ingress_ack") == 0) {
        auto sequence = cJSON_GetObjectItem(root, "sequence");
        auto sample_end = cJSON_GetObjectItem(root, "sampleEnd");
        auto boot = cJSON_GetObjectItem(root, "bootId");
        bool matches_boot =
            (cJSON_IsString(boot) && std::to_string(boot_id_) == boot->valuestring) ||
            (cJSON_IsNumber(boot) && boot->valuedouble == static_cast<double>(boot_id_));
        if (!matches_boot || !cJSON_IsNumber(sample_end) ||
            !std::isfinite(sample_end->valuedouble) || sample_end->valuedouble < 0 ||
            sample_end->valuedouble > static_cast<double>(sent_sample_end_.load()) ||
            sample_end->valuedouble != std::floor(sample_end->valuedouble))
            return;
        const auto end = static_cast<uint64_t>(sample_end->valuedouble);
        auto previous = acknowledged_sample_end_.load();
        while (end > previous && !acknowledged_sample_end_.compare_exchange_weak(previous, end)) {
        }
        if (end > previous)
            last_ack_progress_us_.store(esp_timer_get_time());
        auto dropped = cJSON_GetObjectItem(root, "serverQueueDroppedFrames");
        if (cJSON_IsNumber(dropped) && dropped->valuedouble > 0) {
            ESP_LOGW(TAG, "Server dropped audio; marking this test interrupted");
            AbortRecording();
        }
        ESP_LOGI(TAG, "Voice Lab ingress ack: sequence=%lld sample_end=%lld",
                 cJSON_IsNumber(sequence) ? static_cast<long long>(sequence->valuedouble) : -1,
                 cJSON_IsNumber(sample_end) ? static_cast<long long>(sample_end->valuedouble) : -1);
        return;
    }

    auto status = cJSON_GetObjectItem(root, "status");
    if (cJSON_IsString(status)) {
        ESP_LOGI(TAG, "Voice Lab audio status: %s", status->valuestring);
        if (strcmp(status->valuestring, "accepted") == 0) {
            const auto* ready = cJSON_GetObjectItem(root, "captureReadyVersion");
            const auto* revision = cJSON_GetObjectItem(root, "revision");
            const bool matches =
                recording_revision_ < 0 ||
                (JsonInteger(ready, 1, 1) &&
                 JsonInteger(revision, recording_revision_, recording_revision_) &&
                 JsonText(cJSON_GetObjectItem(root, "recordingId"), recording_id_.c_str()) &&
                 JsonText(cJSON_GetObjectItem(root, "bootId"), std::to_string(boot_id_).c_str()));
            if (matches) {
                ESP_LOGI(TAG, "Server capture ready: revision=%d; microphone may start",
                         recording_revision_);
                audio_accepted_.store(true);
            } else {
                ESP_LOGW(TAG, "Server capture readiness identity mismatch");
                AbortRecording();
            }
        } else if (strcmp(status->valuestring, "completed") == 0) {
            audio_completed_.store(true);
            if (recording_.load())
                AbortRecording();
        } else
            AbortRecording();
    }
}

std::string VoiceLabClient::GetStatusJson() const {
    auto device_key = GetDeviceKey();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "connected", IsConnected());
    cJSON_AddBoolToObject(root, "audio_connected", audio_connected_.load());
    cJSON_AddBoolToObject(root, "recording", recording_.load());
    cJSON_AddBoolToObject(root, "recording_session_active", recording_.load());
    cJSON_AddBoolToObject(root, "paused",
                          false);  // Compatibility with existing server status readers.
    cJSON_AddBoolToObject(root, "audio_finalization_pending",
                          tail_pending_.load() && !recording_.load());
    cJSON_AddBoolToObject(root, "interrupted", interrupted_.load());
    cJSON_AddBoolToObject(root, "localRecording", archive_recording_.load());
    cJSON_AddBoolToObject(root, "localUploadPending", HasLocalPendingAudio());
    cJSON_AddBoolToObject(root, "realtimeAudioGap", HasRealtimeAudioGap());
    cJSON_AddNumberToObject(root, "localSavedSamples", static_cast<double>(archive_.Samples()));
    cJSON_AddNumberToObject(root, "legacy_recording_limit_seconds", 0);
    cJSON_AddStringToObject(root, "recording_authorization",
                            "session_lease_or_fresh_admin_revision_after_idle");
    cJSON_AddNumberToObject(root, "recording_control_version", 1);
    cJSON_AddBoolToObject(root, "session_lease_active", lease_deadline_us_.load() > 0);
    AppendRecordingIdentity(root);
    cJSON_AddBoolToObject(root, "auto_connect", IsAutoConnectEnabled());
    cJSON_AddStringToObject(root, "server_host", GetConfiguredHost().c_str());
    cJSON_AddNumberToObject(root, "server_port", GetConfiguredPort());
    cJSON_AddBoolToObject(root, "server_tls", IsTlsEnabled());
    cJSON_AddStringToObject(root, "server_url", GetConfiguredServerUrl().c_str());
    cJSON_AddStringToObject(root, "device_key", device_key.c_str());
    cJSON_AddStringToObject(root, "hardware_profile", GetHardwareProfile().c_str());
    cJSON_AddStringToObject(root, "audio_frontend", GetAudioFrontend().c_str());
    cJSON_AddBoolToObject(root, "paired", !GetDeviceToken().empty());
    cJSON_AddBoolToObject(root, "has_enrollment_code", !GetEnrollmentCode().empty());
    cJSON_AddStringToObject(root, "audio_protocol", kAudioProtocol);
    cJSON_AddNumberToObject(root, "recording_sample_rate", kAudioSampleRate);
    cJSON_AddNumberToObject(root, "recording_channels", recording_channels_.load());
    cJSON_AddNumberToObject(root, "recording_frame_duration", kAudioFrameDurationMs);
    cJSON_AddBoolToObject(root, "playback_url", true);

    auto result = PrintJson(root);
    cJSON_Delete(root);
    return result;
}

void VoiceLabClient::RegisterMcpTools() {
    EnsureControlTask();
    EnsureUsbProvisioningTask();
    SetRecordingIndicator(false);

    auto& mcp_server = McpServer::GetInstance();

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.configure",
        "Configure ESP-side Voice Lab host, port, TLS, device key, enrollment code, and "
        "auto-connect behavior.",
        PropertyList({
            Property("server_host", kPropertyTypeString, std::string(CONFIG_VOICE_LAB_SERVER_HOST)),
            Property("server_port", kPropertyTypeInteger, CONFIG_VOICE_LAB_SERVER_PORT, 1, 65535),
            Property("server_tls", kPropertyTypeBoolean,
                     static_cast<bool>(CONFIG_VOICE_LAB_SERVER_TLS)),
            Property("device_key", kPropertyTypeString, std::string(CONFIG_VOICE_LAB_DEVICE_KEY)),
            Property("hardware_profile", kPropertyTypeString,
                     std::string(CONFIG_VOICE_LAB_HARDWARE_PROFILE)),
            Property("audio_frontend", kPropertyTypeString,
                     std::string(CONFIG_VOICE_LAB_AUDIO_FRONTEND)),
            Property("enrollment_code", kPropertyTypeString, std::string("")),
            Property("auto_connect", kPropertyTypeBoolean, true),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string previous_device_key;
            {
                Settings current("voice_lab", false);
                previous_device_key = current.GetString("device_key", CONFIG_VOICE_LAB_DEVICE_KEY);
            }
            auto next_device_key = properties["device_key"].value<std::string>();
            auto enrollment_code =
                NormalizeEnrollmentCode(properties["enrollment_code"].value<std::string>());

            Settings settings("voice_lab", true);
            settings.EraseKey("server_url");
            settings.SetString("server_host", properties["server_host"].value<std::string>());
            settings.SetInt("server_port", properties["server_port"].value<int>());
            settings.SetBool("server_tls", properties["server_tls"].value<bool>());
            settings.SetString("device_key", next_device_key);
            settings.SetString("hw_profile", properties["hardware_profile"].value<std::string>());
            settings.SetString("audio_frontend", properties["audio_frontend"].value<std::string>());
            if (!enrollment_code.empty()) {
                settings.SetString("enrollment_code", enrollment_code);
            }
            if (next_device_key != previous_device_key || !enrollment_code.empty()) {
                settings.EraseKey("device_token");
                settings.EraseKey("token");
            }
            settings.SetBool("auto_connect", properties["auto_connect"].value<bool>());
            return true;
        });

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.pair",
        "Exchange a short Voice Lab enrollment code for a device credential and store it in NVS.",
        PropertyList({
            Property("enrollment_code", kPropertyTypeString),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            return VoiceLabClient::GetInstance().PairWithEnrollmentCode(
                properties["enrollment_code"].value<std::string>());
        });

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.unpair",
        "Clear the stored Voice Lab device credential and enrollment code from NVS.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            VoiceLabClient::GetInstance().ClearPairing();
            return true;
        });

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.reset",
        "Reset only Voice Lab NVS settings; Wi-Fi credentials are not changed.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            VoiceLabClient::GetInstance().ResetVoiceLabSettings();
            return true;
        });

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.get_status",
        "Get Voice Lab connection, recording, playback and audio capability status.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            return VoiceLabClient::GetInstance().GetStatusJson();
        });

    mcp_server.AddUserOnlyTool(
        "self.voice_lab.connect", "Connect to Voice Lab immediately.", PropertyList(),
        [](const PropertyList&) -> ReturnValue { return VoiceLabClient::GetInstance().Connect(); });

    mcp_server.AddUserOnlyTool("self.voice_lab.disconnect",
                               "Disconnect from Voice Lab and stop recording.", PropertyList(),
                               [](const PropertyList&) -> ReturnValue {
                                   VoiceLabClient::GetInstance().Disconnect();
                                   return true;
                               });

    mcp_server.AddTool("self.voice_lab.start_recording",
                       "Start streaming microphone audio to Voice Lab as 16 kHz mono PCM frames.",
                       PropertyList({
                           Property("recording_id", kPropertyTypeString, std::string("")),
                       }),
                       [](const PropertyList& properties) -> ReturnValue {
                           return VoiceLabClient::GetInstance().StartRecording(
                               properties["recording_id"].value<std::string>());
                       });

    mcp_server.AddTool("self.voice_lab.stop_recording",
                       "Stop streaming microphone audio to Voice Lab.", PropertyList(),
                       [](const PropertyList&) -> ReturnValue {
                           return VoiceLabClient::GetInstance().StopRecording();
                       });

    mcp_server.AddTool("self.voice_lab.play_url",
                       "Play an HTTP(S) Ogg audio URL on the device through the ESP playback path.",
                       PropertyList({
                           Property("url", kPropertyTypeString),
                       }),
                       [](const PropertyList& properties) -> ReturnValue {
                           return VoiceLabClient::GetInstance().RequestPlayback(
                               properties["url"].value<std::string>());
                       });

    mcp_server.AddTool("self.voice_lab.stop_playback",
                       "Stop current Voice Lab playback on the device.", PropertyList(),
                       [](const PropertyList&) -> ReturnValue {
                           VoiceLabClient::GetInstance().StopPlayback();
                           return true;
                       });
}
