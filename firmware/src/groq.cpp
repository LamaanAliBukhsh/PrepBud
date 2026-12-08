#include "groq.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <WiFi.h>
#include "esp_heap_caps.h"
#include "prompt.h"
#include "secrets.h"

static const char* API_HOST  = "https://api.groq.com";
static const char* LLM_MODEL = "openai/gpt-oss-120b";   // 20b lost track of sessions
static const char* TTS_MODEL = "canopylabs/orpheus-v1-english";
static const char* STT_MODEL = "whisper-large-v3-turbo";
const char* TTS_VOICE = "austin";
static const size_t TTS_MAX_CHARS = 200;                // Orpheus hard limit

// ------------------------------------------------------------------ Wi-Fi
bool secretsFilledIn() {
  return strcmp(WIFI_SSID, "phone-hotspot-name") != 0 && strncmp(GROQ_API_KEY, "gsk_...", 7) != 0;
}

bool wifiUp() { return WiFi.status() == WL_CONNECTED; }

bool wifiConnect(uint32_t timeoutMs) {
  if (wifiUp()) return true;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);              // lower latency for HTTPS
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  const uint32_t t0 = millis();
  while (!wifiUp() && millis() - t0 < timeoutMs) delay(100);
  if (wifiUp()) {
    Serial.printf("[WIFI] connected to %s, IP %s, RSSI %d dBm\n", WIFI_SSID,
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
  }
  Serial.printf("[WIFI] could not join \"%s\" (status %d)\n", WIFI_SSID, WiFi.status());
  return false;
}

// ------------------------------------------------------------------ HTTP helpers
// Stream that writes into a fixed buffer (PSRAM); used for the TTS download.
class BufferStream : public Stream {
 public:
  BufferStream(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap) {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* data, size_t n) override {
    const size_t room = cap_ - len_;
    if (n > room) { overflow_ = true; n = room; }
    memcpy(buf_ + len_, data, n);
    len_ += n;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
  size_t length() const { return len_; }
  bool overflowed() const { return overflow_; }

 private:
  uint8_t* buf_;
  size_t cap_, len_ = 0;
  bool overflow_ = false;
};

static void setupHttp(HTTPClient& http, NetworkClientSecure& client, const char* path,
                      const char* contentType) {
  client.setInsecure();              // no certificate pinning (fine for this project)
  http.setConnectTimeout(10000);
  http.setTimeout(30000);
  http.begin(client, String(API_HOST) + path);
  http.addHeader("Authorization", String("Bearer ") + GROQ_API_KEY);
  http.addHeader("Content-Type", contentType);
}

static String httpErr(int code, const String& body) {
  if (code < 0) return "net: " + HTTPClient::errorToString(code);
  return "HTTP " + String(code) + ": " + body.substring(0, 300);
}

// ------------------------------------------------------------------ LLM
static String buildLlmBody(const std::vector<ChatMsg>& history, bool withEffort) {
  JsonDocument doc;
  doc["model"] = LLM_MODEL;
  JsonArray msgs = doc["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = SYSTEM_PROMPT;
  for (const ChatMsg& m : history) {
    JsonObject o = msgs.add<JsonObject>();
    o["role"] = m.role;
    o["content"] = m.content;
  }
  doc["temperature"] = 0.6;
  if (withEffort) doc["reasoning_effort"] = "low";
  JsonObject rf = doc["response_format"].to<JsonObject>();
  rf["type"] = "json_schema";
  JsonObject js = rf["json_schema"].to<JsonObject>();
  js["name"] = "quiz_turn";
  js["strict"] = true;
  js["schema"] = serialized(REPLY_SCHEMA);
  String body;
  serializeJson(doc, body);
  return body;
}

static bool parseReplyString(const char* json, Reply& out) {
  if (!json) return false;
  JsonDocument inner;
  if (deserializeJson(inner, json)) return false;
  out = normalizeReply(inner.as<JsonVariantConst>());
  return true;
}

// "Please try again in 225.99ms" / "in 4.5s" -> ms to wait, or -1 if missing or > 20 s.
static long retryAfterMs(const String& resp) {
  const int at = resp.indexOf("try again in ");
  if (at < 0) return -1;
  const char* p = resp.c_str() + at + 13;
  char* end = nullptr;
  const float v = strtof(p, &end);
  if (end == p) return -1;
  long ms;
  if (end[0] == 'm' && end[1] == 's') ms = long(v);
  else if (end[0] == 's') ms = long(v * 1000);
  else return -1;                          // minutes: too long to wait
  return ms <= 20000 ? ms + 300 : -1;
}

bool llmTurn(const std::vector<ChatMsg>& history, Reply& out, String& err) {
  bool withEffort = true;
  int rateWaits = 0;
  for (int attempt = 0; attempt < 3; attempt++) {
    const String body = buildLlmBody(history, withEffort);
    NetworkClientSecure client;
    HTTPClient http;
    setupHttp(http, client, "/openai/v1/chat/completions", "application/json");
    const int code = http.POST(body);
    const String resp = code > 0 ? http.getString() : String();
    http.end();

    if (code == 400 && withEffort && resp.indexOf("reasoning_effort") >= 0) {
      withEffort = false;            // model rejected the option: resend without it
      attempt--;
      continue;
    }
    if (code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, resp) &&
          parseReplyString(doc["choices"][0]["message"]["content"], out)) return true;
      err = "bad JSON from LLM";
      continue;
    }
    if (code == 400 && resp.indexOf("json_validate_failed") >= 0) {
      // Groq rejected slightly-off JSON: salvage it instead of paying for another call.
      JsonDocument doc;
      if (!deserializeJson(doc, resp) &&
          parseReplyString(doc["error"]["failed_generation"], out)) {
        Serial.println("[LLM] schema mismatch: repaired the reply locally");
        return true;
      }
      Serial.printf("[LLM] unusable JSON, retrying (%d/3)\n", attempt + 1);
      err = "unusable JSON";
      continue;
    }
    if (code == 429 && rateWaits < 3) {
      // Free tier: 8000 tokens/min, ~3000 per request. Groq says how long to wait.
      const long wait = retryAfterMs(resp);
      if (wait >= 0) {
        Serial.printf("[LLM] rate limit (tokens/min), waiting %ld ms\n", wait);
        delay(wait);
        rateWaits++;
        attempt--;
        continue;
      }
    }
    err = code == 429 ? "RATE LIMIT (429): wait a minute" : httpErr(code, resp);
    if (code == 429 || code == 401) return false;   // retrying won't help
    Serial.printf("[LLM] %s, retrying (%d/3)\n", err.c_str(), attempt + 1);
  }
  return false;
}

