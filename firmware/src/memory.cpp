#include "memory.h"

#include <vector>

constexpr size_t MAX_TOPICS = 6;

enum class Mark : uint8_t { Pending, Pass, Miss, Reviewed };

struct Asked {
  String gist;        // question sentence, clipped to 70 chars (for notes / matching)
  String full;        // whole question sentence (spoken again when a miss comes back)
  String idea;        // graded_concept, set when graded
  Mark mark = Mark::Pending;
  int at = 0;         // question number on this topic (1, 2, ...)
};

struct TopicMem {
  String topic;
  std::vector<Asked> asked;
  int count = 0;      // questions asked on this topic so far
  int pending = -1;   // index of the question waiting for an answer
};

static std::vector<TopicMem> topics;   // most recently used first

static bool same(const String& a, const String& b) { return a.equalsIgnoreCase(b); }

static TopicMem* find(const String& topic, bool create) {
  for (size_t i = 0; i < topics.size(); i++) {
    if (!same(topics[i].topic, topic)) continue;
    if (i) { TopicMem t = topics[i]; topics.erase(topics.begin() + i); topics.insert(topics.begin(), t); }
    return &topics[0];
  }
  if (!create || !topic.length()) return nullptr;
  TopicMem t;
  t.topic = topic;
  topics.insert(topics.begin(), t);
  if (topics.size() > MAX_TOPICS) topics.pop_back();
  return &topics[0];
}

String questionIn(const String& spoken, int* startPos) {
  int q = spoken.lastIndexOf('?');
  if (q < 0) {
    // No "?": the model sometimes asks with an instruction ("Explain why ..."). Use the
    // last sentence instead.
    q = spoken.length() - 1;
    while (q >= 0 && spoken[q] == ' ') q--;
    if (q < 0) return "";
  }
  int start = 0;
  for (int i = q - 1; i >= 0; i--)
    if (spoken[i] == '.' || spoken[i] == '!' || spoken[i] == '?') { start = i + 1; break; }
  // Skip a label the model sometimes adds: "Next question: What is ...?"
  const int colon = spoken.indexOf(':', start);
  if (colon > start && colon < q && colon - start <= 30) start = colon + 1;
  while (start < q && spoken[start] == ' ') start++;
  if (startPos) *startPos = start;
  return spoken.substring(start, q + 1);
}

// Stored form: the question sentence clipped to 70 chars. Screen keywords ("caching")
// were too vague: the model repeated questions.
static String questionOf(const String& spoken) {
  String s = questionIn(spoken);
  if (s.length() > 70) s = s.substring(0, 67) + "...";
  return s;
}

// ---- similarity: content words in common (Jaccard), ignoring filler and topic words
static void words(const String& text, const String& topic, std::vector<String>& out) {
  static const char* STOP[] = {"what", "which", "why", "how", "when", "where", "who", "does",
    "do", "did", "is", "are", "was", "the", "a", "an", "of", "in", "on", "to", "for", "and",
    "or", "it", "its", "with", "by", "from", "that", "this", "can", "you", "your", "explain",
    "describe", "main", "used", "use", "role", "purpose", "between", "happens", "if", "be",
    "primary", "core", "key", "basic", "important", "useful", "mean", "meaning", "define",
    "definition", "work", "function", "next", "question", "here"};
  String lowTopic = topic;
  lowTopic.toLowerCase();
  String w;
  const String s = text + " ";
  for (size_t i = 0; i < s.length(); i++) {
    const char c = tolower(s[i]);
    if (isalnum(c)) { w += c; continue; }
    if (w.length() >= 2) {
      bool skip = lowTopic.indexOf(w) >= 0;
      for (const char* st : STOP) if (w == st) skip = true;
      if (w.length() > 3 && w.endsWith("s")) w.remove(w.length() - 1);   // records -> record
      bool dup = false;
      for (const String& o : out) if (o == w) dup = true;
      if (!skip && !dup) out.push_back(w);
    }
    w = "";
  }
}

static bool similar(const String& a, const String& b, const String& topic) {
  std::vector<String> wa, wb;
  words(a, topic, wa);
  words(b, topic, wb);
  if (wa.empty() && wb.empty()) return true;   // both just "what is <topic>" in other words
  if (wa.empty() || wb.empty()) return false;
  size_t common = 0;
  for (const String& x : wa) for (const String& y : wb) if (x == y) common++;
  const size_t uni = wa.size() + wb.size() - common;
  const size_t small = min(wa.size(), wb.size());
  // >= 60% overlap, or every content word of the shorter one appears in the other
  return common * 10 >= uni * 6 || (small >= 2 && common == small);
}

static String gistOf(String line) {   // "Q2: TTL meaning" -> "TTL meaning" (fallback)
  line.trim();
  const int colon = line.indexOf(':');
  if (line.length() > 1 && (line[0] == 'Q' || line[0] == 'q') && isDigit(line[1]) && colon > 0 && colon < 4)
    line = line.substring(colon + 1);
  line.trim();
  return line;
}

void memoryBegin() {
  topics.clear();
  Serial.printf("MEMORY : RAM only, cleared on reset (misses return after %d questions)\n",
                REVIEW_GAP);
}

