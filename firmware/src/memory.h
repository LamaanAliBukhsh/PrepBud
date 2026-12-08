// Question memory, RAM only (owner decision 2026-12-05, "approach A"): lost on reset /
// power-off, kept across sessions (hold / DONE) while the device stays on.
//
// Per topic it keeps every question asked (its sentence, clipped to 70 chars), so the model never repeats an exact question but may still
// ask other questions on the same idea. A MISSED question comes back later: once
// REVIEW_GAP more questions have been asked on that topic, the device re-asks it (word for
// word, once per session) in place of the model's next question.
#pragma once
#include <Arduino.h>

constexpr int REVIEW_GAP = 10;   // questions before a miss may come back (~2 sessions)
// Questions kept per topic (~2 KB note, ~500 tokens). At the end of the session that
// reaches it, the device says so and that topic starts fresh.
constexpr int TOPIC_LIMIT = 40;

// The last question sentence in `spoken` ("" if none); startPos = where it begins.
String questionIn(const String& spoken, int* startPos = nullptr);

void memoryBegin();
// A question is being asked now (call after every reply that asks one).
// gist = the question sentence from `spoken` (fallback: the oled line without "Qn: ").
void memoryAsked(const String& topic, const String& spoken, const String& oledLine);
// The pending question on this topic was graded.
void memoryGraded(const String& topic, const String& idea, bool passed);
// Note for the START instruction: every topic this power-on ("" if none).
String memoryStartNote();
// Note for later instructions: this topic only ("" if nothing asked yet).
String memoryTurnNote(const String& topic);
// The question waiting for an answer on this topic ("" if none).
String memoryPending(const String& topic);
// An earlier question on this topic that `question` repeats or rewords ("" if none).
// Misses that are due for review are allowed back and never count as repeats.
String memoryRepeatOf(const String& topic, const String& question);
// Oldest missed question at least REVIEW_GAP questions old ("" if none): the device
// re-asks it word for word, at most once per session.
String memoryDueMiss(const String& topic);
String memoryAskedList(const String& topic);   // " | " separated, for the new-question call
int memoryCount(const String& topic);           // questions asked on this topic so far
void memoryForgetTopic(const String& topic);    // limit reached: start this topic fresh
String memoryDump();             // for "/memory"
void memoryClear();              // for "/forget"
