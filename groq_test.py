"""
PrepBud - laptop test of the whole cloud pipeline.

Runs one simulated quiz turn using the same raw HTTP requests the ESP32 will send later:
  1. LLM   : "start a quiz on <topic>"        -> JSON {spoken, oled, ...}
  2. TTS   : speak the question               -> WAV (prints sample rate + header layout)
  3. STT   : transcribe that WAV back         -> checks Whisper works (round trip)
  4. LLM   : grade a deliberately WRONG answer -> must come back "miss"
  5. TTS   : speak the feedback               -> second WAV

Setup (Windows PowerShell):
    pip install requests
    $env:GROQ_API_KEY="gsk_..."
    python groq_test.py

Setup (macOS / Linux):
    pip install requests
    export GROQ_API_KEY="gsk_..."
    python3 groq_test.py

Output WAVs land in ./out so you can listen to them.
"""

import json
import os
import re
import struct
import sys
import time

import requests

API = "https://api.groq.com/openai/v1"
STT_MODEL = "whisper-large-v3-turbo"
LLM_MODEL = "openai/gpt-oss-120b"   # 20b lost track of the session; 120b was as fast
TTS_MODEL = "canopylabs/orpheus-v1-english"
TTS_VOICE = "austin"        # also: troy, autumn, diana, hannah, daniel
TTS_MAX_CHARS = 200         # Orpheus hard limit per request

TOPIC = "TCP congestion control"
# Deliberately wrong (true fact, wrong question style): the grader MUST mark this "miss".
WRONG_ANSWER = "I think TCP just uses UDP underneath to handle that."

KEY = os.environ.get("GROQ_API_KEY")
if not KEY:
    sys.exit("Set GROQ_API_KEY first (see the top of this file).")
AUTH = {"Authorization": f"Bearer {KEY}"}
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out")
os.makedirs(OUT, exist_ok=True)

# ---------------------------------------------------------------- quiz prompt
# The DEVICE owns the session (question number, score, when it ends). Every student
# message is wrapped in a [bracketed instruction] that says exactly what to do this turn,
# so the model never has to count. See turn_message() below.
QUESTIONS = 5

SYSTEM_PROMPT = """You are PrepBud, a strict but friendly oral examiner inside a tiny
study device. Your words are spoken aloud. The student's words come from speech
recognition, so expect small transcription errors and missing punctuation.

Each student message starts with an instruction in [square brackets] from the device.
Always follow it exactly: it tells you which question number you are on and whether to
ask another question. The device keeps score; you never count questions yourself.

Questions:
- Mix question types across the session: definitions ("What is..."), why, how,
  compare, and what happens if. Keep them specific to the topic, not overly broad.
- Each must be answerable in one or two spoken sentences. One question at a time.
- Never repeat an earlier question. Make each question slightly harder than the last.

Classify the student's reply as intent:
- "answer": any attempt to answer, including "I don't know", "skip" or a wrong answer.
- "repeat": they want the same question again.
- "change": they want a different question (too vague, too easy, off-syllabus, etc.).
- "unclear": noise, a cut-off sentence, or something unrelated.

Grading (only when intent is "answer"; fair, like a good teacher hearing a spoken answer):
- Grade ONLY against the question that was asked. Judge the meaning, not the wording.
- The answer comes from speech recognition: read sound-alike words as what the student
  meant (e.g. "boot server" = root server, "TLT" = TLD) and ignore repeated words.
- pass: the core idea is right, even if informal, incomplete or in a rough order.
- miss: wrong, vague, "I don't know", "skip", or an answer to a different question.
- On a miss give the right answer in a few words. Never praise a miss.

Memory from earlier sessions (in the instruction, when there is any):
- "Questions already asked": never ask them again, not even reworded. A genuinely
  different question on the same idea is fine, so a topic does not run out.
- "Missed earlier": when it fits, re-ask ONE of these in new words.
- If the memory is for a different topic, ignore it.

What to say (spoken):
- answer: start with "Right." on a pass, "Not quite." on a wrong attempt, or
  "No problem." if they said they don't know or skipped. Then at most 12 words: on a
  miss, the right answer. Then the next question if the instruction says to ask one.
- repeat: the same question again, word for word.
- change: a different question with the same number, no feedback.
- unclear: briefly ask them to say it again, then repeat the question.
- Plain speech, no markdown, no symbols. Plain ASCII only: no long dashes, no special
  hyphens, no curly quotes (the screen font cannot show them). HARD LIMIT 180 characters.

Fields, in this order, always all of them:
- intent: answer, repeat, change or unclear.
- verdict: pass or miss when intent is answer, otherwise none.
- graded_concept: key concept of the question you just GRADED, max 16 characters, "" if none.
- answer: the correct answer to the question you just GRADED, max 12 words, "" if none.
  On a miss, the spoken feedback gives THIS answer, never the answer to the next question.
- topic: short topic label, max 10 characters.
- oled: keyword line for the tiny screen for the question being asked now, max 20
  characters (e.g. "Q2: slow start"); after the last question use "Session over".
- spoken: what the device says."""

