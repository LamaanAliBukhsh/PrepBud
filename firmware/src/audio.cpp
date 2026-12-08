#include "audio.h"

#include <ESP_I2S.h>
#include <atomic>
#include "esp_heap_caps.h"

// Pins (CLAUDE.md section 4)
constexpr int MIC_SCK = 4, MIC_WS = 5, MIC_SD = 6;
constexpr int AMP_BCLK = 15, AMP_LRC = 16, AMP_DIN = 17;

constexpr size_t REC_MAX_SAMPLES = MIC_RATE * REC_MAX_MS / 1000;
constexpr int SETTLE_SAMPLES = MIC_RATE / 10;   // discard ~100 ms after start

static I2SClass mic, amp;
static int16_t* recBuf = nullptr;     // PSRAM
static size_t recLen = 0;
static int settleLeft = 0;
static bool recOn = false;

static TaskHandle_t playerTask = nullptr;
static const int16_t* playPcm = nullptr;
static size_t playLen = 0;
static uint32_t playRate = 24000, ampRate = 0;
static std::atomic<bool> playOn{false}, playAbort{false};
static std::atomic<int> volPct{75};   // amp runs on 3V3: above ~80% risks brownouts

// ------------------------------------------------------------------ playback task
static void playerLoop(void*) {
  int16_t buf[512];                   // 256 stereo frames
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (playRate != ampRate) {
      amp.configureTX(playRate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
      ampRate = playRate;
    }
    const int vol = volPct * 256 / 100;
    size_t i = 0;
    while (i < playLen && !playAbort) {
      const size_t n = min<size_t>(256, playLen - i);
      for (size_t j = 0; j < n; j++) {
        const int16_t v = int16_t((int32_t(playPcm[i + j]) * vol) >> 8);
        buf[2 * j] = buf[2 * j + 1] = v;   // same sample on both slots
      }
      amp.write((uint8_t*)buf, n * 4);
      i += n;
    }
    memset(buf, 0, sizeof(buf));         // flush silence so the amp doesn't hum/click
    for (int k = 0; k < 6; k++) amp.write((uint8_t*)buf, sizeof(buf));
    playOn = false;
  }
}

bool audioBegin() {
  recBuf = (int16_t*)heap_caps_malloc(REC_MAX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
  mic.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);
  const bool micOk = mic.begin(I2S_MODE_STD, MIC_RATE, I2S_DATA_BIT_WIDTH_32BIT,
                               I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
  amp.setPins(AMP_BCLK, AMP_LRC, AMP_DIN);
  const bool ampOk = amp.begin(I2S_MODE_STD, 24000, I2S_DATA_BIT_WIDTH_16BIT,
                               I2S_SLOT_MODE_STEREO);
  ampRate = 24000;
  xTaskCreatePinnedToCore(playerLoop, "player", 4096, nullptr, 3, &playerTask, 1);
  Serial.printf("AUDIO  : mic %s, amp %s, record buffer %s\n", micOk ? "OK" : "FAILED",
                ampOk ? "OK" : "FAILED", recBuf ? "OK" : "FAILED");
  return micOk && ampOk && recBuf;
}

// ------------------------------------------------------------------ recording
void recordStart() {
  recLen = 0;
  settleLeft = SETTLE_SAMPLES;
  recOn = recBuf != nullptr;
}

void recordPoll() {
  if (!recOn) return;
  int32_t raw[256];                      // ~16 ms per call
  const size_t got = mic.readBytes((char*)raw, sizeof(raw)) / 4;
  for (size_t i = 0; i < got; i++) {
    if (settleLeft > 0) { settleLeft--; continue; }
    if (recLen < REC_MAX_SAMPLES) recBuf[recLen++] = int16_t(raw[i] >> 16);
  }
}

size_t recordStop() {
  recOn = false;
  if (!recLen) return 0;
  int64_t sum = 0;
  for (size_t i = 0; i < recLen; i++) sum += recBuf[i];
  const int32_t dc = sum / (int64_t)recLen;
  int32_t peak = 1;
  for (size_t i = 0; i < recLen; i++) peak = max(peak, abs(recBuf[i] - dc));
  // Automatic gain: speech peaked ~6000 in tests; bring it to ~16000, at most x8.
  const float gain = constrain(16000.0f / peak, 1.0f, 8.0f);
  for (size_t i = 0; i < recLen; i++) {
    const int32_t v = int32_t((recBuf[i] - dc) * gain);
    recBuf[i] = int16_t(constrain(v, -32767, 32767));
  }
  Serial.printf("[REC] %lu ms, peak %ld, gain x%.1f\n", (unsigned long)recordedMs(),
                (long)peak, gain);
  return recLen;
}

bool recording() { return recOn; }
uint32_t recordedMs() { return recLen * 1000 / MIC_RATE; }
const int16_t* recordBuffer() { return recBuf; }

// ------------------------------------------------------------------ playback API
void playStart(const int16_t* pcm, size_t samples, uint32_t rate) {
  playStop();
  while (playOn) delay(1);               // previous run winds down within ~20 ms
  playPcm = pcm;
  playLen = samples;
  playRate = rate;
  playAbort = false;
  playOn = true;                         // set before notifying: no race with playing()
  xTaskNotifyGive(playerTask);
}

void playStop() { if (playOn) playAbort = true; }
bool playing() { return playOn; }
void setVolume(int percent) { volPct = constrain(percent, 0, 100); }
int volume() { return volPct; }
