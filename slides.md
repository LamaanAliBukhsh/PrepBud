# PrepBud: slide deck outline

One title per slide, a few pointers each. "Visual" is a suggestion for what to put on the
slide. The wiring diagram is in `wiring.html` (also published as a page); the numbers come
from `instructor.md`.

---

## 1. PrepBud
- A one-button study buddy that quizzes you out loud
- "Put your phone in another room. Tap and get drilled."
- Visual: photo of the breadboard build with the OLED on

## 2. The problem
- Studying on your phone = notifications, feeds, five tabs later you're on YouTube
- Reading notes over and over feels productive, but you aren't testing yourself
- Oral exams and vivas need practice *saying* answers, not just reading them

## 3. The idea
- Tap, say a topic ("quiz me on DNS"), answer out loud
- 5 questions per session, each graded, with one line of feedback
- Ends with a score and what to review
- Eyes-free: pace around, scribble on paper, no screen to stare at

## 4. Where it's useful
- Exam prep and viva practice (CS, biology, law, anything with definitions and "why" questions)
- Quick 5-minute revision between classes
- Students who learn better by speaking than by reading
- Shared study desks and libraries: a device with one job, no phone needed

## 5. Why not just an app?
- It wins by what it leaves out: no unlock, no notifications, no feed
- One job, short sessions, then it stops
- A physical button is a habit trigger: tap and you're studying

## 6. What a session sounds like
- Me: "Quiz me on DNS"
- PrepBud: "What is DNS in one sentence?"
- Me: "It translates website names into IP addresses"
- PrepBud: "Right. Good job. That makes 1 question on DNS."
- Visual: the OLED at each step (READY, LISTENING, THINKING, SPEAKING, DONE)

## 7. Hardware
- ESP32-S3 DevKitC-1 N16R8: the brain, Wi-Fi, 8 MB PSRAM
- INMP441 digital mic (I2S)
- MAX98357A amplifier + 4 ohm speaker (I2S)
- SSD1306 0.96" OLED (I2C) for glanceable status
- One push button, laptop USB power
- Visual: parts photo with labels

## 8. Circuitry
- Everything wires to one header of the ESP32
- Mic: GPIO 4/5/6 · amp: GPIO 15/16/17 · OLED: GPIO 8/9 · button: GPIO 7
- Shared 3.3 V and GND rails; mic and OLED must never see 5 V
- Visual: `wiring.html` diagram

## 9. System architecture
- Device: records, plays audio, runs the screen, buttons and session rules
- Cloud (Groq): speech-to-text (Whisper), the LLM (gpt-oss-120b), text-to-speech (Orpheus)
- Why the cloud: the LLM alone is tens of GB; the board has 8 MB of PSRAM
- Visual: device box ↔ three cloud boxes

## 10. One turn, step by step
- Tap → record into PSRAM → tap to send
- Upload WAV → Whisper → text → LLM → JSON reply → TTS → WAV back → speaker
- About 4 seconds per turn (STT ~1 s, LLM ~1.5 s, TTS ~1.5 s)
- Visual: left-to-right flow with the timings under each arrow

## 11. The state machine (FSM)
- READY → LISTENING → THINKING → SPEAKING → YOUR TURN … → DONE
- Tap moves it forward; hold always jumps back to READY
- Taps ignored while THINKING (no double sends)
- ERROR / NO WIFI states with tap to retry
- Visual: state bubbles with the gesture on each arrow

## 12. User manual: the button
| Screen | Tap | Double-tap | Hold 0.7 s |
|---|---|---|---|
| READY / YOUR TURN | start listening | replay last reply | new session |
| LISTENING | send answer | | new session |
| THINKING | ignored | ignored | cancel |
| SPEAKING | interrupt, start listening | replay | new session |
| DONE | new session | | new session |
| ERROR | retry | | new session |