FIELDS = ["intent", "verdict", "graded_concept", "answer", "topic", "oled", "spoken"]
DEFAULTS = {"intent": "unclear", "verdict": "none", "graded_concept": "", "answer": "", "topic": "",
            "oled": "", "spoken": ""}
SCHEMA = {
    "type": "object",
    "properties": {
        "intent": {"type": "string", "enum": ["answer", "repeat", "change", "unclear"]},
        "verdict": {"type": "string", "enum": ["pass", "miss", "none"]},
        "graded_concept": {"type": "string"},
        "answer": {"type": "string"},
        "topic": {"type": "string"},
        "oled": {"type": "string"},
        "spoken": {"type": "string"},
    },
    "required": FIELDS,
    "additionalProperties": False,
}


def fail(resp, what):
    print(f"\n[{what}] HTTP {resp.status_code}\n{resp.text[:800]}")
    sys.exit(1)


def normalize(data):
    """Fill missing / invalid fields with safe defaults. The firmware does the same."""
    missing = [k for k in FIELDS if k not in data]
    out = {k: data.get(k, DEFAULTS[k]) for k in FIELDS}
    if "intent" not in data or out["intent"] not in SCHEMA["properties"]["intent"]["enum"]:
        # a lost intent with a real verdict was still an answer
        out["intent"] = "answer" if out["verdict"] in ("pass", "miss") else "unclear"
    if out["intent"] != "answer" or out["verdict"] not in ("pass", "miss"):
        out["verdict"] = "none"
    return out, missing


# ---------------------------------------------------------------- session (device logic)
class Session:
    """Exactly what the firmware will keep in RAM."""
    def __init__(self):
        self.question = 0      # question currently asked (0 = no topic yet)
        self.score = 0
        self.missed = []
        self.done = False
        self.topic = ""


def turn_message(session, said, note="", current=""):
    """Wrap what the student said with this turn's instruction.
    note: question memory (firmware: memoryStartNote() / memoryTurnNote()), sent only with
    the current turn; the firmware keeps the note-free version in history."""
    q = session.question
    extra = f" {note}" if note else ""
    cur = f' ("{current}")' if current else ""   # anchors grading to the right question
    if q == 0:
        tag = (f"[Start a {QUESTIONS}-question session on the topic the student names."
               f"{extra} Ask question 1.]")
    elif q < QUESTIONS:
        tag = (f"[Reply to question {q} of {QUESTIONS}{cur}. If it is an answer, grade it "
               f"against that question, then ask question {q + 1}.{extra}]")
    else:
        tag = (f"[Reply to question {q} of {QUESTIONS}{cur}, the LAST one. If it is an answer, "
               f"grade it and end with one short encouraging sentence. Do NOT ask another "
               f"question.]")
    return f"{tag}\n{said}"


def apply_reply(session, d):
    """Update the device's session from the model's reply. Returns True if graded."""
    if not session.topic and d.get("topic"):
        session.topic = d["topic"]   # fixed for the session
    if session.question == 0:
        session.question = 1           # topic accepted, question 1 asked
        return False
    if d["intent"] != "answer":
        return False                   # repeat / change / unclear: same question number
    if d["verdict"] == "pass":
        session.score += 1
    else:
        session.missed.append(d["graded_concept"] or f"Q{session.question}")
    if session.question >= QUESTIONS:
        session.done = True
    else:
        session.question += 1
    return True


