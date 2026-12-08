// Quiz session logic: a C++ port of Session / turn_message / apply_reply / normalize
// from groq_test.py. The DEVICE owns the session (CLAUDE.md 7.1); the LLM only
// classifies, grades and writes words.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <vector>

extern int QUESTIONS;          // questions per session: 5 by default, "/questions N" to change

struct Reply {
  String intent = "unclear";   // answer | repeat | change | unclear
  String verdict = "none";     // pass | miss | none
  String gradedConcept;
  String answer;               // correct answer to the graded question (stops answer leaks)
  String topic;
  String oled;
  String spoken;
};

struct QuizSession {
  int question = 0;            // question currently asked (0 = no topic yet)
  int score = 0;
  bool done = false;
  std::vector<String> missed;  // concepts to review
  String topic;                // topic label from the LLM (for the memory)
  bool reviewed = false;       // an old miss was already brought back this session
};

// 7.2: wrap what the student said with this turn's instruction.
// note: question memory (memoryStartNote() / memoryTurnNote()), added inside the tag when
// a new question will be asked. Sent only with the current turn, not kept in history.
// current: the question being answered (memoryPending()), "" if unknown.
String turnMessage(const QuizSession& s, const String& said, const String& note = "",
                   const String& current = "");

// 7.5: update the session from the model's reply. Returns true if a question was graded.
bool applyReply(QuizSession& s, const Reply& r);

// 7.4: fill missing / invalid fields with safe defaults.
Reply normalizeReply(JsonVariantConst src);

// The normalized reply as compact JSON, stored in history as the assistant message.
String replyToJson(const Reply& r);

// 7.7: map dashes / curly quotes / ellipsis to ASCII, drop other non-ASCII.
String asciiOnly(const String& in);

// Cut to at most maxLen chars, at a word boundary if possible.
String clipWords(const String& in, size_t maxLen);

// "REVIEW: a, b" list for the DONE screen (duplicates removed).
String reviewList(const QuizSession& s);
