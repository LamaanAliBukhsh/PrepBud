"""
PrepBud - play a full quiz session by typing, to tune the prompt before it goes on the ESP32.

Uses the exact prompt, JSON schema and models from groq_test.py.
Type your answers like you would say them. Try being wrong, vague, off-topic,
or typing "repeat that" to check the examiner behaves.

    python quiz_cli.py                                   # text only (fast, saves TTS quota)
    python quiz_cli.py --speak                           # also speaks every reply (Windows)
    python quiz_cli.py --speak --voice diana             # pick a TTS voice
    python quiz_cli.py --model openai/gpt-oss-20b        # compare (default is 120b)

Needs GROQ_API_KEY set, same as groq_test.py.
"""

import argparse
import json
import sys

import groq_test as g


def play(path):
    try:
        import winsound
        winsound.PlaySound(path, winsound.SND_FILENAME)
    except ImportError:
        print(f"  (open {path} to listen)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--speak", action="store_true", help="speak each reply with Orpheus")
    ap.add_argument("--model", default=g.LLM_MODEL, help="LLM model id")
    ap.add_argument("--voice", default=g.TTS_VOICE, help="TTS voice (with --speak)")
    args = ap.parse_args()
    g.LLM_MODEL = args.model
    g.TTS_VOICE = args.voice

    print(f"PrepBud typed session  |  LLM={g.LLM_MODEL}  |  Ctrl+C to quit")
    print("First line: say the topic like you would to the device, e.g. 'quiz me on DNS'.\n")
    said = input("Topic> ").strip() or "Quiz me on TCP congestion control."
    session = g.Session()
    messages = [{"role": "system", "content": g.SYSTEM_PROMPT}]
    turn = 0

    while True:
        messages.append({"role": "user", "content": g.turn_message(session, said)})
        asked = session.question
        raw, d = g.ask_llm(messages, verbose=False)
        messages.append({"role": "assistant", "content": raw})
        g.apply_reply(session, d)
        verdict = d["verdict"].upper() if d["verdict"] != "none" else "-"
        print(f"\n  [{d['intent']} / {verdict}]  (replying to Q{asked})")
        print(f"  OLED  [{d['topic'][:10]:<10}] Q{session.question}/{g.QUESTIONS}   {d['oled'][:21]}")
        print(f"  SAYS  {d['spoken']}\n")
        if args.speak:
            turn += 1
            path, _ = g.tts(d["spoken"], f"cli_{turn}.wav")
            play(path)
        if session.done:
            break
        said = input("You> ").strip() or "(silence)"

    print("=" * 50)
    print(f"  OLED  DONE  Score {session.score}/{g.QUESTIONS}")
    print(f"  REVIEW: {', '.join(dict.fromkeys(c for c in session.missed if c)) or 'nothing, nice'}")
    print(f"  Conversation size sent on the last turn: "
          f"{len(json.dumps(messages))} bytes (ESP32 must fit this in RAM)")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit("\nbye")