// Mic recording (INMP441) and speaker playback (MAX98357A) over I2S.
// Recording is polled from the main loop; playback runs in its own task so the
// UI stays responsive and a tap can interrupt it.
#pragma once
#include <Arduino.h>

constexpr uint32_t MIC_RATE = 16000;
// Listening ends on a tap. 60 s is only a safety cap (1.9 MB of PSRAM) for a forgotten tap.
constexpr uint32_t REC_MAX_MS = 60000;

bool audioBegin();

// ---- recording (call recordPoll() every loop while recording)
void recordStart();
void recordPoll();
// Stops, removes DC and applies automatic gain. Returns the number of samples.
size_t recordStop();
bool recording();
uint32_t recordedMs();
const int16_t* recordBuffer();

// ---- playback (16-bit mono PCM; buffer must stay valid while playing)
void playStart(const int16_t* pcm, size_t samples, uint32_t rate);
void playStop();          // abort, returns immediately
bool playing();
void setVolume(int percent);   // 0-100
int volume();