void memoryAsked(const String& topic, const String& spoken, const String& oledLine) {
  String gist = questionOf(spoken);
  if (!gist.length()) gist = gistOf(oledLine);
  if (!gist.length() || same(gist, "Session over")) return;
  TopicMem* t = find(topic, true);
  if (!t) return;
  for (size_t i = 0; i < t->asked.size(); i++) {
    Asked& o = t->asked[i];
    if (!same(o.gist, gist)) continue;
    if (o.mark == Mark::Miss) {                 // an old miss brought back: counts as new
      o.mark = Mark::Pending;
      o.at = ++t->count;
      Serial.printf("[MEMORY] %s Q#%d review of a miss: \"%s\"\n", t->topic.c_str(), o.at,
                    gist.c_str());
    }
    t->pending = i;                             // repeat / unclear: same question again
    return;
  }
  Asked a;
  a.gist = gist;
  a.full = questionIn(spoken);
  if (!a.full.length()) a.full = gist;
  a.at = ++t->count;
  t->asked.push_back(a);
  t->pending = t->asked.size() - 1;
  Serial.printf("[MEMORY] %s Q#%d asked: \"%s\"\n", t->topic.c_str(), a.at, gist.c_str());
}

void memoryGraded(const String& topic, const String& idea, bool passed) {
  TopicMem* t = find(topic, false);
  if (!t || t->pending < 0 || t->pending >= (int)t->asked.size()) return;
  Asked& a = t->asked[t->pending];
  a.idea = idea;
  a.mark = passed ? Mark::Pass : Mark::Miss;
  // An old miss on the same concept has now been asked again: retire it.
  for (size_t i = 0; i < t->asked.size(); i++) {
    Asked& o = t->asked[i];
    if ((int)i != t->pending && o.mark == Mark::Miss && idea.length() && same(o.idea, idea))
      o.mark = Mark::Reviewed;
  }
  Serial.printf("[MEMORY] %s \"%s\" -> %s\n", t->topic.c_str(), a.gist.c_str(),
                passed ? "pass" : "miss (comes back later)");
  t->pending = -1;
}

// Only "already asked" goes to the model. Reviews of old misses are done by the device
// (memoryDueMiss): telling the model to re-ask them made it grade against the wrong question.
static String topicNote(const TopicMem& t, bool withName) {
  String asked;
  for (const Asked& a : t.asked) { if (asked.length()) asked += " | "; asked += a.gist; }
  if (!asked.length()) return "";
  return (withName ? t.topic + ": q" : String("Q")) + "uestions already asked, do NOT ask "
         "these again or reword them (a different question on the same idea is fine): " + asked;
}

String memoryDueMiss(const String& topic) {
  for (const TopicMem& t : topics)
    if (same(t.topic, topic))
      for (const Asked& a : t.asked)
        if (a.mark == Mark::Miss && t.count - a.at >= REVIEW_GAP) return a.full;
  return "";
}

String memoryStartNote() {
  String out;
  for (const TopicMem& t : topics) {
    const String n = topicNote(t, true);
    if (n.length()) out += (out.length() ? " " : "") + n;
  }
  return out.length() ? "Memory from earlier sessions. " + out : out;
}

String memoryTurnNote(const String& topic) {
  for (const TopicMem& t : topics) if (same(t.topic, topic)) return topicNote(t, false);
  return "";
}

String memoryPending(const String& topic) {
  for (const TopicMem& t : topics)
    if (same(t.topic, topic) && t.pending >= 0 && t.pending < (int)t.asked.size())
      return t.asked[t.pending].gist;
  return "";
}

String memoryRepeatOf(const String& topic, const String& question) {
  if (!question.length()) return "";
  for (const TopicMem& t : topics) {
    if (!same(t.topic, topic)) continue;
    for (const Asked& a : t.asked) {
      const bool due = a.mark == Mark::Miss && t.count - a.at >= REVIEW_GAP;
      if (!due && similar(a.gist, question, topic)) return a.gist;
    }
  }
  return "";
}

String memoryAskedList(const String& topic) {
  String out;
  for (const TopicMem& t : topics)
    if (same(t.topic, topic))
      for (const Asked& a : t.asked) { if (out.length()) out += " | "; out += a.gist; }
  return out;
}

int memoryCount(const String& topic) {
  for (const TopicMem& t : topics) if (same(t.topic, topic)) return t.count;
  return 0;
}

void memoryForgetTopic(const String& topic) {
  for (size_t i = 0; i < topics.size(); i++)
    if (same(topics[i].topic, topic)) { topics.erase(topics.begin() + i); return; }
}

String memoryDump() {
  String out;
  for (const TopicMem& t : topics) {
    out += "\n  " + t.topic + " (" + t.count + " asked):";
    for (const Asked& a : t.asked) {
      const char* m = a.mark == Mark::Pass ? "pass" : a.mark == Mark::Miss ? "MISS"
                    : a.mark == Mark::Reviewed ? "miss, reviewed" : "pending";
      out += "\n    #" + String(a.at) + " " + a.gist + " [" + m + "]";
    }
  }
  return out.length() ? out : String(" empty");
}

void memoryClear() {
  topics.clear();
  Serial.println("[MEMORY] cleared");
}
