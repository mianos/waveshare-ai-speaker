#include "Led.h"

#include <cmath>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "board.h"

namespace {
enum State { kIdle, kListening, kThinking, kSpeaking };

volatile State   s_state = kIdle;
volatile int64_t s_since = 0;          // esp_timer_us when the state was set
constexpr int64_t kThinkingTimeoutUs = 12LL * 1000 * 1000;
constexpr float   kChaseLapS = 1.5f;     // one lap round the strip per 1.5 s
constexpr uint8_t kThinkR = 55, kThinkG = 0, kThinkB = 65;

void set(State st, uint8_t r, uint8_t g, uint8_t b) {
    s_state = st;
    s_since = esp_timer_get_time();
    bsp_led_set(r, g, b);
}
}  // namespace

void ledIdle()  { set(kIdle, 0, 0, 0); }

void ledListening(bool withoutWakeWord) {
    // Green: it heard the wake word. Amber: the ask-again window is already
    // open, so you can start talking without saying "Hi ESP" again.
    if (withoutWakeWord) set(kListening, 70, 25, 0);
    else                 set(kListening, 0, 40, 0);
}

// Captured and uploaded: STT plus the flow's round trip, which is the part of
// the wait the user has no other feedback for.
void ledThinking() { set(kThinking, kThinkR, kThinkG, kThinkB); }

void ledSpeaking(bool on) {
    if (on) set(kSpeaking, 0, 0, 40);   // reactive writer modulates from here
    else    ledIdle();
}

// Thinking: a single bright head chasing round the 7-pixel strip with a short
// tail - the rotating indicator Alexa and Google Home use, and the one thing a
// striped strip does better than a single lamp. One lap every ~1.5 s, never
// fully dark (dark reads as "done"), and no flicker: above ~3 Hz reads as
// fault.
void ledTick() {
    if (s_state != kThinking) return;
    const int64_t now = esp_timer_get_time();
    if (now - s_since > kThinkingTimeoutUs) {
        ledIdle();
        return;
    }
    const int pixels = bsp_led_count();
    if (pixels <= 0) return;
    // Head position wraps around; the tail is what makes it read as motion
    // rather than as a single pixel blinking.
    float head = (float)(now - s_since) * 1e-6f / kChaseLapS * (float)pixels;
    head = head - (float)pixels * std::floor(head / (float)pixels);
    for (int i = 0; i < pixels; ++i) {
        float d = std::fabs((float)i - head);
        if (d > (float)pixels * 0.5f) d = (float)pixels - d;   // wrap the tail
        const float k = std::exp(-d * d / 0.9f);               // comet falloff
        bsp_led_set_pixel(i, (uint8_t)(kThinkR * k), (uint8_t)(kThinkG * k),
                          (uint8_t)(kThinkB * k));
    }
    bsp_led_show();
}