static const char NEWQ_SCHEMA[] = R"JSON({
  "type": "object",
  "properties": {
    "questions": {"type": "array", "items": {
      "type": "object",
      "properties": {"question": {"type": "string"}, "oled": {"type": "string"}},
      "required": ["question", "oled"], "additionalProperties": false}}
  },
  "required": ["questions"],
  "additionalProperties": false
})JSON";

bool llmNewQuestions(const String& topic, const String& avoid, int k,
                     std::vector<NewQuestion>& out, String& err) {
  JsonDocument doc;
  doc["model"] = LLM_MODEL;
  JsonArray msgs = doc["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] =
      "You write oral exam questions for a student. Each question: specific, answerable in one "
      "or two spoken sentences, max 90 characters, plain ASCII, ends with a question mark. "
      "Mix types: what is, why, how, compare, what happens if. Every question must be clearly "
      "different from each listed one, not a rewording, and different from each other. "
      "oled: a keyword label for a tiny screen, max 16 characters.";
  JsonObject usr = msgs.add<JsonObject>();
  usr["role"] = "user";
  usr["content"] = "Topic: " + topic + "\nAlready asked: " + avoid + "\nWrite " + String(k) +
                   " new questions.";
  doc["temperature"] = 0.9;
  doc["reasoning_effort"] = "low";
  JsonObject rf = doc["response_format"].to<JsonObject>();
  rf["type"] = "json_schema";
  JsonObject js = rf["json_schema"].to<JsonObject>();
  js["name"] = "new_questions";
  js["strict"] = true;
  js["schema"] = serialized(NEWQ_SCHEMA);
  String body;
  serializeJson(doc, body);

  for (int attempt = 0; attempt < 3; attempt++) {
    NetworkClientSecure client;
    HTTPClient http;
    setupHttp(http, client, "/openai/v1/chat/completions", "application/json");
    const int code = http.POST(body);
    const String resp = code > 0 ? http.getString() : String();
    http.end();
    if (code == 429) {
      const long wait = retryAfterMs(resp);
      if (wait < 0) { err = "RATE LIMIT (429)"; return false; }
      delay(wait);
      continue;
    }
    if (code != 200) { err = httpErr(code, resp); continue; }
    JsonDocument top, inner;
    if (deserializeJson(top, resp) ||
        deserializeJson(inner, (const char*)(top["choices"][0]["message"]["content"] | "{}"))) {
      err = "bad JSON (new questions)";
      continue;
    }
    out.clear();
    for (JsonObjectConst q : inner["questions"].as<JsonArrayConst>())
      out.push_back({asciiOnly(q["question"] | ""), asciiOnly(q["oled"] | "")});
    return !out.empty();
  }
  return false;
}

// ------------------------------------------------------------------ TTS
bool ttsFetch(const String& text, uint8_t* buf, size_t cap, size_t& len, String& err) {
  JsonDocument doc;
  doc["model"] = TTS_MODEL;
  doc["voice"] = TTS_VOICE;
  doc["input"] = clipWords(text, TTS_MAX_CHARS);
  doc["response_format"] = "wav";
  String body;
  serializeJson(doc, body);

  int rateWaits = 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    NetworkClientSecure client;
    HTTPClient http;
    setupHttp(http, client, "/openai/v1/audio/speech", "application/json");
    const int code = http.POST(body);
    if (code == 200) {
      BufferStream out(buf, cap);
      const int n = http.writeToStream(&out);   // handles chunked transfer too
      http.end();
      len = out.length();
      if (out.overflowed()) { err = "TTS reply bigger than buffer"; return false; }
      if (n < 0 || len < 64) { err = "TTS download failed (" + String(n) + ")"; continue; }
      return true;
    }
    const String resp = code > 0 ? http.getString() : String();
    http.end();
    if (code == 429) {
      // Orpheus has its own per-minute / per-day limits. Wait if Groq says how long.
      const long wait = retryAfterMs(resp);
      Serial.printf("[TTS] rate limit: %s\n", resp.substring(0, 200).c_str());
      if (wait >= 0 && rateWaits < 3) {
        Serial.printf("[TTS] waiting %ld ms\n", wait);
        delay(wait);
        rateWaits++;
        attempt--;
        continue;
      }
      err = "TTS LIMIT (429)";
      return false;
    }
    err = httpErr(code, resp);
    if (code == 401 || code == 400) return false;
  }
  return false;
}

