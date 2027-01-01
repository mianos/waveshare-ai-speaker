// ws-voice — Waveshare ESP32-S3 audio board voice → MQTT bridge.
//
// On the "Hi, ESP" wakeword (on-device esp-sr WakeNet) it records the following
// speech (AFE-enhanced 16 kHz mono, ended by VAD silence or a max cap), POSTs
// the audio to a configurable Whisper-style STT server, and publishes the
// transcript to MQTT for Node-RED to act on. Shares its infrastructure
// components (wifimanager, mqttwrapper, settingsbase, webserver, jsonwrapper)
// with doorbell3 / ldr3 / atomecho.
//
// The ES8311 speaker (independent of the mic, always brought up best-effort —
// see bsp_audio_out_init) plays a short chime at boot, on first Wi-Fi connect,
// and a blip on each wakeword (all gated on play_tone, default on); once MQTT
// actually connects (not just Wi-Fi — the broker may be unreachable even with
// an IP) it also speaks "Connected" via TTS. Plus on-demand speech via the
// "say" command (FastKoko/Kokoro-FastAPI TTS, see tts_url). DAC bring-up is
// non-fatal, so audio failures can never stall boot or take down the
// mic/MQTT path. The on-board RGB LED lights green while a wakeword is being
// captured.
//
// MQTT (cmnd/<name>/...):
//   settings    any subset of the /config JSON (e.g. {"stt_url": "..."})
//   say         {"text":"...", "voice":"..."}   voice optional; speak via TTS
//   play        {"url":"..."}   fetch + play a raw-PCM clip (16 kHz mono
//               s16le); url optional ({"url":""} plays the play_url setting —
//               the wrapper drops a bare {} before dispatch, so the payload
//               must be non-empty JSON)
//   timer       {"seconds":N,"label":"...","announce":bool} start/replace a
//               countdown (label/announce optional; announce speaks the
//               remaining time once a minute until expiry); {"cancel":true}
//               to cancel. One timer at a time; see TimerManager for why
//               scheduling lives on-device.
//   restart     {}
//   reprovision {}   clears Wi-Fi creds, reboots into ESP-Touch v2 provisioning
// Publishes:
//   tele/<name>/wake      {"event":"wake"}                on each wakeword
//   tele/<name>/stt       {"text":...,"ms":...,"stt_ms":...}  on transcription
//   tele/<name>/stterror  {...}                           on STT failure
//   tele/<name>/tts       {"text":...,"ms":...,"tts_ms":...}  on speech played
//   tele/<name>/ttserror  {...}                           on TTS failure
//   tele/<name>/play      {"url":...,"ms":...,"http_ms":...}  on clip played
//   tele/<name>/playerror {...}                           on play failure
//   tele/<name>/timer     {"active":bool,"ends_at":epoch,"label":...} on
//                         timer start/cancel/expiry
//   tele/<name>/init,status                               identity + telemetry

#include <string>
#include <regex>
#include <cstdlib>
#include <ctime>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"

#include "NvsStorageManager.h"
#include "WifiManager.h"
#include "Settings.h"
#include "MqttClient.h"
#include "WifiWebServer.h"
#include "VoiceWebServer.h"
#include "JsonWrapper.h"

#include "board.h"
#include "PcmPlayer.h"
#include "SttClient.h"
#include "TtsClient.h"
#include "TimerManager.h"
#include "VoicePipeline.h"
#include "ToneGen.h"

static const char* TAG = "wsvoice";

// Task stacks that do not touch flash can live in PSRAM, like the voice/STT/
// TTS/player workers. The TCB stays in internal RAM; only the stack moves.
struct PsramTask {
    StaticTask_t tcb;
    StackType_t* stack = nullptr;
};

