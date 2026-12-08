// PrepBud firmware - full voice loop
//
//   tap -> LISTENING (mic records until the next tap, 60 s cap) -> tap -> THINKING:
//   Whisper STT -> Groq LLM (device-owned session, CLAUDE.md 7.1-7.5) -> Orpheus TTS WAV
//   into PSRAM -> SPEAKING (played through the amp) -> YOUR TURN ... -> DONE.
// Typing a line in the serial monitor still works instead of speaking (handy for tests).
// "/stt" sends the last reply audio to Whisper; "/vol N" sets the speaker volume.
//
// Wiring today:
//   OLED  VCC -> 3V3   GND -> GND   SDA -> GPIO 8   SCL -> GPIO 9
//   Button: GPIO 7 -> button -> GND (or a jumper you touch to GND)
//
// Gestures:
//   Tap        : IDLE -> LISTENING (type now) | SPEAKING -> interrupt | ERROR -> retry
//   Double-tap : repeat the last reply
//   Hold       : new session (cancel whatever is happening)
// Serial commands: /stt  /wifi  /new  /help

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Fonts/FreeSansBold9pt7b.h>   // state word: ~13 px tall, a bit smaller than size 2
#include <atomic>
#include <WiFi.h>
#include "esp_heap_caps.h"
#include "audio.h"
#include "groq.h"
#include "quiz.h"
#include "memory.h"

// ------------------------------------------------------------------ pins
constexpr int PIN_SDA = 8;
constexpr int PIN_SCL = 9;
constexpr int PIN_BTN = 7;

// ------------------------------------------------------------------ display
constexpr int SCREEN_W = 128;
constexpr int SCREEN_H = 64;
constexpr uint8_t OLED_ADDR = 0x3C;
constexpr int YELLOW_STRIP_H = 16;   // top 16 rows are yellow on this module
// I2C at 100 kHz both during and after transfers: 400 kHz over 20 cm jumper wires
// corrupted bytes and scrambled the screen.
Adafruit_SSD1306 oled(SCREEN_W, SCREEN_H, &Wire, -1, 100000, 100000);
bool oledOk = false;

// ------------------------------------------------------------------ timing (ms)
constexpr uint32_t DEBOUNCE_MS   = 25;
constexpr uint32_t HOLD_MS       = 700;
constexpr uint32_t DOUBLE_GAP_MS = 300;
bool audioOk = false;                      // mic + amp started
// Voice: tap to send, 60 s safety cap. Without audio (text mode): 60 s to type.
uint32_t listenMaxMs() { return audioOk ? REC_MAX_MS : 60000; }
constexpr uint32_t WARN_MS = 10000;        // countdown bar only in the last 10 s

// ------------------------------------------------------------------ audio buffer
constexpr size_t TTS_CAP = 1024 * 1024;    // longest reply (~12 s) is ~600 KB
uint8_t* ttsBuf = nullptr;                 // PSRAM, allocated once at boot

// ================================================================== gestures
enum class Gesture { None, Tap, DoubleTap, Hold };

const char* gestureName(Gesture g) {
  switch (g) {
    case Gesture::Tap:       return "Tap";
    case Gesture::DoubleTap: return "DoubleTap";
    case Gesture::Hold:      return "Hold";
    default:                 return "None";
  }
}

// Non-blocking: call update() every loop. Returns a gesture once, when it is decided.
class GestureButton {
 public:
  explicit GestureButton(int pin) : pin_(pin) {}
  void begin() { pinMode(pin_, INPUT_PULLUP); }

  Gesture update() {
    const uint32_t now = millis();
    const bool raw = digitalRead(pin_) == LOW;          // pressed = pulled to GND

    if (raw != lastRaw_) { lastRaw_ = raw; lastEdge_ = now; }
    if (raw != down_ && now - lastEdge_ >= DEBOUNCE_MS) {   // stable change
      down_ = raw;
      if (down_) {
        pressedAt_ = now;
        holdFired_ = false;
      } else if (!holdFired_) {
        taps_++;
        releasedAt_ = now;
      }
    }

    if (down_ && !holdFired_ && now - pressedAt_ >= HOLD_MS) {
      holdFired_ = true;
      taps_ = 0;
      return Gesture::Hold;                 // fires while still held: feels responsive
    }
    if (!down_ && taps_ >= 2) {
      taps_ = 0;
      return Gesture::DoubleTap;
    }
    if (!down_ && taps_ == 1 && now - releasedAt_ >= DOUBLE_GAP_MS) {
      taps_ = 0;
      return Gesture::Tap;                  // waited long enough: not a double
    }
    return Gesture::None;
  }

