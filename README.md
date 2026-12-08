# PrepBud

A one-button study buddy that quizzes you out loud. Tap, say a topic ("quiz me on DNS"),
answer 5 questions, get graded, get a score.

*Put your phone in another room. Tap and get drilled.*

## Hardware
- ESP32-S3 DevKitC-1 (N16R8)
- INMP441 I2S mic, MAX98357A I2S amp + 4 ohm speaker
- SSD1306 0.96" OLED (I2C), one push button

Wiring: see [wiring.html](wiring.html).

## How it works
Mic -> Whisper (speech to text) -> gpt-oss-120b (grades + replies) -> Orpheus (text to speech) -> speaker.
All three run on [Groq](https://groq.com). The device keeps the score and question count.

## Controls
- **Tap:** start / send answer / interrupt
- **Double-tap:** replay last reply
- **Hold:** new session

## Build
1. Copy `firmware/include/secrets.h.example` to `secrets.h` and fill in your Wi-Fi and Groq API key.
2. Open `firmware/` with the [pioarduino](https://github.com/pioarduino/platform-espressif32) extension in VS Code, or run:
   ```
   cd firmware
   pio run -t upload
   ```
