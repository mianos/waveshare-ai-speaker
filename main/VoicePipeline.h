#pragma once

#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "MicLevel.h"

struct Settings;
class MqttClient;
class SttClient;

// esp-sr voice trigger + utterance capture.
//
// Two pinned tasks (mirroring esp-sr's reference topology):
//   feed  (core 0) — pulls mic frames from the board and feeds the AFE.
//   detect(core 1) — fetches AFE output; on the "Hi, ESP" wakeword it captures
//                    the following speech (AFE-enhanced mono 16 kHz), ending on
//                    VAD silence or a max-duration cap, then hands the buffer to
//                    SttClient.
//
// WakeNet is only a trigger here — there is no on-device command recognition;
// meaning comes from the STT transcript.
class VoicePipeline {
public:
    VoicePipeline(Settings& settings, MqttClient& mqtt, SttClient& stt);

    // Initialise esp-sr (models from the "model" flash partition) and start the
    // feed + detect tasks. Call after bsp_board_init(). If the model partition
    // holds no usable WakeNet model (e.g. a /model upload was interrupted),
    // logs and returns without starting — the device stays up (web/MQTT/OTA)
    // so a fresh model can be uploaded, instead of boot-looping.
    void start();

    // Live WakeNet threshold, 0.0-1.0 (esp-sr's per-model value is ~0.63)
    void setWakeThreshold(float t);

    // Open a capture window without a wake word (used to ask again).
    // delayMs lets the spoken prompt finish before the mic opens.
    void listenNow(uint32_t ms, uint32_t delayMs);

    // Permanently suspend the feed/detect/tone tasks so nothing reads the
    // memory-mapped model flash any more. Called by the /model upload handler
    // right before it rewrites the model partition; the device reboots
    // immediately after the write, so there is deliberately no resume path.
    void suspendForModelUpdate();

    // Observability for /healthz: whether start() completed (tasks running)
    // and which WakeNet model esp_srmodel_filter picked from the partition —
    // the only remote way to distinguish "pipeline disabled (bad model
    // partition)" from "running but not triggering".
    bool        startedOk() const { return started_; }
    const char* wakeModel() const { return wakeModel_[0] ? wakeModel_ : "none"; }

private:
    static void feedTrampoline(void* arg);
    static void captureTrampoline(void* arg);
    static void toneTrampoline(void* arg);
    void feedTask();
    void captureTask();

    // Dedicated tone task: waits for a notification from the detect task and
    // plays the wake blip, so playback never blocks the capture loop (playing
    // inline on the detect task came out silent).
    void toneLoop();
    void playWakeTone();

    TaskHandle_t toneTaskHandle_    = nullptr;
    TaskHandle_t feedTaskHandle_    = nullptr;
    TaskHandle_t captureTaskHandle_ = nullptr;

    bool     started_ = false;
    volatile bool forceListen_ = false;
    uint32_t forceListenAt_ = 0;
    uint32_t forceListenMs_ = 0;
    // True while the wake blip is playing: those frames are the beep, not the
    // user, so the detect task drops them from the capture and from the gate.
    volatile bool toneBusy_ = false;
    char     wakeModel_[32] = {0};
    uint32_t wakeCount_ = 0;  // wakes since boot; only touched by the detect task

    // Mic channel layout read back from the AFE pcm_config after
    // afe_config_init(), so feedTask() can log per-mic-channel levels without
    // guessing which interleaved slots are mic vs. reference/unused.
    static constexpr int kMaxMicChannels = 4;
    int     micNum_ = 0;
    uint8_t micIds_[kMaxMicChannels] = {0, 0, 0, 0};

    // mic_level_log accumulates raw per-mic levels for the span of one wake
    // capture (started/reset by captureTask, filled in by feedTask on every
    // chunk while active) and logs one summary when the capture ends — a
    // periodic/free-running print mostly shows ambient noise between events
    // rather than anything about the recording itself.
    SemaphoreHandle_t     levelMutex_ = nullptr;
    bool                  levelActive_ = false;
    miclevel::ChannelAccum levelAccum_[kMaxMicChannels];

    Settings&   settings_;
    MqttClient& mqtt_;
    SttClient&  stt_;
};
