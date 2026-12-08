// PrepBud Day 2 audio test (env:audiotest only, not part of the main firmware).
// Flash:  pio run -e audiotest -t upload      Back to normal:  pio run -e prepbud -t upload
//
// Each run (at boot, then on Enter in the serial monitor or a tap on GPIO 7):
//   1. AMP:  plays a quiet 1 s beep (440 Hz).
//   2. MIC:  records 3 s at 16 kHz ("SPEAK NOW"), prints level stats.
//   3. LOOP: plays the recording back with automatic gain.
//
// Wiring: Mic SCK->4 WS->5 SD->6 L/R->GND VDD->3V3 | Amp BCLK->15 LRC->16 DIN->17 Vin->5V
#include <Arduino.h>
#include <ESP_I2S.h>
#include "esp_heap_caps.h"
#include "driver/gpio.h"

constexpr int MIC_SCK = 4, MIC_WS = 5, MIC_SD = 6;
constexpr int AMP_BCLK = 15, AMP_LRC = 16, AMP_DIN = 17;
constexpr int PIN_BTN = 7;
constexpr uint32_t RATE = 16000;
constexpr int REC_SECONDS = 3;
constexpr size_t REC_SAMPLES = RATE * REC_SECONDS;

I2SClass mic, amp;
int32_t* raw = nullptr;     // 32-bit mic slots
int16_t* pcm = nullptr;     // converted 16-bit audio

// The amp runs in STEREO with the same sample on both slots, so it sounds whatever
// channel the MAX98357A listens to (its SD pin picks left, right or the average).
void writeMono(const int16_t* s, size_t count) {
  int16_t buf[512];
  while (count) {
    const size_t n = min<size_t>(count, 256);
    for (size_t i = 0; i < n; i++) buf[2 * i] = buf[2 * i + 1] = s[i];
    amp.write((uint8_t*)buf, n * 4);
    s += n;
    count -= n;
  }
}

void playTone(uint32_t ms, int amplitude) {
  Serial.printf("[AMP] tone 440 Hz, %lu ms, amplitude %d...\n", (unsigned long)ms, amplitude);
  int16_t buf[256];
  uint32_t n = 0;
  const uint32_t total = RATE * ms / 1000;
  while (n < total) {
    for (int i = 0; i < 256; i++, n++)
      buf[i] = int16_t(amplitude * sinf(2 * PI * 440 * n / RATE));
    writeMono(buf, 256);
  }
  int16_t silence[256] = {0};
  for (int i = 0; i < 8; i++) writeMono(silence, 256);
}

void playBeep() { playTone(1000, 12000); }   // ~37% of full scale: clearly audible

void record() {
  // throw away ~100 ms while the mic settles
  for (int i = 0; i < 16; i++) mic.readBytes((char*)raw, 100 * 4);
  Serial.println("[MIC] >>> SPEAK NOW for 3 seconds <<<");
  size_t got = 0;
  while (got < REC_SAMPLES * 4) {
    const size_t n = mic.readBytes((char*)raw + got, min<size_t>(1024, REC_SAMPLES * 4 - got));
    if (n == 0) { Serial.println("[MIC] read returned 0 bytes!"); break; }
    got += n;
  }
  Serial.println("[MIC] done");
}

// INMP441: 24-bit audio, left-justified in a 32-bit slot -> top 16 bits = raw >> 16.
float analyseAndConvert() {
  int64_t sum = 0;
  int zeros = 0;
  for (size_t i = 0; i < REC_SAMPLES; i++) {
    const int32_t s = raw[i] >> 16;
    sum += s;
    if (raw[i] == 0) zeros++;
  }
  const int32_t dc = sum / (int64_t)REC_SAMPLES;
  int32_t rmin = INT32_MAX, rmax = INT32_MIN;
  for (size_t i = 0; i < REC_SAMPLES; i++) { rmin = min(rmin, raw[i]); rmax = max(rmax, raw[i]); }
  Serial.printf("[MIC] raw32 min %ld max %ld | samples:", (long)rmin, (long)rmax);
  for (int i = 1000; i < 1012; i++) Serial.printf(" %08lX", (unsigned long)raw[i]);
  Serial.println();
  int32_t peak = 0;
  double sq = 0;
  for (size_t i = 0; i < REC_SAMPLES; i++) {
    const int32_t s = (raw[i] >> 16) - dc;
    peak = max(peak, abs(s));
    sq += double(s) * s;
  }
  const float rms = sqrt(sq / REC_SAMPLES);
  Serial.printf("[MIC] raw16: peak %ld  rms %.0f  dc %ld  all-zero samples %d of %u\n",
                (long)peak, rms, (long)dc, zeros, (unsigned)REC_SAMPLES);
  if (zeros > (int)REC_SAMPLES * 9 / 10)
    Serial.println("[MIC] almost all ZERO -> no data: check SD->6, SCK->4, WS->5, VDD->3V3, L/R->GND");
  else if (peak < 50)
    Serial.println("[MIC] signal tiny -> mic barely connected or very quiet room");

  // automatic gain: bring the peak up to ~12000, capped at x64
  float gain = peak > 0 ? 12000.0f / peak : 1.0f;
  gain = constrain(gain, 1.0f, 64.0f);
  for (size_t i = 0; i < REC_SAMPLES; i++) {
    const int32_t v = int32_t(((raw[i] >> 16) - dc) * gain);
    pcm[i] = int16_t(constrain(v, -32767, 32767));
  }
  Serial.printf("[MIC] playback gain x%.1f (the firmware will use a fixed gain near this)\n", gain);
  return gain;
}