# ---------------------------------------------------------------- LLM
def ask_llm(messages, verbose=True):
    body = {
        "model": LLM_MODEL,
        "messages": messages,
        "temperature": 0.6,
        "reasoning_effort": "low",   # keeps gpt-oss fast; removed automatically if rejected
        "response_format": {
            "type": "json_schema",
            "json_schema": {"name": "quiz_turn", "strict": True, "schema": SCHEMA},
        },
    }
    t0 = time.time()
    data = None
    for attempt in range(3):
        r = requests.post(f"{API}/chat/completions", headers=AUTH, json=body, timeout=30)
        if r.status_code == 400 and "reasoning_effort" in r.text and "reasoning_effort" in body:
            body.pop("reasoning_effort")
            continue
        if r.status_code == 200:
            data = json.loads(r.json()["choices"][0]["message"]["content"])
            break
        if r.status_code == 400 and "json_validate_failed" in r.text:
            # Groq rejected slightly-off JSON. Salvage it instead of paying for another call.
            try:
                data = json.loads(r.json()["error"]["failed_generation"])
                print("  ! Groq rejected the JSON (schema mismatch); repaired it locally")
                break
            except (KeyError, ValueError, TypeError):
                print(f"  ! unusable JSON, retrying ({attempt + 1}/3)")
                continue
        fail(r, "LLM")
    if data is None:
        sys.exit("[LLM] gave up after 3 attempts")
    dt = time.time() - t0

    data, missing = normalize(data)
    if missing:
        print(f"  ! filled missing fields with defaults: {', '.join(missing)}")
    content = json.dumps(data)          # store the clean version in the conversation
    print(f"  LLM  {dt:5.2f}s  ({len(content)} bytes of JSON, which the ESP32 must parse)")
    if verbose:
        print("  " + json.dumps(data, indent=2).replace("\n", "\n  "))
    for field, limit in (("spoken", 180), ("oled", 21), ("topic", 10)):
        if len(data[field]) > limit:
            print(f"  ! {field} is {len(data[field])} chars (limit {limit}); firmware will truncate")
    return content, data


# ---------------------------------------------------------------- TTS
def clip_for_tts(text):
    if len(text) <= TTS_MAX_CHARS:
        return text
    cut = text[:TTS_MAX_CHARS].rsplit(" ", 1)[0]
    print(f"  ! spoken text was {len(text)} chars, clipped to {len(cut)} for TTS")
    return cut


