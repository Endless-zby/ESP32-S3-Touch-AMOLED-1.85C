#pragma once
#include <Arduino.h>
#include "rtp.h"

enum AudioMode {
  AUDIO_IDLE = 0,
  AUDIO_RINGBACK,   // caller hears ringback while callee rings
  AUDIO_RINGING,    // local ring tone for an incoming call
  AUDIO_CALL,       // full duplex RTP
  AUDIO_VOICE,      // full duplex with the cloud voice session (VoiceSession rings)
};

bool audio_init();
void audio_start_task(RtpSession *rtp);
void audio_set_mode(AudioMode m);
AudioMode audio_mode();
void audio_set_volume(uint8_t percent);   // 0..100 (speaker)
void audio_set_mic_gain(uint8_t percent); // 0..200
void audio_set_aec_mode(uint8_t mode);    // 0 off, 1 FD low cost (default), 2 VoIP high perf, 3 FD high perf (V2 only)
void audio_set_slots(uint8_t micSlot, uint8_t refSlot); // V2: mic TDM slot 0..3; ref 0..3 = TDM slot, 4 = software reference
void audio_set_ref_delay(uint16_t ms);     // software reference delay
void audio_set_aec_filter(uint8_t n);      // esp-sr filter_length (echo tail = n x 16 ms)
void audio_set_ref_gain(uint8_t code);     // ES7210 reference-channel PGA gain code 0..14 (10 = 30 dB)
void audio_set_mic_pga(uint8_t code);      // ES7210 MIC1/MIC2 PGA gain code 0..14
void audio_set_ref_dig_gain(uint8_t x);    // software gain on the reference (x1..x8)
void audio_set_res_suppress(bool on);      // residual echo suppression after the AEC
void audio_set_mute(bool mute);
void audio_click();                       // short key click
// Wake acknowledgement chime, rendered by the audio task while idle so the PA
// is only switched on briefly.
enum AudioPrompt {
  AUDIO_PROMPT_NONE = 0,
  AUDIO_PROMPT_WAKE,        // rising two-note chime (idle mode)
  AUDIO_PROMPT_WAKE_GREET,  // chime, then the cached greeting PCM (idle mode; falls back to the chime alone)
  AUDIO_PROMPT_THINKING,    // soft two-note "working on it" tone, mixed into the voice session while the reply is pending
};
void audio_prompt(uint8_t kind);
bool audio_prompt_busy();
void audio_prompt_cancel();               // stop a THINKING tone early (the reply has started)
// Greeting cache: while the first reply of a session plays, the audio task can
// record the 16 kHz PCM it sends to the speaker; later wakes replay it at once
// (AUDIO_PROMPT_WAKE_GREET) while the cloud session is still connecting.
void audio_greeting_capture_begin();      // arm: record the next far-end burst in voice mode
void audio_greeting_capture_abort();      // discard an unfinished recording (barge-in, second reply)
bool audio_greeting_ready();              // a complete greeting (>= 0.6 s) is cached
void audio_greeting_clear();
// Current local esp_vad state on the echo-cancelled signal (true = speech).
// UI only: interruptions are decided by the server (xiaozhi-esp32 does the same).
bool audio_vad_state();
// 0..100 recent mic / speaker levels, for UI meters
uint8_t audio_mic_level();
uint8_t audio_spk_level();