void playRecording() {
  Serial.println("[AMP] playing your recording...");
  writeMono(pcm, REC_SAMPLES);
  int16_t silence[256] = {0};
  for (int i = 0; i < 8; i++) writeMono(silence, 256);
  Serial.println("[AMP] done");
}

// Listen on BOTH channels: audio on the right one means L/R isn't reaching GND.
void probeChannels() {
  mic.end();
  mic.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);
  mic.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
  // Weak pull-down on SD: a mic that drives the line overrides it; a floating line reads 0.
  gpio_pulldown_en((gpio_num_t)MIC_SD);
  gpio_pullup_dis((gpio_num_t)MIC_SD);
  for (int i = 0; i < 8; i++) mic.readBytes((char*)raw, 4096);   // settle
  const size_t frames = 8000;                                      // 0.5 s
  mic.readBytes((char*)raw, frames * 8);
  for (int ch = 0; ch < 2; ch++) {
    int32_t lo = INT32_MAX, hi = INT32_MIN;
    for (size_t i = 0; i < frames; i++) {
      const int32_t v = raw[i * 2 + ch] >> 16;
      lo = min(lo, v); hi = max(hi, v);
    }
    Serial.printf("[PROBE] %s channel: min %ld max %ld  (first raw %08lX %08lX)\n",
                  ch ? "RIGHT" : "LEFT ", (long)lo, (long)hi,
                  (unsigned long)raw[ch], (unsigned long)raw[2 + ch]);
  }
  mic.end();
  mic.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);
  mic.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
}

// Amp Vin through a 1:1 divider (two equal resistors) into GPIO 10.
void measureVin() {
  constexpr int PIN_VSENSE = 10;
  uint32_t mv = 0;
  for (int i = 0; i < 16; i++) mv += analogReadMilliVolts(PIN_VSENSE);
  mv = mv / 16 * 2;
  Serial.printf("[VIN] amp Vin = %.2f V  (%s)\n", mv / 1000.0f,
                mv > 4300 ? "OK, 5V is there"
                : mv > 2800 ? "LOW: looks like 3V3, not 5V"
                : mv > 300 ? "LOW: weak supply / bad contact"
                           : "NOTHING: Vin gets no power (or divider not wired)");
}

void runTest() {
  Serial.println("\n=== PrepBud audio test ===");
  measureVin();
  probeChannels();
  playBeep();
  delay(300);
  record();
  analyseAndConvert();
  playRecording();
  Serial.println("Press Enter (or tap GPIO 7) to run again.");
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  pinMode(PIN_BTN, INPUT_PULLUP);
  raw = (int32_t*)heap_caps_malloc(REC_SAMPLES * 4, MALLOC_CAP_SPIRAM);
  pcm = (int16_t*)heap_caps_malloc(REC_SAMPLES * 2, MALLOC_CAP_SPIRAM);
  if (!raw || !pcm) { Serial.println("PSRAM alloc failed"); while (true) delay(1000); }

  mic.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);
  if (!mic.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO,
                 I2S_STD_SLOT_LEFT))
    Serial.println("[MIC] I2S begin FAILED");
  amp.setPins(AMP_BCLK, AMP_LRC, AMP_DIN);
  if (!amp.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("[AMP] I2S begin FAILED");

  runTest();
}

void loop() {
  static uint32_t pressedAt = 0;
  if (Serial.available()) {
    const char c = Serial.read();
    while (Serial.available()) Serial.read();
    if (c == 't') playTone(10000, 12000);   // 10 s tone: wiggle wires while it plays
    else if (c == 'v') measureVin();
    else runTest();
  }
  if (digitalRead(PIN_BTN) == LOW) {
    if (!pressedAt) pressedAt = millis();
  } else if (pressedAt) {
    if (millis() - pressedAt > 30) runTest();
    pressedAt = 0;
  }
  delay(5);
}