static TaskHandle_t createPsramTask(PsramTask& task, TaskFunction_t fn, const char* name,
                                    uint32_t stackBytes, void* arg, UBaseType_t prio) {
    if (!task.stack) {
        task.stack = static_cast<StackType_t*>(
            heap_caps_malloc(stackBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!task.stack) {
        ESP_LOGE(TAG, "PSRAM task %s: no stack", name);
        return nullptr;
    }
    return xTaskCreateStaticPinnedToCore(fn, name, stackBytes / sizeof(StackType_t), arg, prio,
                                         task.stack, &task.tcb, tskNO_AFFINITY);
}

static PsramTask s_telemetry_task, s_chime_task, s_say_task;

// Defined in VoicePipeline.cpp; the logger hook below fills them in.
extern volatile float    g_wakeProb;
extern volatile uint32_t g_wakeProbTick;

// --- Log ring ---------------------------------------------------------------
// The USB console is not always attached, and a failure on the voice path
// ("captured, transcribed, but the flow never heard it") leaves nothing behind
// that can be inspected afterwards. Keep the last lines that matter and serve
// them from GET /log so the device can explain itself after the fact.
static constexpr int kLogRingLines = 8;
static char   s_logRing[kLogRingLines][176];
static int    s_logNext = 0;
static int    s_logFilled = 0;
static portMUX_TYPE s_logMux = portMUX_INITIALIZER_UNLOCKED;

static bool logLineWanted(const char* line) {
    if (line[0] == 'E' || line[0] == 'W') return true;   // every warning/error
    const char* tag = strstr(line, ") ");                // "I (1234) tag: msg"
    if (tag == nullptr) return false;
    tag += 2;
    static const char* kTags[] = {"stt", "pcmplay", "voice", "tts", "wakenet"};
    for (const char* t : kTags) {
        const size_t n = strlen(t);
        if (strncmp(tag, t, n) == 0 && tag[n] == ':') return true;
    }
    return false;
}

static void logRingAdd(const char* line) {
    if (!logLineWanted(line)) return;
    portENTER_CRITICAL(&s_logMux);
    char* dst = s_logRing[s_logNext];
    strncpy(dst, line, sizeof(s_logRing[0]) - 1);
    dst[sizeof(s_logRing[0]) - 1] = 0;
    s_logNext = (s_logNext + 1) % kLogRingLines;
    if (s_logFilled < kLogRingLines) s_logFilled++;
    portEXIT_CRITICAL(&s_logMux);
}

std::string logRingDump() {
    // Build the response in one pre-reserved string while holding the ring
    // lock. A second static [lines][176] snapshot doubled the RAM cost of this
    // diagnostic (8.4 KB of internal RAM for 24 lines); that memory is needed
    // for the lwIP STT upload buffers.
    std::string out;
    out.reserve(static_cast<size_t>(kLogRingLines) * 176);
    portENTER_CRITICAL(&s_logMux);
    const int n = s_logFilled;
    for (int i = 0; i < n; ++i) {
        const int idx = (s_logNext - n + i + kLogRingLines * 2) % kLogRingLines;
        out += s_logRing[idx];
        out += '\n';
    }
    portEXIT_CRITICAL(&s_logMux);
    return out;
}

namespace {

// Signalled once on the first STA IP; drives the "connected" tone.
SemaphoreHandle_t s_connected = nullptr;

// Render a short chime (note sequence) and play it out the speaker. Best-effort:
// bsp_audio_play_mono16 no-ops if the ES8311 was not brought up. Called only
// from task contexts (app_main / a dedicated task), never a Wi-Fi callback.
void playChime(const tonegen::Note* notes, size_t nnotes) {
    constexpr uint32_t rate = 16000;
    const size_t n = tonegen::chimeSamples(notes, nnotes, rate);
    int16_t* buf = (int16_t*)heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGW(TAG, "chime alloc failed (%zu samples)", n);
        return;
    }
    tonegen::renderChime(buf, notes, nnotes, rate, tonegen::kDefaultAmplitude, /*fadeMs=*/5);
    bsp_audio_play_mono16(buf, n);
    heap_caps_free(buf);
}

// Rising two-note "power on" cue.
constexpr tonegen::Note kStartChime[] = {{587.0f, 120}, {880.0f, 150}};
// Rising three-note "connected" cue — distinct from the start chime.
constexpr tonegen::Note kConnectChime[] = {{880.0f, 90}, {1174.0f, 90}, {1568.0f, 140}};

// Waits for the first IP, then plays the connected chime once and exits.
void connectChimeTask(void*) {
    if (xSemaphoreTake(s_connected, portMAX_DELAY) == pdTRUE) {
        ESP_LOGI(TAG, "playing connected tone");
        playChime(kConnectChime, sizeof(kConnectChime) / sizeof(kConnectChime[0]));
    }
    vTaskDelete(nullptr);
}

struct App {
    Settings*    settings;
    MqttClient*  mqtt;
    WiFiManager* wifi;
    TtsClient*   tts = nullptr;  // set once constructed, later in app_main
    TimerManager* timer = nullptr;  // set once constructed, later in app_main
    PcmPlayer*   player = nullptr;  // set once constructed, later in app_main
    VoicePipeline* voice = nullptr; // set once constructed, later in app_main
};

// Wi-Fi getting an IP doesn't mean the broker is actually reachable (auth
// failure, firewalled port, broker down) — wait_for_connection() blocks on
// the real MQTT_EVENT_CONNECTED, so speaking "Connected" here confirms the
// whole pipeline is up, not just the network link.
void mqttConnectedSpeechTask(void* arg) {
    auto* app = static_cast<App*>(arg);
    app->mqtt->wait_for_connection();
    if (app->settings->playTone && app->tts) {
        ESP_LOGI(TAG, "mqtt connected; saying 'Connected'");
        app->tts->speak("Connected");
    }
    vTaskDelete(nullptr);
}

std::string uptimeString() {
    uint32_t seconds = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t days = seconds / 86400; seconds %= 86400;
    uint32_t hours = seconds / 3600; seconds %= 3600;
    uint32_t minutes = seconds / 60;
    return std::to_string(days) + "d " + std::to_string(hours) + "h " +
           std::to_string(minutes) + "m";
}

std::string localIp() {
    char buf[16] = "0.0.0.0";
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, buf, sizeof(buf));
    }
    return std::string(buf);
}

