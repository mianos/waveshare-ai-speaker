#pragma once

// Message-state indicator on the RGB strip. One owner, so the states cannot
// fight over the LED: the pipeline reports listening, STT reports thinking,
// playback reports speaking, and a stale "thinking" clears itself.
//
//   idle      off
//   listening green   (heard the wake word)
//   listening amber   (listen window open with no wake word - just talk)
//   thinking  violet  (captured, waiting on STT + the reply)
//   speaking  blue    (audio is playing; the reactive writer sets the level)
void ledIdle();
void ledListening(bool withoutWakeWord);
void ledThinking();
void ledSpeaking(bool on);

// Called from the capture loop: clears a "thinking" state that was never
// followed by a reply, so a dropped command cannot leave a violet light on.
void ledTick();