static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }

bool parseWav(const uint8_t* b, size_t len, WavInfo& w) {
  if (len < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return false;
  size_t pos = 12;
  bool haveFmt = false;
  while (pos + 8 <= len) {
    const uint32_t size = le32(b + pos + 4);
    if (!memcmp(b + pos, "fmt ", 4) && pos + 24 <= len) {
      w.channels = le16(b + pos + 10);
      w.rate = le32(b + pos + 12);
      w.bits = le16(b + pos + 22);
      haveFmt = true;
    } else if (!memcmp(b + pos, "data", 4)) {
      w.dataOffset = pos + 8;
      w.dataBytes = len - w.dataOffset;      // ignore the placeholder size field
      if (size != 0 && size != 0xFFFFFFFF && size < w.dataBytes) w.dataBytes = size;
      return haveFmt;
    }
    if (size == 0xFFFFFFFF) return false;
    pos += 8 + size + (size & 1);
  }
  return false;
}

// ------------------------------------------------------------------ STT
static void wavHeader44(uint8_t* h, uint32_t pcmBytes, uint32_t rate) {
  auto put32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; i++) h[at + i] = v >> (8 * i); };
  auto put16 = [&](int at, uint16_t v) { h[at] = v; h[at + 1] = v >> 8; };
  memcpy(h, "RIFF", 4);      put32(4, 36 + pcmBytes);
  memcpy(h + 8, "WAVEfmt ", 8);
  put32(16, 16);             put16(20, 1);            put16(22, 1);   // PCM, mono
  put32(24, rate);           put32(28, rate * 2);     put16(32, 2);   put16(34, 16);
  memcpy(h + 36, "data", 4); put32(40, pcmBytes);
}

bool sttPcm(const uint8_t* pcm, size_t bytes, uint32_t rate, const String& hint,
            String& text, String& err) {
  static const char* B = "----prepbud";
  String head;
  auto field = [&](const char* name, const String& value) {
    head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"" + name +
            "\"\r\n\r\n" + value + "\r\n";
  };
  field("model", STT_MODEL);
  field("language", "en");
  field("response_format", "json");
  if (hint.length()) field("prompt", hint);
  head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"file\"; "
          "filename=\"audio.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  const String tail = String("\r\n--") + B + "--\r\n";

  // Whole multipart body in PSRAM (simple, and PSRAM is plentiful).
  const size_t total = head.length() + 44 + bytes + tail.length();
  uint8_t* body = (uint8_t*)heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
  if (!body) { err = "no PSRAM for STT body"; return false; }
  size_t at = 0;
  memcpy(body, head.c_str(), head.length());  at += head.length();
  wavHeader44(body + at, bytes, rate);        at += 44;
  memcpy(body + at, pcm, bytes);              at += bytes;
  memcpy(body + at, tail.c_str(), tail.length());

  bool ok = false;
  for (int attempt = 0; attempt < 2 && !ok; attempt++) {
    NetworkClientSecure client;
    HTTPClient http;
    setupHttp(http, client, "/openai/v1/audio/transcriptions",
              (String("multipart/form-data; boundary=") + B).c_str());
    const int code = http.POST(body, total);
    const String resp = code > 0 ? http.getString() : String();
    http.end();
    if (code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, resp)) {
        text = doc["text"] | "";
        text.trim();
        ok = true;
      } else {
        err = "bad JSON from STT";
      }
    } else {
      err = httpErr(code, resp);
      if (code == 429 || code == 401 || code == 400) break;
    }
  }
  heap_caps_free(body);
  return ok;
}