def tts(text, filename):
    body = {"model": TTS_MODEL, "voice": TTS_VOICE, "input": clip_for_tts(text),
            "response_format": "wav"}
    t0 = time.time()
    r = requests.post(f"{API}/audio/speech", headers=AUTH, json=body, timeout=30)
    if r.status_code != 200:
        fail(r, "TTS")
    dt = time.time() - t0
    path = os.path.join(OUT, filename)
    info = inspect_wav(r.content)
    with open(path, "wb") as f:
        f.write(fix_wav_sizes(r.content, info))   # real sizes so any player opens it
    secs = info["data_bytes"] / (info["rate"] * info["channels"] * info["bits"] // 8)
    print(f"  TTS  {dt:5.2f}s  -> out/{filename}  ({len(r.content)/1024:.0f} KB, {secs:.1f}s of audio)")
    print(f"       format: {info['rate']} Hz, {info['bits']}-bit, {info['channels']} ch, "
          f"PCM data starts at byte {info['data_offset']}"
          + ("" if info["data_offset"] == 44 else "  <- NOT 44: parse the header, don't skip 44"))
    if info["size_field_bogus"]:
        print("       note: data-size field is a streaming placeholder; use bytes received instead")
    return path, info


def fix_wav_sizes(b, info):
    """Replace streaming placeholder sizes with real ones (for saving to disk only)."""
    b = bytearray(b)
    b[4:8] = struct.pack("<I", len(b) - 8)
    b[info["data_offset"] - 4:info["data_offset"]] = struct.pack("<I", info["data_bytes"])
    return bytes(b)


def inspect_wav(b):
    """Walk the RIFF chunks exactly the way the firmware will."""
    if b[:4] != b"RIFF" or b[8:12] != b"WAVE":
        sys.exit("TTS did not return a WAV file")
    pos, fmt, info = 12, None, {}
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack("<I", b[pos + 4:pos + 8])[0]
        if cid == b"fmt ":
            audio_fmt, ch, rate, _, _, bits = struct.unpack("<HHIIHH", b[pos + 8:pos + 24])
            fmt = dict(format=audio_fmt, channels=ch, rate=rate, bits=bits)
        elif cid == b"data":
            remaining = len(b) - (pos + 8)
            bogus = size in (0, 0xFFFFFFFF) or size > remaining
            info = dict(data_offset=pos + 8, data_bytes=remaining if bogus else size,
                        size_field_bogus=bogus)
            break
        pos += 8 + size + (size & 1)
    if not fmt or not info:
        sys.exit("WAV header missing fmt or data chunk")
    return {**fmt, **info}


# ---------------------------------------------------------------- STT
def stt(path, hint):
    t0 = time.time()
    with open(path, "rb") as f:
        r = requests.post(
            f"{API}/audio/transcriptions", headers=AUTH, timeout=30,
            files={"file": ("audio.wav", f, "audio/wav")},
            data={"model": STT_MODEL, "language": "en", "response_format": "json",
                  "prompt": hint},   # jargon hints so Whisper spells terms right
        )
    if r.status_code != 200:
        fail(r, "STT")
    dt = time.time() - t0
    text = r.json()["text"].strip()
    print(f"  STT  {dt:5.2f}s  \"{text}\"")
    return text, dt


# ---------------------------------------------------------------- run
def main():
    print(f"Models: STT={STT_MODEL}  LLM={LLM_MODEL}  TTS={TTS_MODEL}/{TTS_VOICE}\n")
    messages = [{"role": "system", "content": SYSTEM_PROMPT}]

    session = Session()
    print("1) Student: \"Quiz me on", TOPIC + "\"")
    messages.append({"role": "user", "content": turn_message(session, f"Quiz me on {TOPIC}.")})
    raw, q = ask_llm(messages)
    messages.append({"role": "assistant", "content": raw})
    apply_reply(session, q)

    print("\n2) Speak the question")
    qpath, info = tts(q["spoken"], "q1.wav")

    print("\n3) Transcribe it back (Whisper round trip)")
    stt(qpath, hint=f"{TOPIC}, congestion window, cwnd, slow start, ssthresh")

    print(f"\n4) Student gives a WRONG answer: \"{WRONG_ANSWER}\"")
    messages.append({"role": "user", "content": turn_message(session, WRONG_ANSWER)})
    t_llm = time.time()
    raw, fb = ask_llm(messages)
    t_llm = time.time() - t_llm
    apply_reply(session, fb)
    praised = re.match(r"\s*(correct|right|yes|great|good job|well done)\b", fb["spoken"], re.I)
    graded_ok = fb["intent"] == "answer" and fb["verdict"] == "miss" and not praised
    moved_on = "?" in fb["spoken"]
    print("  grading check :", "OK (marked miss)" if graded_ok else "FAILED: grader is too lenient")
    print("  next question :", "OK (asked Q2)" if moved_on else "FAILED: did not ask question 2")

    print("\n5) Speak the feedback + next question")
    t_tts = time.time()
    tts(fb["spoken"], "q1_feedback.wav")
    t_tts = time.time() - t_tts

    print("\nSummary")
    print(f"  TTS audio format to configure the amp with: {info['rate']} Hz, "
          f"{info['bits']}-bit, {info['channels']} channel(s)")
    print(f"  One answer->reply turn on the laptop: ~{t_llm + t_tts:.1f}s for LLM+TTS "
          f"(+ STT time, + ESP32 overhead)")
    print("  Listen to the files in ./out. If all 5 steps printed, the cloud side is proven.")


if __name__ == "__main__":
    main()