 private:
  int pin_;
  bool lastRaw_ = false, down_ = false, holdFired_ = false;
  uint32_t lastEdge_ = 0, pressedAt_ = 0, releasedAt_ = 0;
  uint8_t taps_ = 0;
};

GestureButton button(PIN_BTN);

// ================================================================== state
enum class State { Idle, Listening, Thinking, Speaking, Done, Error };

const char* stateName(State s) {
  switch (s) {
    case State::Idle:      return "Idle";
    case State::Listening: return "Listening";
    case State::Thinking:  return "Thinking";
    case State::Speaking:  return "Speaking";
    case State::Done:      return "Done";
    case State::Error:     return "Error";
  }
  return "?";
}

State state = State::Idle;
uint32_t stateSince = 0;
bool needsRedraw = true;

// Quiz session + conversation. Shared with the worker task: always under `lock`.
SemaphoreHandle_t lock;
QuizSession quiz;
std::vector<ChatMsg> history;
std::atomic<uint32_t> sessionGen{0};       // bumped on new session: stale jobs are dropped

// What the screen shows (main loop only).
struct Ui {
  char topic[11] = "";
  int question = 0, score = 0, asked = 0;   // asked: questions on this topic so far
  bool done = false;
  char line1[22] = "";       // question keyword from the LLM ("Q2: slow start")
  char line2[22] = "";       // verdict: PASS / MISSED: concept
  char review[64] = "";
  char errTitle[12] = "";
  char errLine[22] = "";
} ui;

// Last reply audio, for "speaking" and double-tap repeat.
size_t ttsLen = 0;
WavInfo wav;
uint32_t speakMs = 0;
bool hasReply = false;
String lastSaid;             // for retry after an error (typed input)
bool lastWasAudio = false;   // ... or the last recording, still in the record buffer
size_t lastSamples = 0;