// ---- MQTT command handlers (cmnd/<name>/<cmd>) ----

esp_err_t handleSettings(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    app->settings->loadFromJson(d);
    app->settings->save();
    app->settings->log();
    return ESP_OK;
}

// {"volume": 0-100} -> speaker_volume. A thin wrapper around the same
// loadFromJson()/onChange machinery as "settings", just under a shorter,
// dedicated key/topic for a value that's tweaked often.
esp_err_t handleVolume(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    int vol = 0;
    if (!d.GetField("volume", vol)) {
        ESP_LOGW(TAG, "volume command without 'volume'");
        return ESP_OK;
    }
    JsonWrapper doc;
    doc.AddItem("speaker_volume", vol);
    app->settings->loadFromJson(doc);
    app->settings->save();
    return ESP_OK;
}

esp_err_t handleSay(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    std::string text, voice;
    if (!d.GetField("text", text) || text.empty()) {
        ESP_LOGW(TAG, "say command without text");
        return ESP_OK;
    }
    d.GetField("voice", voice);
    if (app->tts) app->tts->speak(text, voice);
    return ESP_OK;
}

// {"url":"..."} fetches and plays a raw-PCM cue clip (16 kHz mono s16le). url
// is optional — missing/empty falls back to Settings::playUrl. See PcmPlayer.
esp_err_t handlePlay(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    std::string url;
    d.GetField("url", url);
    if (app->player) app->player->play(url);
    return ESP_OK;
}


// --- WakeNet probability capture -------------------------------------------
// The SDK exposes no wake confidence: esp_wn_trigger.c computes it and logs
// "detected, prob:%f". We tee the logger, keep the value, and publish it with
// the wake event so the threshold can be tuned from data instead of guesses.
static char       g_probTag[24]  = {0};
static vprintf_like_t s_prev_vprintf = nullptr;

static int logHook(const char* fmt, va_list args) {
    char buf[256];
    va_list copy;
    va_copy(copy, args);
    vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);
    logRingAdd(buf);
    const char* hit = strstr(buf, "detected, prob:");
    if (hit != nullptr) {
        g_wakeProb = strtof(hit + strlen("detected, prob:"), nullptr);
        g_wakeProbTick = xTaskGetTickCount();
        const char* sep = strstr(buf, ": ");
        if (sep && (size_t)(sep - buf) < sizeof(g_probTag)) {
            memcpy(g_probTag, buf, (size_t)(sep - buf));
            g_probTag[sep - buf] = 0;
        }
    }
    return s_prev_vprintf ? s_prev_vprintf(fmt, args) : vprintf(fmt, args);
}

// {"on":1} raises every component to DEBUG so the prob line emits; {"on":0}
// puts it back. Serial only, and only while measuring.
esp_err_t handleWakeDebug(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    int on = 0;
    d.GetField("on", on);
    esp_log_level_set("*", on ? ESP_LOG_DEBUG : ESP_LOG_INFO);
    ESP_LOGI(TAG, "wake debug logs %s", on ? "on" : "off");
    return ESP_OK;
}

