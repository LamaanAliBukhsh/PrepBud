#include "quiz.h"

int QUESTIONS = 5;

String turnMessage(const QuizSession& s, const String& said, const String& note,
                   const String& current) {
  const int q = s.question;
  const String extra = note.length() ? " " + note : String("");
  // Naming the current question anchors the grading (with a long memory note the model
  // sometimes gave feedback for an older question).
  const String cur = current.length() ? " (\"" + current + "\")" : String("");
  String tag;
  if (q == 0) {
    tag = "[Start a " + String(QUESTIONS) + "-question session on the topic the student names." +
          extra + " Ask question 1.]";
  } else if (q < QUESTIONS) {
    tag = "[Reply to question " + String(q) + " of " + String(QUESTIONS) + cur +
          ". If it is an answer, grade it against that question, then ask question " +
          String(q + 1) + "." + extra + "]";
  } else {
    tag = "[Reply to question " + String(q) + " of " + String(QUESTIONS) + cur +
          ", the LAST one. If it is an answer, grade it and end with one short "
          "encouraging sentence. Do NOT ask another question.]";
  }
  return tag + "\n" + said;
}

bool applyReply(QuizSession& s, const Reply& r) {
  if (!s.topic.length() && r.topic.length()) s.topic = r.topic;   // fixed for the session
  if (s.question == 0) {          // topic accepted, question 1 asked
    s.question = 1;
    return false;
  }
  if (r.intent != "answer") return false;   // repeat / change / unclear: same number
  if (r.verdict == "pass") {
    s.score++;
  } else {
    s.missed.push_back(r.gradedConcept.length() ? r.gradedConcept : "Q" + String(s.question));
  }
  if (s.question >= QUESTIONS) s.done = true;
  else s.question++;
  return true;
}

static bool oneOf(const String& v, std::initializer_list<const char*> options) {
  for (const char* o : options) if (v == o) return true;
  return false;
}

Reply normalizeReply(JsonVariantConst src) {
  Reply r;
  const bool hasIntent = !src["intent"].isNull();
  r.intent        = src["intent"] | "";
  r.verdict       = src["verdict"] | "none";
  r.gradedConcept = src["graded_concept"] | "";
  r.answer        = src["answer"] | "";
  r.topic         = src["topic"] | "";
  r.oled          = src["oled"] | "";
  r.spoken        = src["spoken"] | "";
  if (!hasIntent || !oneOf(r.intent, {"answer", "repeat", "change", "unclear"})) {
    // a lost intent with a real verdict was still an answer
    r.intent = oneOf(r.verdict, {"pass", "miss"}) ? "answer" : "unclear";
  }
  if (r.intent != "answer" || !oneOf(r.verdict, {"pass", "miss"})) r.verdict = "none";
  return r;
}

String replyToJson(const Reply& r) {
  JsonDocument d;
  d["intent"] = r.intent;
  d["verdict"] = r.verdict;
  d["graded_concept"] = r.gradedConcept;
  d["answer"] = r.answer;
  d["topic"] = r.topic;
  d["oled"] = r.oled;
  d["spoken"] = r.spoken;
  String out;
  serializeJson(d, out);
  return out;
}

String asciiOnly(const String& in) {
  String out;
  out.reserve(in.length());
  const uint8_t* p = (const uint8_t*)in.c_str();
  const size_t n = in.length();
  for (size_t i = 0; i < n; i++) {
    const uint8_t c = p[i];
    if (c < 0x80) { out += (char)c; continue; }
    // General Punctuation block: E2 80 xx
    if (c == 0xE2 && i + 2 < n && p[i + 1] == 0x80) {
      const uint8_t x = p[i + 2];
      if (x >= 0x90 && x <= 0x95) out += '-';          // U+2010-2015 dashes / hyphens
      else if (x == 0x98 || x == 0x99) out += '\'';    // curly single quotes
      else if (x == 0x9C || x == 0x9D) out += '"';     // curly double quotes
      else if (x == 0xA6) out += "...";                // ellipsis
      i += 2;
      continue;
    }
    if (c == 0xC2 && i + 1 < n && p[i + 1] == 0xA0) { out += ' '; i++; continue; }  // nbsp
    // any other multi-byte character: skip its continuation bytes
    while (i + 1 < n && (p[i + 1] & 0xC0) == 0x80) i++;
  }
  return out;
}

String clipWords(const String& in, size_t maxLen) {
  if (in.length() <= maxLen) return in;
  String cut = in.substring(0, maxLen);
  const int sp = cut.lastIndexOf(' ');
  if (sp > (int)maxLen / 2) cut = cut.substring(0, sp);
  return cut;
}

String reviewList(const QuizSession& s) {
  String out;
  for (size_t i = 0; i < s.missed.size(); i++) {
    bool dup = false;
    for (size_t j = 0; j < i; j++) if (s.missed[j] == s.missed[i]) dup = true;
    if (dup || !s.missed[i].length()) continue;
    if (out.length()) out += ", ";
    out += s.missed[i];
  }
  return out;
}