## 13. User manual: the screen
- Yellow strip: topic and question number (`DNS  Q3/5`)
- Big word: what it's doing (LISTENING, THINKING …)
- Bottom lines: `PASS` / `MISSED: concept`, a seconds counter while you talk
- End: `DONE  Score 3/5  total 15` + `REVIEW: ...`

## 14. The quiz brain
- The **device** keeps score and counts questions; the LLM only grades and talks
- Why: when the model counted, it graded one answer twice and skipped a question
- The LLM replies in strict JSON: intent, verdict, concept, answer, spoken text
- Grading is fair for speech: "TLT server" is read as "TLD server"
- "I don't know" gets "No problem." plus the answer, not a telling-off

## 15. Memory: no repeated questions
- Every question asked on a topic is kept (RAM only, wiped on power-off)
- The device checks each new question against the list; if it's a repeat, it swaps in a fresh one
- Missed questions come back after 10 more questions, once per session
- 40-question limit per topic, then it says so and starts that topic fresh
- Test: 15 questions on DNS, zero repeats

## 16. Compute
- 2 cores at 240 MHz, split on purpose
- Core 0: Wi-Fi and HTTPS calls (each blocks for 1-3 s)
- Core 1: buttons, screen, recording, playback (so a tap always responds instantly)
- On the device: audio gain and volume, WAV parsing, JSON, the repeat check (< 1 ms)
- Heavy AI runs in the cloud

## 17. Memory (RAM)
- 320 KB internal: program 15%, ~215 KB free after 23 turns
- 8 MB PSRAM: 1 MB reply buffer + 1.9 MB recording buffer (60 s)
- Each HTTPS connection needs ~40-50 KB, so only one call at a time
- No crashes or resets across the test sessions

## 18. Bandwidth
- Upload: 32 KB per second of speech (a 4 s answer is 128 KB)
- Download: 48 KB per second of reply audio (160-630 KB per reply)
- ~0.3-1.5 MB per turn, ~2-6 MB per session
- Real bottleneck: Groq free tier = 8,000 tokens/min, ~3,000 per request → ~2-3 turns/min
- The device waits and retries automatically instead of showing an error

## 19. Storage
- 16 MB flash; the firmware uses 1.2 MB (18% of its slot)
- System prompt (3.4 KB) lives inside the firmware
- Nothing saved across power-off, on purpose: a fresh start every time

## 20. Power
- Laptop USB, 5 V in, everything on the 3.3 V regulator
- Amp on 3.3 V: this board's 5V pin is dead over USB
- Volume capped at 75%; above ~80% risks brownouts
- Louder option for later: 5 V amp + capacitor

## 21. Performance
| Step | Time |
|---|---|
| Speech-to-text | 0.8-2.2 s |
| LLM | 1.1-2.6 s |
| Text-to-speech | 1.1-2.6 s |
| Whole turn | 3.3-5.1 s typical |

## 22. Testing
- Every gesture tested on the device: tap, double-tap replay, interrupt, hold to cancel
- Full 5-question sessions to the DONE screen
- 15 questions across 3 sessions: no repeats, a missed question came back
- Laptop simulations to test prompt changes before flashing

## 23. Problems we hit
- No sound: the 5V pin outputs 0 V on this clone, and the capacitor went in backwards → amp moved to 3.3 V
- Silent mic: loose push-fit headers → soldered
- OLED scrambling over long jumper wires → I2C slowed to 100 kHz
- LLM repeating questions and giving away the next answer → device-side check + an `answer` field
- Whisper heard "Quiz me on DNS" as "Excuse me on DNS" → spelling hint

## 24. Limitations
- Needs Wi-Fi and a Groq key: no offline mode
- Free-tier rate limit caps how fast you can answer
- Breadboard and jumper wires, not a finished enclosure
- Memory is gone after a power-off

## 25. What's next
- Enclosure with a big button
- 5 V amp for louder sound
- Optional memory that survives power-off (flash storage)
- Your own notes per subject, so questions come from your syllabus

## 26. Thanks / Q&A
- Live demo: tap, "quiz me on <topic>", answer one right and one wrong
- Questions?