void copyLine(char* dst, size_t cap, const String& src) {
  strncpy(dst, src.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

// ================================================================== worker (core 0)
enum class ErrKind { None, Wifi, Api };

struct JobResult {
  uint32_t gen = 0;
  bool ok = false, cancelled = false, graded = false;
  ErrKind errKind = ErrKind::None;
  String err;
  Reply reply;
  int question = 0, score = 0, asked = 0;
  bool done = false;
  String review;
  size_t ttsLen = 0;
  WavInfo wav;
  String ttsErr;
  String spoken;               // the text that was (or should have been) spoken
  bool speakOnly = false;      // result of a TTS-only retry
};

TaskHandle_t workerTask = nullptr;
String jobSaid;              // typed text, or empty when jobAudio
bool jobAudio = false;       // transcribe the record buffer first
size_t jobSamples = 0;
String jobHint;              // topic, helps Whisper spell jargon
uint32_t jobGen = 0;
bool jobSpeakOnly = false;   // only fetch TTS for jobSaid (the session is already updated)
String retrySpeak;           // reply whose TTS failed: an Error tap fetches it again
JobResult jobResult;
std::atomic<bool> jobDone{false};

// Device-side repeat check. If the question the model just asked repeats (or rewords) one
// asked earlier on this topic, keep its feedback but swap in a fresh question: ask for 2
// new ones, then 3, then 4, until one is not a repeat.
void replaceRepeat(const String& topic, int qnum, Reply& rep) {
  int start = 0;
  const String q = questionIn(rep.spoken, &start);
  const String dupOf = memoryRepeatOf(topic, q);
  if (!dupOf.length()) return;
  Serial.printf("[DUP] \"%s\" repeats \"%s\"\n", q.c_str(), dupOf.c_str());
  String avoid = memoryAskedList(topic) + " | " + q;
  for (int k = 2; k <= 4; k++) {
    std::vector<NewQuestion> fresh;
    String err;
    if (!llmNewQuestions(topic, avoid, k, fresh, err)) {
      Serial.printf("[DUP] could not get new questions (%s), keeping it\n", err.c_str());
      return;
    }
    for (const NewQuestion& n : fresh) {
      if (!n.question.endsWith("?") || memoryRepeatOf(topic, n.question).length()) {
        avoid += " | " + n.question;
        continue;
      }
      rep.spoken = rep.spoken.substring(0, start) + n.question;   // feedback + new question
      rep.oled = "Q" + String(qnum) + ": " + n.oled;
      Serial.printf("[DUP] replaced with \"%s\"\n", n.question.c_str());
      return;
    }
    Serial.printf("[DUP] all %d were repeats too\n", k);
  }
}

// Download the spoken reply's WAV into PSRAM (sets r.ttsLen + r.wav, or r.ttsErr).
void speakInto(const String& spoken, JobResult& r) {
  const uint32_t t0 = millis();
  r.spoken = spoken;
  Serial.printf("[SAY] %s\n", spoken.c_str());
  size_t len = 0;
  String err;
  if (ttsFetch(spoken, ttsBuf, TTS_CAP, len, err) && parseWav(ttsBuf, len, r.wav)) {
    r.ttsLen = len;
    Serial.printf("[TTS] %lu ms  %u KB  %lu Hz %u-bit %uch, PCM at byte %u, %.1f s of audio\n",
                  (unsigned long)(millis() - t0), (unsigned)(len / 1024),
                  (unsigned long)r.wav.rate, r.wav.bits, r.wav.channels,
                  (unsigned)r.wav.dataOffset,
                  r.wav.dataBytes / float(r.wav.rate * r.wav.channels * r.wav.bits / 8));
  } else {
    r.ttsErr = err.length() ? err : "could not parse WAV";
    Serial.printf("[TTS] FAILED: %s\n", r.ttsErr.c_str());
  }
}

void runPipeline(const String& typed, JobResult& r) {
  const uint32_t t0 = millis();
  if (!wifiUp() && !wifiConnect(8000)) {
    r.errKind = ErrKind::Wifi;
    r.err = "hotspot not found";
    return;
  }

  String said = typed;
  if (jobAudio) {                         // speech -> text (Whisper)
    String text, err;
    if (!sttPcm((const uint8_t*)recordBuffer(), jobSamples * 2, MIC_RATE, jobHint, text, err)) {
      r.errKind = ErrKind::Api;
      r.err = "STT " + err;
      return;
    }
    Serial.printf("[HEARD] %lu ms  \"%s\"\n", (unsigned long)(millis() - t0), text.c_str());
    said = text.length() ? text : String("(silence)");
  }

  // Snapshot the session, build this turn's message.
  xSemaphoreTake(lock, portMAX_DELAY);
  std::vector<ChatMsg> h = history;
  const QuizSession s = quiz;
  xSemaphoreGive(lock);
  // Memory note goes only into what is SENT; history keeps the short version.
  const String note = s.question == 0 ? memoryStartNote() : memoryTurnNote(s.topic);
  const String cur = s.question > 0 ? memoryPending(s.topic) : String();
  const ChatMsg plain = {"user", turnMessage(s, said, "", cur)};
  h.push_back({"user", turnMessage(s, said, note, cur)});

  Reply rep;
  String err;
  if (!llmTurn(h, rep, err)) {
    r.errKind = ErrKind::Api;
    r.err = err;
    return;
  }
  // A new question is expected after the start, an answer (not the last) or "change".
  bool reviewNow = false;
  const bool asksNew = s.question == 0 || rep.intent == "change" ||
                       (rep.intent == "answer" && s.question < QUESTIONS);
  if (asksNew) {
    const int qnum = s.question == 0 ? 1 : rep.intent == "change" ? s.question : s.question + 1;
    const String topic = s.topic.length() ? s.topic : rep.topic;
    const String due = (s.question > 0 && !s.reviewed) ? memoryDueMiss(topic) : String();
    int start = 0;
    if (due.length() && questionIn(rep.spoken, &start).length()) {
      rep.spoken = rep.spoken.substring(0, start) + "Here is one you missed before. " + due;
      rep.oled = "Q" + String(qnum) + ": review";
      reviewNow = true;
      Serial.printf("[REVIEW] bringing back \"%s\"\n", due.c_str());
    } else {
      replaceRepeat(topic, qnum, rep);
    }
  }
  const uint32_t tLlm = millis();
  Serial.printf("[LLM] %lu ms  intent=%s verdict=%s concept=\"%s\" oled=\"%s\"\n",
                (unsigned long)(tLlm - t0), rep.intent.c_str(), rep.verdict.c_str(),
                rep.gradedConcept.c_str(), rep.oled.c_str());

  // Commit to the shared session, unless the user started a new one meanwhile.
  xSemaphoreTake(lock, portMAX_DELAY);
  if (sessionGen != r.gen) {
    xSemaphoreGive(lock);
    r.cancelled = true;
    return;
  }
  h.back() = plain;                               // drop the memory note from history
  h.push_back({"assistant", replyToJson(rep)});   // store the NORMALIZED reply
  history = h;
  r.graded = applyReply(quiz, rep);
  if (reviewNow) quiz.reviewed = true;
  r.question = quiz.question;
  r.score = quiz.score;
  r.done = quiz.done;
  r.review = reviewList(quiz);
  const String memTopic = quiz.topic;
  size_t convBytes = 0;
  for (const ChatMsg& m : history) convBytes += m.content.length();
  xSemaphoreGive(lock);
  r.reply = rep;
  r.ok = true;
  if (r.graded) memoryGraded(memTopic, asciiOnly(rep.gradedConcept), rep.verdict == "pass");
  if (!r.done) memoryAsked(memTopic, asciiOnly(rep.spoken), asciiOnly(rep.oled));   // the question asked now

  // Session over: say how many questions this topic has had; at the limit, start it fresh.
  String spoken = clipWords(asciiOnly(rep.spoken), 200);
  if (r.done && memTopic.length()) {
    r.asked = memoryCount(memTopic);
    String tail = "That makes " + String(r.asked) + (r.asked == 1 ? " question on " : " questions on ") +
                  memTopic + ".";
    if (r.asked >= TOPIC_LIMIT) {
      tail = "That is " + String(r.asked) + " questions on " + memTopic +
             ", the limit. Next time this topic starts fresh.";
      memoryForgetTopic(memTopic);
    }
    spoken = clipWords(asciiOnly(rep.spoken), 199 - tail.length()) + " " + tail;
  }

  (void)tLlm;
  speakInto(spoken, r);
  Serial.printf("[TURN] %lu ms total | conversation %u bytes | Q%d/%d score %d\n",
                (unsigned long)(millis() - t0), (unsigned)convBytes, r.question, QUESTIONS,
                r.score);
}

void workerLoop(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    JobResult r;
    r.gen = jobGen;
    if (jobSpeakOnly) {
      r.speakOnly = true;
      r.ok = true;
      if (!wifiUp() && !wifiConnect(8000)) r.ttsErr = "no Wi-Fi";
      else speakInto(jobSaid, r);
    } else {
      runPipeline(jobSaid, r);
    }
    jobResult = r;
    jobDone = true;
  }
}

// ================================================================== transitions
void enter(State next, const char* why) {
  Serial.printf("[FSM] %-9s --%s--> %s\n", stateName(state), why, stateName(next));
  state = next;
  stateSince = millis();
  needsRedraw = true;

  // Audio hooks: only SPEAKING plays, only LISTENING records.
  if (recording() && next != State::Listening) recordStop();   // discard
  playStop();
  if (next == State::Listening && audioOk) recordStart();
  if (next == State::Speaking && audioOk && ttsLen && wav.bits == 16 && wav.channels == 1)
    playStart((const int16_t*)(ttsBuf + wav.dataOffset), wav.dataBytes / 2, wav.rate);
}

void newSession() {
  xSemaphoreTake(lock, portMAX_DELAY);
  quiz = QuizSession();
  history.clear();
  sessionGen++;
  xSemaphoreGive(lock);
  ui = Ui();
  hasReply = false;
  lastSaid = "";
  lastWasAudio = false;
  retrySpeak = "";
}

void startJob(const char* why) {
  // Whisper spelling hint: the topic, or the opening phrase ("Quiz me on" was heard as
  // "Excuse me on").
  jobHint = ui.topic[0] ? String(ui.topic) : String("Quiz me on");
  jobGen = sessionGen;
  jobSpeakOnly = false;
  jobDone = false;
  enter(State::Thinking, why);
  xTaskNotifyGive(workerTask);
}

// Error tap after a failed TTS: fetch only the audio again (the answer is already graded).
void retrySpeech() {
  jobSaid = retrySpeak;
  jobAudio = false;
  jobGen = sessionGen;
  jobSpeakOnly = true;
  jobDone = false;
  enter(State::Thinking, "RetryTTS");
  xTaskNotifyGive(workerTask);
}

void submit(const String& said) {              // typed input
  if (state == State::Thinking) { Serial.println("[IN] busy, wait for the reply"); return; }
  if (state == State::Done) newSession();
  lastSaid = said;
  lastWasAudio = false;
  jobSaid = said;
  jobAudio = false;
  Serial.printf("[YOU] %s\n", said.c_str());
  startJob("Sent");
}

void submitAudio(size_t samples) {             // the recording in the record buffer
  lastWasAudio = true;
  lastSamples = samples;
  jobSaid = "";
  jobAudio = true;
  jobSamples = samples;
  startJob("Sent");
}

// Tap or timeout while LISTENING: send what was recorded.
void finishListening(const char* why) {
  if (!audioOk) { enter(State::Idle, "Cancel"); return; }   // text mode: nothing recorded
  const size_t n = recordStop();
  if (recordedMs() < 400) {                   // a stray tap, not speech
    Serial.println("[REC] too short, ignored");
    enter(State::Idle, "TooShort");
    return;
  }
  (void)why;
  submitAudio(n);
}

void showError(ErrKind kind, const String& err) {
  copyLine(ui.errTitle, sizeof(ui.errTitle), kind == ErrKind::Wifi ? "NO WIFI" : "API ERROR");
  copyLine(ui.errLine, sizeof(ui.errLine), err);
  Serial.printf("[ERR] %s: %s\n", ui.errTitle, err.c_str());
  enter(State::Error, "Fail");
}

void handleResult() {
  jobDone = false;
  JobResult r = jobResult;
  if (r.gen != sessionGen || r.cancelled) return;     // a new session started meanwhile
  if (!r.ok) { showError(r.errKind, r.err); return; }

  if (r.speakOnly) {                                  // TTS retry: nothing else changes
    if (r.ttsErr.length() && audioOk) { showError(ErrKind::Api, r.ttsErr); return; }
    retrySpeak = "";
    ttsLen = r.ttsLen;
    wav = r.wav;
    hasReply = ttsLen > 0;
    speakMs = 2500;
    if (ttsLen && wav.rate && wav.bits)
      speakMs = uint32_t(uint64_t(wav.dataBytes) * 1000 / (wav.rate * wav.channels * (wav.bits / 8)));
    enter(State::Speaking, "Reply");
    return;
  }

  const Reply& rep = r.reply;
  const String topic = clipWords(asciiOnly(rep.topic), 10);
  if (topic.length()) copyLine(ui.topic, sizeof(ui.topic), topic.substring(0, 10));
  String label = asciiOnly(rep.oled);
  label.replace('_', ' ');                       // "cname_purpose" -> "cname purpose"
  copyLine(ui.line1, sizeof(ui.line1), label.substring(0, 21));
  if (r.graded) {
    const String v = rep.verdict == "pass" ? String("PASS")
                                           : "MISSED: " + asciiOnly(rep.gradedConcept);
    copyLine(ui.line2, sizeof(ui.line2), v.substring(0, 21));
  } else {
    ui.line2[0] = '\0';
  }
  ui.question = r.question;
  ui.score = r.score;
  ui.done = r.done;
  if (r.done) ui.asked = r.asked;
  copyLine(ui.review, sizeof(ui.review), r.review);

  ttsLen = r.ttsLen;
  wav = r.wav;
  // The answer is graded and the screen updated, but there is no audio: say so instead
  // of a silent SPEAKING. A tap on the Error screen fetches only the audio again.
  if (r.ttsErr.length() && audioOk) {
    retrySpeak = r.spoken;
    hasReply = false;
    showError(ErrKind::Api, r.ttsErr);
    return;
  }
  retrySpeak = "";
  hasReply = true;
  speakMs = 2500;                        // no audio? show SPEAKING briefly anyway
  if (ttsLen && wav.rate && wav.bits) {
    speakMs = uint32_t(uint64_t(wav.dataBytes) * 1000 / (wav.rate * wav.channels * (wav.bits / 8)));
  }
  enter(State::Speaking, "Reply");
}

void handleGesture(Gesture g) {
  if (g == Gesture::None) return;
  Serial.printf("[BTN] %s\n", gestureName(g));

  if (g == Gesture::Hold) {                 // hold always means "start over"
    newSession();
    enter(State::Idle, "Hold");
    return;
  }

  switch (state) {
    case State::Idle:
      if (g == Gesture::Tap) enter(State::Listening, "Tap");
      else if (g == Gesture::DoubleTap && hasReply) enter(State::Speaking, "Repeat");
      break;
    case State::Listening:
      if (g == Gesture::Tap) finishListening("Tap");
      break;
    case State::Thinking:
      break;                                // ignore taps while waiting on the cloud
    case State::Speaking:
      if (g == Gesture::Tap) enter(State::Listening, "Interrupt");
      else if (g == Gesture::DoubleTap) enter(State::Speaking, "Repeat");
      break;
    case State::Done:
      if (g == Gesture::Tap) { newSession(); enter(State::Idle, "Tap"); }
      break;
    case State::Error:
      if (g == Gesture::Tap) {
        if (retrySpeak.length()) retrySpeech();       // only the audio failed
        else if (lastWasAudio) submitAudio(lastSamples);   // the recording is still in the buffer
        else if (lastSaid.length()) submit(lastSaid);
        else enter(State::Idle, "Tap");
      }
      break;
  }
}

void tickState() {
  const uint32_t t = millis() - stateSince;
  switch (state) {
    case State::Listening:
      if (t >= listenMaxMs()) finishListening("Timeout");
      break;
    case State::Thinking:
      if (jobDone) handleResult();
      break;
    case State::Speaking: {
      // real audio: done when playback ends; otherwise (no amp) after the audio length
      const bool over = (audioOk && ttsLen) ? !playing() : t >= speakMs;
      if (over) enter(ui.done ? State::Done : State::Idle, "Finished");
      break;
    }
    default:
      break;
  }
}

// ================================================================== serial input
void transcribeLastReply() {
  if (!ttsLen || wav.bits != 16 || wav.channels != 1) {
    Serial.println("[STT] nothing to transcribe yet: get a reply first");
    return;
  }
  Serial.printf("[STT] sending %.1f s of audio to Whisper...\n",
                wav.dataBytes / float(wav.rate * 2));
  const uint32_t t0 = millis();
  String text, err;
  if (sttPcm(ttsBuf + wav.dataOffset, wav.dataBytes, wav.rate, ui.topic, text, err))
    Serial.printf("[STT] %lu ms  \"%s\"\n", (unsigned long)(millis() - t0), text.c_str());
  else
    Serial.printf("[STT] FAILED: %s\n", err.c_str());
}

void printHelp() {
  Serial.println("Type what you would say and press Enter, e.g. \"quiz me on DNS\".");
  Serial.println("Or tap the button, speak, tap again to send.");
  Serial.println("Commands: /stt (Whisper test on the last reply)  /vol 0-100  /questions 1-10  /memory  /forget  /wifi  /scan  /new  /help");
}

void handleLine(String line) {
  line.trim();
  if (!line.length()) return;
  if (line[0] != '/') { submit(line); return; }
  if (state == State::Thinking) { Serial.println("[IN] busy, wait for the reply"); return; }
  if (line == "/stt") transcribeLastReply();
  else if (line == "/wifi") {
    if (!wifiConnect(10000)) Serial.println("[WIFI] still not connected");
  } else if (line == "/scan") {
    WiFi.disconnect();               // a pending connect attempt makes the scan fail (-2)
    delay(200);
    const int n = WiFi.scanNetworks();
    Serial.printf("[SCAN] %d networks (the ESP32 only sees 2.4 GHz):\n", n);
    for (int i = 0; i < n; i++)
      Serial.printf("  \"%s\"  ch %d  %d dBm  auth %d\n", WiFi.SSID(i).c_str(),
                    WiFi.channel(i), WiFi.RSSI(i), (int)WiFi.encryptionType(i));
    WiFi.scanDelete();
  } else if (line.startsWith("/questions")) {
    if (line.length() > 11) {
      QUESTIONS = constrain(line.substring(11).toInt(), 1, 10);
      newSession();                     // the count only changes between sessions
      enter(State::Idle, "New");
    }
    Serial.printf("[QUIZ] %d question(s) per session\n", QUESTIONS);
  } else if (line.startsWith("/vol")) {
    if (line.length() > 5) setVolume(line.substring(5).toInt());
    Serial.printf("[VOL] %d%%\n", volume());
  } else if (line == "/memory") {
    Serial.printf("[MEMORY]%s\n", memoryDump().c_str());
  } else if (line == "/forget") memoryClear();
  else if (line == "/new") { newSession(); enter(State::Idle, "New"); }
  else printHelp();
}

void readSerial() {
  static String line;
  while (Serial.available()) {
    const char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleLine(line); line = ""; }
    else if (line.length() < 300) line += c;
  }
}