// {"ms":6000,"delay_ms":2200} opens a capture window with no wake word, so the
// user can simply repeat themselves after an "ask again" prompt. delay_ms
// lets the spoken prompt finish first; the LED goes green when it opens.
esp_err_t handleListen(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    int ms = 6000, delay = 2200;
    d.GetField("ms", ms);
    d.GetField("delay_ms", delay);
    if (ms < 1000) ms = 1000;
    if (ms > 8000) ms = 8000;
    if (delay < 0) delay = 0;
    if (delay > 5000) delay = 5000;
    if (app->voice) app->voice->listenNow((uint32_t)ms, (uint32_t)delay);
    return ESP_OK;
}

// {"seconds": N, "label": "...", "announce": bool} starts/replaces a countdown
// (label/announce optional; announce speaks the remaining time once a minute
// until expiry); {"cancel": true} cancels whatever is running. See TimerManager.
esp_err_t handleTimer(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    if (!app->timer) return ESP_OK;

    bool doCancel = false;
    if (d.GetField("cancel", doCancel) && doCancel) {
        app->timer->cancel();
        return ESP_OK;
    }

    int seconds = 0;
    if (!d.GetField("seconds", seconds) || seconds <= 0) {
        ESP_LOGW(TAG, "timer command without a valid 'seconds'");
        return ESP_OK;
    }
    std::string label;
    d.GetField("label", label);
    bool announce = false;
    d.GetField("announce", announce);
    app->timer->start(seconds, label, announce);
    return ESP_OK;
}

esp_err_t handleRestart(MqttClient*, const std::string&, const JsonWrapper&, void*) {
    ESP_LOGW(TAG, "restart requested");
    esp_restart();
    return ESP_OK;
}

esp_err_t handleReprovision(MqttClient*, const std::string&, const JsonWrapper&, void* ctx) {
    ESP_LOGW(TAG, "reprovision requested");
    static_cast<App*>(ctx)->wifi->clear();  // clears Wi-Fi creds and restarts
    return ESP_OK;
}

// --- OTA rollback verification (see atomecho/ldr3 for the rationale) ---
constexpr int OTA_VERIFY_TIMEOUT_MS = 120000;
SemaphoreHandle_t s_got_ip = nullptr;

void onGotIp(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_got_ip)    xSemaphoreGive(s_got_ip);
        if (s_connected) xSemaphoreGive(s_connected);  // fires the connected tone
    }
}

void otaVerifyTask(void*) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "OTA: image pending verify; waiting up to %ds for connectivity",
                 OTA_VERIFY_TIMEOUT_MS / 1000);
        if (xSemaphoreTake(s_got_ip, pdMS_TO_TICKS(OTA_VERIFY_TIMEOUT_MS)) == pdTRUE) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "OTA: connectivity confirmed, image marked valid");
        } else {
            ESP_LOGE(TAG, "OTA: no IP within timeout; rolling back");
            esp_ota_mark_app_invalid_rollback_and_reboot();
            ESP_LOGE(TAG, "OTA: rollback not possible; keeping current image");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
    vTaskDelete(nullptr);
}

void telemetryTask(void* arg) {
    auto* app = static_cast<App*>(arg);
    const std::string base = "tele/" + app->settings->sensorName + "/";

    for (int i = 0; i < 20 && time(nullptr) < 1700000000; ++i) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    const esp_app_desc_t* desc = esp_app_get_description();
    JsonWrapper init;
    init.AddItem("version", 1);
    init.AddItem("build", std::string(desc->version));
    init.AddItem("built", std::string(desc->date) + " " + std::string(desc->time));
    init.AddTime();
    init.AddItem("hostname", app->settings->sensorName);
    init.AddItem("ip", localIp());
    app->mqtt->publish(base + "init", init.ToString());

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        JsonWrapper d;
        d.AddTime();
        d.AddItem("uptime", uptimeString());
        d.AddItem("heap_free", (int)esp_get_free_heap_size());
        d.AddItem("psram_free", (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        app->mqtt->publish(base + "status", d.ToString());
    }
}

}  // namespace

