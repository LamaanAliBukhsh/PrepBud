// Groq cloud calls: Wi-Fi, LLM (chat completions), TTS (Orpheus WAV), STT (Whisper).
// Request shapes match CLAUDE.md section 6 and groq_test.py.
#pragma once
#include <Arduino.h>
#include <vector>
#include "quiz.h"

extern const char* TTS_VOICE;   // troy, autumn, diana, hannah, austin, daniel

struct ChatMsg {
  String role;      // "user" or "assistant" (system prompt is added automatically)
  String content;
};

struct WavInfo {
  uint32_t rate = 0;
  uint16_t bits = 0, channels = 0;
  size_t dataOffset = 0, dataBytes = 0;
};

bool wifiConnect(uint32_t timeoutMs);
bool wifiUp();
bool secretsFilledIn();

// history must end with the new user message. On success `out` is normalized.
bool llmTurn(const std::vector<ChatMsg>& history, Reply& out, String& err);

// k fresh questions on `topic`, none of them in `avoid` (" | " separated). Used when the
// quiz reply repeats an earlier question. Short prompt: ~300-600 tokens.
struct NewQuestion { String question, oled; };
bool llmNewQuestions(const String& topic, const String& avoid, int k,
                     std::vector<NewQuestion>& out, String& err);

// Download the spoken reply as WAV into buf (PSRAM). len = bytes actually received.
bool ttsFetch(const String& text, uint8_t* buf, size_t cap, size_t& len, String& err);

// Walk RIFF chunks (TTS data starts at byte 78, not 44, and its size fields are
// streaming placeholders, so use the bytes received).
bool parseWav(const uint8_t* buf, size_t len, WavInfo& w);

// Upload 16-bit mono PCM to Whisper (we write a proper 44-byte header).
bool sttPcm(const uint8_t* pcm, size_t bytes, uint32_t rate, const String& hint,
            String& text, String& err);