// ================================================================== drawing
void drawScreen() {
  if (!oledOk) return;
  const uint32_t t = millis() - stateSince;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);

  // yellow strip: topic + question counter
  oled.setTextSize(1);
  oled.setCursor(0, 4);
  oled.print(ui.topic[0] ? ui.topic : "PREPBUD");
  if (ui.question >= 1 && ui.question <= QUESTIONS && !ui.done) {
    char q[8];
    snprintf(q, sizeof(q), "Q%d/%d", ui.question, QUESTIONS);
    oled.setCursor(SCREEN_W - 6 * strlen(q), 4);
    oled.print(q);
  }

  // blue area: state label (custom font: cursor y is the text BASELINE)
  oled.setFont(&FreeSansBold9pt7b);
  oled.setCursor(0, YELLOW_STRIP_H + 18);
  switch (state) {
    case State::Idle:      oled.print(ui.question ? "YOUR TURN" : "READY"); break;
    case State::Listening: oled.print("LISTENING"); break;
    case State::Thinking:  oled.print("THINKING");  break;
    case State::Speaking:  oled.print("SPEAKING");  break;
    case State::Done:      oled.print("DONE");      break;
    case State::Error:     oled.print(ui.errTitle); break;
  }
  oled.setFont();   // back to the built-in 6x8 font

  // detail line
  oled.setCursor(0, 42);
  if (state == State::Listening) {
    const uint32_t maxMs = listenMaxMs();
    oled.printf(audioOk ? "tap to send  %lus" : "type + Enter  %lus", (unsigned long)(t / 1000));
    if (t + WARN_MS >= maxMs) {                           // near the cap: shrinking bar
      const int w = map(min(t, maxMs), maxMs - WARN_MS, maxMs, SCREEN_W, 0);
      oled.fillRect(0, 52, w, 3, SSD1306_WHITE);
    }
  } else if (state == State::Thinking) {
    for (uint32_t i = 0; i <= (t / 300) % 4; i++) oled.print(". ");
  } else if (state == State::Done) {
    oled.printf("Score %d/%d  total %d", ui.score, QUESTIONS, ui.asked);
  } else if (state == State::Error) {
    oled.print(ui.errLine);
  } else {
    oled.print(ui.line1[0] ? ui.line1 : "Say a topic");
  }

  // bottom line: verdict, review list, or a hint
  if (state != State::Listening) {
    oled.setCursor(0, 56);
    if (state == State::Done) {
      String rv = String("REVIEW: ") + (ui.review[0] ? ui.review : "none!");
      oled.print(rv.substring(0, 21));
    } else if (state == State::Error) {
      oled.print("tap:retry hold:new");
    } else if (ui.line2[0]) {
      oled.print(ui.line2);
    } else {
      oled.print(state == State::Speaking ? "tap:interrupt 2x:rpt" : "tap:talk  hold:new");
    }
  }
  oled.display();
}

