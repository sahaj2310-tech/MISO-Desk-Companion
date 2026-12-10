# MISO: an affective IoT desk companion on one ESP32-S3

MISO (미소, "smile") is a small desk robot for study spaces. It shows the room's state on an animated face, moves a
pan-tilt head, chirps with a buzzer voice, answers spoken questions (English and Korean) and logs its sensor readings
straight to Cloud Firestore. Everything runs on a single **ESP32-S3 (N16R8)**; a laptop hub and a phone app are optional.

Made by **Sahaj**.

## Features
- Animated face (ILI9341, DMA double-buffered, ~20 fps): 6 moods, one-shot reactions (knock, dizzy, dark, bright, hello,
  too close, loud, fog, heat, stinky) and continuous "ambient" animations that follow the live readings.
- Sensors: DHT11 (temperature, humidity), KY-018 light, MQ-135 air (relative), HC-SR04 distance, KY-002 shock,
  KY-036 touch, INMP441 I2S microphone.
- **Actuation-aware knock detection**: the shock threshold depends on what the head is doing (still / following / gesture),
  and a microphone bang can confirm a borderline knock.
- **Two-stage wake word**: say "MEE-so"; the name is taught once (5 recordings) and matched on the chip with MFCC + DTW,
  then the question goes to Gemini, which also checks that MISO was really addressed.
- Log-scale light detection, sleep in the dark, Telegram alerts, phone web app served by MISO itself (QR code).
- Cloud: MISO writes readings to Firestore with a device key; security rules allow only creating readings.

## Repository layout
| Path | What |
|---|---|
| `miso_bot/` | ESP32-S3 firmware (Arduino core 3.3.x). `app_page.h` = the web app, gzipped (`tools/embed_app.py`). |
| `miso_app.html` | Web app (live dashboard, controls, Ask MISO, history, alerts). |
| `hub/` | Optional laptop hub (FastAPI): Gemini answers, Firestore logging and summaries, alert engine. |
| `tools/` | USB bridge (`servo_bridge.ps1`), app embedding, screenshots, Telegram setup. |
| `start_miso_app.cmd` | Starts the hub and the bridge and opens the app (Windows). |

## Wiring (ESP32-S3 GPIO)
| Part | Pins |
|---|---|
| ILI9341 TFT (SPI) | SCK 12, MOSI 11, MISO 13, CS 10, DC 9, RST 8 |
| Pan / tilt SG90 servos | 1 / 2 (external 5 V) |
| Passive buzzer | 16 |
| DHT11 | 38 |
| Light (KY-018) | 4 (ADC) |
| MQ-135 | 6 via a 10k/10k divider |
| HC-SR04 | TRIG 21, ECHO 47 (through 10k) |
| Touch (KY-036) / Shock (KY-002) | 7 / 39 |
| INMP441 mic (I2S) | SD 40, WS 42, SCK 41, L/R to GND |

## Build and upload
1. Copy `miso_bot/secrets.example.h` to `miso_bot/secrets.h` and fill it in (never commit it).
2. Arduino libraries: Adafruit GFX, Adafruit ILI9341, ArduinoJson, U8g2_for_Adafruit_GFX.
3. Board: ESP32-S3, FQBN `esp32:esp32:esp32s3:FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,PSRAM=opi,CDCOnBoot=default`.
4. After any change to `miso_app.html`, run `python tools/embed_app.py`, then upload.

## Cloud (optional)
- Create a Firebase project with Cloud Firestore and set `MISO_FIREBASE_PROJECT` (firmware) and `FS_PROJECT`
  (`miso_app.html`).
- Hub: set the user environment variables `GEMINI_API_KEY` and `MISO_FIREBASE_KEY` (path to a service-account JSON kept
  outside the repository), then `pip install -r hub/requirements.txt`.
- `python hub/firebase_device_setup.py` installs the security rules (create-only readings with the device key) and tests them.
- Telegram alerts: `python tools/telegram_setup.py`.

## Serial commands (115200 baud)
Moods `n h a s t u`, looks `l r k j c`, blink `b`, head `^pan,tilt;` `!c !y !n !t !x !v !f`, voice `*g *h ...`, speech
`$text;`, volume `%0-3;`, test reactions `&f &h &w &d &k &s &n &b &a &c &o &l`, teach name `E`, talk now `T`,
diagnostics `D` (wiring + Wi-Fi), `F` (frame rate + memory), `K` (shock debug), `W` (voice debug), `?` (state).

## Privacy
No API keys or credentials are stored in this repository. MISO does not store audio: a question is recorded in RAM,
sent to the Gemini API over HTTPS and discarded. The voice debug log stores only match scores.