extern "C" void app_main(void) {
    static NvsStorageManager nvs;      // constructing this initialises NVS flash
    static Settings settings(nvs);
    settings.log();

    s_got_ip = xSemaphoreCreateBinary();
    s_connected = xSemaphoreCreateBinary();  // created before Wi-Fi can signal it

    // WakeNet10's AFE leaves internal RAM fragmented (largest block ~1.9 KB),
    // which is too small for httpd's 4 KB task stack. Hold a contiguous block
    // from boot and release it just before the web server starts.
    static void* s_internal_reserve = heap_caps_malloc(8192, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "internal reserve: %s", s_internal_reserve ? "ok (8 KB)" : "failed");

    // Wi-Fi: ESP-Touch v2 provisioning on first boot, else reconnect. onGotIp
    // feeds OTA rollback verification.
    static WiFiManager wifi(nvs, onGotIp, nullptr);
    std::string host = settings.sensorName;
    wifi.configSetHostName(host);

    // AFE runs continuously on both cores; a radio doze between DTIM beacons
    // would also add latency to the STT upload. Keep the radio awake.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    setenv("TZ", settings.tz.c_str(), 1);
    tzset();
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp_cfg);

    // MQTT (anonymous, plain mqtt://, Last-Will on the status topic).
    static std::string uri = "mqtt://" + settings.mqttServer + ":" + std::to_string(settings.mqttPort);
    static std::string statusTopic = "tele/" + settings.sensorName + "/status";
    static std::string lwt = "{\"status\":\"offline\"}";
    static esp_mqtt_client_config_t mcfg = {};
    mcfg.broker.address.uri        = uri.c_str();
    mcfg.credentials.client_id     = settings.sensorName.c_str();
    mcfg.session.last_will.topic   = statusTopic.c_str();
    mcfg.session.last_will.msg     = lwt.c_str();
    mcfg.session.last_will.msg_len = (int)lwt.size();
    mcfg.session.last_will.qos     = 1;
    static MqttClient mqtt(mcfg, settings.sensorName);

    static App app{ &settings, &mqtt, &wifi };

    const std::string b = "cmnd/" + settings.sensorName + "/";
    mqtt.registerHandler(b + "settings",    std::regex(b + "settings"),    handleSettings,    &app);
    mqtt.registerHandler(b + "volume",      std::regex(b + "volume"),      handleVolume,      &app);
    mqtt.registerHandler(b + "say",         std::regex(b + "say"),         handleSay,         &app);
    mqtt.registerHandler(b + "play",        std::regex(b + "play"),        handlePlay,        &app);
    mqtt.registerHandler(b + "listen",      std::regex(b + "listen"),      handleListen,      &app);
    mqtt.registerHandler(b + "wake_debug",  std::regex(b + "wake_debug"),  handleWakeDebug,   &app);
    mqtt.registerHandler(b + "timer",       std::regex(b + "timer"),       handleTimer,       &app);
    mqtt.registerHandler(b + "restart",     std::regex(b + "restart"),     handleRestart,     &app);
    mqtt.registerHandler(b + "reprovision", std::regex(b + "reprovision"), handleReprovision, &app);
    mqtt.start();

    // ota_verify touches flash, so its 4 KB stack stays internal. The
    // telemetry stack does not touch flash and goes to PSRAM; starting it here
    // still happens before the AFE allocates.
    {
        TaskHandle_t otaH = nullptr, telH = nullptr;
        xTaskCreate(otaVerifyTask, "ota_verify", 4096, nullptr, 4, &otaH);
        telH = createPsramTask(s_telemetry_task, telemetryTask, "telemetry", 4096, &app, 4);
        if (!otaH) ESP_LOGE(TAG, "ota_verify task FAILED");
        if (!telH) ESP_LOGE(TAG, "telemetry task FAILED - no status will be published");
    }

    // Audio + voice: board mic path, then the STT uploader, then the esp-sr
    // wake/capture pipeline that feeds it.
    ESP_ERROR_CHECK(bsp_board_init());

    // Override the ES7210's compiled-in default mic PGA gain with the
    // configured value, if it differs. A live I2C register write — no re-init
    // needed — so this is safe to do unconditionally right after board bring-up.
    if (settings.micHwGainDb < 0 || settings.micHwGainDb > 38) {
        ESP_LOGW(TAG, "mic_hw_gain_db %d out of range [0,38]; leaving board default", settings.micHwGainDb);
    } else {
        esp_err_t gainRet = bsp_mic_set_gain((float)settings.micHwGainDb);
        ESP_LOGI(TAG, "mic hw gain: %d dB -> %s", settings.micHwGainDb, esp_err_to_name(gainRet));
    }
    // mic_hw_gain_db applies live -- bsp_mic_set_gain() is just an I2C register
    // write, safe to call any time after bsp_board_init(), same as speaker_volume.
    settings.onChange("mic_hw_gain_db", [] {
        if (settings.micHwGainDb < 0 || settings.micHwGainDb > 38) {
            ESP_LOGW(TAG, "mic_hw_gain_db %d out of range [0,38]; ignoring", settings.micHwGainDb);
            return;
        }
        esp_err_t r = bsp_mic_set_gain((float)settings.micHwGainDb);
        ESP_LOGI(TAG, "mic hw gain changed: %d dB -> %s", settings.micHwGainDb, esp_err_to_name(r));
    });

    // On-board RGB LED — independent of the speaker, best-effort (non-fatal).
    // Flashed green by the voice pipeline while a wakeword is being captured.
    bsp_led_init();

    // Speaker DAC (ES8311). Brought up unconditionally, AFTER the mic ADC and
    // BEFORE the feed task starts, and deliberately NOT ESP_ERROR_CHECK'd — a
    // DAC failure must never take the mic/MQTT path down. Unconditional (not
    // gated on play_tone) because both the tone cues below AND on-demand TTS
    // ("say") need it; play_tone only gates whether the tone cues play.
    esp_err_t audioOutRet = bsp_audio_out_init();
    ESP_LOGI(TAG, "audio out init: %s", esp_err_to_name(audioOutRet));
    if (audioOutRet == ESP_OK) {
        if (settings.speakerVolume < 0 || settings.speakerVolume > 100) {
            ESP_LOGW(TAG, "speaker_volume %d out of range [0,100]; leaving board default", settings.speakerVolume);
        } else {
            esp_err_t volRet = bsp_speaker_set_volume(settings.speakerVolume);
            ESP_LOGI(TAG, "speaker volume: %d -> %s", settings.speakerVolume, esp_err_to_name(volRet));
        }
        if (settings.playTone) {
            ESP_LOGI(TAG, "playing start tone");
            playChime(kStartChime, sizeof(kStartChime) / sizeof(kStartChime[0]));
            createPsramTask(s_chime_task, connectChimeTask, "connchime", 4096, nullptr, 4);
        }
    } else {
        ESP_LOGW(TAG, "speaker unavailable; tones and TTS playback disabled");
    }
    // speaker_volume applies live -- no reboot needed, unlike the AFE tuning
    // fields above. Harmless to register even if the DAC never came up:
    // bsp_speaker_set_volume() just keeps no-op'ing.
    settings.onChange("speaker_volume", [] {
        if (settings.speakerVolume < 0 || settings.speakerVolume > 100) {
            ESP_LOGW(TAG, "speaker_volume %d out of range [0,100]; ignoring", settings.speakerVolume);
            return;
        }
        esp_err_t r = bsp_speaker_set_volume(settings.speakerVolume);
        ESP_LOGI(TAG, "speaker volume changed: %d -> %s", settings.speakerVolume, esp_err_to_name(r));
    });

    static SttClient stt(settings, mqtt);
    static VoicePipeline voice(settings, mqtt, stt);
    voice.start();
    // STT's stack lives in PSRAM; start it after the AFE, which is the safe
    // point for external-memory task stacks on this board.
    stt.start();

    // wn_threshold (thousandths) applies live: set_wakenet_threshold() is a
    // runtime call on the AFE. -1 leaves esp-sr's per-model value alone.
    settings.onChange("wn_threshold", [] {
        if (settings.wnThreshold >= 0) {
            voice.setWakeThreshold(settings.wnThreshold / 1000.0f);
        }
    });

    static TtsClient tts(settings, mqtt);
    tts.start();
    app.tts = &tts;
    createPsramTask(s_say_task, mqttConnectedSpeechTask, "mqtt_say", 4096, &app, 4);

    static TimerManager timerMgr(mqtt, tts, settings.sensorName);
    app.timer = &timerMgr;

    // Cue clip player ("play" command). Shares the board play lock with the
    // tone cues and TTS, so requests serialise rather than collide.
    static PcmPlayer player(settings, mqtt);
    player.start();
    s_prev_vprintf = esp_log_set_vprintf(logHook);
    app.player = &player;
    app.voice = &voice;

    // Web server: /healthz, /reset, /set_hostname plus /firmware, /model,
    // /config, /config/reset, /say, /play.
    static WifiWebContext webctx(&wifi);
    static VoiceWebServer web(&webctx, settings, tts, player, voice);
    if (s_internal_reserve) { heap_caps_free(s_internal_reserve); s_internal_reserve = nullptr; }
    ESP_LOGI(TAG, "heap before web: internal=%u dma=%u psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    web.start();

    ESP_LOGI(TAG, "ws-voice started");
}