void drawMessage(const char* big, const char* small) {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0, 4);
  oled.print("PREPBUD");
  oled.setFont(&FreeSansBold9pt7b);
  oled.setCursor(0, YELLOW_STRIP_H + 18);
  oled.print(big);
  oled.setFont();
  oled.setCursor(0, 42);
  oled.print(small);
  oled.display();
}

// ================================================================== boot checks
void printBoardInfo() {
  Serial.println("\n=== PrepBud - text mode (cloud pipeline, no mic/amp yet) ===");
  Serial.printf("Chip   : %s rev %d, %d cores @ %lu MHz\n", ESP.getChipModel(),
                ESP.getChipRevision(), ESP.getChipCores(), (unsigned long)ESP.getCpuFreqMHz());
  Serial.printf("Flash  : %lu MB\n", (unsigned long)(ESP.getFlashChipSize() / (1024 * 1024)));
}

bool testPsram() {
  if (!psramFound()) {
    Serial.println("PSRAM  : NOT FOUND -> check memory_type = qio_opi in platformio.ini");
    return false;
  }
  Serial.printf("PSRAM  : %lu bytes total, %lu free\n",
                (unsigned long)ESP.getPsramSize(), (unsigned long)ESP.getFreePsram());

  const size_t n = 1024 * 1024;  // 1 MB: about 30 s of 16 kHz mono audio
  auto* buf = static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM));
  if (!buf) { Serial.println("PSRAM  : 1 MB allocation FAILED"); return false; }
  for (size_t i = 0; i < n; i++) buf[i] = uint8_t(i * 31 + 7);
  size_t bad = 0;
  for (size_t i = 0; i < n; i++) if (buf[i] != uint8_t(i * 31 + 7)) bad++;
  heap_caps_free(buf);
  Serial.printf("PSRAM  : 1 MB write/read test %s\n", bad ? "FAILED" : "PASSED");
  return bad == 0;
}

void scanI2C() {
  Serial.println("OLED   : not found at 0x3C. Scanning I2C bus...");
  int found = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { Serial.printf("         device at 0x%02X\n", a); found++; }
  }
  if (!found) Serial.println("         nothing. Check VCC->3V3, GND, SDA->8, SCL->9.");
}

// ================================================================== main
void setup() {
  Serial.begin(115200);
  delay(1500);                       // give the serial monitor time to attach
  printBoardInfo();
  testPsram();

  Wire.begin(PIN_SDA, PIN_SCL);
  // oled.begin() only fails on malloc, never on a missing screen, so ping it first.
  // Retry: the first transaction after boot can be missed while the OLED powers up.
  bool oledAcked = false;
  for (int i = 0; i < 5 && !oledAcked; i++) {
    Wire.beginTransmission(OLED_ADDR);
    oledAcked = Wire.endTransmission() == 0;
    if (!oledAcked) delay(50);
  }
  oledOk = oledAcked && oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (oledOk) Serial.println("OLED   : OK");
  else scanI2C();

  button.begin();
  lock = xSemaphoreCreateMutex();
  ttsBuf = static_cast<uint8_t*>(heap_caps_malloc(TTS_CAP, MALLOC_CAP_SPIRAM));
  if (!ttsBuf) Serial.println("PSRAM  : could not allocate the 1 MB TTS buffer!");

  if (!secretsFilledIn()) {
    Serial.println("WIFI   : edit firmware/include/secrets.h (hotspot name, password, Groq key)");
    drawMessage("SETUP", "edit secrets.h");
  } else {
    drawMessage("WIFI...", "joining hotspot");
    wifiConnect(15000);
  }

  audioOk = audioBegin();
  memoryBegin();

  // Cloud calls block for seconds: run them on core 0, UI stays on core 1.
  xTaskCreatePinnedToCore(workerLoop, "cloud", 16384, nullptr, 1, &workerTask, 0);

  newSession();
  enter(State::Idle, "Boot");
  printHelp();
}

void loop() {
  handleGesture(button.update());
  readSerial();
  recordPoll();             // reads ~16 ms of mic audio while LISTENING (no-op otherwise)
  tickState();

  // redraw on change, ~10x/s while animating, and once a second so I2C glitches heal
  static uint32_t lastDraw = 0;
  const bool animating = state == State::Listening || state == State::Thinking;
  if (needsRedraw || (animating && millis() - lastDraw >= 100) || millis() - lastDraw >= 1000) {
    drawScreen();
    lastDraw = millis();
    needsRedraw = false;
  }

  // memory report every 10 s: internal free must stay stable across many turns
  static uint32_t lastHeap = 0;
  if (millis() - lastHeap >= 10000) {
    lastHeap = millis();
    Serial.printf("[MEM] internal free %lu  |  PSRAM free %lu\n",
                  (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }
}
