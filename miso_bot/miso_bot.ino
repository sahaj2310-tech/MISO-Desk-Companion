// MISO robot: eyes (2.8" ILI9341) + pan-tilt head (2 servos) + droid voice (passive buzzer)
// Board: ESP32-S3 N16R8.  Libraries: Adafruit ILI9341, Adafruit GFX.  Arduino-ESP32 core 3.x.
// Web app: ../miso_app.html (double-click ../start_miso_app.cmd); phones: http://<MISO's IP>/
//
// Wiring
//   TFT   SCK 12, MOSI 11, MISO 13, CS 10, DC 9, RST 8, VCC + LED 3V3   (touch CS 4 held high)
//   Head  pan servo signal GPIO 17, tilt servo signal GPIO 18, servo power 5 V, shared GND
//   Voice passive buzzer + to GPIO 16 (bare buzzer: through a 100 ohm resistor), - to GND
//
// Serial commands, 115200 baud. Framed commands end with ; or newline.
//   Eyes   n h a s t u  mood: normal happy angry sad tired surprised      b  blink
//          l r k j c    look left / right / up / down / centre            z + -  auto look-around toggle / on / off
//          #RRGGBB;  colour     @x,y;  look (x -60..60, y -45..45)       =w,h,r;  eye width, height, roundness
//   Head   ^pan,tilt;  aim, e.g. ^120,80;        ~deg/s;  head speed
//          !c centre  !t test sweep  !y nod  !n shake  !x relax  !v check servo pulses  !f head follows the eyes on/off
//   Voice  *g hello  *h happy  *s sad  *a angry  *u surprised  *t sleepy  *q question  *y yes  *n no
//          *l laugh  *b babble  *x stop  *v check buzzer signal   (emotes also set the eyes and move the head)
//          $text;   say text in droid language (the same text always makes the same sound)
//          %0-3;    volume (0 = mute)
//   ?      print the state of everything

#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <initializer_list>
#include <algorithm>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"           // the screen: frames go out by DMA while the next one is drawn
#include "soc/io_mux_reg.h"
#include <WiFi.h>                        // only for the Wi-Fi check (command D); the radio stays off otherwise
#include <ESP_I2S.h>                     // INMP441 microphone
#include <WebServer.h>                   // the phone control centre (http://MISO's IP/)
#include <ArduinoJson.h>                 // talking to Gemini when the laptop isn't there
#include "mbedtls/base64.h"              // sending MISO's voice recordings to Gemini
#include "qrcode.h"                      // QR codes for phones (Espressif's QR generator, part of the ESP32 core)
#include "phone_page.h"
#include "app_page.h"                    // the full web app, gzipped (made by tools/embed_app.py)
#include <NetworkClientSecure.h>         // HTTPS to Cloud Firestore (checked with the built-in root certificates)
#include <HTTPClient.h>
#include <time.h>
#include <U8g2_for_Adafruit_GFX.h>       // answers as words on the screen (English + Korean fonts)
#include <Preferences.h>                 // settings kept over a restart (hands-free listening on/off)
// Wi-Fi, device key, AI key, Telegram and Firebase project live in secrets.h next to this sketch (copy
// secrets.example.h, fill it in; it is git-ignored). Without that file MISO runs offline (face, head, sensors, voice).
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef MISO_WIFI_SSID
#define MISO_WIFI_SSID ""
#define MISO_WIFI_PASS ""
#define MISO_DEVICE_KEY ""
#endif
#ifndef MISO_GEMINI_KEY                  // optional Gemini API key: MISO answers questions without the laptop
#define MISO_GEMINI_KEY ""
#endif
#ifndef MISO_TELEGRAM_TOKEN              // Telegram bot for alerts (token + chat id in miso_secrets.h; empty = off)
#define MISO_TELEGRAM_TOKEN ""
#define MISO_TELEGRAM_CHAT ""
#endif
#ifndef MISO_WIFI2_SSID                  // optional second network (e.g. the home router); MISO joins whichever it sees
#define MISO_WIFI2_SSID ""
#define MISO_WIFI2_PASS ""
#endif
const char *WIFI_SSIDS[] = {MISO_WIFI_SSID, MISO_WIFI2_SSID};
const char *WIFI_PASSES[] = {MISO_WIFI_PASS, MISO_WIFI2_PASS};
// Everything MISO prints goes to USB (the laptop) AND into a 32 KB memory log, so a phone on Wi-Fi gets the same
// live stream (data lines + events) as the laptop app: Serial below is this tee, the real port is Serial0.
char *logRing = nullptr;
const uint32_t LOG_SIZE = 32768;
volatile uint32_t logTotal = 0;
portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

class MisoSerial : public Stream {       // (all code inside the class: a free function here would move Arduino's
 public:                                 //  auto-prototypes above the type definitions)
  static void tee(const uint8_t *b, size_t n) {
    if (!logRing || !n) return;
    portENTER_CRITICAL(&logMux);
    uint32_t at = logTotal % LOG_SIZE, first = min((uint32_t)n, LOG_SIZE - at);
    memcpy(logRing + at, b, first);
    if (first < n) memcpy(logRing, b + first, n - first);
    logTotal += n;
    portEXIT_CRITICAL(&logMux);
  }
  void begin(unsigned long baud) { Serial0.begin(baud); }
  size_t setRxBufferSize(size_t n) { return Serial0.setRxBufferSize(n); }
  int available() override { return Serial0.available(); }
  int read() override { return Serial0.read(); }
  int peek() override { return Serial0.peek(); }
  void flush() override { Serial0.flush(); }
  size_t write(uint8_t c) override { tee(&c, 1); return Serial0.write(c); }
  size_t write(const uint8_t *b, size_t n) override { tee(b, n); return Serial0.write(b, n); }
  operator bool() const { return true; }
};
MisoSerial misoSerial;
#undef Serial
#define Serial misoSerial

#ifndef MISO_FIREBASE_PROJECT            // your Firebase project id (Cloud Firestore)
#define MISO_FIREBASE_PROJECT "your-firebase-project-id"
#endif
#define FS_DOCS "projects/" MISO_FIREBASE_PROJECT "/databases/(default)/documents"
const char *FS_COMMIT_URL = "https://firestore.googleapis.com/v1/" FS_DOCS ":commit";

// ================================================================ pins
#define PIN_SCK   12
#define PIN_MOSI  11
#define PIN_MISO  13
#define TFT_CS    10
#define TFT_DC     9
#define TFT_RST    8

const int PAN_PIN = 1;                   // right header (moved from 17/18 on 2026-12-02): pan servo signal
const int TILT_PIN = 2;                  // right header: tilt servo signal (servo power stays on the external 5 V)
const int BUZZER_PIN = 16;
const int TOUCH_PIN = 7;                 // KY-036 touch DO (HIGH when touched)
const int LIGHT_PIN = 4;                 // KY-018 photoresistor (analog)
const int MQ135_PIN = 6;                 // MQ-135 AO through a 10k/10k divider (analog)
const int SHOCK_PIN = 39;                // KY-002 shock
const int DHT_PIN = 38;                  // DHT11
const int US_TRIG = 21, US_ECHO = 47;    // HC-SR04 (ECHO through 10k), as wired by the team
const bool DARK_IS_HIGH = true;          // KY-018: covering it raises the voltage (flip if dark/bright are swapped)
const int MIC_SCK = 41, MIC_WS = 42, MIC_SD = 40;   // INMP441 I2S microphone (VDD 3V3, L/R to GND)

// LEDC channels: 0 and 1 share timer 0 (servos, 50 Hz); channel 2 has timer 1 to itself, so the
// buzzer can change pitch without disturbing the servo pulses.
const int PAN_CH = 0, TILT_CH = 1, BUZZER_CH = 2;
const ledc_timer_t BUZZER_TIMER = LEDC_TIMER_1;
const uint8_t BUZZER_BITS = 10;
const bool BUZZER_ACTIVE_LOW = false;   // set true only for a buzzer module that sounds when its input is LOW

// ================================================================ types (kept above all functions for Arduino's auto-prototypes)
// Animation runs on TIME, not frames: gK = how many "nominal 50 ms frames" passed since the last frame. So the face
// moves at the same speed whether a frame took 30 ms or 90 ms (Wi-Fi, AI and web work on the other core vary it).
float gK = 1.0f;

struct Smooth {                          // a value that eases toward its target
  float cur, target, speed;              // speed = share of the remaining distance covered per 50 ms
  void step() { cur += (target - cur) * (1.0f - powf(1.0f - speed, gK)); }
};

struct Spring {                          // follows its target with a small overshoot, like a real eye flick
  float cur, vel, target, k, damp;
  void step() { vel += (target - cur) * k * gK; vel *= powf(damp, gK); cur += vel * gK; }
};

enum Mood { NORMAL, HAPPY, ANGRY, SAD, TIRED, SURPRISED };

struct Axis {                            // one servo
  const char *name;
  int pin;
  float minDeg, maxDeg, centerDeg;
  bool invert;
  float pos, from, to;
  int lastUs;
  bool on;
};

struct Step { float pan, tilt, dps; uint16_t holdMs; };      // one step of a head gesture

struct IdleEv { uint32_t at; uint8_t op; int16_t a, b; };    // one timed step of an idle activity
struct AiQuestion { uint32_t id; char q[402]; };   // a phone's question for MISO's own AI
struct HistPt { uint32_t ts; float t, h, light, air, dist, noise; uint32_t knocks; };   // one 30-s reading in memory
struct MAlert {                          // one alert from MISO's own check (phone app, no laptop)
  uint32_t id; uint8_t rule; const char *kind, *level, *sensor;
  char title[48]; char msg[160]; uint32_t started, ended; bool active, acked;
};
struct CloudReading {                    // one 30-s reading waiting for the cloud (NaN / -1 = no value)
  time_t ts; float t, h, light, air, dist, noise, noisePk; uint32_t knocks, touches; uint8_t mood, fx; bool asleep; int8_t rssi;
};
enum : uint8_t { OP_MOOD, OP_LOOK, OP_BLINK, OP_WINK, OP_MOUTH, OP_END };

// Sensor reactions (screen effects)
enum : uint8_t { FX_NONE, FX_FOG, FX_FIRE, FX_HOT, FX_DIZZY, FX_KNOCK, FX_STINKY, FX_DARK, FX_BRIGHT, FX_HELLO, FX_TOOCLOSE, FX_KO, FX_LOUD, FX_COUNT };

// Hands-free voice: waiting for "MISO" -> someone talks -> Gemini checks the first second for the name -> listening face
// while the question is recorded -> thinking -> the answer comes out as words on the screen -> waiting again
enum : uint8_t { VS_WAIT, VS_HEAR, VS_CHECK, VS_LISTEN, VS_THINK, VS_ANSWER };
struct SubWord { uint16_t off; uint8_t len, line; int16_t x, w; uint32_t at; };   // one word of an answer on the screen

enum : uint8_t { GLIDE, ARC, EASE_OUT, EASE_IN };            // pitch shapes of a chirp
struct Syl { uint16_t f0, f1, ms; uint8_t shape, wob, wobHz; uint16_t gen; };   // one chirp (f0 = 0: silence)
struct TSyl { float f0, f1; uint16_t ms; uint8_t shape, wob; uint16_t gap; };   // chirp planned from text

// ================================================================ eyes
Adafruit_ILI9341 tft(&SPI, TFT_DC, TFT_CS, TFT_RST);
GFXcanvas16 *canvas = nullptr;           // the frame being drawn (in PSRAM) -> no flicker
GFXcanvas16 *cvs[2] = {nullptr, nullptr};   // two frames take turns: one is drawn while the other goes to the screen

const int SCREEN_W = 320, SCREEN_H = 240;
const int DEFAULT_W = 88, DEFAULT_H = 100, DEFAULT_R = 28, EYE_GAP = 56;
const int LEFT_CX = SCREEN_W / 2 - EYE_GAP / 2 - DEFAULT_W / 2;
const int RIGHT_CX = SCREEN_W / 2 + EYE_GAP / 2 + DEFAULT_W / 2;
const int EYE_CY = 96;                   // eyes sit a little high to leave room for the mouth
const int MOUTH_CY = 196;

uint32_t colorHex = 0x00DCFF;            // the chosen eye colour; each mood tints it
int baseW = DEFAULT_W, baseH = DEFAULT_H, eyeRadius = DEFAULT_R;

Spring lookX {0, 0, 0, 0.16f, 0.62f}, lookY {0, 0, 0, 0.16f, 0.62f};
Smooth colR {0x00, 0x00, 0.12f}, colG {0xDC, 0xDC, 0.12f}, colB {0xFF, 0xFF, 0.12f};   // colour fades between moods
Smooth mSmile {0.3f, 0.3f, 0.15f}, mOpen {0, 0, 0.2f}, mWidth {46, 46, 0.15f};        // mouth shape
Smooth microX {0, 0, 0.10f}, microY {0, 0, 0.10f};   // tiny eye drift so the face never looks frozen (glides, no jumps)
Smooth eyeW {DEFAULT_W, DEFAULT_W, 0.2f}, eyeH {DEFAULT_H, DEFAULT_H, 0.2f};
Smooth openness {1, 1, 0.55f};
Smooth lidTired {0, 0, 0.2f}, lidAngry {0, 0, 0.2f}, lidSad {0, 0, 0.2f}, lidHappy {0, 0, 0.2f};
Smooth talk {0, 0, 0.35f};               // bounce of the eyes on every chirp

const char *MOOD_NAMES[] = {"normal", "happy", "angry", "sad", "tired", "surprised"};
Mood currentMood = NORMAL;
Mood homeMood = NORMAL;                  // the face chosen by touching; reactions return to it
uint32_t moodPopAt = 0;                  // a quick squash-and-bounce when the face changes

bool autoMode = true;
bool blinking = false;
int pendingBlinks = 0;
unsigned long blinkStart = 0, nextBlink = 0, nextLook = 0, nextMood = 0;

// ================================================================ head
const uint32_t SERVO_HZ = 50;
const uint8_t SERVO_BITS = 14;           // 16384 steps per 20 ms
const uint32_t SERVO_PERIOD_US = 1000000UL / SERVO_HZ;
const int US_AT_0 = 500, US_AT_180 = 2400;

const float PAN_MIN = 10, PAN_MAX = 170, PAN_CENTER = 90;     // soft limits in degrees
const float TILT_MIN = 30, TILT_MAX = 150, TILT_CENTER = 90;
const bool PAN_INVERT = false, TILT_INVERT = false;

Axis pan  = {"pan",  PAN_PIN,  PAN_MIN,  PAN_MAX,  PAN_CENTER,  PAN_INVERT,  PAN_CENTER,  PAN_CENTER,  PAN_CENTER,  -1, false};
Axis tilt = {"tilt", TILT_PIN, TILT_MIN, TILT_MAX, TILT_CENTER, TILT_INVERT, TILT_CENTER, TILT_CENTER, TILT_CENTER, -1, false};

float headSpeed = 90;                    // peak degrees per second
bool headMoving = false, headQuiet = false, headFollow = true;   // the head turns to where the eyes look (!f toggles)
uint32_t moveStartMs = 0, moveDurMs = 0;
Step seq[12];
int seqLen = 0, seqPos = 0;
uint16_t pendingHold = 0;
uint32_t holdUntil = 0;

// ================================================================ voice
QueueHandle_t voiceQ = nullptr;
volatile uint16_t voiceGen = 0;          // bumped to cut off whatever is playing
volatile bool voiceBusy = false;
volatile uint32_t sylCount = 0;          // counts chirps, so the eyes can bounce with each one
volatile uint8_t volume = 2;
const float VOLUME_AMP[] = {0.0f, 0.3f, 0.6f, 1.0f};
uint32_t phraseMs = 0;                   // length of the phrase being queued
uint32_t lastFreq = 0;                   // used only by the voice task

// ================================================================ idle activities
bool idleOn = true;                      // toggle with i
uint32_t nextIdle = 15000, lastUserCmd = 0;
IdleEv idleQ[16];
int idleN = 0;
Mood idlePrevMood = NORMAL;
Smooth winkL {0, 0, 0.45f};              // closes only the left eye

// ================================================================ touch
uint32_t touchCount = 0;

// ================================================================ room sensors + reactions
volatile int lightMv = -1, mqMv = -1;    // read on core 0; -1 = nothing connected
volatile uint32_t shockEdges = 0;
float tempC = NAN, humid = NAN, distCm = NAN;
float tempBase = NAN, humBase = NAN, lightBase = NAN, mqBase = NAN;   // the recent "normal" level of each sensor
uint32_t knocks = 0;
uint8_t fx = FX_NONE;                    // reaction playing now
uint32_t fxStart = 0, fxDur = 0;
uint32_t fxLast[FX_COUNT];               // for cooldowns
const char *FX_NAMES[] = {"none", "fog", "fire", "hot", "dizzy", "knock", "stinky", "dark", "bright", "hello", "too close", "knocked out", "loud"};
// (knock 0.25 s and dizzy 2.5 s: every knock you make gets a reaction; longer ones made knocks look ignored)
const uint32_t FX_COOLDOWN[] = {0, 30000, 30000, 120000, 2500, 250, 60000, 20000, 20000, 15000, 8000, 3000, 8000};
Smooth crossEye {0, 0, 0.2f};            // cross-eyed when something is very close

// Continuous, sensor-synced visuals: each is 0..1, follows the live reading and fades smoothly (about 1 s)
Smooth ambFog {0, 0, 0.05f}, ambFire {0, 0, 0.05f}, ambHot {0, 0, 0.04f}, ambCold {0, 0, 0.04f};
Smooth ambDark {0, 0, 0.06f}, ambAir {0, 0, 0.04f}, ambNear {0, 0, 0.08f}, ambNoise {0, 0, 0.06f};
Smooth closeK {0, 0, 0.18f};             // someone very close (< 20 cm): big crossed eyes, flashing border, distance
uint32_t closeUntil = 0;
float humSteady = NAN;                   // humidity, median of the last 3 readings (one DHT11 glitch can't fake fog)
// microphone (written by the mic task on core 0)
volatile float noiseDb = NAN, noisePeak = NAN;   // room loudness over the last 0.5 s, about dB SPL (average, loudest 25 ms)
volatile float micBg = NAN;              // the quiet background level
volatile bool micOk = false;             // the mic is sending a real signal
volatile int micChannel = 0;             // 0 = left (L/R to GND), 1 = right (picked automatically)
volatile uint32_t micLoudAt = 0;         // time of the last sudden loud sound (clap, bang)
volatile uint32_t userTalkAt = 0;        // last time someone made a sound close to MISO (sensor reactions wait)
volatile float micLoudDb = 0;
// hands-free voice (see VS_...): only the first second of what people say goes to Gemini, to check for the name;
// the whole question goes only after "MISO" was heard
volatile bool listenOn = false;          // ALWAYS on (Sahaj's choice 2026-12-10) when MISO has its AI key; V can only switch it on
volatile uint8_t voiceState = VS_WAIT;
volatile uint32_t voiceStateAt = 0;
int32_t *clipBuf = nullptr;              // the recording at 8 kHz (PSRAM)
const int CLIP_MAX = 8000 * 10;          // at most 10 s
volatile int clipLen = 0, wakeLen = 0;   // samples recorded / samples sent for the name check
volatile uint8_t micReq = 0;             // mic task -> AI task: 1 = check for the name, 2 = answer the question
volatile int8_t wakeResult = -1;         // AI task -> mic task: -1 waiting, 0 = not for MISO, 1 = MISO was called
volatile float micLevel = 0;             // how loud the speaker is right now (0..1): the listening face follows it
volatile bool micHold = false;           // the loop: MISO is speaking / showing an answer, don't record
volatile bool listenGaveUp = false;      // "MISO" but no question followed
volatile uint32_t micRestUntil = 0;      // a short pause before listening again
volatile int8_t enrollStep = -1;         // teaching the name (command E): -1 no, 0-4 = waiting for recording n
volatile uint8_t enrollFeedback = 0;     // mic task -> loop: 1 got one, 2 try again, 3 all learned, 4 gave up
volatile bool enrollReq = false, touchTalkReq = false, wakeTouch = false;   // wakeTouch: the head was tapped to talk
uint32_t uiListenUntil = 0, uiThinkUntil = 0;   // listening / thinking faces asked for by the laptop app or the AI hub
uint32_t waveStart = 0;                  // a hand waves on the screen ("MISO, say hi")
bool shockDebug = false;                 // command K: print the contacts of every shake (for tuning)
int SHOCK_NEED_FOLLOW = 3, SHOCK_NEED_GESTURE = 14;   // contacts within 0.2 s that count as a knock while the head moves
uint32_t lastKnockAt = 0, lastShockAt = 0;   // last counted knock / last time the shock spring moved at all
uint32_t knockAt[3] = {0, 0, 0};         // the last 3 knocks (3 within 2 s = shaken -> dizzy)
float eyeSquint = 0;                     // 0..1: the eyes squeeze to a slit (too bright!)
uint32_t frN = 0, frSum = 0, frMax = 0, frPush = 0, frSince = 0;   // frame timing (command F)
volatile bool shotReq = false;           // command S: send the next frame to the laptop (tools/screenshot.py)
Preferences prefs;
// talking text (an answer comes out of MISO's mouth as words, see subtitleSet)
U8G2_FOR_ADAFRUIT_GFX u8f;
char subText[600];
SubWord subW[140];
int subN = 0, subShown = 0;
bool subActive = false, subKo = false, subSpoken = false;
uint32_t subSetAt = 0, subStart = 0, subEndAt = 0, subTotalMs = 1, wordPopAt = 0;
float subScale = 1.0f;
Smooth subK {0, 0, 0.2f}, subScroll {0, 0, 0.22f}, listenK {0, 0, 0.25f}, thinkK {0, 0, 0.25f};
const int SUB_TOP = 122, SUB_LH = 22, SUB_LINES = 5, SUB_W = 300;
float lightRef = NAN, mqRef = NAN;       // the room's long-term normal light / air (follow slow daylight / drift)
bool asleep = false;                     // MISO sleeps when the room stays dark, wakes when the light returns
uint32_t darkSince = 0;

// KY-002: a knock makes the spring move and the line leave its resting level for a moment. The resting level is
// learned (HIGH with the pull-up; LOW if the module is wired the other way or its spring rests closed), so both
// wirings work. A real spring touch lasts well over 150 us; an electrical blip (servo PWM, Wi-Fi) is shorter: ignored.
// Shaking it hard can make thousands of edges a second; this interrupt runs on the same core as the face, so after
// 60 edges in one frame it pauses itself for ~40 ms (counted as a contact) and the face keeps drawing.
// A light tap makes only very short touches (< 150 us), which were thrown away (the D check counted twice as many
// "blips" as contacts): now 6+ edges within 8 ms (the spring ringing) also count as a contact. The servo pulses come
// in pairs every 20 ms, so they never make 6 edges that close together.
volatile uint32_t shockContacts = 0, shockFallUs = 0, shockBurst = 0, shockLastUs = 0, shockRun = 0;
volatile uint8_t shockIdle = 1;
volatile bool shockMuted = false;
void IRAM_ATTR onShock() {
  uint32_t t = micros();
  shockEdges++;
  if (++shockBurst > 60) {
    gpio_intr_disable((gpio_num_t)SHOCK_PIN);
    shockMuted = true; shockContacts++; shockFallUs = 0;
    return;
  }
  if (t - shockLastUs < 8000) { if (++shockRun == 6) shockContacts++; } else shockRun = 1;   // a ringing spring
  shockLastUs = t;
  if (digitalRead(SHOCK_PIN) != shockIdle) shockFallUs = t;                        // left the resting level
  else if (shockFallUs && t - shockFallUs >= 150) { shockContacts++; shockFallUs = 0; }   // back after a real touch
}

// ================================================================ screen output: DMA in the background
// The whole frame (320 x 240 x 2 = 150 KB) used to go out with the CPU waiting: 61 ms of every 76 ms frame (12 fps).
// Now the loop hands a finished frame to this task and draws the next one into the other canvas meanwhile. The task
// swaps the bytes (the ILI9341 wants the high byte first) into two 24-line buffers in internal RAM and queues them to
// the ESP-IDF SPI driver, which sends them by DMA (same 26.7 MHz clock as before).
spi_device_handle_t lcdDev = nullptr;
SemaphoreHandle_t lcdGo = nullptr, lcdDone = nullptr;
const uint16_t *volatile lcdSrc = nullptr;
const int LCD_LINES = 6;                 // 2 x 3.8 KB of internal RAM (TLS connections need the rest)
uint32_t *lcdBuf[2] = {nullptr, nullptr};

void IRAM_ATTR lcdPreCb(spi_transaction_t *t) { gpio_set_level((gpio_num_t)TFT_DC, (int)(intptr_t)t->user); }

void lcdSend(bool data, const uint8_t *b, int n) {   // up to 4 bytes, the CPU waits (commands)
  spi_transaction_t t = {};
  t.length = n * 8; t.flags = SPI_TRANS_USE_TXDATA; t.user = (void *)(intptr_t)(data ? 1 : 0);
  memcpy(t.tx_data, b, n);
  spi_device_polling_transmit(lcdDev, &t);
}

void lcdTask(void *) {
  static spi_transaction_t tr[2];
  const int per = SCREEN_W * LCD_LINES / 2, chunks = SCREEN_H / LCD_LINES;   // 32-bit words per chunk (2 pixels each)
  for (;;) {
    xSemaphoreTake(lcdGo, portMAX_DELAY);
    const uint32_t *src = (const uint32_t *)lcdSrc;
    const uint8_t ca[] = {0x2A}, cx[] = {0, 0, (SCREEN_W - 1) >> 8, (SCREEN_W - 1) & 0xFF};
    const uint8_t pa[] = {0x2B}, py[] = {0, 0, (SCREEN_H - 1) >> 8, (SCREEN_H - 1) & 0xFF}, wr[] = {0x2C};
    lcdSend(false, ca, 1); lcdSend(true, cx, 4); lcdSend(false, pa, 1); lcdSend(true, py, 4); lcdSend(false, wr, 1);
    spi_transaction_t *rt;
    for (int c = 0; c < chunks; c++) {
      if (c >= 2) spi_device_get_trans_result(lcdDev, &rt, portMAX_DELAY);   // that buffer is free again
      uint32_t *b = lcdBuf[c & 1];
      const uint32_t *p = src + c * per;
      for (int i = 0; i < per; i++) { uint32_t v = p[i]; b[i] = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); }
      spi_transaction_t &t = tr[c & 1];
      memset(&t, 0, sizeof t);
      t.length = per * 32; t.tx_buffer = b; t.user = (void *)1;
      spi_device_queue_trans(lcdDev, &t, portMAX_DELAY);
    }
    for (int k = 0; k < 2; k++) spi_device_get_trans_result(lcdDev, &rt, portMAX_DELAY);
    xSemaphoreGive(lcdDone);
  }
}

bool lcdDmaInit() {                      // after tft.begin(): the Adafruit driver set the screen up, DMA takes over
  cvs[1] = new GFXcanvas16(SCREEN_W, SCREEN_H);
  lcdBuf[0] = (uint32_t *)heap_caps_malloc(SCREEN_W * LCD_LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  lcdBuf[1] = (uint32_t *)heap_caps_malloc(SCREEN_W * LCD_LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!cvs[1] || !cvs[1]->getBuffer() || !lcdBuf[0] || !lcdBuf[1]) return false;
  SPI.end();
  spi_bus_config_t bc = {};
  bc.mosi_io_num = PIN_MOSI; bc.miso_io_num = -1; bc.sclk_io_num = PIN_SCK; bc.quadwp_io_num = -1; bc.quadhd_io_num = -1;
  bc.max_transfer_sz = SCREEN_W * LCD_LINES * 2 + 16;
  if (spi_bus_initialize(SPI2_HOST, &bc, SPI_DMA_CH_AUTO) != ESP_OK) { SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI); return false; }
  spi_device_interface_config_t dc = {};
  dc.clock_speed_hz = 26666667; dc.mode = 0; dc.spics_io_num = TFT_CS; dc.queue_size = 4; dc.pre_cb = lcdPreCb;
  if (spi_bus_add_device(SPI2_HOST, &dc, &lcdDev) != ESP_OK) {
    lcdDev = nullptr; spi_bus_free(SPI2_HOST); SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI); return false;
  }
  pinMode(TFT_DC, OUTPUT);
  lcdGo = xSemaphoreCreateBinary(); lcdDone = xSemaphoreCreateBinary();
  xSemaphoreGive(lcdDone);
  xTaskCreatePinnedToCore(lcdTask, "lcd", 3072, nullptr, 3, nullptr, 1);
  return true;
}

void lcdShow() {                         // the frame in `canvas` is finished: show it, and draw the next into the other one
  if (!lcdDev) { tft.drawRGBBitmap(0, 0, canvas->getBuffer(), SCREEN_W, SCREEN_H); return; }
  xSemaphoreTake(lcdDone, portMAX_DELAY);   // (the previous frame is usually out already)
  lcdSrc = canvas->getBuffer();
  xSemaphoreGive(lcdGo);
  canvas = canvas == cvs[0] ? cvs[1] : cvs[0];
  u8f.begin(*canvas);
}

// HC-SR04: the echo pulse is timed by this interrupt, so the face never waits for it
volatile uint32_t echoRise = 0, echoUs = 0;
void IRAM_ATTR onEcho() {
  uint32_t t = micros();
  if (gpio_get_level((gpio_num_t)US_ECHO)) echoRise = t;
  else if (echoRise) { echoUs = t - echoRise; echoRise = 0; }
}

// ================================================================ eyes: state
void applyShape() {
  bool big = (currentMood == SURPRISED);
  eyeW.target = constrain(baseW + (big ? 16 : 0), 20, 150);
  eyeH.target = constrain(baseH + (big ? 20 : 0), 20, 220);
}

// Every mood has its own colour (normal uses the chosen colour); it fades smoothly every frame
uint32_t colorHoldUntil = 0;             // a colour picked in the app / by the AI shows on every mood for 60 s
bool tempColor = false;                  // the AI's colour is temporary: the old colour comes back afterwards
uint32_t savedColor = 0;

void updateColorTarget() {
  uint32_t tint = colorHex;
  float amt = 0, dim = 1;
  if (millis() < colorHoldUntil) {}      // keep the picked colour, whatever the mood
  else switch (currentMood) {
    case HAPPY:     tint = 0xFFD23F; amt = 1.0f; break;   // sunny yellow
    case SURPRISED: tint = 0xFF5FD2; amt = 1.0f; break;   // pink
    case SAD:       tint = 0x3D6BFF; amt = 1.0f; break;   // blue
    case ANGRY:     tint = 0xFF2D2D; amt = 1.0f; break;   // red
    case TIRED:     tint = 0xA67CFF; amt = 1.0f; dim = 0.8f; break;   // soft purple, a bit dimmer
    default: break;                                      // normal: the chosen colour (cyan by default)
  }
  float r = (colorHex >> 16) & 0xFF, g = (colorHex >> 8) & 0xFF, b = colorHex & 0xFF;
  colR.target = (r + (((tint >> 16) & 0xFF) - r) * amt) * dim;
  colG.target = (g + (((tint >> 8) & 0xFF) - g) * amt) * dim;
  colB.target = (b + ((tint & 0xFF) - b) * amt) * dim;
}

void setMouth(float smile, float open, float width) {
  mSmile.target = smile; mOpen.target = open; mWidth.target = width;
}

void setMood(Mood m) {
  if (m != currentMood) moodPopAt = millis();
  currentMood = m;
  lidTired.target = (m == TIRED) ? 1 : 0;
  lidAngry.target = (m == ANGRY) ? 1 : 0;
  lidSad.target   = (m == SAD) ? 1 : 0;
  lidHappy.target = (m == HAPPY) ? 1 : 0;
  applyShape();
  if (m == TIRED || m == SAD) lookY.target = 18;
  switch (m) {                           // smile (-1 frown .. 1 smile), open (0..1), width (px)
    case HAPPY:     setMouth(0.9f, 0.35f, 64); break;
    case ANGRY:     setMouth(-0.55f, 0.0f, 40); break;
    case SAD:       setMouth(-0.8f, 0.0f, 44); break;
    case TIRED:     setMouth(-0.05f, 0.08f, 28); break;
    case SURPRISED: setMouth(0.0f, 1.0f, 30); break;
    default:        setMouth(0.3f, 0.0f, 46); break;
  }
  updateColorTarget();
  Serial.printf("Mood: %s\n", MOOD_NAMES[m]);
}

void setAuto(bool on) {
  autoMode = on;
  Serial.printf("Auto mode: %s\n", on ? "ON" : "OFF");
}

void manualControl() {
  if (autoMode) setAuto(false);
}

void setColor(uint32_t hex) {
  colorHex = hex & 0xFFFFFF;
  updateColorTarget();
  Serial.printf("Color: #%06lX\n", (unsigned long)colorHex);
}

void blink(int times) { pendingBlinks = times; }

void look(float x, float y) {
  lookX.target = constrain(x, -60, 60);
  lookY.target = constrain(y, -35, 28);  // keeps the eyes clear of the mouth
}

// ================================================================ eyes: drawing
uint16_t rgb(float r, float g, float b) {
  return tft.color565(constrain((int)r, 0, 255), constrain((int)g, 0, 255), constrain((int)b, 0, 255));
}

void drawEye(int cx, int cy, bool isLeft, uint16_t col, uint16_t glow, float breathe) {
  float shut = 1.0f - openness.cur;      // 0 = open, 1 = closed: a blink squashes and widens the eye
  int w = (int)(eyeW.cur * breathe * (1.0f + 0.04f * talk.cur + 0.14f * shut));
  int h = (int)(eyeH.cur * breathe * openness.cur * (1.0f - 0.10f * talk.cur));
  // cartoon feel: stretch in the direction the eye is flicking, and pop when the face changes
  float vx = fabsf(lookX.vel), vy = fabsf(lookY.vel);
  float e = (millis() - moodPopAt) / 380.0f;
  float pop = (e < 1.0f) ? sinf(e * PI) * (1.0f - e) * 0.32f : 0.0f;
  float sx = 1.0f + min(0.22f, vx * 0.035f) - min(0.10f, vy * 0.015f) + pop;
  float sy = 1.0f + min(0.22f, vy * 0.035f) - min(0.10f, vx * 0.015f) - pop * 0.6f;
  w = (int)(w * sx);
  h = (int)(h * sy);
  if (isLeft) h = (int)(h * (1.0f - 0.92f * winkL.cur));
  h = (int)(h * (1.0f - eyeSquint));     // too bright: the eyes squeeze to a slit
  if (h < 6) h = 6;
  int r = min(eyeRadius, min(w, h) / 2);
  int x = cx - w / 2;
  int y = cy - h / 2;
  const uint16_t K = ILI9341_BLACK;

  canvas->fillRoundRect(x - 5, y - 5, w + 10, h + 10, r + 5, glow);   // soft glow ring
  canvas->fillRoundRect(x, y, w, h, r, col);
  if (h > 28) {                          // two white sparkles make the eyes look alive
    canvas->fillCircle(x + (int)(w * 0.30f), y + (int)(h * 0.26f), max(3, w / 11), ILI9341_WHITE);
    canvas->fillCircle(x + (int)(w * 0.47f), y + (int)(h * 0.43f), max(2, w / 28), ILI9341_WHITE);
  }

  // Eyelids are black shapes drawn over the eye (6 px wider so they also cover the glow)
  if (lidTired.cur > 0.02f) {
    canvas->fillRect(x - 6, y - 6, w + 12, (int)(h * 0.45f * lidTired.cur) + 6, K);
  }
  if (lidAngry.cur > 0.02f) {            // inner corners pulled down
    int drop = (int)(h * 0.5f * lidAngry.cur);
    int innerX = isLeft ? x + w + 6 : x - 6;
    canvas->fillTriangle(x - 6, y - 6, x + w + 6, y - 6, innerX, y + drop, K);
  }
  if (lidSad.cur > 0.02f) {              // outer corners pulled down
    int drop = (int)(h * 0.5f * lidSad.cur);
    int outerX = isLeft ? x - 6 : x + w + 6;
    canvas->fillTriangle(x - 6, y - 6, x + w + 6, y - 6, outerX, y + drop, K);
  }
  if (lidHappy.cur > 0.02f) {            // rounded cut from below -> "^" shaped eyes
    int top = y + h - (int)(h * 0.55f * lidHappy.cur);
    int bw = w + 20;
    canvas->fillRoundRect(x - 10, top, bw, h + 6, min(bw / 2, h / 2), K);
  }
}

// Mouth: a thick curve that can open. smile -1..1 bends it, open 0..1 opens it, and it opens on every chirp.
void drawMouth(int cx, int cy, uint16_t col, uint16_t inner) {
  float W = mWidth.cur, smile = mSmile.cur;
  float open = max(mOpen.cur, talk.cur * 0.75f);
  const float T = 7, DEPTH = 16, OPEN_H = 28;
  if (currentMood == ANGRY) cy += random(-1, 2);   // a little tremble
  int half = (int)(W / 2);
  for (int pass = 0; pass < 2; pass++) {           // pass 0: the mouth, pass 1: the dark inside
    float pad = pass ? T : 0;
    for (int dx = -half; dx <= half; dx++) {
      float u = dx / (W / 2.0f);
      float env = sqrtf(max(0.0f, 1.0f - u * u));
      float yc = cy + smile * DEPTH * (0.5f - u * u);   // smile: corners up, middle down
      float top = yc - OPEN_H * open * env * 0.35f - T / 2 + pad;
      float bot = yc + OPEN_H * open * env * 0.65f + T / 2 - pad;
      if (pass && (open < 0.15f || abs(dx) > half - T)) continue;
      if (bot > top) canvas->drawFastVLine(cx + dx, (int)top, (int)(bot - top) + 1, pass ? inner : col);
    }
  }
  float yEnd = cy + smile * DEPTH * -0.5f;         // round the two corners
  canvas->fillCircle(cx - half, (int)yEnd, (int)(T / 2), col);
  canvas->fillCircle(cx + half, (int)yEnd, (int)(T / 2), col);
}

// ================================================================ eyes: behaviour
void autoBehaviour(unsigned long now) {
  if (now > nextBlink) {
    blink(random(100) < 20 ? 2 : 1);     // sometimes a double blink
    nextBlink = now + random(2000, 5500);
  }
  if (now > nextLook) {
    int contact = ambNear.cur > 0.4f ? 80 : 35;   // someone in front: mostly eye contact
    if (random(100) < contact) look(0, ambNear.cur > 0.4f ? -6 : 0);
    else look(random(-50, 51), random(-35, 36));
    nextLook = now + random(1200, 4000);
  }
  if (now > nextMood && !idleOn) {       // random moods only when idle activities are off
    Mood m = random(100) < 50 ? NORMAL : (Mood)random(1, 6);
    setMood(m);
    nextMood = now + random(5000, 11000);
  }
}

void updateBlink(unsigned long now) {
  if (!blinking && pendingBlinks > 0) {
    blinking = true;
    blinkStart = now;
    openness.target = 0;
  }
  if (blinking && now - blinkStart > 110) {
    openness.target = asleep ? 0.15f : 1;   // asleep: the eyes stay almost shut
    if (now - blinkStart > 220) {        // eye re-opened, ready for the next one
      blinking = false;
      pendingBlinks--;
    }
  }
}

// ================================================================ head: servo output
uint32_t usToDuty(int us) {
  return (uint32_t)(((uint64_t)us << SERVO_BITS) / SERVO_PERIOD_US);
}

void writeAxis(Axis &a) {
  float deg = a.invert ? 180.0f - a.pos : a.pos;
  int us = US_AT_0 + (int)lroundf(deg * (US_AT_180 - US_AT_0) / 180.0f);
  if (a.on && us == a.lastUs) return;
  ledcWrite(a.pin, usToDuty(us));
  a.lastUs = us;
  a.on = true;
}

void relaxAxis(Axis &a) {
  ledcWrite(a.pin, 0);                   // no pulses: the servo goes limp
  a.on = false;
  a.lastUs = -1;
}

// Self-check: read the pin back while LEDC drives it and measure the real pulse (proves the ESP32 side only)
bool waitLevel(int pin, int level, uint32_t startUs) {
  while (gpio_get_level((gpio_num_t)pin) != level)
    if (micros() - startUs > 60000) return false;
  return true;
}

void checkPulses(Axis &a) {
  PIN_INPUT_ENABLE(IO_MUX_GPIO0_REG + a.pin * 4);
  for (int i = 0; i < 2; i++) {
    uint32_t t0 = micros();
    if (!waitLevel(a.pin, 0, t0)) { Serial.printf("%s GPIO %d: stuck HIGH, no pulses\n", a.name, a.pin); return; }
    if (!waitLevel(a.pin, 1, t0)) { Serial.printf("%s GPIO %d: stuck LOW, no pulses%s\n", a.name, a.pin, a.on ? "" : " (relaxed)"); return; }
    uint32_t rise = micros();
    if (!waitLevel(a.pin, 0, t0)) { Serial.printf("%s GPIO %d: stuck HIGH after a rise\n", a.name, a.pin); return; }
    uint32_t fall = micros();
    if (!waitLevel(a.pin, 1, t0)) { Serial.printf("%s GPIO %d: only one pulse seen\n", a.name, a.pin); return; }
    uint32_t next = micros();
    Serial.printf("%s GPIO %d: measured pulse %lu us every %lu us (expected %d us every %lu us)\n",
                  a.name, a.pin, (unsigned long)(fall - rise), (unsigned long)(next - rise), a.lastUs, (unsigned long)SERVO_PERIOD_US);
  }
}

// ================================================================ head: smooth moves and gestures
void headStart(float p, float t, float dps) {
  p = constrain(p, pan.minDeg, pan.maxDeg);
  t = constrain(t, tilt.minDeg, tilt.maxDeg);
  pan.from = pan.pos;   pan.to = p;
  tilt.from = tilt.pos; tilt.to = t;
  float dist = max(fabsf(p - pan.pos), fabsf(t - tilt.pos));
  moveDurMs = (uint32_t)(1.5f * dist / dps * 1000.0f);   // smoothstep peaks at 1.5x its average speed
  if (moveDurMs < 40) moveDurMs = 40;
  moveStartMs = millis();
  headMoving = true;
}

void headMoveTo(float p, float t) {      // a single move cancels any running gesture
  seqLen = 0; seqPos = 0; headQuiet = false;
  headStart(p, t, headSpeed);
}

// Gestures are written small; they play 1.8x bigger (and 1.5x faster, so the rhythm stays) around their resting point
// (the last step), so a nod or a shake is clearly visible from across a table.
const float GESTURE_GAIN = 1.8f, GESTURE_SPEED = 1.5f;
void headGesture(std::initializer_list<Step> steps) {
  int n = 0;
  for (const Step &s : steps) if (n < 12) seq[n++] = s;
  if (n) {
    float bp = seq[n - 1].pan, bt = seq[n - 1].tilt;
    for (int i = 0; i < n; i++) {
      seq[i].pan = bp + (seq[i].pan - bp) * GESTURE_GAIN;
      seq[i].tilt = bt + (seq[i].tilt - bt) * GESTURE_GAIN;
      if (seq[i].dps > 0) seq[i].dps *= GESTURE_SPEED;
    }
  }
  seqLen = n; seqPos = 0;
  holdUntil = millis();
  headMoving = false;
  headQuiet = false;
}

void headUpdate() {
  if (headMoving) {
    float u = (millis() - moveStartMs) / (float)moveDurMs;
    if (u >= 1.0f) { u = 1.0f; headMoving = false; }
    float e = u * u * (3.0f - 2.0f * u);
    pan.pos = pan.from + (pan.to - pan.from) * e;
    tilt.pos = tilt.from + (tilt.to - tilt.from) * e;
    writeAxis(pan);
    writeAxis(tilt);
    if (!headMoving) {
      holdUntil = millis() + pendingHold;
      pendingHold = 0;
      if (seqLen == 0 && !headQuiet) Serial.printf("at pan=%.0f tilt=%.0f\n", pan.pos, tilt.pos);
    }
    return;
  }
  if (seqLen == 0) return;
  if ((int32_t)(millis() - holdUntil) < 0) return;
  if (seqPos >= seqLen) {                // gesture finished
    seqLen = 0;
    Serial.printf("done: pan=%.0f tilt=%.0f\n", pan.pos, tilt.pos);
    return;
  }
  const Step &s = seq[seqPos++];
  pendingHold = s.holdMs;
  headStart(s.pan, s.tilt, s.dps > 0 ? s.dps : headSpeed);
}

// Head slowly follows where the eyes look (toggle with !f)
void headFollowUpdate() {
  static uint32_t last = 0;
  if (!headFollow || seqLen || headMoving || millis() - last < 150) return;
  last = millis();
  float fp = PAN_CENTER + lookX.target * (50.0f / 60.0f);   // eyes fully left/right = head turned 50 degrees
  float ft = TILT_CENTER - lookY.target * (28.0f / 45.0f);  // eyes up/down = head tilted up to 28 degrees
  if (fabsf(fp - pan.to) > 4 || fabsf(ft - tilt.to) > 4) {
    headStart(fp, ft, 110);
    headQuiet = true;
  }
}

void headTest() {
  const float pc = PAN_CENTER, tc = TILT_CENTER;
  Serial.println("test: pan left/right, then tilt up/down");
  headGesture({{pc, tc, 0, 300}, {pc - 50, tc, 0, 400}, {pc + 50, tc, 0, 400}, {pc, tc, 0, 400},
               {pc, tc + 30, 0, 400}, {pc, tc - 30, 0, 400}, {pc, tc, 0, 0}});
}

void headNod() {
  const float p = pan.to, t = tilt.to;
  headGesture({{p, t - 15, 200, 0}, {p, t + 10, 200, 0}, {p, t - 15, 200, 0}, {p, t + 10, 200, 0}, {p, t, 150, 0}});
}

void headShake() {
  const float p = pan.to, t = tilt.to;
  headGesture({{p - 20, t, 220, 0}, {p + 20, t, 220, 0}, {p - 20, t, 220, 0}, {p + 20, t, 220, 0}, {p, t, 160, 0}});
}

// ================================================================ voice: buzzer output (runs in the voice task)
void buzzerOff() {
  ledcWrite(BUZZER_PIN, BUZZER_ACTIVE_LOW ? (1u << BUZZER_BITS) : 0);
}

void buzzerTone(float f, float amp) {
  uint32_t fi = (uint32_t)constrain(f, 120.0f, 8000.0f);
  if (fi != lastFreq) {                  // change the pitch without restarting the timer (no clicks)
    ledc_set_freq(LEDC_LOW_SPEED_MODE, BUZZER_TIMER, fi);
    lastFreq = fi;
  }
  amp = constrain(amp, 0.0f, 1.0f);
  // The loudness of a square wave's main tone goes with sin(pi * duty), so pick the duty from the wanted loudness
  uint32_t d = (uint32_t)(asinf(amp) / PI * (1u << BUZZER_BITS));
  ledcWrite(BUZZER_PIN, BUZZER_ACTIVE_LOW ? (1u << BUZZER_BITS) - d : d);
}

float shapeT(uint8_t shape, float t) {
  switch (shape) {
    case ARC:      return sinf(PI * t);              // f0 -> f1 (middle) -> f0
    case EASE_OUT: return 1.0f - (1.0f - t) * (1.0f - t);
    case EASE_IN:  return t * t;
    default:       return t;
  }
}

// Plays queued chirps on core 0, updating the pitch every millisecond so glides and warbles are smooth
// while core 1 is busy drawing the eyes.
void voiceTask(void *) {
  Syl s;
  for (;;) {
    if (xQueueReceive(voiceQ, &s, pdMS_TO_TICKS(30)) != pdTRUE) {
      if (voiceBusy) { buzzerOff(); voiceBusy = false; }
      continue;
    }
    if (s.gen != voiceGen) continue;     // left over from a phrase that was cut off
    voiceBusy = true;
    if (s.f0) sylCount++;
    if (!s.f1) s.f1 = s.f0;
    uint32_t start = millis();
    for (;;) {
      uint32_t el = millis() - start;
      if (el >= s.ms || s.gen != voiceGen) break;
      if (!s.f0 || !volume) {
        buzzerOff();
      } else {
        float t = (float)el / s.ms;
        float f = s.f0 * powf((float)s.f1 / s.f0, shapeT(s.shape, t));     // glide in musical (log) steps
        if (s.wob) f *= 1.0f + s.wob * 0.01f * sinf(2.0f * PI * s.wobHz * el * 0.001f);
        else if (s.ms >= 140) f *= 1.0f + 0.015f * sinf(2.0f * PI * 8.0f * el * 0.001f);   // gentle wobble on long notes
        // soft rounded start and end: no harsh click, sounds rounder and cuter
        uint16_t atk = s.ms / 4 < 10 ? s.ms / 4 : 10;
        uint16_t rel = s.ms / 3 < 22 ? s.ms / 3 : 22;
        float env = 1.0f;
        if (atk && el < atk) env = sinf(0.5f * PI * el / atk);
        else if (rel && s.ms - el < rel) env = sinf(0.5f * PI * (s.ms - el) / rel);
        buzzerTone(f, VOLUME_AMP[volume] * env);
      }
      vTaskDelay(1);
    }
    if (s.gen != voiceGen) buzzerOff();
  }
}

// ================================================================ voice: phrases (queued from core 1)
void voiceCut() {
  voiceGen++;
  xQueueReset(voiceQ);
  phraseMs = 0;
}

const float CUTE_PITCH = 1.12f;          // everything a little higher = squeakier and cuter

void say(float f0, float f1, uint16_t ms, uint8_t shape, uint8_t wob, uint8_t wobHz) {
  f0 *= CUTE_PITCH; f1 *= CUTE_PITCH;
  Syl s = {(uint16_t)constrain(f0, 0.0f, 8000.0f), (uint16_t)constrain(f1, 0.0f, 8000.0f), ms, shape, wob, wobHz, voiceGen};
  if (xQueueSend(voiceQ, &s, 0) == pdTRUE) phraseMs += ms;
}
void chirp(float f0, float f1, uint16_t ms) { say(f0, f1, ms, GLIDE, 0, 0); }
void chirp(float f0, float f1, uint16_t ms, uint8_t shape) { say(f0, f1, ms, shape, 0, 0); }
void rest(uint16_t ms) { say(0, 0, ms, GLIDE, 0, 0); }

void sndHello() {                        // "bwee-dee-doo!": two quick rising boops and a happy trill
  chirp(1500, 2200, 65, EASE_OUT); rest(25);
  chirp(1900, 2700, 65, EASE_OUT); rest(30);
  say(2200, 3100, 170, EASE_IN, 5, 22);
}
void sndHappy() {                        // a bouncy little arpeggio, then a sparkly trill
  const float n[] = {1568, 1976, 2349, 3136};
  for (float f : n) { chirp(f * 0.94f, f, 55, EASE_OUT); rest(25); }
  say(2800, 3200, 180, ARC, 6, 26);
}
void sndSad() {
  say(1300, 900, 420, EASE_OUT, 3, 6); rest(70);
  say(1000, 620, 560, EASE_IN, 4, 5);
}
void sndAngry() {
  for (int i = 0; i < 5; i++) { say(520, 430, 55, GLIDE, 18, 45); rest(18); }
  say(700, 380, 220, EASE_IN, 12, 40);
}
void sndSurprised() {
  chirp(800, 3000, 190, EASE_IN);
  chirp(3000, 3500, 90, ARC);
}
void sndSleepy() {
  say(700, 1150, 650, ARC, 2, 5); rest(80);
  say(900, 480, 520, EASE_OUT, 3, 4);
}
void sndQuestion() {
  chirp(1600, 1350, 90); rest(35);
  say(1300, 2700, 240, EASE_IN, 3, 20);
}
void sndYes() {
  chirp(1600, 2200, 80, EASE_OUT); rest(40);
  chirp(1900, 2700, 110, EASE_OUT);
}
void sndNo() {
  chirp(2200, 1600, 110, EASE_IN); rest(45);
  chirp(1800, 1100, 160, EASE_IN);
}
void sndLaugh() {
  float f = 2700;
  for (int i = 0; i < 6; i++) { chirp(f, f - 450, 55, EASE_OUT); rest(30); f -= 90; }
}
void sndBabble() {
  int n = random(5, 10);
  for (int i = 0; i < n; i++) {
    float f0 = random(1300, 2800);
    say(f0, f0 * random(70, 141) / 100.0f, random(55, 131), random(0, 4), random(4) == 0 ? random(3, 8) : 0, 28);
    rest(random(15, 61));
  }
}

// ---------------------------------------------------------------- text -> droid language
uint32_t mix32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
  return x;
}

TSyl plan[80];
int planN = 0, sentencePos = 0;

void planPunct(char c) {                 // punctuation changes the last chirp before it
  if (!planN) return;
  TSyl &s = plan[planN - 1];
  bool ended = s.gap >= 280;
  if (c == ',' || c == ';' || c == ':') { if (s.gap < 150) s.gap = 150; }
  else if (c == '-') { if (s.gap < 90) s.gap = 90; }
  else if (ended) return;
  else if (c == '.') { s.f1 = s.f0 * 0.72f; s.shape = EASE_OUT; s.ms += 40; s.gap = 280; sentencePos = 0; }
  else if (c == '?') { s.f0 *= 0.92f; s.f1 = s.f0 * 1.6f; s.shape = EASE_IN; s.ms += 70; s.gap = 280; sentencePos = 0; }
  else if (c == '!') { s.f0 *= 1.15f; s.f1 = s.f0 * 1.25f; s.shape = EASE_OUT; s.wob = 7; s.ms += 50; s.gap = 280; sentencePos = 0; }
}

void planWord(const char *w, int len) {  // one chirp per syllable, pitch picked from the letters
  int groups = 0;
  bool inVowel = false;
  for (int i = 0; i < len; i++) {
    bool v = strchr("aeiouy", w[i]) != nullptr;
    if (v && !inVowel) groups++;
    inVowel = v;
  }
  int syl = isdigit((unsigned char)w[0]) ? constrain(len, 1, 4) : constrain(groups, 1, 4);
  uint32_t wh = 2166136261U;
  for (int i = 0; i < len; i++) wh = (wh ^ (uint8_t)w[i]) * 16777619U;

  for (int i = 0; i < syl && planN < 78; i++) {
    uint32_t r = mix32(wh + i * 0x9E3779B9U);
    float base = (1650 + r % 1100) * (1.0f - 0.02f * min(sentencePos, 6));    // higher, cuter talking voice
    float ratio; uint8_t shape;
    switch ((r >> 11) % 5) {
      case 0:  ratio = 1.28f; shape = EASE_OUT; break;   // chirp up
      case 1:  ratio = 0.78f; shape = EASE_IN;  break;   // drop
      case 2:  ratio = 1.12f; shape = ARC;      break;   // bump
      case 3:  ratio = 0.90f; shape = GLIDE;    break;   // slide down a little
      default: ratio = 1.45f; shape = EASE_IN;  break;   // whoop
    }
    TSyl &s = plan[planN++];
    s.f0 = base;
    s.f1 = base * ratio;
    s.shape = shape;
    s.ms = 50 + (r >> 16) % 40 + min(len, 10) * 4 / syl;               // short, bubbly syllables
    s.wob = ((r >> 24) % 6 == 0) ? 5 : 0;
    s.gap = (i < syl - 1) ? 10 + (r >> 8) % 15 : 45 + (r >> 4) % 35;
    sentencePos++;
  }
}

// Lip sync: while a phone or the laptop reads MISO's words aloud ({1; ... {0;), MISO moves its mouth in a speech
// rhythm and stays quiet itself (no droid chirps over the human-like voice). Without a speaking device MISO chirps.
bool lipSync = false;
uint32_t lipUntil = 0, lipNextSyl = 0, lipNextNod = 0;

void lipSyncSet(bool on) {
  if (on == lipSync) { if (on) lipUntil = millis() + 30000; return; }
  lipSync = on;
  if (on) {
    voiceCut();                          // the device's voice replaces MISO's chirps
    idleN = 0;
    lipUntil = millis() + 30000;         // safety: stop by itself if the "done" never arrives
    lipNextSyl = millis(); lipNextNod = millis() + 700;
    blink(1);
    if (subActive) { subSpoken = true; subtitleGo(1.0f); }   // the words on the screen follow the voice
  } else {
    talk.target = 0;
    blink(1);
  }
}

void speakText(const char *text) {
  if (lipSync) return;                   // a phone/laptop is already saying these words out loud
  planN = 0; sentencePos = 0;
  const char *p = text;
  char word[24];
  while (*p && planN < 78) {
    while (*p && !isalnum((unsigned char)*p)) planPunct(*p++);
    int len = 0;
    while (*p && isalnum((unsigned char)*p)) {
      if (len < 23) word[len++] = tolower((unsigned char)*p);
      p++;
    }
    if (len) planWord(word, len);
  }
  if (!planN) return;
  if (plan[planN - 1].gap < 280) planPunct('.');

  voiceCut();
  for (int i = 0; i < planN; i++) {
    const TSyl &s = plan[i];
    say(s.f0, s.f1, s.ms, s.shape, s.wob, 30);
    rest(s.gap);
  }
  Serial.printf("Say: \"%s\" (%d chirps, %.1f s)\n", text, planN, phraseMs / 1000.0f);
  // the words on the screen keep pace with the chirps (an answer that is already showing, or new words to say)
  if (!subActive || millis() - subSetAt > 10000) subtitleSet(text, false);
  if (subActive && !subSpoken) subtitleGo((float)phraseMs / subTotalMs);

  // Lift the head a little while talking
  const float hp = pan.to, ht = tilt.to;
  headGesture({{hp, ht + 5, 40, (uint16_t)(phraseMs < 60000 ? phraseMs : 60000)}, {hp, ht, 40, 0}});
}

// Self-check: play two test pitches and measure them on the buzzer pin (proves the ESP32 side only)
void measureBuzzer(int expectHz) {
  PIN_INPUT_ENABLE(IO_MUX_GPIO0_REG + BUZZER_PIN * 4);
  uint32_t t0 = micros();
  if (!waitLevel(BUZZER_PIN, 0, t0) || !waitLevel(BUZZER_PIN, 1, t0)) {
    Serial.printf("buzzer GPIO %d: no signal (volume=%d)\n", BUZZER_PIN, volume);
    return;
  }
  uint32_t first = micros(), highUs = 0;
  for (int i = 0; i < 20; i++) {         // 20 full periods
    uint32_t rise = micros();
    if (!waitLevel(BUZZER_PIN, 0, t0)) break;
    highUs += micros() - rise;
    if (!waitLevel(BUZZER_PIN, 1, t0)) break;
  }
  float period = (micros() - first) / 20.0f;
  Serial.printf("buzzer GPIO %d: measured %.0f Hz, duty %.0f%% (expected %d Hz)\n",
                BUZZER_PIN, 1e6f / period, 100.0f * highUs / 20.0f / period, expectHz);
}

void voiceCheck() {
  voiceCut();
  say(2000, 2000, 250, GLIDE, 0, 0);
  say(3000, 3000, 250, GLIDE, 0, 0);
  delay(100);  measureBuzzer((int)(2000 * CUTE_PITCH));   // say() raises every pitch by CUTE_PITCH
  delay(200);  measureBuzzer((int)(3000 * CUTE_PITCH));
}

// ---------------------------------------------------------------- emotes: sound + eyes + head together
void emote(char c) {
  const float p = pan.to, t = tilt.to;
  if (c == 'x') { voiceCut(); Serial.println("Voice: stop"); return; }
  if (c == 'v') { voiceCheck(); return; }
  if (c == 'b' && lipSync) return;       // babbling along isn't needed: a device is speaking MISO's words
  voiceCut();
  if (autoMode) nextMood = millis() + 6000;          // keep the emote's mood for a while
  switch (c) {
    case 'g': setMood(HAPPY); blink(1); sndHello();
      headGesture({{p, t + 12, 150, 150}, {p, t, 120, 0}}); break;
    case 'h': setMood(HAPPY); sndHappy();
      headGesture({{p, t + 8, 200, 0}, {p, t - 4, 200, 0}, {p, t + 8, 200, 0}, {p, t, 150, 0}}); break;
    case 's': setMood(SAD); sndSad();
      headGesture({{p - 6, t - 20, 40, 900}, {p, t, 40, 0}}); break;
    case 'a': setMood(ANGRY); sndAngry();
      headGesture({{p - 8, t - 5, 250, 0}, {p + 8, t - 5, 250, 0}, {p - 8, t - 5, 250, 0}, {p, t, 200, 0}}); break;
    case 'u': setMood(SURPRISED); blink(1); sndSurprised();
      headGesture({{p, t + 15, 300, 600}, {p, t, 90, 0}}); break;
    case 't': setMood(TIRED); sndSleepy();
      headGesture({{p, t - 18, 30, 700}, {p, t, 40, 0}}); break;
    case 'q': setMood(NORMAL); look(30, -20); sndQuestion();
      headGesture({{p + 12, t + 8, 120, 900}, {p, t, 90, 0}}); break;
    case 'y': sndYes(); headNod(); break;
    case 'n': sndNo(); headShake(); break;
    case 'l': setMood(HAPPY); sndLaugh();
      headGesture({{p, t + 6, 250, 0}, {p, t, 250, 0}, {p, t + 6, 250, 0}, {p, t, 250, 0}, {p, t + 6, 250, 0}, {p, t, 200, 0}}); break;
    case 'b': blink(1); sndBabble();
      headGesture({{p + 6, t + 4, 100, 200}, {p - 4, t + 2, 100, 200}, {p, t, 100, 0}}); break;
    case 'w': setMood(HAPPY); blink(1); sndHello();       // "hi!": a hand pops up on the screen and waves
      waveStart = millis(); if (!waveStart) waveStart = 1;
      headGesture({{p - 7, t + 6, 90, 0}, {p + 7, t + 6, 90, 0}, {p - 7, t + 6, 90, 0}, {p, t, 80, 0}}); break;
    default: Serial.printf("? unknown emote *%c\n", c); return;
  }
  Serial.printf("Emote: *%c\n", c);
}

// A pin with nothing on it follows the internal pull-up / pull-down; a sensor output doesn't
bool pinFloats(int pin, uint8_t restoreMode = INPUT) {
  pinMode(pin, INPUT_PULLUP);   delayMicroseconds(300);
  int up = digitalRead(pin);
  pinMode(pin, INPUT_PULLDOWN); delayMicroseconds(300);
  int dn = digitalRead(pin);
  pinMode(pin, restoreMode);
  return up == 1 && dn == 0;
}

// ================================================================ diagnostics (command D): wiring + Wi-Fi check
volatile bool diagReq = false, diagDone = false;   // the analog part runs on core 0 (where all ADC reads happen)

void diagAnalog(const char *name, int pin, int scale) {
  bool fl = pinFloats(pin);
  float sum = 0, sq = 0; int mn = 99999, mx = 0;
  const int N = 400;
  for (int i = 0; i < N; i++) {          // 0.4 s at about 1000 reads a second
    int v = analogReadMilliVolts(pin) * scale;
    sum += v; sq += (float)v * v; mn = min(mn, v); mx = max(mx, v);
    delayMicroseconds(1000);
  }
  float mean = sum / N, sd = sqrtf(max(0.0f, sq / N - mean * mean));
  const char *verdict = fl ? "NOT CONNECTED (pin floats: signal wire off)"
                      : (mean < 15 ? "connected but ~0 V (module unpowered or signal wire on GND?)"
                      : (mean > 3150 * scale ? "connected but stuck at the top (check wiring)" : "connected"));
  char b[220];
  snprintf(b, sizeof b, "DIAG %-5s GPIO%-2d %s | mean %.0f mV, min %d, max %d, noise %.1f mV\n", name, pin, verdict, mean, mn, mx, sd);
  Serial.print(b);
}

// ================================================================ cloud: MISO uploads its own readings over Wi-Fi
// Every 30 s the loop queues a reading (up to 2 hours wait while offline); this task sends them to Cloud Firestore in
// batches over HTTPS. No Google key on the robot: the security rules accept MISO's device key only for ADDING readings.
QueueHandle_t cloudQ = nullptr;
volatile bool wifiUp = false, cloudTimeOk = false, aiBusy = false;   // aiBusy: MISO's AI is answering a typed question
volatile int wifiRssi = 0, cloudCode = 0;
volatile uint32_t cloudOkAt = 0, cloudSent = 0;

void addNum(String &b, const char *k, float v) {
  b += ",\""; b += k; b += "\":";
  if (isnan(v) || v < 0) b += "{\"nullValue\":null}";
  else { b += "{\"doubleValue\":"; b += String(v, 1); b += "}"; }
}

String cloudBody(const CloudReading *r, int n) {
  String b;
  b.reserve(760 * n + 32);
  b += "{\"writes\":[";
  for (int i = 0; i < n; i++) {
    char id[32], ts[24];
    snprintf(id, sizeof id, "e%lu-%04x", (unsigned long)r[i].ts, (unsigned)(esp_random() & 0xFFFF));
    struct tm g; gmtime_r(&r[i].ts, &g); strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &g);
    if (i) b += ',';
    b += "{\"update\":{\"name\":\"" FS_DOCS "/devices/miso/readings/"; b += id;
    b += "\",\"fields\":{\"time\":{\"timestampValue\":\""; b += ts; b += "\"}";
    addNum(b, "t", r[i].t); addNum(b, "h", r[i].h); addNum(b, "light", r[i].light); addNum(b, "air", r[i].air);
    addNum(b, "dist", r[i].dist); addNum(b, "noise", r[i].noise); addNum(b, "noisePk", r[i].noisePk);
    b += ",\"knocks\":{\"integerValue\":\""; b += r[i].knocks; b += "\"}";
    b += ",\"touches\":{\"integerValue\":\""; b += r[i].touches; b += "\"}";
    b += ",\"rssi\":{\"integerValue\":\""; b += r[i].rssi; b += "\"}";
    b += ",\"mood\":{\"stringValue\":\""; b += MOOD_NAMES[r[i].mood]; b += "\"}";
    b += ",\"fx\":{\"stringValue\":\""; b += FX_NAMES[r[i].fx]; b += "\"}";
    b += ",\"asleep\":{\"booleanValue\":"; b += r[i].asleep ? "true" : "false"; b += "}";
    b += ",\"src\":{\"stringValue\":\"esp32\"},\"dk\":{\"stringValue\":\"" MISO_DEVICE_KEY "\"}";
    b += "}},\"currentDocument\":{\"exists\":false}}";
  }
  b += "]}";
  return b;
}

// Look for MISO's networks (2.4 GHz only) and join the strongest one. Returns false if none is visible.
int wifiLastWhy = -1;                    // so each reason is printed once
bool wifiJoin() {
  WiFi.disconnect();
  int n = WiFi.scanNetworks(), pick = -1, best = -999;
  for (int i = 0; i < n; i++)
    for (int k = 0; k < 2; k++)
      if (strlen(WIFI_SSIDS[k]) && WiFi.SSID(i) == WIFI_SSIDS[k] && WiFi.RSSI(i) > best) { best = WiFi.RSSI(i); pick = k; }
  WiFi.scanDelete();
  if (pick < 0) {
    if (wifiLastWhy != 1) {
      wifiLastWhy = 1;
      Serial.printf("WiFi: can't see %s%s%s on 2.4 GHz (%d networks around). Is the hotspot on, and its band 2.4 GHz?\n",
                    WIFI_SSIDS[0], strlen(WIFI_SSIDS[1]) ? " or " : "", WIFI_SSIDS[1], n < 0 ? 0 : n);
    }
    return false;
  }
  WiFi.begin(WIFI_SSIDS[pick], WIFI_PASSES[pick]);
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) vTaskDelay(pdMS_TO_TICKS(250));   // up to 10 s
  if (WiFi.status() != WL_CONNECTED && wifiLastWhy != 2) {
    wifiLastWhy = 2;
    Serial.printf("WiFi: %s is visible (%d dBm) but refused MISO: wrong password?\n", WIFI_SSIDS[pick], best);
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifiLastWhy = 0;
    Serial.printf("WiFi: joined %s (%d dBm)\n", WIFI_SSIDS[pick], best);
  }
  return WiFi.status() == WL_CONNECTED;
}

// ---------------------------------------------------------------- Telegram alerts (sent by the cloud task, core 0)
struct TgMsg { char t[360]; };
QueueHandle_t tgQ = nullptr;
volatile int tgCode = 0;                 // last Telegram answer (200 = delivered)
bool tgOn() { return strlen(MISO_TELEGRAM_TOKEN) && strlen(MISO_TELEGRAM_CHAT); }
void tgPush(const char *text) {          // queue a message (any core); dropped if 6 are already waiting
  if (!tgQ) return;
  TgMsg m;
  strlcpy(m.t, text, sizeof m.t);
  xQueueSend(tgQ, &m, 0);
}
static int tgPost(const String &b) {
  NetworkClientSecure c;
  c.useBuiltinCACertBundle();
  HTTPClient h;
  h.setTimeout(10000);
  int code = -1;
  if (h.begin(c, "https://api.telegram.org/bot" MISO_TELEGRAM_TOKEN "/sendMessage")) {   // the URL is never printed
    h.addHeader("Content-Type", "application/json");
    code = h.POST(b);
    h.end();
  }
  return code;
}
static int tgSendNow(const char *text) {  // message + "Open MISO app" button (the app MISO serves on this Wi-Fi)
  String app = "http://" + WiFi.localIP().toString() + "/";
  String b = String("{\"chat_id\":\"") + MISO_TELEGRAM_CHAT + "\",\"text\":\"";
  for (const char *p = text; *p; p++) {
    if (*p == '"' || *p == '\\') { b += '\\'; b += *p; }
    else if (*p == '\n') b += "\\n";
    else if ((uint8_t)*p >= 0x20) b += *p;
  }
  b += "\\n\\nOpen the MISO app: " + app + "\"";
  int code = tgPost(b + ",\"reply_markup\":{\"inline_keyboard\":[[{\"text\":\"\xF0\x9F\x93\xB1 Open MISO app\",\"url\":\"" + app + "\"}]]}}");
  if (code == 400) code = tgPost(b + "}");   // Telegram refused the button (local address): send the link in the text only
  return code;
}

void cloudTask(void *) {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  wifiJoin();
  configTime(0, 0, "time.google.com", "pool.ntp.org");   // UTC clock, so queued readings keep their real time
  NetworkClientSecure tls;
  tls.useBuiltinCACertBundle();
  HTTPClient http;
  http.setReuse(false);                   // (an open HTTPS connection holds ~35 KB of internal RAM: closed after each upload,
                                          //  so MISO's voice connection to Gemini always has room)
  http.setTimeout(15000);
  static CloudReading batch[20];
  uint32_t lastBegin = millis(), waitUntil = 0, lastErrLog = 0;
  bool wasUp = false;
  for (;;) {
    bool up = WiFi.status() == WL_CONNECTED;
    wifiUp = up; wifiRssi = up ? WiFi.RSSI() : 0;
    if (up != wasUp) {
      wasUp = up;
      if (!up) Serial.println("WiFi: disconnected (hotspot off or out of range?)");
    }
    if (!up) {
      if (millis() - lastBegin > 20000) { lastBegin = millis(); wifiJoin(); }   // look again every 20 s
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (time(nullptr) < 1700000000) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }   // wait for the internet clock
    cloudTimeOk = true;
    if (tgQ) {                            // Telegram first: a hello once, then any waiting alert
      static bool tgHello = false;
      TgMsg tm;
      if (!tgHello) {
        tgHello = true;
        snprintf(tm.t, sizeof tm.t, "\xF0\x9F\xA4\x96 MISO is online (Wi-Fi %d dBm, IP %s). Alerts will arrive here.",
                 (int)WiFi.RSSI(), WiFi.localIP().toString().c_str());
        tgCode = tgSendNow(tm.t);
        Serial.printf("Telegram: hello sent (code %d)\n", tgCode);
      } else if (xQueueReceive(tgQ, &tm, 0) == pdTRUE) {
        tgCode = tgSendNow(tm.t);
        Serial.printf("Telegram: alert sent (code %d)\n", tgCode);
        if (tgCode < 0) { xQueueSendToFront(tgQ, &tm, 0); vTaskDelay(pdMS_TO_TICKS(5000)); }   // no network: try again
      }
    }
    if (millis() < waitUntil) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    uint8_t vs = voiceState;             // someone is talking to MISO: the answer goes first, the readings wait (queued)
    if ((vs >= VS_CHECK && vs <= VS_THINK) || aiBusy) { vTaskDelay(pdMS_TO_TICKS(300)); continue; }
    int n = 0;
    while (n < 20 && xQueueReceive(cloudQ, &batch[n], 0) == pdTRUE) n++;
    if (!n) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    int code = -1;
    if (http.begin(tls, FS_COMMIT_URL)) {
      http.addHeader("Content-Type", "application/json");
      code = http.POST(cloudBody(batch, n));
      http.end();
    }
    tls.stop();
    cloudCode = code;
    if (code == 200) {
      cloudOkAt = millis(); cloudSent += n; waitUntil = 0;
    } else {
      if (code != 400)                    // 400 = malformed: drop it; anything else: keep for the next try
        for (int i = n - 1; i >= 0; i--) if (xQueueSendToFront(cloudQ, &batch[i], 0) != pdTRUE) break;
      waitUntil = millis() + (code == 403 ? 60000 : 15000);
      if (millis() - lastErrLog > 60000) {
        lastErrLog = millis();
        Serial.printf("Cloud: upload failed (code %d)%s\n", code,
                      code == 403 ? " - the device rules are not installed (python hub/firebase_device_setup.py)" : "");
      }
    }
  }
}

// ================================================================ phone control centre (hold MISO's head -> QR codes)
// MISO serves a control page to phones on the same Wi-Fi. Their buttons send the same commands as the laptop (run by
// the loop, like USB input). Questions go to the laptop's AI hub as an "Ask:" line over USB; the hub answers with
// `id|lang|text; and the phone speaks it (the phone is MISO's voice). No key ever leaves the laptop.
WebServer web(80);
portMUX_TYPE webMux = portMUX_INITIALIZER_UNLOCKED;
char webBuf[1024];
volatile int webHead = 0, webTail = 0;
char phoneSayBuf[640] = "";              // the last words for the phone to speak: "id|lang|text"
volatile uint32_t phoneSaySeq = 0, askSeq = 0;
volatile uint32_t hubSeenAt = 0;         // last "I'm here" from the laptop's AI hub
QueueHandle_t aiQ = nullptr;             // phone questions for MISO's own AI (when the laptop isn't there)
bool hubOk() { return hubSeenAt && millis() - hubSeenAt < 30000; }
bool ownAiOk() { return strlen(MISO_GEMINI_KEY) && aiQ && WiFi.status() == WL_CONNECTED; }
const char *aiVia() { return hubOk() ? "laptop" : ownAiOk() ? "miso" : "none"; }
volatile bool qrMode = false, qrDirty = false, phoneHello = false;
uint32_t qrUntil = 0;
String qrUrl;
uint8_t qrMod[2][45 * 45];               // QR modules: [0] = join the Wi-Fi, [1] = open the page (version 7 at most)
int qrSz[2] = {0, 0};
uint8_t *qrDst = nullptr;
int *qrSzDst = nullptr;

void webPush(const String &s) {          // phone -> command queue (run by the loop)
  portENTER_CRITICAL(&webMux);
  for (size_t i = 0; i < s.length(); i++) {
    int nx = (webHead + 1) % sizeof webBuf;
    if (nx == webTail) break;
    webBuf[webHead] = s[i];
    webHead = nx;
  }
  portEXIT_CRITICAL(&webMux);
}

int webPop() {
  int c = -1;
  portENTER_CRITICAL(&webMux);
  if (webTail != webHead) { c = (uint8_t)webBuf[webTail]; webTail = (webTail + 1) % sizeof webBuf; }
  portEXIT_CRITICAL(&webMux);
  return c;
}

void jsonEsc(String &o, const char *s) {
  for (; *s; s++) {
    char c = *s;
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) o += ' ';
    else o += c;
  }
}

// "Answer: {...}" in the live stream: the web app (on a phone, from MISO) shows the answer and speaks it.
// raw = "id|lang|text"; heard = what MISO's own mic understood (hands-free), or "".
void printAnswer(const char *raw, const char *heard) {
  const char *a = strchr(raw, '|');
  const char *b = a ? strchr(a + 1, '|') : nullptr;
  if (!a || !b) return;
  String o = "Answer: {\"id\":"; o += String(raw).substring(0, a - raw).toInt();
  o += ",\"lang\":\""; o += String(a + 1).substring(0, b - a - 1);
  o += "\",\"text\":\""; jsonEsc(o, b + 1);
  o += "\",\"heard\":\""; jsonEsc(o, heard);
  o += "\"}\n";
  Serial.print(o);
}

void phoneSeen() {                       // a phone opened the page: greet each new phone once
  static IPAddress seen[8];
  static int n = 0;
  IPAddress ip = web.client().remoteIP();
  for (int i = 0; i < 8; i++) if (seen[i] == ip) return;
  seen[n++ % 8] = ip;
  phoneHello = true;
}

void webTask(void *) {
  while (WiFi.status() != WL_CONNECTED) vTaskDelay(pdMS_TO_TICKS(500));
  web.on("/", HTTP_GET, []() {           // the full web app (same as the laptop), gzipped in flash
    phoneSeen();
    web.sendHeader("Content-Encoding", "gzip");
    web.sendHeader("Cache-Control", "no-cache");
    web.send_P(200, "text/html", (const char *)APP_GZ, APP_GZ_LEN);
  });
  web.on("/lite", HTTP_GET, []() { phoneSeen(); web.send_P(200, "text/html", PHONE_HTML); });   // the small page
  appRoutes();
  web.on("/api/state", HTTP_GET, []() {
    static char b[1100];
    buildStateJson(b, sizeof b, millis());
    web.send(200, "application/json", b);
  });
  web.on("/api/say", HTTP_GET, []() {
    static char t[sizeof phoneSayBuf];
    uint32_t s1, s2;
    do { s1 = phoneSaySeq; memcpy(t, phoneSayBuf, sizeof t); t[sizeof t - 1] = 0; s2 = phoneSaySeq; } while (s1 != s2);
    String o = "{\"seq\":"; o += s1; o += ",\"text\":\""; jsonEsc(o, t); o += "\"}";
    web.send(200, "application/json", o);
  });
  web.on("/api/cmd", HTTP_POST, []() {
    String c = postBody();
    if (c.length() && c.length() < 200) webPush(c);
    web.send(200, "text/plain", "ok");
  });
  web.on("/api/ask", HTTP_POST, []() {
    String q = postBody();
    q.trim();
    if (!q.length() || q.length() > 400) { web.send(400, "text/plain", "empty"); return; }
    uint32_t id = ++askSeq;
    if (hubOk()) {                        // the laptop's AI hub is connected: it answers (more context, cloud log)
      String line = "Ask: {\"id\":"; line += id; line += ",\"q\":\""; jsonEsc(line, q.c_str()); line += "\"}\n";
      Serial.print(line);                 // one write, so it can't mix with the data line
    } else if (ownAiOk()) {               // no laptop: MISO asks Gemini itself
      AiQuestion a; a.id = id; strlcpy(a.q, q.c_str(), sizeof a.q);
      if (xQueueSend(aiQ, &a, 0) != pdTRUE) { web.send(200, "application/json", String("{\"id\":") + id + ",\"busy\":1}"); return; }
    } else {
      web.send(200, "application/json", String("{\"id\":") + id + ",\"offline\":1}");
      return;
    }
    web.send(200, "application/json", String("{\"id\":") + id + "}");
  });
  web.onNotFound([]() { if (!appNotFound()) web.send(404, "text/plain", "not found"); });
  web.begin();
  Serial.printf("Phone: control centre ready at http://%s/\n", WiFi.localIP().toString().c_str());
  for (;;) { web.handleClient(); vTaskDelay(pdMS_TO_TICKS(3)); }
}

// ---------------------------------------------------------------- MISO's own AI (Gemini over Wi-Fi, no laptop)
const char AI_SYSTEM[] PROGMEM =
  "You are MISO (\xEB\xAF\xB8\xEC\x86\x8C, Korean for \"smile\"), a small, friendly desk companion robot in a university study area. "
  "You were made by Sahaj (in Korean replies write the name as \xEC\x84\xB8\xED\x95\xB4\xEC\xA6\x88); when asked who made you, "
  "credit only Sahaj, never a team. You have animated eyes and a mouth on a screen, a pan-tilt head and a buzzer voice; "
  "a phone speaks your words aloud. With every question you get your live readings as JSON: t (C), h (% humidity), "
  "light (mV, higher = darker), air (MQ-135 mV, higher = worse air, a relative value), dist (cm to the nearest person or "
  "object), noise (dB: 30-40 very quiet, 40-55 quiet study room, 60-70 talking, above 70 too loud to study), knocks, "
  "touches, mood (your face), fx (your current reaction), asleep.\n"
  "You may talk about anything: general knowledge, science, studying, maths, coding, advice, jokes, stories, games, "
  "opinions and small talk; be playful and have a personality. Answer naturally and helpfully, usually 1 to 4 "
  "sentences (about 70 words; longer only when asked for a story or an explanation). Your words are spoken aloud and "
  "shown on your screen, so no lists, markdown or emoji. Reply in the language of the question (English or Korean). "
  "Only for the room itself use the readings and never invent one; null means that sensor isn't connected right now. "
  "20-26 C and 30-60 % humidity are comfortable. Pick one emotion for your face. Set action to \"wave\" when someone asks you to say hi or hello, "
  "greet or wave to someone (a hand waves on your screen), \"nod\" or \"shake\" when it fits, otherwise \"none\". "
  "Only when someone asks for a colour, set face_color to #RRGGBB "
  "(you glow in it for a minute); otherwise leave it empty.";
// (measured 2026-12-10 from the laptop: flash-lite-latest answers in ~1.0 s every time; 3.5-flash-lite swings 0.8-8.6 s)
const char *AI_MODELS[] = {"gemini-flash-lite-latest", "gemini-3.1-flash-lite", "gemini-3.5-flash-lite"};
String aiHistQ[3], aiHistA[3];           // the last 3 questions and answers (MISO remembers the conversation)

bool hasHangul(const char *s) { for (; *s; s++) if ((uint8_t)*s >= 0xEA && (uint8_t)*s <= 0xED) return true; return false; }

String aiBody(const char *q) {
  static char st[1100];
  buildStateJson(st, sizeof st, millis());
  JsonDocument d;
  d["systemInstruction"]["parts"][0]["text"] = AI_SYSTEM;
  JsonArray c = d["contents"].to<JsonArray>();
  for (int i = 0; i < 3; i++) {
    if (!aiHistQ[i].length()) continue;
    JsonObject u = c.add<JsonObject>(); u["role"] = "user"; u["parts"][0]["text"] = aiHistQ[i];
    JsonObject m = c.add<JsonObject>(); m["role"] = "model"; m["parts"][0]["text"] = aiHistA[i];
  }
  JsonObject u = c.add<JsonObject>();
  u["role"] = "user";
  u["parts"][0]["text"] = String("MISO's readings right now: ") + st + "\n\nQuestion: " + q;
  JsonObject g = d["generationConfig"].to<JsonObject>();
  g["responseMimeType"] = "application/json";
  g["temperature"] = 0.7;
  g["maxOutputTokens"] = 800;
  JsonObject s = g["responseSchema"].to<JsonObject>();
  s["type"] = "OBJECT";
  JsonObject p = s["properties"].to<JsonObject>();
  p["reply"]["type"] = "STRING";
  p["emotion"]["type"] = "STRING";
  JsonArray e = p["emotion"]["enum"].to<JsonArray>();
  for (const char *x : {"normal", "happy", "surprised", "sad", "angry", "tired", "question", "yes", "no", "laugh", "hello"}) e.add(x);
  p["face_color"]["type"] = "STRING";
  p["language"]["type"] = "STRING";
  JsonArray l = p["language"]["enum"].to<JsonArray>(); l.add("en"); l.add("ko");
  p["action"]["type"] = "STRING";
  JsonArray ac = p["action"]["enum"].to<JsonArray>(); for (const char *x : {"none", "wave", "nod", "shake"}) ac.add(x);
  JsonArray r = s["required"].to<JsonArray>(); r.add("reply"); r.add("emotion"); r.add("language");
  String out;
  serializeJson(d, out);
  return out;
}

// One HTTPS connection to Gemini, kept open between requests (saves about a second of TLS setup each time)
HTTPClient *aiHttp = nullptr;
bool aiWarm = false;                     // the last request used the already-open connection
uint32_t aiLastUse = 0;                  // when the connection was last used (or opened ahead of a question)
volatile uint32_t aiRestUntil = 0;       // Google said "too many requests" (429): hands-free name checks pause a while
bool voiceDebug = false;                 // command W: log what each name check heard (for tuning; off at every start)

// POST body to Gemini, trying each model; the model's JSON answer goes into out
bool geminiPost(NetworkClientSecure &tls, const uint8_t *body, size_t len, JsonDocument &out, uint32_t timeoutMs,
                const char *&used, const char *tag) {
  // Google quietly closes an idle connection; reusing it then means waiting for a timeout. Reuse only a recent one.
  if (tls.connected() && millis() - aiLastUse > 20000) tls.stop();
  struct Touch { ~Touch() { aiLastUse = millis(); } } touch;   // (whatever way this returns)
  for (const char *m : AI_MODELS) {
    used = m;
    for (int attempt = 0; attempt < 2; attempt++) {     // the server closed the kept-open connection: reconnect once
      aiHttp->setTimeout(timeoutMs);
      if (!aiHttp->begin(tls, String("https://generativelanguage.googleapis.com/v1beta/models/") + m + ":generateContent")) break;
      aiHttp->addHeader("Content-Type", "application/json");
      aiHttp->addHeader("x-goog-api-key", MISO_GEMINI_KEY);
      aiWarm = tls.connected();
      int code = aiHttp->POST((uint8_t *)body, len);
      String resp = code > 0 ? aiHttp->getString() : String();
      aiHttp->end();
      if (code < 0 && attempt == 0) { tls.stop(); continue; }
      if (code != 200) {
        Serial.printf("%s: %s answered %d\n", tag, m, code);
        if (code == 429) aiRestUntil = millis() + 30000;   // the key's per-minute limit: save it for real questions
        if (code == 400 || code == 401 || code == 403) return false;   // key or request problem: another model won't help
        break;                                                           // busy (503/429), retired (404), network: next model
      }
      JsonDocument rd;
      if (deserializeJson(rd, resp)) break;
      const char *txt = nullptr;
      for (JsonObject part : rd["candidates"][0]["content"]["parts"].as<JsonArray>())
        if (!(part["thought"] | false) && part["text"].is<const char *>()) { txt = part["text"]; break; }
      if (!txt || deserializeJson(out, txt)) break;
      return true;
    }
  }
  return false;
}

bool aiAsk(NetworkClientSecure &tls, const char *q, String &reply, String &emotion, String &lang, String &color, String &action, const char *&model) {
  String body = aiBody(q);
  JsonDocument ad;
  if (!geminiPost(tls, (const uint8_t *)body.c_str(), body.length(), ad, 20000, model, "AI")) return false;
  reply = (const char *)(ad["reply"] | "");
  emotion = (const char *)(ad["emotion"] | "normal");
  lang = (const char *)(ad["language"] | "en");
  color = (const char *)(ad["face_color"] | "");
  action = (const char *)(ad["action"] | "none");
  return reply.length() > 0;
}

// React to an answer the same way for typed and spoken questions: face + sound (or a wave), colour, the words on
// MISO's screen, and the words for the phone / laptop to speak
void aiReact(uint32_t id, const String &reply, const String &emotion, const String &lang, const String &color, const char *heard,
             const String &action) {
  String clean = reply;
  clean.replace(";", ","); clean.replace("`", "'"); clean.replace("|", "/"); clean.replace("\n", " "); clean.replace("\r", " ");
  const char *EMO[][2] = {{"hello", "*g"}, {"happy", "*h"}, {"laugh", "*l"}, {"question", "*q"}, {"surprised", "*u"},
                          {"yes", "*y"}, {"no", "*n"}, {"sad", "*s"}, {"tired", "*t"}, {"angry", "*a"}};
  if (action == "wave") webPush("*w");                     // "MISO, say hi": a hand waves on the screen
  else for (auto &e : EMO) if (emotion == e[0]) webPush(e[1]);
  if (action == "nod") webPush("!y"); else if (action == "shake") webPush("!n");
  String hex = color; hex.replace("#", "");
  if (hex.length() == 6 && strspn(hex.c_str(), "0123456789abcdefABCDEF") == 6) webPush("#" + hex + "t;");
  String sub = clean; while (sub.length() > 560) sub.remove(sub.lastIndexOf(' '));
  webPush("]" + lang + "|" + sub + ";");                    // the words come out on MISO's screen
  String raw = String(id) + "|" + lang + "|" + clean;
  strlcpy(phoneSayBuf, raw.c_str(), sizeof phoneSayBuf);   // the words for a phone (lite page)
  phoneSaySeq++;
  printAnswer(raw.c_str(), heard);                          // the full app shows + speaks it (and MISO lip-syncs)
  vTaskDelay(pdMS_TO_TICKS(900));
  if (!lipSync) webPush(lang == "ko" ? String("*b") : "$" + clean.substring(0, 140) + ";");   // chirps if no device speaks
}

// MISO's recording (n samples from `from`) as a WAV inside the JSON request, where "@@AUDIO@@" stands
uint8_t *audioBody(JsonDocument &q, int from, int n, size_t &bodyLen) {
  const int32_t *clip = clipBuf + from;
  // speech level = the RMS of the loudest 30 % of 20 ms frames; a click or a knock can't set the volume any more.
  // Gain to about -18 dBFS (max 96x), and a soft limiter instead of hard clipping for the odd loud spike.
  static float *fr = (float *)ps_malloc(512 * sizeof(float));
  int nf = 0;
  for (int i = 0; i + 160 <= n && nf < 512; i += 160) {
    double e = 0;
    for (int k = 0; k < 160; k++) e += (double)clip[i + k] * clip[i + k];
    fr[nf++] = sqrtf((float)(e / 160));
  }
  float speech = 1;
  if (nf) {
    std::sort(fr, fr + nf);
    int from30 = nf * 7 / 10; double sum = 0;
    for (int k = from30; k < nf; k++) sum += fr[k];
    speech = max(1.0f, (float)(sum / (nf - from30)));
  }
  float g = min(4000.0f / speech, 96.0f);
  auto soft = [](float v) {
    float a = fabsf(v);
    if (a <= 24000) return v;
    float o = 24000 + 8000 * tanhf((a - 24000) / 8000);
    return v < 0 ? -o : o;
  };
  size_t wavLen = 44 + n * 2;
  uint8_t *wav = (uint8_t *)ps_malloc(wavLen);
  size_t b64Cap = 4 * ((wavLen + 2) / 3) + 4, b64Len = 0;
  char *b64 = (char *)ps_malloc(b64Cap);
  if (!wav || !b64) { free(wav); free(b64); return nullptr; }
  auto le32 = [&](int o, uint32_t v) { for (int i = 0; i < 4; i++) wav[o + i] = v >> (8 * i); };
  auto le16 = [&](int o, uint16_t v) { wav[o] = v; wav[o + 1] = v >> 8; };
  memcpy(wav, "RIFF", 4); le32(4, wavLen - 8); memcpy(wav + 8, "WAVEfmt ", 8); le32(16, 16); le16(20, 1); le16(22, 1);
  le32(24, 8000); le32(28, 16000); le16(32, 2); le16(34, 16); memcpy(wav + 36, "data", 4); le32(40, n * 2);
  for (int i = 0; i < n; i++) { int v = (int)lroundf(soft(clip[i] * g)); le16(44 + i * 2, (uint16_t)(int16_t)constrain(v, -32767, 32767)); }
  mbedtls_base64_encode((unsigned char *)b64, b64Cap, &b64Len, wav, wavLen);
  free(wav);
  String js;
  serializeJson(q, js);
  int cut = js.indexOf("@@AUDIO@@");
  bodyLen = js.length() - 9 + b64Len;
  uint8_t *body = cut >= 0 ? (uint8_t *)ps_malloc(bodyLen) : nullptr;
  if (body) {
    memcpy(body, js.c_str(), cut);
    memcpy(body + cut, b64, b64Len);
    memcpy(body + cut + b64Len, js.c_str() + cut + 9, js.length() - cut - 9);
  }
  free(b64);
  return body;
}

bool voiceDayOk(bool answer) {           // daily limits, so a noisy room can't use up the AI quota
  static uint32_t day = 0, checks = 0, answers = 0;
  uint32_t d = time(nullptr) / 86400;
  if (d != day) { day = d; checks = answers = 0; }
  uint32_t &c = answer ? answers : checks;
  if (++c > (answer ? 400u : 1500u)) {
    if (c == (answer ? 401u : 1501u)) Serial.println("Voice: today's hands-free limit reached, pausing to save the AI quota");
    return false;
  }
  return true;
}

// Step 1: was MISO called? Only the first second of the sentence goes out, with a tiny question (fast, ~1 s)
bool wakeCheck(NetworkClientSecure &tls) {
  if (!voiceDayOk(false)) return false;
  uint32_t t0 = millis();
  JsonDocument q;
  q["contents"][0]["role"] = "user";
  q["contents"][0]["parts"][0]["inlineData"]["mimeType"] = "audio/wav";
  q["contents"][0]["parts"][0]["inlineData"]["data"] = "@@AUDIO@@";
  q["contents"][0]["parts"][1]["text"] =
    "A short clip from the microphone of MISO, a small desk robot. People call it by saying its name, pronounced "
    "\"MEE-so\" (it may sound like meeso, mee-so, me so, miso, meso, or Korean \xEB\xAF\xB8\xEC\x86\x8C / "
    "\xEB\xAF\xB8\xEC\x86\x8C\xEC\x95\xBC), often as \"hey MISO\", usually at the start, said with any accent. The clip "
    "may stop in the middle of a sentence. First write the first few words you hear in first_words, then decide. "
    "name_said = true if the speaker says that name (or a word that sounds like \"mee-so\") to call the robot. false only "
    "for clearly different words (mister, missile), the food (miso soup), talk without that name, music, noise or beeps.";
  JsonObject gc = q["generationConfig"].to<JsonObject>();
  gc["responseMimeType"] = "application/json"; gc["temperature"] = 0; gc["maxOutputTokens"] = 80;
  JsonObject sc = gc["responseSchema"].to<JsonObject>();
  sc["type"] = "OBJECT";
  sc["properties"]["first_words"]["type"] = "STRING";      // writing down the words first makes the decision better
  sc["properties"]["name_said"]["type"] = "BOOLEAN";
  sc["required"][0] = "first_words"; sc["required"][1] = "name_said";
  sc["propertyOrdering"][0] = "first_words"; sc["propertyOrdering"][1] = "name_said";
  size_t len = 0;
  uint8_t *body = audioBody(q, 1600, wakeLen - 1600, len);   // (the first 0.2 s of the lead-in is just quiet)
  if (!body) return false;
  JsonDocument ad;
  const char *used = "";
  bool ok = geminiPost(tls, body, len, ad, 6000, used, "Voice");
  free(body);
  bool yes = ok && (ad["name_said"] | false);
  // other people's talk is never logged, unless the voice debug switch (command W, off at every start) is on
  String words = (yes || voiceDebug) ? (const char *)(ad["first_words"] | "") : "";
  words.replace("\"", "'"); if (words.length() > 60) words = words.substring(0, 60) + "...";
  Serial.printf("Voice: %s%s%s%s (%.1f s check%s)\n", yes ? "MISO was called" : "heard talking, not for MISO",
                words.length() ? ": \"" : "", words.c_str(), words.length() ? "\"" : "",
                (millis() - t0) / 1000.0f, aiWarm ? "" : ", new connection");
  return yes;
}

// Step 2: the whole question (MISO's name was said): answer it
void voiceAnswer(NetworkClientSecure &tls) {
  uint32_t t0 = millis();
  String heard, reply, emotion = "normal", lang = "en", color, action = "none";
  const char *used = "";
  bool ok = false;
  if (voiceDayOk(true)) {
    static char st[1100];
    buildStateJson(st, sizeof st, millis());
    JsonDocument q;
    q["systemInstruction"]["parts"][0]["text"] = AI_SYSTEM;
    JsonArray c = q["contents"].to<JsonArray>();
    for (int i = 0; i < 3; i++) {
      if (!aiHistQ[i].length()) continue;
      JsonObject u = c.add<JsonObject>(); u["role"] = "user"; u["parts"][0]["text"] = aiHistQ[i];
      JsonObject m = c.add<JsonObject>(); m["role"] = "model"; m["parts"][0]["text"] = aiHistA[i];
    }
    JsonObject u = c.add<JsonObject>();
    u["role"] = "user";
    u["parts"][0]["inlineData"]["mimeType"] = "audio/wav";
    u["parts"][0]["inlineData"]["data"] = "@@AUDIO@@";
    u["parts"][1]["text"] = String("MISO's readings right now: ") + st + (wakeTouch ?
      "\n\nThis audio was recorded by MISO's own microphone right after someone tapped MISO's head to talk to it (no "
      "name needed): addressed = true. heard = exactly what they said, in their language, and answer them in reply. "
      "If they ask you to say hi or hello, greet or wave to someone, set action to \"wave\" (a hand waves on your "
      "screen). If nothing can be understood, leave heard empty and in reply kindly ask them to say it again." :
      "\n\nThis audio was recorded by MISO's own microphone; a check heard the speaker call MISO by name "
      "(pronounced \"MEE-so\": miso, meeso, me-so, hey MISO, \xEB\xAF\xB8\xEC\x86\x8C\xEC\x95\xBC ..., any accent). "
      "addressed = true if that name is said anywhere in the clip; false if it isn't said at all (other talk, a "
      "different word like mister, or the food miso soup). If not addressed, leave heard and reply empty. "
      "The name can be at the start, in the middle or at the end; the question can come before or after it, and "
      "earlier words in the clip may be other talk. If addressed: heard = exactly what they said to MISO, in "
      "their language, and answer them in reply. If they ask you to say hi or hello, greet or wave to someone, set "
      "action to \"wave\" (a hand waves on your screen). If nothing after the name can be understood, leave heard empty "
      "and in reply kindly ask them to say it again.");
    JsonObject gc = q["generationConfig"].to<JsonObject>();
    gc["responseMimeType"] = "application/json"; gc["temperature"] = 0.6; gc["maxOutputTokens"] = 800;
    JsonObject s = gc["responseSchema"].to<JsonObject>(); s["type"] = "OBJECT";
    JsonObject p = s["properties"].to<JsonObject>();
    p["addressed"]["type"] = "BOOLEAN";
    p["heard"]["type"] = "STRING"; p["reply"]["type"] = "STRING"; p["emotion"]["type"] = "STRING";
    JsonArray e = p["emotion"]["enum"].to<JsonArray>();
    for (const char *x : {"normal", "happy", "surprised", "sad", "angry", "tired", "question", "yes", "no", "laugh", "hello"}) e.add(x);
    p["action"]["type"] = "STRING";
    JsonArray ac = p["action"]["enum"].to<JsonArray>(); for (const char *x : {"none", "wave", "nod", "shake"}) ac.add(x);
    p["face_color"]["type"] = "STRING"; p["language"]["type"] = "STRING";
    JsonArray l = p["language"]["enum"].to<JsonArray>(); l.add("en"); l.add("ko");
    JsonArray r = s["required"].to<JsonArray>(); r.add("addressed"); r.add("heard"); r.add("reply"); r.add("emotion"); r.add("language");
    JsonArray po = s["propertyOrdering"].to<JsonArray>();
    for (const char *x : {"addressed", "heard", "reply", "emotion", "action", "face_color", "language"}) po.add(x);
    size_t len = 0;
    uint8_t *body = audioBody(q, 1600, clipLen - 1600, len);
    JsonDocument ad;
    ok = body && geminiPost(tls, body, len, ad, 20000, used, "Voice");
    free(body);
    if (ok) {
      if (!wakeTouch && !(ad["addressed"] | true)) {   // a false alarm after all: a puzzled look, then waiting again
        Serial.printf("Voice: false alarm, not for MISO (%.1f s)\n", (millis() - t0) / 1000.0f);
        listenGaveUp = true;
        micRestUntil = millis() + 800; voiceState = VS_WAIT;
        return;
      }
      heard = (const char *)(ad["heard"] | ""); reply = (const char *)(ad["reply"] | "");
      emotion = (const char *)(ad["emotion"] | "normal"); lang = (const char *)(ad["language"] | "en");
      color = (const char *)(ad["face_color"] | ""); action = (const char *)(ad["action"] | "none");
    }
  }
  if (!ok || !reply.length()) {
    reply = "Sorry, my thinking cloud is busy. Please call me again in a moment!";
    emotion = "tired"; lang = "en"; color = ""; action = "none";
  } else if (heard.length()) {
    for (int i = 0; i < 2; i++) { aiHistQ[i] = aiHistQ[i + 1]; aiHistA[i] = aiHistA[i + 1]; }
    aiHistQ[2] = "Question: " + heard; aiHistA[2] = reply;
  }
  Serial.printf("Voice: answered \"%s\" (%s, %.1f s for %.1f s of sound%s)\n", heard.c_str(), ok ? used : "no model",
                (millis() - t0) / 1000.0f, (clipLen - 1600) / 8000.0f, aiWarm ? "" : ", new connection");
  voiceStateAt = millis(); voiceState = VS_ANSWER;
  aiReact(0, reply, emotion, lang, color, heard.c_str(), action);
}

void aiTask(void *) {
  NetworkClientSecure tls;
  tls.useBuiltinCACertBundle();
  static HTTPClient http;
  http.setReuse(true);
  aiHttp = &http;
  static AiQuestion a;
  for (;;) {
    if (micReq == 1) { micReq = 0; wakeResult = wakeCheck(tls) ? 1 : 0; continue; }   // hands-free, step 1
    if (micReq == 2) { micReq = 0; voiceAnswer(tls); continue; }                       // hands-free, step 2
    if (micReq == 3) {                    // MISO was called: open the connection now, while the question is being asked
      micReq = 0;
      if (!tls.connected() || millis() - aiLastUse > 20000) {
        tls.stop();
        uint32_t t0 = millis();
        bool ok = tls.connect("generativelanguage.googleapis.com", 443);
        aiLastUse = millis();
        if (voiceDebug) Serial.printf("Voice debug: connection to Gemini opened ahead (%s, %lu ms)\n", ok ? "ok" : "failed", (unsigned long)(millis() - t0));
      }
      continue;
    }
    if (xQueueReceive(aiQ, &a, pdMS_TO_TICKS(30)) != pdTRUE) continue;
    uiThinkUntil = millis() + 25000;      // the thinking face while MISO works on a typed question
    aiBusy = true;
    uint32_t t0 = millis();
    String reply, emotion = "normal", lang = "en", color, action = "none";
    const char *model = "";
    bool ok = aiAsk(tls, a.q, reply, emotion, lang, color, action, model);
    if (!ok) {
      bool ko = hasHangul(a.q);
      reply = ko ? "\xEC\xA7\x80\xEA\xB8\x88\xEC\x9D\x80 \xEC\x83\x9D\xEA\xB0\x81\xEC\x9D\xB4 \xEC\x9E\x98 \xEC\x95\x88 \xEB\x82\x98\xEC\x9A\x94. "
                   "\xEC\x9E\xA0\xEC\x8B\x9C \xED\x9B\x84\xEC\x97\x90 \xEB\x8B\xA4\xEC\x8B\x9C \xEB\xAC\xBC\xEC\x96\xB4\xEB\xB4\x90 \xEC\xA3\xBC\xEC\x84\xB8\xEC\x9A\x94!"
                 : "My thinking cloud is busy right now. Please ask me again in a few seconds!";
      emotion = "tired"; lang = ko ? "ko" : "en"; color = "";
    } else {
      for (int i = 0; i < 2; i++) { aiHistQ[i] = aiHistQ[i + 1]; aiHistA[i] = aiHistA[i + 1]; }
      aiHistQ[2] = String("Question: ") + a.q; aiHistA[2] = reply;
    }
    Serial.printf("AI: answered on MISO (%s, %lu ms)%s\n", ok ? model : "no model", (unsigned long)(millis() - t0), ok ? "" : " - said sorry");
    aiBusy = false;
    aiReact(a.id, reply, emotion, lang, color, "", action);
  }
}

void qrCopy(esp_qrcode_handle_t q) {     // called by the QR generator: keep the modules
  int s = esp_qrcode_get_size(q);
  if (s > 45) s = 0;
  *qrSzDst = s;
  for (int y = 0; y < s; y++) for (int x = 0; x < s; x++) qrDst[y * s + x] = esp_qrcode_get_module(q, x, y);
}

bool makeQr(int slot, const char *text) {
  esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
  cfg.display_func = qrCopy;
  cfg.max_qrcode_version = 7;
  cfg.qrcode_ecc_level = ESP_QRCODE_ECC_MED;
  qrDst = qrMod[slot]; qrSzDst = &qrSz[slot]; qrSz[slot] = 0;
  return esp_qrcode_generate(&cfg, text) == ESP_OK && qrSz[slot] > 0;
}

void qrEsc(String &o, const char *s) {   // Wi-Fi QR text: \ ; , : " need a backslash
  for (; *s; s++) { if (strchr("\\;,:\"", *s)) o += '\\'; o += *s; }
}

void openQr() {
  qrMode = true; qrDirty = true; qrUntil = millis() + 90000;
  qrSz[0] = qrSz[1] = 0;
  if (WiFi.status() == WL_CONNECTED) {
    String ssid = WiFi.SSID();
    const char *pass = "";
    for (int k = 0; k < 2; k++) if (ssid == WIFI_SSIDS[k]) pass = WIFI_PASSES[k];
    String w = "WIFI:T:WPA;S:"; qrEsc(w, ssid.c_str()); w += ";P:"; qrEsc(w, pass); w += ";;";
    qrUrl = "http://" + WiFi.localIP().toString() + "/";
    makeQr(0, w.c_str());
    makeQr(1, qrUrl.c_str());
  }
  idleN = 0; winkL.target = 0;
  voiceCut();
  chirp(1500, 2300, 90, EASE_OUT); rest(30); chirp(2300, 2900, 70, EASE_OUT);
  Serial.printf("QR: showing the phone QR codes%s\n", qrSz[1] ? "" : " (MISO is not on Wi-Fi yet)");
}

void closeQr(const char *why) {
  if (!qrMode) return;
  qrMode = false;
  Serial.printf("QR: closed (%s)\n", why);
}

void textAt(const char *t, int cx, int y, int size, uint16_t c) {   // text centred on cx
  canvas->setTextSize(size);
  canvas->setTextColor(c);
  canvas->setCursor(cx - (int)strlen(t) * 3 * size, y);
  canvas->print(t);
}

void drawQrBlock(int slot, int x, int y, int s) {
  int n = qrSz[slot];
  for (int r = 0; r < n; r++)
    for (int c = 0; c < n; c++)
      if (qrMod[slot][r * n + c]) canvas->fillRect(x + c * s, y + r * s, s, s, ILI9341_BLACK);
}

void drawQrScreen() {                    // black on white: phones read it best
  canvas->fillScreen(ILI9341_WHITE);
  const uint16_t INK = rgb(20, 24, 30), SOFT = rgb(95, 105, 115), ACC = rgb(0, 130, 165);
  if (!qrSz[0] || !qrSz[1]) {
    textAt("MISO isn't on Wi-Fi yet", SCREEN_W / 2, 88, 2, INK);
    textAt("Turn the phone hotspot on (2.4 GHz band)", SCREEN_W / 2, 122, 1, SOFT);
    textAt("tap MISO's head to close", SCREEN_W / 2, 222, 1, SOFT);
    return;
  }
  textAt("Scan me with your phone", SCREEN_W / 2, 8, 2, INK);
  int gap = 22;
  int s = min(4, (SCREEN_W - 3 * gap) / (qrSz[0] + qrSz[1]));
  int wA = qrSz[0] * s, wB = qrSz[1] * s, h = max(wA, wB);
  int x = (SCREEN_W - wA - gap - wB) / 2, y = 34;
  drawQrBlock(0, x, y + (h - wA) / 2, s);
  drawQrBlock(1, x + wA + gap, y + (h - wB) / 2, s);
  textAt("1. Join Wi-Fi", x + wA / 2, y + h + 8, 1, ACC);
  textAt("2. Open MISO", x + wA + gap + wB / 2, y + h + 8, 1, ACC);
  textAt(qrUrl.c_str(), SCREEN_W / 2, y + h + 26, 1, SOFT);
  textAt("tap MISO's head to close", SCREEN_W / 2, 226, 1, SOFT);
}

void wifiCheck() {
  if (cloudQ) {                           // MISO uses Wi-Fi for the cloud: report the connection, don't switch it off
    if (WiFi.status() == WL_CONNECTED)
      Serial.printf("DIAG wifi  connected, %d dBm, IP %s | cloud: %s, %lu readings sent, %d waiting, last code %d\n",
                    (int)WiFi.RSSI(), WiFi.localIP().toString().c_str(),
                    cloudOkAt ? "uploading" : (cloudTimeOk ? "not accepted yet" : "waiting for the internet clock"),
                    (unsigned long)cloudSent, (int)uxQueueMessagesWaiting(cloudQ), (int)cloudCode);
    else {
      Serial.printf("DIAG wifi  NOT connected: %s\n", wifiLastWhy == 2 ? "the network is visible but refused MISO (password?)"
                    : "MISO's network is not visible on 2.4 GHz. Turn the phone hotspot on and set its band to 2.4 GHz");
    }
    Serial.printf("DIAG telegram %s\n", !tgOn() ? "off (no bot token in miso_secrets.h)" : tgCode == 200 ? "OK, last message delivered" : tgCode ? "last send failed" : "on, nothing sent yet");
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  int n = WiFi.scanNetworks();           // about 2-3 s
  if (n < 0) {
    Serial.printf("DIAG wifi  radio ERROR (scan failed, code %d)\n", n);
  } else {
    Serial.printf("DIAG wifi  radio OK, %d networks found, MAC %s\n", n, WiFi.macAddress().c_str());
    for (int i = 0; i < n && i < 6; i++)
      Serial.printf("DIAG wifi    %-24s %4d dBm  ch %2d  %s\n", WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i),
                    WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open (may need a web login)" : "password");
  }
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);                   // radio off again (MISO doesn't use Wi-Fi yet)
}

// ================================================================ analog room sensors (light, air) on core 0
// All ADC reads happen in this one task (per-pin ADC settings are unreliable across cores on core 3.x).
// (The KY-039 heart sensor was removed on 2026-12-10: it only ever read ~0 V.)
// DHT11, read here on core 0 (not in the face loop). The DHT library switched interrupts off for the whole read and
// timed out by counting loop cycles: when the sensor glitched (e.g. servo current during a head shake) it spun for
// over 300 ms and the interrupt watchdog RESET MISO. This reader limits every wait in microseconds (whole read < 12 ms).
volatile float dhtT = NAN, dhtH = NAN;
volatile uint32_t dhtSeq = 0;
portMUX_TYPE dhtMux = portMUX_INITIALIZER_UNLOCKED;
bool dhtRead(float &t, float &h) {
  const gpio_num_t P = (gpio_num_t)DHT_PIN;
  uint8_t d[5] = {0, 0, 0, 0, 0};
  pinMode(DHT_PIN, OUTPUT); digitalWrite(DHT_PIN, LOW);
  vTaskDelay(pdMS_TO_TICKS(20));         // start signal (>= 18 ms); the other tasks run meanwhile
  bool ok = true;
  pinMode(DHT_PIN, INPUT_PULLUP);
  portENTER_CRITICAL(&dhtMux);
  auto wait = [&](int level, uint32_t limit) -> int32_t {   // how long the line stays at `level` (-1 = too long)
    uint32_t t0 = (uint32_t)esp_timer_get_time();
    while (gpio_get_level(P) == level) if ((uint32_t)esp_timer_get_time() - t0 > limit) return -1;
    return (int32_t)((uint32_t)esp_timer_get_time() - t0);
  };
  if (wait(1, 200) < 0 || wait(0, 150) < 0 || wait(1, 150) < 0) ok = false;   // the sensor's "here I am"
  for (int i = 0; ok && i < 40; i++) {
    if (wait(0, 120) < 0) { ok = false; break; }
    int32_t hi = wait(1, 150);           // 26-28 us high = 0, 70 us = 1
    if (hi < 0) { ok = false; break; }
    d[i / 8] = (uint8_t)((d[i / 8] << 1) | (hi > 45 ? 1 : 0));
  }
  portEXIT_CRITICAL(&dhtMux);
  if (!ok || (uint8_t)(d[0] + d[1] + d[2] + d[3]) != d[4]) return false;
  h = d[0] + d[1] * 0.1f;
  t = (d[2] & 0x7F) + (d[3] & 0x7F) * 0.1f;
  if ((d[2] | d[3]) & 0x80) t = -t;
  return true;
}

void analogTask(void *) {
  bool lightFloat = false, mqFloat = false;
  int dhtFails = 0;
  uint32_t tick = 0;
  float mqAvg = -1;
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(200));   // 5 readings a second
    if (diagReq) {                       // command D: check each analog sensor's wire, then back to normal
      diagReq = false;
      diagAnalog("light", LIGHT_PIN, 1);
      diagAnalog("air", MQ135_PIN, 2);   // x2: the 10k/10k divider
      lightFloat = pinFloats(LIGHT_PIN); mqFloat = pinFloats(MQ135_PIN);
      diagDone = true;
      continue;
    }
    if (tick % 12 == 5) {                // DHT11 every 2.4 s; one failed read keeps the last values, 3 in a row = no reading
      float t, h;
      if (dhtRead(t, h)) { dhtT = t; dhtH = h; dhtFails = 0; dhtSeq++; }
      else if (++dhtFails >= 3) { dhtT = dhtH = NAN; dhtSeq++; }
    }
    if (tick++ % 50 == 0) { lightFloat = pinFloats(LIGHT_PIN); mqFloat = pinFloats(MQ135_PIN); }   // every 10 s
    // 8 reads each, the 2 highest and 2 lowest dropped (a loose wire or a spike can't move the reading)
    int la[8], ma[8];
    for (int i = 0; i < 8; i++) { la[i] = analogReadMilliVolts(LIGHT_PIN); ma[i] = analogReadMilliVolts(MQ135_PIN); }
    std::sort(la, la + 8); std::sort(ma, ma + 8);
    int l = (la[2] + la[3] + la[4] + la[5]) / 4, m = (ma[2] + ma[3] + ma[4] + ma[5]) / 4;
    lightMv = lightFloat ? -1 : l;
    // air: x2 undoes the 10k/10k divider; averaged over ~2 s, because single MQ-135 readings jump by +/-90 mV
    // (that noise used to fake "stinky" reactions)
    float mqNow = m * 2.0f;
    if (mqFloat) mqAvg = -1;
    else mqAvg = mqAvg < 0 ? mqNow : mqAvg + (mqNow - mqAvg) * 0.1f;
    mqMv = mqAvg < 0 ? -1 : (int)lroundf(mqAvg);
  }
}

// ================================================================ wake word ON MISO ("MEE-so"): no internet, instant
// Sahaj teaches MISO the name once (command E: say it 5 times). Every 12.5 ms the last 32 ms of sound becomes 12 MFCCs
// (the shape of the voice: Hamming window -> FFT -> 20 mel bands -> log -> DCT). While someone talks, the last 1.2 s
// is compared with the 5 recordings by dynamic time warping (DTW lines up fast and slow speech; free start and end, so
// "hey MEE-so" works too). Close enough = MISO was called. Nothing goes to the internet before that: only the question.
// With no taught name, MISO falls back to asking Gemini about the first second (slower, limited per minute).
const int KW_N = 256, KW_HOP = 100, KW_MEL = 20, KW_CEP = 12, KW_RING = 192, KW_TMAX = 80, KW_TN = 5, KW_WIN = 96;
const float KW_Q = 8.0f;                 // stored templates: int8 = value x 8
float kwWin[KW_N], kwTw[KW_N / 2][2], kwDct[KW_CEP][KW_MEL];
float kwMelLo[KW_MEL], kwMelMid[KW_MEL], kwMelHi[KW_MEL];
float kwHist[KW_N];
int kwHistPos = 0, kwHop = 0;
uint32_t kwHistN = 0, kwFrames = 0;
float (*kwFeat)[KW_CEP] = nullptr, kwLvl[KW_RING];   // (kwFeat in PSRAM, made by kwInit)
int8_t kwT[KW_TN][KW_TMAX][KW_CEP];
uint8_t kwTLen[KW_TN];
int kwTCount = 0;
float kwThresh = 0, kwSens = 1.0f;
// (enrollStep, enrollFeedback, enrollReq, touchTalkReq, wakeTouch are with the other globals at the top)

void kwInit() {
  if (!kwFeat) kwFeat = (float (*)[KW_CEP])ps_calloc(KW_RING, sizeof(float) * KW_CEP);
  for (int i = 0; i < KW_N; i++) kwWin[i] = 0.54f - 0.46f * cosf(2 * PI * i / (KW_N - 1));
  for (int i = 0; i < KW_N / 2; i++) { kwTw[i][0] = cosf(2 * PI * i / KW_N); kwTw[i][1] = -sinf(2 * PI * i / KW_N); }
  auto mel = [](float f) { return 2595.0f * log10f(1 + f / 700.0f); };
  auto hz = [](float m) { return 700.0f * (powf(10, m / 2595.0f) - 1); };
  float m0 = mel(125), m1 = mel(3800), bins[KW_MEL + 2];
  for (int i = 0; i < KW_MEL + 2; i++) bins[i] = hz(m0 + (m1 - m0) * i / (KW_MEL + 1)) / (8000.0f / KW_N);
  for (int b = 0; b < KW_MEL; b++) { kwMelLo[b] = bins[b]; kwMelMid[b] = bins[b + 1]; kwMelHi[b] = bins[b + 2]; }
  for (int c = 0; c < KW_CEP; c++)
    for (int b = 0; b < KW_MEL; b++) kwDct[c][b] = sqrtf(2.0f / KW_MEL) * cosf(PI * (c + 1) * (b + 0.5f) / KW_MEL);
}

void kwFrame(float *out) {               // 12 MFCCs of the last 256 samples
  static float re[KW_N], im[KW_N];
  for (int i = 0; i < KW_N; i++) { re[i] = kwHist[(kwHistPos + i) % KW_N] * kwWin[i]; im[i] = 0; }
  for (int i = 1, j = 0; i < KW_N; i++) {  // FFT (radix 2): bit-reversed order, then butterflies
    int bit = KW_N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { float t = re[i]; re[i] = re[j]; re[j] = t; }
  }
  for (int len = 2; len <= KW_N; len <<= 1) {
    int step = KW_N / len, h = len / 2;
    for (int i = 0; i < KW_N; i += len)
      for (int k = 0; k < h; k++) {
        float wr = kwTw[k * step][0], wi = kwTw[k * step][1];
        int a = i + k, b = a + h;
        float xr = re[b] * wr - im[b] * wi, xi = re[b] * wi + im[b] * wr;
        re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
      }
  }
  float lm[KW_MEL];
  for (int b = 0; b < KW_MEL; b++) {
    float e = 0;
    for (int k = (int)kwMelLo[b] + 1; k < kwMelHi[b] && k <= KW_N / 2; k++) {
      float w = k <= kwMelMid[b] ? (k - kwMelLo[b]) / (kwMelMid[b] - kwMelLo[b]) : (kwMelHi[b] - k) / (kwMelHi[b] - kwMelMid[b]);
      e += w * (re[k] * re[k] + im[k] * im[k]);
    }
    lm[b] = logf(e + 1e6f);              // (samples are 24-bit numbers: a quiet room is far above this floor)
  }
  for (int c = 0; c < KW_CEP; c++) { float s = 0; for (int b = 0; b < KW_MEL; b++) s += kwDct[c][b] * lm[b]; out[c] = s; }
}

// new 8 kHz samples -> a feature frame every 100 samples. Cepstral mean normalisation: the room's and the mic's own
// "colour" (a slow average of the voiced frames, ~1.5 s) is taken away, so only the shape of the words is compared.
float kwMean[KW_CEP];
bool kwMeanOk = false;
void kwPush(const int32_t *s, int n, float lvl, bool voiced) {
  for (int i = 0; i < n; i++) {
    kwHist[kwHistPos] = (float)s[i];
    kwHistPos = (kwHistPos + 1) % KW_N;
    kwHistN++;
    if (++kwHop >= KW_HOP && kwHistN >= KW_N) {
      kwHop = 0;
      int r = kwFrames % KW_RING;
      float f[KW_CEP];
      kwFrame(f);
      if (!kwMeanOk) { memcpy(kwMean, f, sizeof f); kwMeanOk = true; }
      if (voiced) for (int c = 0; c < KW_CEP; c++) kwMean[c] += (f[c] - kwMean[c]) * 0.008f;
      for (int c = 0; c < KW_CEP; c++) kwFeat[r][c] = f[c] - kwMean[c];
      kwLvl[r] = lvl;
      kwFrames++;
    }
  }
}

// DTW of a taught recording T (m frames) inside X (n frames), free start and end in X, slope 1/2..2.
// Returns the average distance per step along the best path (smaller = more alike).
float kwDtw(const int8_t (*T)[KW_CEP], int m, const float (*X)[KW_CEP], int n) {
  const int NM = 128;
  if (m < 4 || n < m / 2 + 2 || n > NM) return 1e9f;
  const float INF = 1e30f;
  static float g[3][NM], dl[2][NM];
  static uint16_t st[3][NM];
  float *gA = g[0], *gB = g[1], *gC = g[2], *dP = dl[0], *dC = dl[1];
  uint16_t *sA = st[0], *sB = st[1], *sC = st[2];
  for (int j = 0; j < n; j++) gA[j] = gB[j] = INF;
  for (int i = 0; i < m; i++) {
    float t[KW_CEP];
    for (int c = 0; c < KW_CEP; c++) t[c] = T[i][c] / KW_Q;
    for (int j = 0; j < n; j++) {
      float s = 0;
      for (int c = 0; c < KW_CEP; c++) { float d = t[c] - X[j][c]; s += d * d; }
      dC[j] = sqrtf(s);
    }
    for (int j = 0; j < n; j++) {
      if (i == 0) { gC[j] = 2 * dC[j]; sC[j] = j; continue; }
      float best = INF; uint16_t bs = 0;
      if (j >= 1 && gB[j - 1] < INF) { float v = gB[j - 1] + 2 * dC[j]; if (v < best) { best = v; bs = sB[j - 1]; } }
      if (j >= 2 && gB[j - 2] < INF) { float v = gB[j - 2] + 2 * dC[j - 1] + dC[j]; if (v < best) { best = v; bs = sB[j - 2]; } }
      if (i >= 2 && j >= 1 && gA[j - 1] < INF) { float v = gA[j - 1] + 2 * dP[j] + dC[j]; if (v < best) { best = v; bs = sA[j - 1]; } }
      gC[j] = best; sC[j] = bs;
    }
    float *tg = gA; gA = gB; gB = gC; gC = tg;
    uint16_t *ts = sA; sA = sB; sB = sC; sC = ts;
    float *td = dP; dP = dC; dC = td;
  }
  float res = 1e9f;
  for (int j = 0; j < n; j++) if (gB[j] < INF) res = min(res, gB[j] / (m + j - sB[j] + 1));
  return res;
}

float kwBest(int nWin) {                 // the closest taught recording to the last nWin frames
  static float (*X)[KW_CEP] = (float (*)[KW_CEP])ps_malloc(KW_WIN * sizeof(float) * KW_CEP);
  int n = min<uint32_t>(min(nWin, KW_WIN), kwFrames);
  for (int k = 0; k < n; k++) memcpy(X[k], kwFeat[(kwFrames - n + k) % KW_RING], sizeof X[0]);
  float best = 1e9f;
  for (int t = 0; t < kwTCount; t++) best = min(best, kwDtw(kwT[t], kwTLen[t], X, n));
  return best;
}

// All 5 recordings learned: an odd one out (a cough, a cut-off word) is dropped, and the "close enough" line comes from
// how alike the rest are to each other
void kwFinishEnroll() {
  static float (*X)[KW_CEP] = (float (*)[KW_CEP])ps_malloc(KW_TMAX * sizeof(float) * KW_CEP);
  float D[KW_TN][KW_TN] = {{0}}, avg[KW_TN];
  for (int a = 0; a < KW_TN; a++)
    for (int b = 0; b < KW_TN; b++) {
      if (a == b) continue;
      for (int k = 0; k < kwTLen[b]; k++) for (int c = 0; c < KW_CEP; c++) X[k][c] = kwT[b][k][c] / KW_Q;
      D[a][b] = min(kwDtw(kwT[a], kwTLen[a], X, kwTLen[b]), 50.0f);
    }
  for (int a = 0; a < KW_TN; a++) { avg[a] = 0; for (int b = 0; b < KW_TN; b++) if (a != b) avg[a] += (D[a][b] + D[b][a]) / 2; avg[a] /= KW_TN - 1; }
  float sorted[KW_TN]; memcpy(sorted, avg, sizeof avg);
  std::sort(sorted, sorted + KW_TN);
  float med = sorted[KW_TN / 2];
  bool keep[KW_TN]; int kept = 0;
  for (int a = 0; a < KW_TN; a++) { keep[a] = avg[a] <= med * 1.4f; kept += keep[a]; }
  float sum = 0; int n = 0;
  for (int a = 0; a < KW_TN; a++) for (int b = 0; b < KW_TN; b++) if (a != b && keep[a] && keep[b]) { sum += D[a][b]; n++; }
  float mean = n ? sum / n : med;
  int w = 0;                                            // pack the kept recordings to the front
  for (int a = 0; a < KW_TN; a++) if (keep[a]) { if (w != a) { memcpy(kwT[w], kwT[a], sizeof kwT[0]); kwTLen[w] = kwTLen[a]; } w++; }
  for (int a = w; a < KW_TN; a++) kwTLen[a] = 0;
  kwThresh = mean * 1.0f;                // (1.3 let any speech through in a noisy room; ">" / "<" fine-tune it)
  kwTCount = w;
  float mx = 0;
  for (int a = 0; a < KW_TN; a++) if (keep[a]) mx = max(mx, avg[a]);
  size_t wr = prefs.putBytes("kw3T", kwT, sizeof kwT);
  prefs.putBytes("kw3L", kwTLen, sizeof kwTLen);
  prefs.putFloat("kw3Th", kwThresh);
  prefs.putUChar("kw3N", kwTCount);
  Serial.printf("Voice: learned the name from %d of 5 recordings (alike %.2f, odd-one-out limit %.2f -> called below %.2f)%s\n",
                kwTCount, mean, med * 1.4f, kwThresh, wr == sizeof kwT ? "" : " - could NOT save it, it is lost at restart");
  (void)mx;
}

void kwLoad() {
  for (const char *k : {"kwT", "kwL", "kwTh", "kw2T", "kw2L", "kw2Th", "kw2N"}) if (prefs.isKey(k)) prefs.remove(k);   // older formats
  kwSens = prefs.getFloat("kwS", 1.0f);
  if (prefs.getBytesLength("kw3T") == sizeof kwT && prefs.getBytes("kw3L", kwTLen, sizeof kwTLen) == sizeof kwTLen) {
    prefs.getBytes("kw3T", kwT, sizeof kwT);
    kwThresh = prefs.getFloat("kw3Th", 0);
    kwTCount = kwThresh > 0 ? prefs.getUChar("kw3N", KW_TN) : 0;
  }
}

// ================================================================ microphone: INMP441 on I2S, loudness in about dB SPL
// 16 kHz stereo frames (the mic talks on one channel, chosen by its L/R pin). Each 25 ms block: high-pass (drops DC
// and desk rumble), RMS -> dBFS -> dB SPL (INMP441: -26 dBFS = 94 dB SPL, so SPL = dBFS + 120). MISO's own buzzer and
// servos are left out, so the noise level and the "loud sound" reaction only follow the room.
I2SClass micI2S;

void micTask(void *) {
  micI2S.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);          // bit clock, word select, (no output), data in
  if (!micI2S.begin(I2S_MODE_STD, 16000, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("ERROR: the microphone (I2S) did not start");
    vTaskDelete(nullptr);
  }
  int32_t *buf = (int32_t *)ps_malloc(800 * sizeof(int32_t));   // 400 stereo frames = 25 ms (PSRAM)
  static float blk[400];                                // this block's samples of the mic channel (for recording)
  const int PRE_BL = 80;                                // the last 2 s at 8 kHz (25 ms blocks), so the name and the
  int32_t *pre = (int32_t *)ps_malloc(PRE_BL * 200 * 4);   // start of a sentence are never cut off
  if (pre) memset(pre, 0, PRE_BL * 200 * 4);
  int preHead = 0, loudRun = 0, quietRun = 0, voiced = 0, after = 0, blocks = 0, ci = 0;
  bool rechecked = false;
  static uint32_t checkAt[6] = {0};                     // times of the last 6 name checks (Gemini fallback)
  float spk = 0;                                        // how loud the speaker is (finds the end of the question)
  uint32_t kwNext = 0, kwVoiceAt = 0, eStart = 0, eLast = 0, eDeadline = 0;
  float burstBest = 1e9f;
  bool eRec = false;
  uint32_t qGraceUntil = 0;                             // the question starts counting after the end of the name
  kwInit();
  float hpIn[2] = {0, 0}, hpOut[2] = {0, 0}, bg = NAN;
  int dead[2] = {0, 0};
  double winE = 0; long winN = 0; float winPeak = -999; uint32_t winStart = millis(), ownUntil = 0, buzzUntil = 0;
  for (;;) {
    size_t bytes = micI2S.readBytes((char *)buf, 800 * sizeof(int32_t));
    int frames = bytes / 8;
    if (frames <= 0) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
    double e[2] = {0, 0};
    bool same[2] = {true, true};
    for (int i = 0; i < frames; i++)
      for (int c = 0; c < 2; c++) {
        int32_t raw = buf[2 * i + c];
        if (raw != buf[c]) same[c] = false;
        float x = (float)(raw >> 8);                    // the 24-bit sample
        float y = x - hpIn[c] + 0.975f * hpOut[c];      // high-pass at about 65 Hz
        hpIn[c] = x; hpOut[c] = y;
        e[c] += (double)y * y;
        if (c == micChannel && i < 400) blk[i] = y;
      }
    for (int c = 0; c < 2; c++) dead[c] = same[c] ? min(dead[c] + 1, 1000) : 0;
    // L/R to GND = left channel; if left never changes but right does, the mic is on the right
    if (dead[0] > 40 && dead[1] == 0) micChannel = 1;
    else if (dead[1] > 40 && dead[0] == 0) micChannel = 0;
    int ch = micChannel;
    micOk = dead[ch] < 40;                              // 1 s of one fixed value = no signal (SD, L/R or 3V3 wiring)
    uint32_t now = millis();
    if (voiceBusy || headMoving) ownUntil = now + 250;  // MISO's own chirps and servo whirr don't count
    if (voiceBusy) buzzUntil = now + 250;               // (the wake word only skips the buzzer: the head moves a lot)
    if (micOk && now >= ownUntil) {
      float spl = 20.0f * log10f(max(sqrtf((float)(e[ch] / frames)), 1.0f) / 8388608.0f) + 120.0f;
      if (isnan(bg)) bg = spl;
      bg += (spl - bg) * (spl < bg ? 0.1f : 0.003f);    // quiet background: drops fast, rises slowly
      // a startle only for a SHORT loud sound (clap, bang): its loud part lasts <= 3 blocks (75 ms) and it then falls
      // 15 dB. A loud word ("MEE-so" said close to the mic) stays loud longer and must not make MISO jump: the jump's
      // sound and head move would cut the name in half.
      static float lb[12];
      static int ln = 0;
      static bool waitQuiet = false;
      if (waitQuiet) { if (spl < bg + 10) waitQuiet = false; }
      else if (ln == 0) { if (spl > bg + 18 && spl > 70) lb[ln++] = spl; }
      else {
        lb[ln++] = spl;
        float pk = 0;
        for (int i = 0; i < ln; i++) pk = max(pk, lb[i]);
        bool fell = spl < pk - 15 || spl < bg + 10;
        if (fell || ln >= 12) {
          int hot = 0;
          for (int i = 0; i < ln; i++) if (lb[i] > pk - 8) hot++;
          if (fell && hot <= 3) { micLoudDb = pk; micLoudAt = now; }
          else if (!fell) waitQuiet = true;                // talking / music: wait until it is quiet again
          ln = 0;
        }
      }
      if (spl > max(bg + 10, 50.0f)) userTalkAt = now;     // someone speaks (or makes a sound) close to MISO
      winE += e[ch]; winN += frames; winPeak = max(winPeak, spl);
      micBg = bg;
    }
    // ---- hands-free voice (VS_...): 25 ms blocks at 8 kHz. Only the first second of a sentence goes out to check for
    // "MISO"; the rest of the sentence keeps recording meanwhile, so nothing said after the name is lost.
    uint8_t vs = voiceState;
    int n8 = min(frames, 400) / 2;
    int32_t d8[200], q8[200];
    for (int i = 0; i < n8; i++) d8[i] = (int32_t)((blk[2 * i] + blk[2 * i + 1]) * 0.5f);   // 16 -> 8 kHz (wake word:
    // the taught recordings were made this way, so it stays). What Gemini hears goes through a proper 31-tap half-band
    // low-pass first: the 2-sample average let the "s" and "f" sounds above 4 kHz fold back down as hiss.
    {
      static const float HB[8] = {0.3137375f, -0.0930905f, 0.043989f, -0.0215919f, 0.0098041f, -0.0037725f, 0.0010645f, -0.0001259f};
      static float z[30 + 400];                          // the last 30 samples of the previous block + this block
      int nIn = n8 * 2;
      memcpy(z + 30, blk, nIn * sizeof(float));
      for (int j = 0; j < n8; j++) {
        const float *c = z + 30 + 2 * j + 1 - 15;        // centre of the filter for output j
        float y = 0.5f * c[0];
        for (int m = 0; m < 8; m++) y += HB[m] * (c[-(2 * m + 1)] + c[2 * m + 1]);
        q8[j] = (int32_t)y;
      }
      memmove(z, z + nIn, 30 * sizeof(float));
    }
    float lvl = 20.0f * log10f(max(sqrtf((float)(e[ch] / frames)), 1.0f) / 8388608.0f) + 120.0f;
    bool own = now < ownUntil;                           // MISO's own chirps / servos: neither voice nor quiet
    if (pre) {                                           // always keep the last 2 s
      memcpy(pre + preHead * 200, q8, n8 * 4);
      if (n8 < 200) memset(pre + preHead * 200 + n8, 0, (200 - n8) * 4);
      preHead = (preHead + 1) % PRE_BL;
    }
    auto copyLast = [&](int nb) {                        // the last nb blocks -> the start of the recording
      int k = 0;
      for (int b = 0; b < nb && pre; b++) { memcpy(clipBuf + k, pre + ((preHead - nb + b + PRE_BL) % PRE_BL) * 200, 800); k += 200; }
      clipLen = k;
    };
    bool buzz = now < buzzUntil;
    // wake-word features. The voice "average" (cepstral mean) learns only from real sounds around MISO, never from its
    // own servo whirr or chirps: the head moves often, and that noise made the first "MEE-so" after a pause score badly.
    if (micOk) kwPush(d8, n8, buzz ? -1000.0f : lvl, !own && !isnan(bg) && lvl > bg + 6);
    // ---- teaching the name (command E): 5 recordings of "MEE-so", each a word between short pauses
    if (enrollReq && micOk && !isnan(bg)) {
      enrollReq = false; enrollStep = 0; eRec = false; eDeadline = now + 90000;
      if (vs <= VS_LISTEN) voiceState = VS_WAIT;
      Serial.println("Voice: teaching my name - say \"MEE-so\" 5 times, with a short pause after each");
    }
    if (enrollStep >= 0 && micOk && !isnan(bg)) {
      // only close, clear speech (14 dB above the room); the word is cut to the part within 18 dB of its loudest
      // moment, so talk in the background at its edges is left out
      static float ePeak = 0;
      bool v = !own && lvl > max(bg + 14, 50.0f);
      if (!eRec) { if (v) { eRec = true; eStart = kwFrames > 10 ? kwFrames - 10 : 0; eLast = kwFrames; ePeak = lvl; } }
      else {
        if (v) { eLast = kwFrames; ePeak = max(ePeak, lvl); }
        if (kwFrames - eLast > 24 || kwFrames - eStart > 140) {   // 0.3 s quiet = the word is over
          eRec = false;
          uint32_t a = eStart, z = min(kwFrames, eLast + 6);
          while (a < z && kwLvl[a % KW_RING] < ePeak - 18) a++;
          while (z > a && kwLvl[(z - 1) % KW_RING] < ePeak - 18) z--;
          eStart = a > 3 ? a - 3 : 0;
          uint32_t end = min(kwFrames, z + 3);
          int len = end - eStart;
          if (len >= 28 && len <= KW_TMAX) {             // 0.35 - 1 s: a whole "MEE-so", not a cough or a sentence
            for (int k = 0; k < len; k++)
              for (int c = 0; c < KW_CEP; c++)
                kwT[enrollStep][k][c] = (int8_t)constrain(lroundf(kwFeat[(eStart + k) % KW_RING][c] * KW_Q), -127L, 127L);
            kwTLen[enrollStep] = len;
            enrollStep++;
            Serial.printf("Voice: got recording %d of 5 (%.2f s)\n", enrollStep, len / 80.0f);
            if (enrollStep >= KW_TN) { kwFinishEnroll(); enrollStep = -1; enrollFeedback = 3; }
            else enrollFeedback = 1;
          } else {
            enrollFeedback = 2;
            Serial.printf("Voice: that was %s - say just \"MEE-so\", then pause\n", len < 28 ? "too short" : "too long");
          }
        }
      }
      if (enrollStep >= 0 && (int32_t)(now - eDeadline) > 0) {
        enrollStep = -1; enrollFeedback = 4; kwLoad();
        Serial.println("Voice: teaching stopped (it took too long); the name MISO knew before stays");
      }
    }
    if (!(listenOn && clipBuf && micOk && !isnan(bg)) || enrollStep >= 0) {
      if (vs == VS_HEAR || vs == VS_CHECK || vs == VS_LISTEN) voiceState = VS_WAIT;
      micLevel = 0;
    } else {
      bool voicedNow = !own && lvl > bg + 6;
      micLevel = own ? micLevel * 0.8f : constrain((lvl - bg - 4) / 22.0f, 0.0f, 1.0f);
      auto append = [&]() { if (clipLen + n8 <= CLIP_MAX) { memcpy(clipBuf + clipLen, q8, n8 * 4); clipLen += n8; } };
      auto count = [&]() {
        if (own) return;
        if (voicedNow) { voiced++; after++; quietRun = 0; if (lvl > spk) spk = lvl; } else quietRun++;
      };
      auto listen = [&](bool touch) {                    // -> the listening face, record the question
        voiced = 0; after = 0; quietRun = 0; wakeTouch = touch; burstBest = 1e9f; qGraceUntil = now + (touch ? 0 : 400);
        voiceStateAt = now; voiceState = VS_LISTEN; vs = VS_LISTEN;
        if (!micReq) micReq = 3;                         // the AI task connects to Gemini while the question is asked
      };
      if (touchTalkReq) {                                // head tapped: listen right away, no name needed
        touchTalkReq = false;
        if (vs <= VS_CHECK && !micHold) { copyLast(8); spk = 0; listen(true); Serial.println("Voice: listening - ask your question now"); }
        else Serial.println("Voice: busy answering, try again in a moment");
      }
      // at most 6 name checks a minute (busy rooms; the key also has a per-minute limit), none while Google says "too many"
      bool budget = (!checkAt[ci] || now - checkAt[ci] > 60000) && (int32_t)(now - aiRestUntil) >= 0;
      switch (vs) {
        case VS_ANSWER:                                  // the last answer is still on screen: "MISO" works again
          if (kwTCount < 3 || micHold) break;            // (taught name only; never while MISO is still speaking)
          [[fallthrough]];
        case VS_WAIT: {
          if (kwTCount >= 3) {                           // the name was taught: MISO recognises it by itself
            // only close, clear speech counts: 8 dB above the room and 48 dB+ at the mic (far talk and hum don't)
            static float burstPeak = 0;
            static uint32_t quietBurstAt = 0;
            bool v = !buzz && !micHold && lvl > max(bg + 8, 48.0f);   // (was +10 / 50 dB: a normal voice from ~1 m was "too far")
            if (v) kwVoiceAt = kwFrames;
            if (!buzz && lvl > bg + 6) { burstPeak = max(burstPeak, lvl); quietBurstAt = kwFrames; }
            if (burstPeak > 0 && kwFrames - quietBurstAt > 40) {      // a sound ended that was too quiet to check
              if (voiceDebug && kwFrames - kwVoiceAt > 80) Serial.printf("Voice debug: too quiet / far to check (%.0f dB, room %.0f dB)\n", burstPeak, bg);
              burstPeak = 0;
            }
            if (kwFrames - kwVoiceAt < 40 && kwFrames >= kwNext && !micHold && now >= micRestUntil) {
              kwNext = kwFrames + 8;                     // every 100 ms while someone talks
              float s = kwBest(KW_WIN), th = kwThresh * kwSens;
              burstBest = min(burstBest, s);
              if (s < th) {
                Serial.printf("Voice: MISO was called (heard on MISO, %.2f < %.2f)\n", s, th);
                spk = 0;
                for (int k = 0; k < 40; k++) spk = max(spk, kwLvl[(kwFrames - 1 - k) % KW_RING]);
                int before = 0;                          // talk before the name ("what's the time, MEE-so?")
                for (int k = 56; k < 160; k++) if (kwLvl[(kwFrames - 1 - k) % KW_RING] > bg + 6) before++;
                copyLast(PRE_BL - 2);                    // the name and the ~1.9 s before it
                listen(false);
                if (before >= 40) after = 12;            // a question came first: a pause now may end it
              }
            } else if (burstBest < 1e8f && kwFrames - kwVoiceAt >= 40) {
              if (voiceDebug) Serial.printf("Voice debug: closest to the name %.2f (called below %.2f)\n", burstBest, kwThresh * kwSens);
              burstBest = 1e9f;
            }
            break;
          }
          // no taught name: ask Gemini about the first second (slower)
          // someone talking near MISO (about 48 dB+ at the mic), not quiet chatter across the room
          loudRun = (!own && !micHold && lvl > bg + 9 && lvl > 48) ? loudRun + 1 : 0;
          if (loudRun >= 3 && voiceDebug && !budget) Serial.println("Voice debug: someone talks, but no name checks left this minute");
          if (loudRun >= 3 && budget && now >= micRestUntil) {      // 75 ms of voice: record (with the 0.4 s before)
            if (voiceDebug) Serial.printf("Voice debug: recording (%.0f dB, room %.0f dB)\n", lvl, bg);
            copyLast(16);
            voiced = 3; after = 0; quietRun = 0; blocks = 0; rechecked = false; spk = lvl;
            voiceStateAt = now; voiceState = VS_HEAR;
          }
          break;
        }
        case VS_HEAR:
          // (MISO's own chirps / head moves meanwhile just don't count as voice; the recording goes on)
          if (micHold) { voiceState = VS_WAIT; if (voiceDebug) Serial.println("Voice debug: dropped, MISO is speaking"); break; }
          append(); count(); blocks++;
          if (voiced < 7 && quietRun >= 16) {                       // a clap or bang, not talking
            voiceState = VS_WAIT;
            if (voiceDebug) Serial.printf("Voice debug: dropped, too short for a word (%d voiced blocks)\n", voiced);
            break;
          }
          if (blocks >= 40 || (voiced >= 7 && quietRun >= 12)) {     // 1 s of talking, or a pause after a word
            if (!budget) { voiceState = VS_WAIT; if (voiceDebug) Serial.println("Voice debug: dropped, no name checks left this minute"); break; }
            wakeLen = clipLen; wakeResult = -1; after = 0; quietRun = 0;
            checkAt[ci] = now; ci = (ci + 1) % 6;
            voiceStateAt = now; voiceState = VS_CHECK;
            micReq = 1;                                  // the AI task: was it "MISO"?
          }
          break;
        case VS_CHECK:                                   // still recording while Gemini listens to the first part
          append(); count();
          if (wakeResult == 0 && after >= 8 && !rechecked) {
            rechecked = true;                            // (once per sentence: chatter shouldn't use up the checks)
            // not "MISO" so far, but someone kept talking (maybe they call MISO right now): check that newer part
            // instead of throwing it away (from 0.2 s before it, at most the last 2.4 s)
            int from = max(wakeLen - 1600, clipLen - 19200), n = clipLen - from;
            memmove(clipBuf + 1600, clipBuf + from, n * 4);
            memset(clipBuf, 0, 1600 * 4);
            clipLen = 1600 + n; voiced = after; after = 0; blocks = n / 200; quietRun = min(quietRun, 11);
            voiceStateAt = now; voiceState = VS_HEAR;
          } else if (wakeResult == 0 || now - voiceStateAt > 9000) { voiceState = VS_WAIT; micRestUntil = now + 300; }
          else if (wakeResult == 1) {
            // "hey MISO" and a pause: what came after the check was only the end of the name, so wait for the question
            // ("MISO, what's ...?" in one go keeps its question)
            if (after < 24 && quietRun >= 8) after = 0;
            voiceStateAt = now; voiceState = VS_LISTEN;
          }
          break;
        case VS_LISTEN: {                                // MISO was called: record the question
          append();
          // the question is over when THIS speaker goes quiet: quieter than the room + 6 dB, or 18 dB below their own
          // voice (other people talking further away don't keep the recording going)
          // The end of "MEE-so" itself (the name is caught while it is still being said) used to count as the
          // question, so a pause after the name ended the recording before the question came: the first 0.4 s
          // after the name don't count as the question. The question needs 0.3 s of voice; it ends after 0.9 s of
          // quiet while it is short (people pause to think at the start), 0.75 s once it is longer.
          if (!own && (int32_t)(now - qGraceUntil) >= 0) {
            if (lvl > max(bg + 6, spk - 20)) { after++; quietRun = 0; if (lvl > spk) spk = lvl; }
            else quietRun++;
          }
          uint32_t held = now - voiceStateAt;
          int needQuiet = after < 40 ? 36 : 30;
          if ((after >= 12 && quietRun >= needQuiet) || (after >= 12 && held > 8500) || clipLen + 200 > CLIP_MAX) {
            if (quietRun > 8) clipLen = clipLen - (quietRun - 8) * 200;        // keep only 0.2 s of the quiet end
            voiceStateAt = now; voiceState = VS_THINK;
            micReq = 2;
          } else if (after < 12 && held > 6000) {                              // called, then nothing
            listenGaveUp = true; voiceState = VS_WAIT; micRestUntil = now + 800;
          }
          break;
        }
        default: break;                                  // thinking / answering: the mic only measures the room
      }
    }
    if (now - winStart >= 500) {
      if (!micOk) { noiseDb = noisePeak = NAN; }
      else if (winN > 0) {
        noiseDb = 20.0f * log10f(max(sqrtf((float)(winE / winN)), 1.0f) / 8388608.0f) + 120.0f;
        noisePeak = winPeak;
      }                                                  // (a window full of MISO's own sound keeps the last value)
      winE = 0; winN = 0; winPeak = -999; winStart = now;
    }
  }
}

// hands-free voice, small signs only (the listening / thinking / answer faces are drawn with the face):
// a calm green dot = waiting for "MISO", little bars at the top = someone is talking (is it "MISO"?)
void drawListenIndicator(uint32_t now) {
  uint8_t vs = voiceState;
  if (vs == VS_HEAR || vs == VS_CHECK) {
    float lv = micLevel;
    for (int i = 0; i < 5; i++) {
      int h = 3 + (int)((4 + 10 * lv) * (0.5f + 0.5f * sinf(now * 0.02f + i * 1.3f)));
      canvas->fillRoundRect(SCREEN_W / 2 - 22 + i * 10, 12 - h / 2, 6, h, 3, rgb(120, 230, 255));
    }
  } else if (vs == VS_WAIT) {
    float k = 0.55f + 0.45f * sinf(now * 0.004f);
    canvas->fillCircle(SCREEN_W - 14, 12, 4, rgb(60 * k, 200 * k, 120 * k));
  }
}

// Listening face: where the mouth was, bars that move with the speaker's voice, and sound arcs beside the eyes
Smooth levelS {0, 0, 0.45f};
void drawListening(uint32_t now, float k, int cx, int cy, uint16_t col) {
  levelS.target = micLevel; levelS.step();
  float lv = levelS.cur;
  for (int i = 0; i < 7; i++) {
    float wav = 0.35f + 0.65f * fabsf(sinf(now * 0.013f + i * 0.85f));
    float shape = 1.0f - fabsf(i - 3) / 4.5f;          // taller in the middle
    int h = (int)((6 + 34 * lv * wav * shape + 4 * shape) * k);
    canvas->fillRoundRect(cx - 45 + i * 13, cy - h / 2, 8, max(4, h), 4, col);
  }
  drawSoundWaves(now, (0.45f + 0.55f * lv) * k);
}

// Thinking face: three dots bounce where the mouth was
void drawThinking(uint32_t now, float k, int cx, int cy, uint16_t col) {
  for (int i = 0; i < 3; i++) {
    int y = cy - (int)(9 * max(0.0f, sinf(now * 0.011f - i * 0.9f)) * k);
    canvas->fillCircle(cx - 24 + i * 24, y, max(2, (int)(7 * k)), col);
  }
}

// ---------------------------------------------------------------- waving hand ("MISO, say hi", *w)
const uint32_t WAVE_MS = 2800;
void capsule(float x0, float y0, float x1, float y1, int r, uint16_t c) {   // a thick line with round ends
  float dx = x1 - x0, dy = y1 - y0, L = sqrtf(dx * dx + dy * dy);
  if (L > 0.5f) {
    float nx = -dy / L * r, ny = dx / L * r;
    canvas->fillTriangle(x0 + nx, y0 + ny, x0 - nx, y0 - ny, x1 + nx, y1 + ny, c);
    canvas->fillTriangle(x0 - nx, y0 - ny, x1 - nx, y1 - ny, x1 + nx, y1 + ny, c);
  }
  canvas->fillCircle((int)x0, (int)y0, r, c);
  canvas->fillCircle((int)x1, (int)y1, r, c);
}

void drawHand(float wx, float wy, float ang, float arm, int grow, uint16_t c) {   // wrist at wx,wy; ang = tilt
  float cs = cosf(ang), sn = sinf(ang);
  auto P = [&](float x, float y, float &ox, float &oy) { ox = wx + x * cs - y * sn; oy = wy + x * sn + y * cs; };
  float ax, ay, bx, by;
  if (arm > 1) { P(0, 0, ax, ay); P(0, arm, bx, by); capsule(ax, ay, bx, by, 9 + grow, c); }
  const float fa[4] = {-0.42f, -0.14f, 0.14f, 0.42f}, fl[4] = {21, 26, 25, 20};
  for (int i = 0; i < 4; i++) {                           // fingers fan out from the top of the palm
    P(fa[i] * 18, -30, ax, ay); P(fa[i] * 18 + sinf(fa[i]) * fl[i], -30 - cosf(fa[i]) * fl[i], bx, by);
    capsule(ax, ay, bx, by, 6 + grow, c);
  }
  P(-14, -16, ax, ay); P(-29, -27, bx, by); capsule(ax, ay, bx, by, 6 + grow, c);   // thumb
  P(0, -20, ax, ay); canvas->fillCircle((int)ax, (int)ay, 19 + grow, c);              // palm
  P(0, -6, ax, ay); canvas->fillCircle((int)ax, (int)ay, 13 + grow, c);
}

void drawWave(uint32_t now, uint16_t col, float sk) {
  uint32_t e = now - waveStart;
  if (!waveStart || e > WAVE_MS) return;
  float up = min(min(1.0f, e / 280.0f), min(1.0f, (WAVE_MS - e) / 320.0f));
  up = 1.0f - (1.0f - up) * (1.0f - up);                  // ease out: pops up from below, sinks back down
  float sw = sinf(e * 0.0165f);                           // about 2.6 waves a second
  float ang = 0.42f * sw * min(1.0f, e / 400.0f);
  float hidden = SCREEN_H + 75, top = 214 - 90 * sk;      // wrist height when up (higher while an answer is on screen)
  float wx = SCREEN_W - 40 + 4 * sk, wy = hidden + (top - hidden) * up;
  float arm = 40 * (1 - sk);
  uint16_t dark = rgb(((col >> 11) << 3) * 0.3f, (((col >> 5) & 0x3F) << 2) * 0.3f, ((col & 0x1F) << 3) * 0.3f);
  drawHand(wx, wy, ang, arm, 3, dark);                    // a dark outline, then the hand in MISO's colour
  drawHand(wx, wy, ang, arm, 0, col);
  if (fabsf(sw) > 0.35f && up > 0.9f)                     // motion arcs on the side the hand swings to
    for (int i = 0; i < 2; i++)
      canvas->drawCircleHelper((int)wx, (int)wy - 34, 50 + i * 9, sw > 0 ? 0x2 : 0x1, rgb(255, 235, 140));
}

// ---------------------------------------------------------------- talking text: an answer comes out as words
// The eyes move up, the mouth goes away, and each word flies out from where the mouth was into its place. The words
// keep pace with whoever says them: the phone / laptop voice ({1; ... {0;), MISO's chirps, or a reading pace.
// (its variables are with the other globals at the top: the voice code above uses them)

// curly quotes, dashes, "..." and emoji -> plain characters the fonts have
void subClean(const char *in, char *out, size_t cap) {
  size_t o = 0;
  const uint8_t *p = (const uint8_t *)in;
  auto put = [&](const char *s) { while (*s && o + 1 < cap) out[o++] = *s++; };
  while (*p && o + 4 < cap) {
    if (p[0] == 0xE2 && p[1] == 0x80) {
      uint8_t c = p[2];
      if (c == 0x98 || c == 0x99) put("'"); else if (c == 0x9C || c == 0x9D) put("\"");
      else if (c == 0x93 || c == 0x94) put("-"); else if (c == 0xA6) put("..."); else put(" ");
      p += 3;
    } else if (p[0] >= 0xF0) { p += 4; }                   // emoji: no glyphs
    else if (p[0] == 0xC2 && p[1] == 0xA0) { put(" "); p += 2; }
    else if (*p == '\n' || *p == '\r' || *p == '\t') { put(" "); p++; }
    else out[o++] = (char)*p++;
  }
  out[o] = 0;
}

void subFont() { u8f.setFont(subKo ? u8g2_font_unifont_t_korean2 : u8g2_font_helvB14_tf); }

void subtitleSet(const char *text, bool ko) {
  subClean(text, subText, sizeof subText);
  subKo = ko || hasHangul(subText);
  subFont();
  int space = subKo ? 7 : 5, x = 0, line = 0;
  uint32_t t = 0;
  char tmp[64];
  subN = 0;
  const char *p = subText;
  while (*p && subN < 140) {
    while (*p == ' ') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != ' ') p++;
    int len = min((int)(p - s), 63);
    memcpy(tmp, s, len); tmp[len] = 0;
    int w = u8f.getUTF8Width(tmp);
    if (x > 0 && x + w > SUB_W) { x = 0; line++; }
    SubWord &sw = subW[subN++];
    sw.off = s - subText; sw.len = len; sw.line = line; sw.x = x; sw.w = w; sw.at = t;
    x += w + space;
    int syl = 0;                                          // how long the word takes to say
    for (int i = 0; i < len; i++) if (((uint8_t)tmp[i] & 0xC0) != 0x80) syl++;
    char last = tmp[len - 1];
    t += subKo ? 110 + 150 * syl : 90 + 45 * syl;
    if (last == ',' || last == ';' || last == ':') t += 200;
    else if (last == '.' || last == '!' || last == '?') t += 350;
  }
  subTotalMs = max<uint32_t>(t, 1);
  subShown = 0; subActive = subN > 0; subSetAt = millis(); subStart = 0; subEndAt = 0; subSpoken = false; subScale = 1.0f;
  subScroll.cur = subScroll.target = 0;
  uiThinkUntil = 0; uiListenUntil = 0;
  idleN = 0; winkL.target = 0;
}

// (re)start the words at this pace, keeping the ones already out
void subtitleGo(float scale) {
  if (!subActive) return;
  subScale = scale;
  uint32_t at = subShown < subN ? subW[subShown].at : subTotalMs;
  subStart = millis() - (uint32_t)(at * scale);
  if (subStart == 0) subStart = 1;
}

void subtitleEnd() {
  subActive = false; subN = 0; subShown = 0;
  if (voiceState == VS_ANSWER) { micRestUntil = millis() + 800; voiceState = VS_WAIT; }
}

void subtitleTick(uint32_t now) {
  if (!subActive) return;
  now = millis();                        // (set during this frame's commands, so later than the frame's start time)
  int32_t age = (int32_t)(now - subSetAt);
  if (!subStart && age > 1500) subtitleGo(1.0f);   // nobody says it out loud: a reading pace
  if (subSpoken && !lipSync && subShown < subN && subScale > 0.2f) subtitleGo(0.12f);   // the voice finished first
  if (subStart) {
    while (subShown < subN && now >= subStart + (uint32_t)(subW[subShown].at * subScale)) {
      subShown++; wordPopAt = now;
      if (!lipSync) talk.cur = max(talk.cur, 0.5f);        // the eyes bounce with every word
    }
    int line = subShown ? subW[subShown - 1].line : 0;
    subScroll.target = line >= SUB_LINES ? (line - SUB_LINES + 1) * SUB_LH : 0;
  }
  if (subShown >= subN && !subEndAt && !lipSync && !voiceBusy)   // all out (and said): time to read it
    subEndAt = now + constrain(1600 + (int)strlen(subText) * 12, 2500, 6000);
  if ((subEndAt && now > subEndAt) || age > 70000) subtitleEnd();
}

void drawSubtitle(uint32_t now, uint16_t col, float k, int mouthX, int mouthY) {
  if (!subN || k < 0.5f) return;
  subFont();
  u8f.setFontMode(1);
  u8f.setFontDirection(0);
  int scroll = (int)lroundf(subScroll.cur);
  float cr = ((col >> 11) << 3), cg = (((col >> 5) & 0x3F) << 2), cb = ((col & 0x1F) << 3);
  char tmp[64];
  for (int i = 0; i < subShown; i++) {
    const SubWord &w = subW[i];
    float tx = 10 + w.x, ty = SUB_TOP + 16 + w.line * SUB_LH - scroll;   // baseline
    float fade = constrain((ty - SUB_TOP - 2) / 14.0f, 0.0f, 1.0f) * min(1.0f, (k - 0.5f) * 2);   // the top line fades out
    if (fade <= 0.02f || ty > SCREEN_H + 16) continue;
    float r = 235, g = 240, b = 248;
    if (i == subShown - 1) {                              // the newest word flies out of the mouth into its place
      float e = min(1.0f, (now - wordPopAt) / 240.0f), s = 1.0f - (1.0f - e) * (1.0f - e) * (1.0f - e);
      float mx = mouthX - w.w / 2.0f, my = mouthY + 6;
      tx = mx + (tx - mx) * s; ty = my + (ty - my) * s;
      fade = max(fade, 0.4f + 0.6f * e);
      r = cr + (r - cr) * e; g = cg + (g - cg) * e; b = cb + (b - cb) * e;
    }
    memcpy(tmp, subText + w.off, w.len); tmp[w.len] = 0;
    u8f.setForegroundColor(rgb(r * fade, g * fade, b * fade));
    u8f.drawUTF8((int)tx, (int)ty, tmp);
  }
}

// sound waves beside the eyes: (( ))
void drawSoundWaves(uint32_t now, float k) {
  uint16_t c = rgb(150 + 105 * k, 200 + 55 * k, 255);
  for (int i = 0; i < 3; i++) {
    int r = 10 + (int)((now / 40 + i * 9) % 27);
    float fade = (1.0f - (r - 10) / 27.0f) * k;
    if (fade < 0.08f) continue;
    uint16_t cc = rgb(((c >> 11) << 3) * fade, (((c >> 5) & 0x3F) << 2) * fade, ((c & 0x1F) << 3) * fade);
    for (int w = 0; w < 2; w++) {
      canvas->drawCircleHelper(SCREEN_W - 26, EYE_CY, r + w, 0x2 | 0x4, cc);   // right side: ))
      canvas->drawCircleHelper(26, EYE_CY, r + w, 0x1 | 0x8, cc);              // left side: ((
    }
  }
}

// ================================================================ touch: one tap = next face, triple tap = knocked out
const Mood MODE_ORDER[] = {NORMAL, HAPPY, SURPRISED, SAD, ANGRY, TIRED};

void nextMode() {
  static int mi = 0;
  touchCount++;
  mi = (mi + 1) % 6;
  homeMood = MODE_ORDER[mi];
  idleN = 0; winkL.target = 0;
  if (fx != FX_NONE) { fx = FX_NONE; crossEye.target = 0; }
  voiceCut();
  setMood(homeMood);
  blink(1);
  float f = 1700 + mi * 160;             // each face has its own little "boop"
  chirp(f, f * 1.35f, 70, EASE_OUT); rest(25); chirp(f * 1.2f, f * 1.6f, 90, EASE_OUT);
  const float p = PAN_CENTER, t = TILT_CENTER;
  headGesture({{p, t + 6, 140, 120}, {p, t, 120, 0}});
  Serial.printf("Touch: mode -> %s (#%lu)\n", MOOD_NAMES[homeMood], (unsigned long)touchCount);
  nextIdle = millis() + random(20000, 40000);
}

// The KY-036 output flickers a little: a tap counts once it is steady for 50 ms.
// Taps less than 0.65 s apart are counted together; 3 or more = knocked out.
// Holding the touch for 1.2 s shows the QR codes for phones (hold again or tap to close).
void checkTouch() {
  static bool raw = false, stable = false, holdFired = false;
  static uint32_t changedAt = 0, lastTap = 0, pressedAt = 0;
  static int taps = 0;
  uint32_t now = millis();
  bool r = digitalRead(TOUCH_PIN);
  if (r != raw) { raw = r; changedAt = now; }
  if (raw != stable && now - changedAt > 50) {
    stable = raw;
    if (stable) { taps++; lastTap = now; pressedAt = now; }
    else holdFired = false;
  }
  if (stable && !holdFired && now - pressedAt > 1200) {   // hold the head: QR codes for phones
    holdFired = true;
    taps = 0;
    touchCount++;
    Serial.printf("Touch: hold -> QR code (#%lu)\n", (unsigned long)touchCount);
    if (qrMode) closeQr("held again"); else openQr();
  }
  if (taps && !stable && now - lastTap > 500) {   // tapping has finished
    if (qrMode) { touchCount++; closeQr("tap"); }
    else if (taps >= 3) { touchCount++; Serial.printf("Touch: triple tap (#%lu)\n", (unsigned long)touchCount); startFx(FX_KO, false, "triple tap"); }
    else nextMode();                     // one (or two) taps = next face / mood (Sahaj's choice, 2026-12-03)
    taps = 0;
  }
}

// ================================================================ room sensors: read, log, and react to sudden changes
void fmtVal(char *b, size_t n, float v, int dec) {
  if (isnan(v) || v < 0) snprintf(b, n, "-"); else snprintf(b, n, "%.*f", dec, v);
}

// Everything MISO senses and shows, as JSON: the "J" data line (USB) and the phone page (/api/state) use the same
size_t buildStateJson(char *out, size_t n, uint32_t now) {
  char t[8], h[8], l[8], a[8], d[8], nz[8], np[8];
  fmtVal(t, 8, tempC, 0); fmtVal(h, 8, humid, 0); fmtVal(l, 8, lightMv, 0); fmtVal(a, 8, mqMv, 0);
  fmtVal(d, 8, distCm, 0);
  fmtVal(nz, 8, micOk ? (float)noiseDb : NAN, 0); fmtVal(np, 8, micOk ? (float)noisePeak : NAN, 0);
  auto js = [](const char *v) { return strcmp(v, "-") ? v : "null"; };
  IPAddress ip = wifiUp ? WiFi.localIP() : IPAddress(0, 0, 0, 0);
  return snprintf(out, n,
    "{\"up\":%lu,\"t\":%s,\"h\":%s,\"light\":%s,\"air\":%s,\"airWarm\":%d,\"dist\":%s,\"knocks\":%lu,"
    "\"touches\":%lu,\"mood\":\"%s\",\"home\":\"%s\",\"fx\":\"%s\","
    "\"noise\":%s,\"noisePk\":%s,\"mic\":%d,"
    "\"wifi\":%d,\"rssi\":%d,\"ip\":\"%u.%u.%u.%u\",\"tg\":%d,\"cloudAge\":%ld,\"cloudQ\":%d,\"cloudCode\":%d,\"qr\":%d,\"saySeq\":%lu,\"hub\":%d,\"ai\":\"%s\","
    "\"listen\":%d,\"vstate\":%d,\"lip\":%d,\"kw\":%d,\"teach\":%d,"
    "\"pan\":%.0f,\"tilt\":%.0f,\"vol\":%d,\"idle\":%d,\"auto\":%d,\"asleep\":%d,"
    "\"amb\":{\"fog\":%.2f,\"fire\":%.2f,\"hot\":%.2f,\"cold\":%.2f,\"dark\":%.2f,\"air\":%.2f,\"near\":%.2f,\"noise\":%.2f}}",
    (unsigned long)(now / 1000), js(t), js(h), js(l), js(a), now < 180000, js(d), (unsigned long)knocks,
    (unsigned long)touchCount, MOOD_NAMES[currentMood], MOOD_NAMES[homeMood], FX_NAMES[fx],
    js(nz), js(np), (int)micOk,
    (int)wifiUp, (int)wifiRssi, ip[0], ip[1], ip[2], ip[3], tgOn() ? (tgCode == 200 ? 2 : 1) : 0, cloudOkAt ? (long)((now - cloudOkAt) / 1000) : -1L,
    cloudQ ? (int)uxQueueMessagesWaiting(cloudQ) : -1, (int)cloudCode, (int)qrMode, (unsigned long)phoneSaySeq,
    (int)(hubSeenAt && now - hubSeenAt < 30000), aiVia(), (int)listenOn, (int)voiceState, (int)lipSync,
    kwTCount > 0 ? 1 : 0, (int)enrollStep,
    pan.pos, tilt.pos, volume, idleOn, autoMode, asleep,
    ambFog.cur, ambFire.cur, ambHot.cur, ambCold.cur, ambDark.cur, ambAir.cur, ambNear.cur, ambNoise.cur);
}

void readSensors(uint32_t now) {
  static uint32_t seenDht = 0, lastUs = 0, lastLog = 0;
  if (dhtSeq != seenDht) {               // a new DHT11 reading from core 0 (every 2.4 s)
    seenDht = dhtSeq;
    float t = dhtT, h = dhtH;
    static float hb[3]; static int hn = 0;
    if (!isnan(t) && !isnan(h) && t > -20 && t < 70 && h > 0 && h <= 100) {
      tempC = t; humid = h;
      hb[hn % 3] = h; hn++;
      humSteady = hn < 3 ? h : max(min(hb[0], hb[1]), min(max(hb[0], hb[1]), hb[2]));   // median of 3
      if (isnan(tempBase)) { tempBase = t; humBase = h; }
    } else {
      tempC = humid = humSteady = NAN; hn = 0;
    }
  }
  if (now - lastUs >= 100) {             // ultrasonic: 10 times a second, never waits (the echo is timed by an interrupt;
    lastUs = now;                        //  pulseIn used to freeze the face for up to 15 ms, 4 times a second)
    static int misses = 0;               // one missed echo is common: keep the last distance until 3 misses in a row
    uint32_t us = echoUs; echoUs = 0;    // the echo of the previous ping
    if (us && us < 15000) {
      float d = us * 0.0343f / 2.0f;
      distCm = isnan(distCm) || fabsf(d - distCm) > 25 ? d : distCm + (d - distCm) * 0.6f;   // light smoothing
      misses = 0;
    } else if (++misses >= 4) distCm = NAN;
    echoRise = 0;
    digitalWrite(US_TRIG, HIGH); delayMicroseconds(10);
    digitalWrite(US_TRIG, LOW);
  }
  static uint32_t lastContacts = 0, busyUntil = 0, gestUntil = 0, winStart = 0, seenEdges = 0;
  static int winContacts = 0, winMax = 0;
  static uint8_t winHead = 0;
  static int lvlNow = -1;                // learn the shock pin's resting level: whatever it stays at for 2 s
  static uint32_t lvlSince = 0;
  int lvl = digitalRead(SHOCK_PIN);
  if (lvl != lvlNow) { lvlNow = lvl; lvlSince = now; }
  else if (now - lvlSince > 2000 && shockIdle != lvl) { shockIdle = lvl; shockFallUs = 0; }
  static uint32_t mutedAt = 0;           // the interrupt paused itself (a flood of edges): back on after 40 ms
  if (shockMuted) {
    if (!mutedAt) mutedAt = now;
    else if (now - mutedAt >= 40) { mutedAt = 0; shockFallUs = 0; shockBurst = 0; shockMuted = false; gpio_intr_enable((gpio_num_t)SHOCK_PIN); }
  } else shockBurst = 0;
  // MISO's own head moves shake the spring. Smooth "follow the eyes" moves only a little; gestures (nod, shake, the
  // reactions' moves) and their sudden stops as much as a light tap. Before, EVERY knock during any head move was
  // ignored, and the head moves every few seconds: that was the "sometimes it ignores the knock".
  if (headMoving) busyUntil = now + 300;
  if (seqLen > 0) gestUntil = now + 700;    // (the spring keeps ringing a moment after the head stops)
  if (shockEdges != seenEdges) { seenEdges = shockEdges; lastShockAt = now; }
  uint32_t contacts = shockContacts;
  uint8_t head = (int32_t)(gestUntil - now) > 0 ? 2 : (int32_t)(busyUntil - now) > 0 ? 1 : 0;   // 0 still, 1 following, 2 gesture
  if (contacts != lastContacts) {
    if (now - winStart > 200) {
      if (shockDebug && winMax) Serial.printf("Shock debug: %d contacts in 0.2 s (head %s)\n", winMax, winHead == 2 ? "gesture" : winHead ? "following" : "still");
      winStart = now; winContacts = 0; winMax = 0; winHead = 0;
    }
    winContacts += contacts - lastContacts;
    lastContacts = contacts;
    winMax = max(winMax, winContacts); winHead = max(winHead, head);
    // one hit = a burst of contacts (a real knock rings the spring for a while)
    int need = head == 2 ? SHOCK_NEED_GESTURE : head == 1 ? SHOCK_NEED_FOLLOW : 1;
    if (winContacts >= need && now - knockAt[0] > 250 && now > 3000) { winContacts = 0; registerKnock(now, ""); }
  }
  static uint32_t lastJson = 0;           // a data line twice a second, so the dashboard stays in step with the face
  if (now - lastJson >= 500) {
    lastJson = now;
    static char js[1100];
    buildStateJson(js, sizeof js, now);
    Serial.printf("J%s\n", js);
  }
  if (now - lastLog >= 3000) {
    lastLog = now;
    char t[8], h[8], l[8], a[8], d[8];
    fmtVal(t, 8, tempC, 0); fmtVal(h, 8, humid, 0); fmtVal(l, 8, lightMv, 0); fmtVal(a, 8, mqMv, 0); fmtVal(d, 8, distCm, 0);
    Serial.printf("Sensors: t=%s h=%s light=%s air=%s dist=%s knocks=%lu\n", t, h, l, a, d, (unsigned long)knocks);
  }
}

void registerKnock(uint32_t now, const char *how) {
  knocks++; lastKnockAt = now;
  knockAt[2] = knockAt[1]; knockAt[1] = knockAt[0]; knockAt[0] = now;
  Serial.printf("Knock #%lu%s\n", (unsigned long)knocks, how);
  if (fx == FX_DIZZY) { fxDur = min<uint32_t>(now - fxStart + 2500, 9000); return; }   // still shaking: dizzy for longer
  if (fx == FX_KO) return;                                // already knocked out
  bool dizzy = knockAt[2] && now - knockAt[2] < 2000 &&   // 3 knocks within 2 s = shaken
               !(fxLast[FX_DIZZY] && now - fxLast[FX_DIZZY] < FX_COOLDOWN[FX_DIZZY]);
  startFx(dizzy ? FX_DIZZY : FX_KNOCK, false, dizzy ? "shaken" : *how ? "felt + heard" : "");
}

// Light on a log scale: the photoresistor divider turns "twice as bright" into very different millivolts near the
// top (dim room, ~3000 mV) and the middle (~1500 mV). ln(brightness): +0.7 = about twice as bright.
float lightLevel(float mv) {
  float v = constrain(mv, 40.0f, 3260.0f);
  return logf(DARK_IS_HIGH ? (3300.0f - v) / v : v / (3300.0f - v));
}

// Continuous visuals that follow the live readings (the one-shot reactions only mark the start of a change)
void updateAmbient(uint32_t now) {
  // humidity clearly above its normal level (e.g. breath, a kettle) -> fog that thins as the air dries.
  // Only a real rise counts (median of 3 readings, 5 % margin): the DHT11 is +/-5 % and can read high for hours,
  // so a high absolute reading alone no longer shows fog (very humid rooms are flagged by the web app's alerts).
  ambFog.target = (!isnan(humSteady) && !isnan(humBase)) ? constrain((humSteady - humBase - 5) / 12.0f, 0.0f, 0.85f) : 0;
  // room noise from the microphone: sound waves beside the eyes when it gets loud
  ambNoise.target = (micOk && !isnan(noiseDb)) ? constrain((noiseDb - 58) / 15.0f, 0.0f, 1.0f) : 0;
  // temperature: small flames while warmer than normal, sweat when hot, shivering when cold
  ambFire.target = (!isnan(tempC) && !isnan(tempBase)) ? constrain((tempC - tempBase - 1) / 3.0f, 0.0f, 1.0f) : 0;
  ambHot.target  = !isnan(tempC) ? constrain((tempC - 29) / 4.0f, 0.0f, 1.0f) : 0;
  ambCold.target = !isnan(tempC) ? constrain((18 - tempC) / 4.0f, 0.0f, 1.0f) : 0;
  // light: darkness compared with the room's long-term normal (which follows slow daylight changes, ~4 min)
  static uint32_t lastRef = 0;
  float dark = 0;
  if (lightMv >= 0) {
    float L = lightLevel(lightMv);       // (lightRef is on the same log scale)
    if (isnan(lightRef)) lightRef = L;
    dark = constrain((lightRef - L - 0.3f) / 1.4f, 0.0f, 1.0f);   // 0.6 (sleep) = about 3x darker than normal
    if (now - lastRef >= 1000) { lastRef = now; if (dark < 0.15f) lightRef += (L - lightRef) * 0.004f; }
  } else {
    dark = ambDark.target;               // a dropped reading (loose wire): keep the last state, not a new "normal"
  }
  ambDark.target = dark;
  // air worse than the room's normal, once the MQ-135 has warmed up
  static uint32_t lastMq = 0;
  float air = 0;
  if (mqMv >= 0 && now > 180000) {
    if (isnan(mqRef)) mqRef = mqMv;
    air = constrain((mqMv - mqRef - 100) / 300.0f, 0.0f, 1.0f);
    if (now - lastMq >= 1000) { lastMq = now; if (air < 0.15f) mqRef += (mqMv - mqRef) * 0.003f; }
  } else if (mqMv < 0) {
    mqRef = NAN;
  }
  ambAir.target = air;
  // someone in front: the closer, the stronger the eye contact
  ambNear.target = (!isnan(distCm) && distCm < 70) ? constrain((70 - distCm) / 50.0f, 0.0f, 1.0f) : 0;

  // sleep after 30 s of darkness, wake up when the light comes back
  if (dark > 0.6f) { if (!darkSince) darkSince = now; } else darkSince = 0;
  const float p = PAN_CENTER, t = TILT_CENTER;
  if (asleep && (fx != FX_NONE || currentMood != TIRED)) {   // a touch, knock or command woke MISO
    asleep = false;
    if (darkSince) darkSince = now;      // still dark: falls asleep again after another 30 s
    openness.target = 1;
    Serial.println("Sleep: woken up");
  }
  if (!asleep && darkSince && now - darkSince > 30000 && fx == FX_NONE) {
    asleep = true;
    idleN = 0; winkL.target = 0;
    voiceCut();
    setMood(TIRED);
    openness.target = 0.15f;
    say(700, 1150, 650, ARC, 2, 5); rest(80); say(900, 480, 520, EASE_OUT, 3, 4);   // a yawn
    headGesture({{p, t - 15, 20, 0}});
    Serial.println("Sleep: the room stayed dark, MISO fell asleep");
  }
  if (asleep && dark < 0.35f) {
    asleep = false;
    openness.target = 1;
    setMood(homeMood); blink(2);
    chirp(1300, 2000, 80, EASE_OUT); rest(30); say(1700, 2600, 160, EASE_IN, 5, 22);   // good morning
    headGesture({{p, t + 6, 60, 200}, {p, t, 60, 0}});
    Serial.println("Sleep: the light is back, MISO woke up");
  }

  // a colour picked in the app / by the AI: back to the mood colours after 60 s
  static bool held = false;
  if (millis() < colorHoldUntil) held = true;
  else if (held) {
    held = false;
    if (tempColor) { tempColor = false; setColor(savedColor); }
    else updateColorTarget();
  }

  // now and then a sound that matches what MISO feels
  static uint32_t nextAmbSound = 0;
  if (fx == FX_NONE && !asleep && !voiceBusy && now > nextAmbSound) {
    if (ambAir.cur > 0.4f)       { say(420, 300, 90, GLIDE, 30, 60); rest(130); say(400, 290, 90, GLIDE, 30, 60); nextAmbSound = now + 20000; }
    else if (ambCold.cur > 0.5f) { say(1400, 1300, 320, GLIDE, 18, 28); nextAmbSound = now + 20000; }   // "brrr"
    else if (ambHot.cur > 0.5f)  { say(1800, 700, 450, EASE_IN, 3, 8); nextAmbSound = now + 25000; }    // "phew"
    else nextAmbSound = now + 2000;
  }
}

void stepAmbient() {
  ambFog.step(); ambFire.step(); ambHot.step(); ambCold.step(); ambDark.step(); ambAir.step(); ambNear.step(); ambNoise.step();
}

void checkEvents(uint32_t now) {
  static uint32_t lastBase = 0;
  if (now - lastBase >= 2500) {          // slowly follow each sensor's normal level
    lastBase = now;
    if (!isnan(tempC)) tempBase += (tempC - tempBase) * 0.02f;
    if (!isnan(humSteady)) humBase += (humSteady - humBase) * 0.02f;
    // light "normal": follow small drifts only; a big change (covering, a lamp) becomes normal after ~60 s
    static uint32_t lightOffSince = 0;
    if (lightMv < 0) {}                  // a dropped reading (loose wire): keep the normal level
    else if (isnan(lightBase)) lightBase = lightMv;
    else if (fabsf(lightLevel(lightMv) - lightLevel(lightBase)) < 0.35f) { lightBase += (lightMv - lightBase) * 0.08f; lightOffSince = 0; }
    else if (!lightOffSince) lightOffSince = now;
    else if (now - lightOffSince > 60000) { lightBase = lightMv; lightOffSince = 0; }
    if (mqMv >= 0) mqBase = isnan(mqBase) ? mqMv : mqBase + (mqMv - mqBase) * 0.02f;
    else mqBase = NAN;
  }
  // light: needs a working connection for 3 s, and a change that lasts about 1 s (5 readings in a row)
  static uint32_t lightOkSince = 0, lastLightCheck = 0;
  static int darkRun = 0, brightRun = 0;
  if (lightMv < 0) lightOkSince = 0; else if (!lightOkSince) lightOkSince = now;
  if (now - lastLightCheck >= 200) {
    lastLightCheck = now;
    bool ok = lightMv >= 0 && !isnan(lightBase) && lightOkSince && now - lightOkSince > 3000;
    float d = ok ? lightLevel(lightBase) - lightLevel(lightMv) : 0;   // > 0 = darker; 0.9 = about 2.5x
    darkRun = (ok && d > 0.9f) ? darkRun + 1 : 0;
    brightRun = (ok && -d > 0.9f) ? brightRun + 1 : 0;
  }

  if (fx != FX_NONE) return;
  // someone is talking to MISO: reactions (like "hello" when they lean in) would drown their words in MISO's own sounds
  if (voiceState != VS_WAIT || subActive || uiListenUntil || enrollStep >= 0) return;
  if ((int32_t)(now - userTalkAt) < 1500) return;   // someone is saying something close by (maybe "MEE-so"): wait
  char why[48];
  if (!isnan(humSteady) && humSteady - humBase >= 10) {
    snprintf(why, sizeof why, "humidity %.0f -> %.0f %%", humBase, humSteady); startFx(FX_FOG, false, why); return;
  }
  if (!isnan(tempC) && tempC - tempBase >= 2) {
    snprintf(why, sizeof why, "temperature %.0f -> %.0f C", tempBase, tempC); startFx(FX_FIRE, false, why); return;
  }
  if (!isnan(tempC) && tempC >= 32) {
    snprintf(why, sizeof why, "%.0f C", tempC); startFx(FX_HOT, false, why); return;
  }
  if (darkRun >= 5 || brightRun >= 5) {
    snprintf(why, sizeof why, "light %.0f -> %d mV", lightBase, (int)lightMv);
    startFx(darkRun >= 5 ? FX_DARK : FX_BRIGHT, false, why);
    darkRun = brightRun = 0;
    return;
  }
  if (mqMv >= 0 && !isnan(mqBase) && now > 180000 && mqMv - mqBase > max(150.0f, mqBase * 0.25f)) {
    snprintf(why, sizeof why, "air %.0f -> %d mV", mqBase, (int)mqMv); startFx(FX_STINKY, false, why); return;
  }
  static bool wasFar = true;
  if (!isnan(distCm)) {
    snprintf(why, sizeof why, "%.0f cm", distCm);
    if (distCm < 20) { startFx(FX_TOOCLOSE, false, why); return; }
    if (distCm < 60 && wasFar) { wasFar = false; startFx(FX_HELLO, false, why); return; }
    if (distCm > 90) wasFar = true;
  }
}

// Start a reaction: mood, sound and head move; the screen effect is drawn every frame while it lasts
void startFx(uint8_t type, bool test, const char *why) {
  uint32_t now = millis();
  if (type == FX_NONE || type >= FX_COUNT) return;
  if (!test && fxLast[type] && now - fxLast[type] < FX_COOLDOWN[type]) return;
  if (type == FX_KNOCK && (fx == FX_DIZZY || fx == FX_KO)) return;   // a knock interrupts anything smaller
  fxLast[type] = now;
  fx = type; fxStart = now;
  idleN = 0; winkL.target = 0; crossEye.target = 0;
  voiceCut();
  const float p = PAN_CENTER, t = TILT_CENTER;
  switch (type) {
    case FX_FOG:
      fxDur = 6500; setMood(TIRED);
      say(500, 420, 700, ARC, 6, 4); rest(200); chirp(1300, 1100, 80); rest(40); say(1100, 2000, 200, EASE_IN, 3, 20);
      idleAdd(1200, OP_LOOK, -45, -10); idleAdd(2600, OP_LOOK, 45, -10); idleAdd(4000, OP_LOOK, 0, 0);
      headGesture({{p - 15, t, 50, 900}, {p + 15, t, 50, 900}, {p, t, 50, 0}});
      break;
    case FX_FIRE:
      fxDur = 5000; setMood(SURPRISED);
      colR.target = 255; colG.target = 120; colB.target = 30;          // fire-orange eyes
      for (int i = 0; i < 3; i++) { chirp(1200, 2400, 120, EASE_IN); rest(40); }
      say(2400, 2600, 300, GLIDE, 10, 30);
      headGesture({{p - 15, t, 220, 0}, {p + 15, t, 220, 0}, {p - 15, t, 220, 0}, {p, t, 180, 0}});
      break;
    case FX_HOT:
      fxDur = 4000; setMood(TIRED);
      colR.target = 255; colG.target = 170; colB.target = 90;
      say(1800, 700, 450, EASE_IN, 3, 8);
      break;
    case FX_DIZZY:                       // spiral eyes spinning opposite ways, the face sways, stars and birds circle,
      fxDur = 4200; setMood(SURPRISED);  // then MISO shakes it off (see the loop)
      say(1800, 600, 900, GLIDE, 12, 7); rest(100); say(900, 500, 500, GLIDE, 10, 6);
      rest(250); chirp(2800, 3400, 60, EASE_OUT); rest(90); chirp(2900, 3500, 60, EASE_OUT);   // little birds
      headGesture({{p + 6, t, 70, 0}, {p + 4, t + 4, 70, 0}, {p, t + 6, 70, 0}, {p - 4, t + 4, 70, 0}, {p - 6, t, 70, 0},
                   {p - 4, t - 4, 70, 0}, {p, t - 6, 70, 0}, {p + 4, t - 4, 70, 0}, {p + 6, t, 70, 0}, {p, t, 70, 0}});
      break;
    case FX_KNOCK:                       // "> <" eyes and orange impact lines, then the eyes pop open, the face wobbles,
      fxDur = 1600; setMood(SURPRISED);  // a bump swells on top of the head with stars circling it, and "BONK!"
      chirp(2600, 3200, 50, EASE_OUT); rest(20); say(1500, 700, 260, ARC, 22, 28);   // "bonk" + a wobbly "boing"
      break;                             // (no head move: MISO's own servo jolt shook the spring = fake extra knocks)
    case FX_STINKY:
      fxDur = 5000; setMood(SAD);
      colR.target = 110; colG.target = 230; colB.target = 90;          // sickly green
      for (int i = 0; i < 3; i++) { say(420, 300, 90, GLIDE, 30, 60); rest(130); }
      headGesture({{p + 25, t - 5, 90, 2500}, {p, t, 60, 0}});
      break;
    case FX_DARK:                        // the dark closes in around the eyes, MISO looks around nervously and
      fxDur = 5600; setMood(SURPRISED);  // trembles, then switches on its own warm "night light" eyes and smiles
      chirp(900, 700, 150); rest(60); chirp(700, 450, 260, EASE_IN);                // "uh-oh"
      rest(500); say(600, 640, 500, ARC, 6, 9);                                     // a nervous "hmm..."
      rest(1300); chirp(1200, 2400, 120, EASE_OUT); rest(30); chirp(2400, 2700, 220, EASE_OUT);   // "ding!" light on
      idleAdd(600, OP_LOOK, -45, 0); idleAdd(1300, OP_LOOK, 45, 0); idleAdd(2000, OP_LOOK, -25, -12);
      idleAdd(2900, OP_LOOK, 0, -4); idleAdd(2900, OP_MOOD, HAPPY, 0);
      headGesture({{p, t - 8, 60, 2200}, {p, t + 4, 80, 600}, {p, t, 60, 0}});      // shrinks down, then perks up
      break;
    case FX_BRIGHT:                      // a flash, the eyes squeeze to slits and turn away from the sun, then MISO
      fxDur = 5200; setMood(NORMAL);     // puts on sunglasses, smiles ("cool"), and takes them off again
      chirp(2400, 1600, 180, EASE_IN); rest(60); say(1600, 1400, 300, GLIDE, 20, 30);   // "ah! too bright"
      rest(800); chirp(900, 1200, 90, EASE_OUT); rest(30); say(1200, 1800, 260, ARC, 4, 10);   // "cool"
      idleAdd(0, OP_LOOK, -35, 18); idleAdd(1500, OP_LOOK, 0, -6); idleAdd(1800, OP_MOOD, HAPPY, 0);
      headGesture({{p - 12, t - 6, 160, 1100}, {p, t + 4, 90, 300}, {p, t, 60, 0}});
      break;
    case FX_HELLO:
      fxDur = 3000; setMood(HAPPY); blink(1); look(0, 0);
      sndHello();
      headGesture({{p, t + 10, 150, 150}, {p, t, 120, 0}});
      break;
    case FX_TOOCLOSE:
      fxDur = 2500; setMood(SURPRISED); crossEye.target = 24;
      say(2600, 1200, 250, EASE_OUT, 8, 20);
      headGesture({{p, t + 12, 200, 1200}, {p, t, 80, 0}});
      break;
    case FX_LOUD:                        // a sudden loud sound (clap, bang): a startled jump
      fxDur = 1800; setMood(SURPRISED); blink(1);
      chirp(1800, 3000, 70, EASE_OUT); rest(30); say(3000, 2200, 180, EASE_OUT, 6, 25);
      headGesture({{p, t + 14, 300, 500}, {p, t, 90, 0}});
      break;
    case FX_KO:                          // "bonk!", X eyes, stars, head droops, then shakes it off
      fxDur = 4500;
      say(1500, 320, 240, EASE_IN, 0, 0); rest(120); say(800, 480, 1000, GLIDE, 10, 6);
      rest(1700); chirp(1300, 1700, 60, EASE_OUT); rest(30); chirp(1500, 2100, 80, EASE_OUT);
      headGesture({{p, t - 22, 160, 2400}, {p - 7, t, 160, 0}, {p + 7, t, 160, 0}, {p, t, 120, 0}});
      break;
  }
  Serial.printf("Effect: %s%s%s%s\n", FX_NAMES[type], *why ? " (" : "", why, *why ? ")" : "");
}

void endFx() {
  fx = FX_NONE;
  crossEye.target = 0;
  setMood(homeMood);
  look(0, 0);
  nextIdle = millis() + 15000;           // a calm pause after a reaction
}

// ---------------------------------------------------------------- effect drawing
const uint8_t BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

float fxLevel(uint32_t now, uint32_t rampIn, uint32_t rampOut) {   // 0 -> 1 -> 0 over the effect
  float e = now - fxStart, k = min(1.0f, e / rampIn);
  float left = (float)fxDur - e;
  if (left < rampOut) k = min(k, max(0.0f, left / rampOut));
  return k;
}

void drawFog(uint32_t now, float k) {    // drifting grey blobs, see-through (dithered)
  const uint16_t G1 = rgb(150, 160, 172), G2 = rgb(105, 112, 124);
  for (int b = 0; b < 8; b++) {
    int r = 38 + (b * 13) % 24;
    int span = SCREEN_W + 2 * r;
    int cx = (int)((b * 61 + now / (16 + (b % 4) * 7)) % span) - r;
    int cy = 30 + (b * 67) % 190;
    for (int yy = -r; yy <= r; yy++) {
      int py = cy + yy;
      if (py < 0 || py >= SCREEN_H) continue;
      for (int xx = -r; xx <= r; xx++) {
        int px = cx + xx;
        if (px < 0 || px >= SCREEN_W) continue;
        int d2 = xx * xx + yy * yy;
        if (d2 > r * r) continue;
        float dens = k * 0.75f * (1.0f - (float)d2 / (r * r));
        if (BAYER[py & 3][px & 3] < dens * 16) canvas->drawPixel(px, py, (b & 1) ? G1 : G2);
      }
    }
  }
}

void drawFire(uint32_t now, float k) {   // flickering flames along the bottom + rising embers
  float t = now * 0.001f;
  for (int i = 0; i < 16; i++) {
    int x = i * 21 + 10;
    float h = (48 + 28 * sinf(t * 9 + i * 1.7f) + random(0, 18)) * k;
    if (h < 4) continue;
    canvas->fillTriangle(x - 16, SCREEN_H, x + 16, SCREEN_H, x, SCREEN_H - (int)h, rgb(225, 35, 10));
    canvas->fillTriangle(x - 10, SCREEN_H, x + 10, SCREEN_H, x, SCREEN_H - (int)(h * 0.7f), rgb(255, 140, 0));
    canvas->fillTriangle(x - 5, SCREEN_H, x + 5, SCREEN_H, x, SCREEN_H - (int)(h * 0.4f), rgb(255, 230, 90));
  }
  for (int e = 0; e < 7; e++) {
    int ex = (e * 57 + (int)(t * 25)) % SCREEN_W;
    int ey = SCREEN_H - 20 - (int)((now / 6 + e * 37) % 170);
    canvas->fillCircle(ex, ey, 2, rgb(255, 200, 60));
  }
}

void drawSweat(uint32_t now) {           // a drop sliding down beside the right eye
  int x = RIGHT_CX + 54, y = EYE_CY - 50 + (int)((now % 1400) * 70 / 1400);
  uint16_t c = rgb(90, 180, 255);
  canvas->fillTriangle(x, y - 13, x - 6, y, x + 6, y, c);
  canvas->fillCircle(x, y + 2, 6, c);
  canvas->fillCircle(x - 2, y, 2, ILI9341_WHITE);
}

void drawStink(uint32_t now) {           // wavy green lines rising
  uint16_t c = rgb(120, 220, 80);
  for (int l = 0; l < 3; l++) {
    int bx = 70 + l * 90, off = (int)((now / 12 + l * 50) % 120);
    for (int y = 0; y < 70; y += 3) {
      int yy = SCREEN_H - 10 - off - y;
      int xx = bx + (int)(8 * sinf((y + now / 8.0f) * 0.12f));
      if (yy > 0) canvas->fillCircle(xx, yy, 2, c);
    }
  }
}

void drawStar(int x, int y, int r, uint16_t c) {
  canvas->fillTriangle(x, y - r, x - r / 3, y, x + r / 3, y, c);
  canvas->fillTriangle(x, y + r, x - r / 3, y, x + r / 3, y, c);
  canvas->fillTriangle(x - r, y, x, y - r / 3, x, y + r / 3, c);
  canvas->fillTriangle(x + r, y, x, y - r / 3, x, y + r / 3, c);
}

void drawSpiral(int cx, int cy, float rot, float sc, uint16_t c) {
  float px = cx, py = cy;
  for (float a = 0.2f; a < 4 * PI; a += 0.2f) {
    float r = (2 + a * 3.6f) * sc;
    float x = cx + r * cosf(a + rot), y = cy + r * sinf(a + rot);
    canvas->drawLine((int)px, (int)py, (int)x, (int)y, c);
    canvas->drawLine((int)px + 1, (int)py, (int)x + 1, (int)y, c);
    canvas->drawLine((int)px, (int)py + 1, (int)x, (int)y + 1, c);
    px = x; py = y;
  }
}

void drawBird(int x, int y, float depth, uint32_t now) {   // a little flapping bird (dizzy)
  float k = 0.45f + 0.55f * depth;
  int sz = 4 + (int)(4 * depth), flap = (int)(sz * 0.9f * sinf(now * 0.03f + x * 0.1f));
  uint16_t c = rgb(150 * k, 210 * k, 255 * k);
  canvas->fillCircle(x, y, max(2, sz / 2), c);
  thickLine(x, y, x - sz - 3, y - flap, c);
  thickLine(x, y, x + sz + 3, y - flap, c);
}

// Dizzy: the whole face sways and tilts like a boat, the spiral eyes spin opposite ways (one grows while the other
// shrinks), the mouth wobbles, and stars and birds circle the head (the ones behind are smaller and dimmer)
void drawDizzyFace(uint32_t now, uint16_t col) {
  float e = now - fxStart;
  float in = min(1.0f, e / 350.0f);
  float sway = sinf(e * 0.0042f), bob = sinf(e * 0.0084f), ang = 0.16f * sway;
  int cx = SCREEN_W / 2 + (int)(18 * sway), cy = EYE_CY + 8 + (int)(5 * bob);
  float ca = cosf(ang), sa = sinf(ang);
  for (int sd = 0; sd < 2; sd++) {
    float dx = (sd ? 1 : -1) * (float)(RIGHT_CX - SCREEN_W / 2);
    int ex = cx + (int)(dx * ca), ey = cy + (int)(dx * sa);
    float sc = in * (1.0f + (sd ? 0.12f : -0.12f) * sinf(e * 0.006f));
    drawSpiral(ex, ey, (sd ? -1.0f : 1.0f) * e * 0.009f, sc, col);
  }
  for (int k = -32; k <= 32; k += 2) {   // the wobbly mouth tilts with the face
    float mx = k, my = MOUTH_CY - EYE_CY - 8 + 5 * sinf(k * 0.28f + e * 0.012f);
    canvas->fillCircle(cx + (int)(mx * ca - my * sa), cy + (int)(mx * sa + my * ca), 3, col);
  }
  for (int i = 0; i < 5; i++) {
    float a = e * 0.0035f + i * 2 * PI / 5;
    float depth = 0.5f + 0.5f * sinf(a);
    int x = cx + (int)(125 * cosf(a)), y = 24 + (int)(14 * sinf(a));
    float k = 0.45f + 0.55f * depth;
    if (i % 2 == 0) drawStar(x, y, 4 + (int)(5 * depth), rgb(255 * k, 220 * k, 60 * k));
    else drawBird(x, y, depth, now);
  }
}

// Knock, first 170 ms: the face is squashed flat, eyes squeezed shut "> <", orange impact lines burst from the top
void drawKnockImpact(uint32_t now, uint16_t col) {
  float e = (now - fxStart) / 170.0f;
  int dy = 14 - (int)(6 * e);
  for (int sd = 0; sd < 2; sd++) {
    int cx = sd ? RIGHT_CX : LEFT_CX, dir = sd ? -1 : 1, cy = EYE_CY + dy;
    for (int o = -4; o <= 4; o++) {
      canvas->drawLine(cx - dir * 30, cy - 22 + o, cx + dir * 24, cy + o, col);
      canvas->drawLine(cx + dir * 24, cy + o, cx - dir * 30, cy + 22 + o, col);
    }
  }
  canvas->fillRoundRect(SCREEN_W / 2 - 24, MOUTH_CY + 4, 48, 9, 4, col);    // teeth clenched
  uint16_t c1 = rgb(255, 120, 30), c2 = rgb(255, 200, 60);
  for (int k = 0; k < 9; k++) {
    float a = PI * (0.12f + 0.76f * k / 8.0f), r0 = 26 + 50 * e, r1 = r0 + 30;
    thickLine(SCREEN_W / 2 + (int)(r0 * cosf(a) * 1.7f), -14 + (int)(r0 * sinf(a)),
              SCREEN_W / 2 + (int)(r1 * cosf(a) * 1.7f), -14 + (int)(r1 * sinf(a)), k & 1 ? c1 : c2);
  }
}

// Knock, afterwards: a bump swells on top of the head and stars circle it, sparks fly out and fall, "BONK!" pops up
void drawKnockAfter(uint32_t now) {
  float t = now - fxStart, left = (float)fxDur - t;
  float grow = min(1.0f, (t - 120) / 250.0f), fade = constrain(left / 350.0f, 0.0f, 1.0f);
  if (grow > 0) {                        // the bump (a pink dome at the top edge)
    int r = (int)(22 * grow * (1.0f + 0.08f * sinf(t * 0.03f)) * fade);
    if (r > 2) {
      canvas->fillCircle(SCREEN_W / 2, 0, r + 3, rgb(120 * fade, 40 * fade, 50 * fade));
      canvas->fillCircle(SCREEN_W / 2, 0, r, rgb(255 * fade, 120 * fade, 140 * fade));
      canvas->fillCircle(SCREEN_W / 2 - r / 3, r / 3, max(1, r / 5), rgb(255 * fade, 220 * fade, 225 * fade));
    }
    for (int i = 0; i < 3; i++) {        // little stars circling the bump
      float a = t * 0.009f + i * 2.094f;
      drawStar(SCREEN_W / 2 + (int)(46 * cosf(a)), 26 + (int)(9 * sinf(a)), 5, rgb(255 * fade, 225 * fade, 70 * fade));
    }
  }
  if (t < 700) {                         // sparks fly out sideways and fall
    float e = t / 700.0f;
    for (int i = 0; i < 6; i++) {
      float dir = i < 3 ? -1.0f : 1.0f, sp = 0.6f + 0.25f * (i % 3);
      int x = SCREEN_W / 2 + (int)(dir * (60 + 150 * e * sp)), y = 30 + (int)(-40 * e * sp + 160 * e * e) + (i % 3) * 8;
      drawStar(x, y, 2 + (int)(6 * (1 - e)), rgb(255, 160 + 60 * (1 - e), 50));
    }
  }
  if (t < 1150) {
    const char *W[] = {"BONK!", "OUCH!", "HEY!", "BOINK!"};
    const char *w = W[knocks % 4];
    float e = t / 1150.0f, f = e > 0.75f ? (1 - e) / 0.25f : 1.0f;
    int sz = t < 110 ? 4 : 3, tw = (int)strlen(w) * 6 * sz, x = (SCREEN_W - tw) / 2 + 70, y = 34 - (int)(10 * e);
    canvas->setTextSize(sz);
    canvas->setTextColor(rgb(150 * f, 30 * f, 20 * f)); canvas->setCursor(x + 3, y + 3); canvas->print(w);
    canvas->setTextColor(rgb(255 * f, 150 * f, 40 * f)); canvas->setCursor(x, y); canvas->print(w);
  }
}

// Dark: the darkness closes in as a soft-edged ellipse around the eyes, then opens again (night light, then normal)
void drawDarkVignette(uint32_t now) {
  float e = now - fxStart, R, end = (float)fxDur - 1000;
  auto ease = [](float u) { u = constrain(u, 0.0f, 1.0f); return u * u * (3 - 2 * u); };
  // (R = the clear area's half height; it is AX times wider. 72 = only the eyes stay lit, the rest goes dark)
  if (e < 600) R = 200 - 128 * ease(e / 600);
  else if (e < 2900) R = 72 + 3 * sinf(e * 0.006f);
  else if (e < 3500) R = 72 + 26 * ease((e - 2900) / 600);
  else if (e < end) R = 98;
  else R = 98 + 110 * ease((e - end) / 1000);
  if (R >= 200) return;
  const float B = 26, AX = 2.0f;
  const int cx = SCREEN_W / 2, cy = EYE_CY + 4;
  const uint16_t K = ILI9341_BLACK;
  for (int y = 0; y < SCREEN_H; y++) {
    float dy = y - cy, ro = R + B;
    if (fabsf(dy) >= ro) { canvas->drawFastHLine(0, y, SCREEN_W, K); continue; }
    int xo = (int)(AX * sqrtf(ro * ro - dy * dy));
    if (cx - xo > 0) canvas->drawFastHLine(0, y, cx - xo, K);
    if (cx + xo < SCREEN_W) canvas->drawFastHLine(cx + xo, y, SCREEN_W - cx - xo, K);
    int xi = fabsf(dy) < R ? (int)(AX * sqrtf(R * R - dy * dy)) : 0;
    for (int sd = -1; sd <= 1; sd += 2)
      for (int x = xi; x < xo; x++) {
        int px = cx + sd * x;
        if (px < 0 || px >= SCREEN_W) continue;
        float dx = x / AX, d = sqrtf(dx * dx + dy * dy);
        if (BAYER[y & 3][px & 3] < (d - R) / B * 16) canvas->drawPixel(px, y, K);
      }
  }
}

// Bright: warm sunlight floods in from the top right corner (dithered, so the face still shows through)
void drawSunGlow(float k) {
  if (k < 0.03f) return;
  const uint16_t Y = rgb(255, 200, 90);
  for (int y = 0; y < SCREEN_H; y += 1)
    for (int x = SCREEN_W / 3; x < SCREEN_W; x++) {
      float dx = SCREEN_W - x, dy = y, d = sqrtf(dx * dx * 0.6f + dy * dy);
      float dens = k * 0.55f * (1.0f - d / 260.0f);
      if (dens > 0 && BAYER[y & 3][x & 3] < dens * 16) canvas->drawPixel(x, y, Y);
    }
}

// Bright: the sun peeks in at the top right corner, rays turning
void drawSun(uint32_t now, float k) {
  int cx = SCREEN_W - 16, cy = 14;
  uint16_t c = rgb(255 * k, 215 * k, 70 * k);
  float rot = now * 0.0015f;
  for (int i = 0; i < 12; i++) {
    float a = rot + i * PI / 6, r0 = 34, r1 = 54 + 8 * sinf(now * 0.01f + i);
    thickLine(cx + (int)(r0 * cosf(a)), cy + (int)(r0 * sinf(a)), cx + (int)(r1 * cosf(a)), cy + (int)(r1 * sinf(a)), c);
  }
  canvas->fillCircle(cx, cy, 26, c);
  canvas->fillCircle(cx, cy, 18, rgb(255 * k, 245 * k, 170 * k));
}

// Bright: sunglasses slide down over the eyes (slide 0 = above the screen, 1 = on), with a shine sweeping across
void drawShades(int lx, int rx, int cy, float slide, uint32_t now) {
  int y = cy - (int)((1.0f - slide) * 160);
  const uint16_t L = rgb(14, 14, 20), RIM = rgb(95, 95, 115);
  const int w = 112, h = 74;
  for (int sd = 0; sd < 2; sd++) {
    int x = (sd ? rx : lx) - w / 2;
    canvas->fillRoundRect(x - 4, y - h / 2 - 4, w + 8, h + 8, 22, RIM);
    canvas->fillRoundRect(x, y - h / 2, w, h, 18, L);
    int g = (int)((now / 6) % 260) - 60;
    for (int o = 0; o < 10; o++) {
      int gx = x + g + o;
      if (gx > x + 8 && gx < x + w - 22) canvas->drawLine(gx, y - h / 2 + 8, gx + 14, y + h / 2 - 8, rgb(60 + o * 7, 60 + o * 7, 80 + o * 7));
    }
    canvas->fillCircle(x + 22, y - h / 2 + 16, 5, rgb(200, 200, 225));
  }
  thickLine(lx + w / 2, y - 14, rx - w / 2, y - 14, RIM);   // bridge
  thickLine(lx - w / 2 - 4, y - 18, 0, y - 30, RIM);        // arms
  thickLine(rx + w / 2 + 4, y - 18, SCREEN_W - 1, y - 30, RIM);
}

// Little extras that make each mood come alive (drawn on top of the normal face)
void thickLine(int x0, int y0, int x1, int y1, uint16_t c) {
  for (int o = -1; o <= 1; o++) { canvas->drawLine(x0 + o, y0, x1 + o, y1, c); canvas->drawLine(x0, y0 + o, x1, y1 + o, c); }
}

void drawMoodDecor(uint32_t now, int ox, int oy) {
  switch (currentMood) {
    case HAPPY: {                        // twinkling sparkles
      const int sx[] = {LEFT_CX - 62, RIGHT_CX + 62, SCREEN_W / 2};
      const int sy[] = {EYE_CY - 46, EYE_CY - 38, EYE_CY - 72};
      for (int i = 0; i < 3; i++) {
        float tw = 0.5f + 0.5f * sinf(now * 0.005f + i * 2.1f);
        drawStar(sx[i] + ox, sy[i] + oy, 4 + (int)(5 * tw), rgb(255, 235, 140));
      }
      break;
    }
    case SAD: {                          // a tear wells up under the left eye, then falls
      uint32_t cyc = now % 3200;
      int x = LEFT_CX + 20 + ox, y0 = EYE_CY + 44 + oy;
      uint16_t c = rgb(110, 185, 255);
      if (cyc < 700) {
        canvas->fillCircle(x, y0, (int)(cyc / 700.0f * 5), c);
      } else {
        float k = (cyc - 700) / 2500.0f;
        int y = y0 + (int)(k * k * 120);
        if (y < SCREEN_H) { canvas->fillCircle(x, y, 5, c); canvas->fillTriangle(x - 5, y, x + 5, y, x, y - 11, c); }
      }
      break;
    }
    case ANGRY: {                        // a pulsing red anger mark
      float s = 1.0f + 0.25f * sinf(now * 0.012f);
      int cx = RIGHT_CX + 60 + ox, cy = EYE_CY - 60 + oy, a = (int)(9 * s), b = (int)(3 * s);
      uint16_t c = rgb(255, 60, 60);
      for (int qx = -1; qx <= 1; qx += 2)
        for (int qy = -1; qy <= 1; qy += 2) {
          thickLine(cx + qx * a, cy + qy * b, cx + qx * b, cy + qy * b, c);
          thickLine(cx + qx * b, cy + qy * b, cx + qx * b, cy + qy * a, c);
        }
      break;
    }
    case TIRED: {                        // Z z z floating up and fading
      for (int i = 0; i < 3; i++) {
        float ph = fmodf(now / 1700.0f + i / 3.0f, 1.0f);
        int x = RIGHT_CX + 36 + (int)(ph * 34) + ox, y = EYE_CY - 34 - (int)(ph * 70) + oy;
        float fade = 1.0f - ph;
        canvas->setTextSize(1 + (int)(ph * 2.5f));
        canvas->setTextColor(rgb(200 * fade, 180 * fade, 255 * fade));
        canvas->setCursor(x, y);
        canvas->print("Z");
      }
      break;
    }
    case SURPRISED: {                    // a bouncing "!"
      int bounce = (int)(4 * fabsf(sinf(now * 0.008f)));
      int cx = SCREEN_W / 2 + ox, y = 6 - bounce;
      uint16_t c = rgb(255, 230, 90);
      canvas->fillRoundRect(cx - 4, y, 9, 22, 4, c);
      canvas->fillCircle(cx, y + 30, 4, c);
      break;
    }
    default: break;
  }
}

// Knocked out: X eyes, a small "o" mouth, stars circling
void drawKOFace(uint32_t now, uint16_t col) {
  int drop = (int)min(18.0f, (now - fxStart) / 60.0f);   // the face sinks a little
  for (int e = 0; e < 2; e++) {
    int cx = e ? RIGHT_CX : LEFT_CX, cy = EYE_CY + drop, r = 26;
    for (int o = -3; o <= 3; o++) {      // thick X
      canvas->drawLine(cx - r + o, cy - r, cx + r + o, cy + r, col);
      canvas->drawLine(cx + r + o, cy - r, cx - r + o, cy + r, col);
    }
  }
  canvas->fillCircle(SCREEN_W / 2, MOUTH_CY + drop / 2, 12, col);
  canvas->fillCircle(SCREEN_W / 2, MOUTH_CY + drop / 2, 7, ILI9341_BLACK);
  for (int s = 0; s < 4; s++) {
    float a = now * 0.005f + s * 1.571f;
    drawStar(SCREEN_W / 2 + (int)(110 * cosf(a)), 24 + drop / 3 + (int)(12 * sinf(a)), 7, rgb(255, 220, 60));
  }
}

void drawTooClose(uint32_t now, float k) {   // flashing warning border, "!" marks and the live distance
  float pulse = 0.5f + 0.5f * sinf(now * 0.014f);
  uint16_t c = rgb(255 * k, (70 + 90 * pulse) * k, 30 * k);
  for (int i = 0; i < 5; i++) canvas->drawRoundRect(i, i, SCREEN_W - 2 * i, SCREEN_H - 2 * i, 16, c);
  if (k < 0.5f) return;
  for (int s = -1; s <= 1; s += 2) {
    int x = SCREEN_W / 2 + s * 128;
    canvas->fillRoundRect(x - 4, 16, 8, 22, 4, c);
    canvas->fillCircle(x, 46, 4, c);
  }
  char t[28];
  if (!isnan(distCm) && distCm < 40) snprintf(t, sizeof t, "TOO CLOSE!  %d cm", (int)lroundf(distCm));
  else strcpy(t, "TOO CLOSE!");
  u8f.setFont(u8g2_font_helvB14_tf); u8f.setFontMode(1); u8f.setForegroundColor(c);
  u8f.drawUTF8((SCREEN_W - u8f.getUTF8Width(t)) / 2, SCREEN_H - 16, t);
}

void fxTest(char c) {                    // &f fog, &h fire, &w hot, &d dizzy, &k knock, &s stinky, &n dark, &b bright, &a hello, &c too close, &o knocked out
  const char *keys = "fhwdksnbacol";   // &l = loud sound
  const uint8_t types[] = {FX_FOG, FX_FIRE, FX_HOT, FX_DIZZY, FX_KNOCK, FX_STINKY, FX_DARK, FX_BRIGHT, FX_HELLO, FX_TOOCLOSE, FX_KO, FX_LOUD};
  const char *k = strchr(keys, c);
  if (k && c) { if (fx != FX_NONE) endFx(); startFx(types[k - keys], true, "test"); }
  else Serial.printf("? unknown effect &%c\n", c);
}

// ================================================================ idle activities: something small every 5-10 s when left alone
void idleAdd(uint16_t ms, uint8_t op, int a, int b) {
  if (idleN < 16) idleQ[idleN++] = {millis() + ms, op, (int16_t)a, (int16_t)b};
}

void idleRun() {
  uint32_t now = millis();
  for (int i = 0; i < idleN;) {
    if ((int32_t)(now - idleQ[i].at) < 0) { i++; continue; }
    IdleEv e = idleQ[i];
    idleQ[i] = idleQ[--idleN];
    switch (e.op) {
      case OP_MOOD:  setMood((Mood)e.a); break;
      case OP_LOOK:  look(e.a, e.b); break;
      case OP_BLINK: blink(e.a); break;
      case OP_WINK:  winkL.target = e.a ? 1.0f : 0.0f; break;
      case OP_MOUTH: setMouth(e.a / 100.0f, e.b / 100.0f, 38); break;
      case OP_END:   winkL.target = 0; setMood(idlePrevMood); look(0, 0); nextMood = now + 10000; break;
    }
  }
}

void idleActivity() {
  idlePrevMood = homeMood;               // go back to the face chosen by touch
  voiceCut();
  const float p = PAN_CENTER, t = TILT_CENTER;
  const int side = random(2) ? 1 : -1;
  const char *name = "";
  switch (random(9)) {
    case 0:
      name = "yawn";
      idleAdd(0, OP_MOOD, TIRED, 0); idleAdd(350, OP_MOUTH, 0, 100);
      say(600, 1000, 700, ARC, 2, 5); rest(60); say(850, 450, 600, EASE_OUT, 3, 4);
      headGesture({{p, t + 8, 40, 600}, {p, t - 6, 40, 300}, {p, t, 60, 0}});
      idleAdd(1500, OP_MOUTH, -5, 8); idleAdd(1900, OP_BLINK, 2, 0); idleAdd(2600, OP_END, 0, 0);
      break;
    case 1:
      name = "look away";
      idleAdd(0, OP_LOOK, side * 55, -8);
      headGesture({{p + side * 18, t, 70, 1400}, {p, t, 60, 0}});
      idleAdd(1900, OP_END, 0, 0);
      break;
    case 2:
      name = "curious glance";
      idleAdd(0, OP_LOOK, side * 45, -25);
      chirp(1500, 1300, 70); rest(30); say(1300, 2300, 180, EASE_IN, 3, 20);
      headGesture({{p + side * 10, t + 8, 90, 900}, {p, t, 80, 0}});
      idleAdd(1700, OP_END, 0, 0);
      break;
    case 3: {
      name = "hum a tune";
      idleAdd(0, OP_MOOD, HAPPY, 0);
      const float notes[] = {1047, 1175, 1319, 1568, 1760, 2093};   // a happy five-note scale
      int n = random(6, 10);
      uint32_t total = 0;
      for (int i = 0; i < n; i++) {
        float f = notes[random(6)];
        uint16_t d = random(2) ? 160 : 240;
        say(f * 0.97f, f, d, EASE_OUT, 3, 6); rest(40);
        total += d + 40;
      }
      headGesture({{p, t + 5, 120, 200}, {p, t - 3, 120, 200}, {p, t + 5, 120, 200}, {p, t, 100, 0}});
      idleAdd(total + 300, OP_END, 0, 0);
      break;
    }
    case 4:
      name = "sneeze";
      idleAdd(0, OP_LOOK, 0, -25); idleAdd(5, OP_MOUTH, 0, 40);
      say(900, 1300, 320, EASE_IN, 0, 0); rest(140); say(1000, 1500, 380, EASE_IN, 0, 0); rest(160);
      say(3200, 600, 140, EASE_IN, 30, 45);
      headGesture({{p, t + 10, 25, 700}, {p, t - 10, 300, 200}, {p, t, 80, 0}});
      idleAdd(1150, OP_BLINK, 1, 0); idleAdd(1160, OP_MOOD, SURPRISED, 0); idleAdd(2000, OP_END, 0, 0);
      break;
    case 5:
      name = "wink";
      idleAdd(0, OP_MOOD, HAPPY, 0); idleAdd(100, OP_WINK, 1, 0);
      chirp(1800, 2600, 90, EASE_OUT);
      idleAdd(550, OP_WINK, 0, 0); idleAdd(1300, OP_END, 0, 0);
      break;
    case 6:
      name = "look around";
      idleAdd(0, OP_LOOK, -50, 0); idleAdd(900, OP_LOOK, 50, 0); idleAdd(1800, OP_LOOK, 0, -10);
      headGesture({{p - 20, t, 60, 500}, {p + 20, t, 60, 500}, {p, t, 60, 0}});
      idleAdd(2600, OP_END, 0, 0);
      break;
    case 7:
      name = "doze off";
      idleAdd(0, OP_MOOD, TIRED, 0); idleAdd(5, OP_LOOK, 0, 22);
      rest(1700); chirp(1200, 1900, 120, EASE_IN);                // "huh?" when it wakes up
      headGesture({{p, t - 14, 18, 600}, {p, t + 4, 250, 300}, {p, t, 80, 0}});
      idleAdd(1700, OP_BLINK, 2, 0); idleAdd(1710, OP_MOOD, SURPRISED, 0); idleAdd(2600, OP_END, 0, 0);
      break;
    default:
      name = "daydream";
      idleAdd(0, OP_LOOK, side * 20, -32);
      say(700, 760, 600, ARC, 2, 4);                              // a soft "hmm"
      headGesture({{p + side * 6, t + 10, 40, 1400}, {p, t, 50, 0}});
      idleAdd(2200, OP_END, 0, 0);
      break;
  }
  Serial.printf("Idle: %s\n", name);
}

// ================================================================ serial
void printState() {
  Serial.printf("State: mood=%s auto=%s color=#%06lX size=%d,%d,%d idle=%s\n",
                MOOD_NAMES[currentMood], autoMode ? "ON" : "OFF", (unsigned long)colorHex, baseW, baseH, eyeRadius,
                idleOn ? "ON" : "OFF");
  Serial.printf("pan=%.0f (limits %.0f-%.0f, pin %d)  tilt=%.0f (limits %.0f-%.0f, pin %d)\n",
                pan.pos, pan.minDeg, pan.maxDeg, pan.pin, tilt.pos, tilt.minDeg, tilt.maxDeg, tilt.pin);
  Serial.printf("speed=%.0f deg/s  pulses=%s  follow=%s\n",
                headSpeed, (pan.on || tilt.on) ? "on" : "off (relaxed)", headFollow ? "on" : "off");
  Serial.printf("voice: volume=%d (0-3)  buzzer GPIO %d\n", volume, BUZZER_PIN);
  Serial.printf("shock: pin GPIO %d now %s, raw edges %lu, knocks %lu (idle should be HIGH with the module's + on 3V3)\n",
                SHOCK_PIN, digitalRead(SHOCK_PIN) ? "HIGH" : "LOW", (unsigned long)shockEdges, (unsigned long)knocks);
}

void printHelp() {
  Serial.println("Eyes : n h a s t u | b | l r k j c | z + - | i idle activities on/off | #RRGGBB; @x,y; =w,h,r;");
  Serial.println("Head : ^pan,tilt; ~speed; | !c centre !t test !y nod !n shake !x relax !v check !f follow");
  Serial.println("Voice: *g hello *w wave *h happy *s sad *a angry *u surprised *t sleepy *q question *y yes *n no *l laugh *b babble *x stop *v check | $text; | %0-3;");
  Serial.println("Talk : V hands-free (always on) | T talk now | E teach name | ]en|words; show words | [l; listening [t; thinking [0; | S screenshot");
  Serial.println("Test : &f fog  &h fire  &w hot  &d dizzy  &k knock  &s stinky  &n dark  &b bright  &a hello  &c too close");
  Serial.println("?    : state");
}

void headCommand(char c) {
  switch (c) {
    case 'c': headMoveTo(PAN_CENTER, TILT_CENTER); break;
    case 't': headTest(); break;
    case 'y': headNod(); break;
    case 'n': headShake(); break;
    case 'x':
      seqLen = 0; headMoving = false;
      relaxAxis(pan); relaxAxis(tilt);
      Serial.println("relaxed (no pulses); any head command wakes them up");
      break;
    case 'v': checkPulses(pan); checkPulses(tilt); break;
    case 'f':
      headFollow = !headFollow;
      Serial.printf("Head follow: %s\n", headFollow ? "ON" : "OFF");
      break;
    default: Serial.printf("? unknown head command !%c\n", c); break;
  }
}

char frameBuf[640];                      // long enough for an AI answer in Korean (UTF-8) for the phone's voice
int frameLen = -1;                       // -1 = not inside a framed command
char frameType = 0;
char prefix = 0;                         // '!' or '*' waiting for its letter

void runFramed(char type, const char *arg) {
  if (type == '#') {
    size_t n = strlen(arg);
    if (n == 6 || (n == 7 && arg[6] == 't')) {   // #RRGGBB; = new colour, #RRGGBBt; = only for a minute (the AI)
      char hex[7]; memcpy(hex, arg, 6); hex[6] = 0;
      if (n == 7) { if (!tempColor) savedColor = colorHex; tempColor = true; }
      else tempColor = false;
      colorHoldUntil = millis() + 60000;
      setColor(strtoul(hex, nullptr, 16));
    }
  } else if (type == '@') {
    int x, y;
    if (sscanf(arg, "%d,%d", &x, &y) == 2) { manualControl(); look(x, y); }
  } else if (type == '=') {
    int w, h, r;
    if (sscanf(arg, "%d,%d,%d", &w, &h, &r) == 3) {
      baseW = constrain(w, 40, 130);
      baseH = constrain(h, 30, 200);
      eyeRadius = constrain(r, 0, 65);
      applyShape();
      Serial.printf("Size: %d,%d,%d\n", baseW, baseH, eyeRadius);
    }
  } else if (type == '^') {
    char *end;
    float p = strtof(arg, &end);
    if (*end != ',') { Serial.println("? use ^pan,tilt;  e.g. ^120,80;"); return; }
    headMoveTo(p, strtof(end + 1, nullptr));
  } else if (type == '~') {
    headSpeed = constrain(strtof(arg, nullptr), 10.0f, 400.0f);
    Serial.printf("speed=%.0f deg/s\n", headSpeed);
  } else if (type == '$') {
    speakText(arg);
  } else if (type == '%') {
    volume = constrain(atoi(arg), 0, 3);
    Serial.printf("voice: volume=%d (0-3)\n", volume);
  } else if (type == '{') {              // {1; / {0; = a phone or the laptop started / stopped speaking MISO's words
    lipSyncSet(arg[0] == '1');
  } else if (type == '`') {              // `id|lang|text; = an answer from the AI hub: phones speak it, MISO shows it
    strlcpy(phoneSayBuf, arg, sizeof phoneSayBuf);
    phoneSaySeq++;
    printAnswer(arg, "");                // the phone app (served by MISO) shows + speaks it from the live stream
    const char *a = strchr(arg, '|'), *b = a ? strchr(a + 1, '|') : nullptr;
    if (b) subtitleSet(b + 1, a[1] == 'k');
  } else if (type == ']') {              // ]lang|text; = an answer from MISO's own AI: show the words
    const char *a = strchr(arg, '|');
    if (a) subtitleSet(a + 1, arg[0] == 'k');
  } else if (type == '[') {              // [l; listening, [t; thinking, [0; neither (the laptop's wake word, the AI hub)
    uint32_t now = millis();
    if (arg[0] == 'l') { if (now > uiListenUntil) listenStart(); uiListenUntil = now + 10000; uiThinkUntil = 0; }
    else if (arg[0] == 't') { uiListenUntil = 0; uiThinkUntil = now + 30000; }
    else { uiListenUntil = 0; uiThinkUntil = 0; }
  }
}

// "MISO" was heard: a little rising "bip?", a blink, eyes on the speaker, the head perks up
void listenStart() {
  if (subActive) subtitleEnd();          // called again while the last answer was still on screen
  voiceCut();
  idleN = 0; winkL.target = 0;
  blink(1);
  look(0, -4);
  nextLook = millis() + 8000;
  moodPopAt = millis();
  chirp(1500, 2300, 70, EASE_OUT);
  const float p = PAN_CENTER, t = TILT_CENTER;
  if (fx == FX_NONE) headGesture({{p, t + 6, 120, 0}});
}

// Command S: the next frame goes to the laptop as run-length-coded RGB565 in base64 lines (tools/screenshot.py).
// Written straight to the USB port (Serial0), so it doesn't fill the phones' copy of the log.
void dumpScreen() {
  const uint16_t *px = canvas->getBuffer();
  const int n = SCREEN_W * SCREEN_H;
  uint8_t run[57];
  int o = 0;
  char b64[90];
  Serial0.printf("SCR:BEGIN %d %d\n", SCREEN_W, SCREEN_H);
  auto flush = [&]() {
    size_t L = 0;
    mbedtls_base64_encode((unsigned char *)b64, sizeof b64, &L, run, o);
    b64[L] = 0;
    Serial0.printf("SCR:%s\n", b64);
    o = 0;
  };
  for (int i = 0; i < n;) {
    uint16_t c = px[i];
    int r = 1;
    while (i + r < n && r < 255 && px[i + r] == c) r++;
    run[o++] = r; run[o++] = c >> 8; run[o++] = c & 0xFF;
    if (o >= 57) flush();
    i += r;
  }
  if (o) flush();
  Serial0.println("SCR:END");
}

void handleSerial() {                   // commands from the laptop (USB) and from phones (Wi-Fi) are handled the same way
  while (Serial.available()) {
    char c = Serial.read();
    if (c != 'H') lastUserCmd = millis();   // idle activities wait while someone controls MISO (not for the hub's "I'm here")
    handleCommandChar(c);
  }
  int w;
  bool any = false;
  while ((w = webPop()) >= 0) { handleCommandChar((char)w); any = true; }
  if (any) lastUserCmd = millis();
}

void handleCommandChar(char c) {
  {
    if (frameLen >= 0) {                 // inside a framed command
      if (c == ';' || c == '\n' || c == '\r') {
        frameBuf[frameLen] = 0;
        runFramed(frameType, frameBuf);
        frameLen = -1;
      } else if (frameLen < (int)sizeof(frameBuf) - 1) {
        frameBuf[frameLen++] = c;
      }
      return;
    }
    if (prefix) {                        // second letter of !x or *x
      char p = prefix;
      prefix = 0;
      if (p == '!') headCommand(c); else if (p == '&') fxTest(c); else emote(c);
      return;
    }

    switch (c) {
      case '#': case '@': case '=': case '^': case '~': case '$': case '%': case '`': case '{': case '[': case ']':
        frameType = c; frameLen = 0; break;
      case 'S': shotReq = true; break;   // screenshot of the next frame (tools/screenshot.py)
      case 'E':                          // teach MISO its name (say "MEE-so" 5 times); E again = stop
        if (enrollStep >= 0) { enrollStep = -1; enrollFeedback = 4; kwLoad(); Serial.println("Voice: teaching stopped; the name MISO knew before stays"); }
        else if (!micOk) Serial.println("Voice: the microphone isn't working, can't learn the name");
        else enrollReq = true;
        break;
      case '>': case '<':                // hears its name more easily / more strictly (saved)
        kwSens = constrain(kwSens + (c == '>' ? 0.08f : -0.08f), 0.4f, 1.8f);
        prefs.putFloat("kwS", kwSens);
        Serial.printf("Voice: name sensitivity %.2f (%s)\n", kwSens, kwTCount ? "1.00 = as taught" : "no name taught yet");
        break;
      case 'T':                          // talk now: MISO's own mic records a question, no name needed (phone 🎤 button)
        if (!(listenOn && clipBuf && micOk)) Serial.println("Voice: MISO's ears are off (V turns them on)");
        else touchTalkReq = true;
        break;
      case 'F':                          // frame timing since the last F
        if (frN) Serial.printf("Frames: %.1f fps, %lu ms per frame on average (waiting for the screen %lu ms), slowest %lu ms, over %.1f s\n",
                               frN * 1000.0f / max<uint32_t>(1, millis() - frSince), (unsigned long)(frSum / frN),
                               (unsigned long)(frPush / frN / 1000), (unsigned long)frMax, (millis() - frSince) / 1000.0f);
        Serial.printf("Memory: internal free %u KB (largest block %u KB), PSRAM free %u KB\n", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                      (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        frN = frSum = frMax = frPush = 0; frSince = millis();
        break;
      case 'K': shockDebug = !shockDebug; Serial.printf("Shock debug: %s\n", shockDebug ? "ON" : "OFF"); break;
      case 'W': voiceDebug = !voiceDebug; Serial.printf("Voice debug: %s\n", voiceDebug ? "ON (logs what each check heard)" : "OFF"); break;
      case '!': case '*': case '&': prefix = c; break;
      case 'n': manualControl(); setMood(NORMAL); break;
      case 'h': manualControl(); setMood(HAPPY); break;
      case 'a': manualControl(); setMood(ANGRY); break;
      case 's': manualControl(); setMood(SAD); break;
      case 't': manualControl(); setMood(TIRED); break;
      case 'u': manualControl(); setMood(SURPRISED); break;
      case 'b': blink(1); Serial.println("Blink"); break;
      case 'l': manualControl(); look(-50, 0); Serial.println("Look left"); break;
      case 'r': manualControl(); look(50, 0); Serial.println("Look right"); break;
      case 'k': manualControl(); look(0, -40); Serial.println("Look up"); break;
      case 'j': manualControl(); look(0, 40); Serial.println("Look down"); break;
      case 'c': manualControl(); look(0, 0); Serial.println("Look center"); break;
      case 'D': diagReq = true; Serial.println("DIAG start (wiring + Wi-Fi check, about 5 s)"); break;
      case 'Q': if (qrMode) closeQr("command"); else openQr(); break;   // the phone QR codes (same as holding the head)
      case 'q':                          // recalibrate: the current readings become "normal"
        if (!isnan(tempC)) { tempBase = tempC; humBase = humid; }
        if (lightMv >= 0) lightBase = lightMv;
        if (mqMv >= 0) mqBase = mqMv;
        Serial.printf("Calibrated: normal is now t=%.0f h=%.0f light=%d air=%d\n", tempBase, humBase, (int)lightMv, (int)mqMv);
        break;
      case 'i':
        idleOn = !idleOn;
        if (!idleOn) { idleN = 0; winkL.target = 0; }
        Serial.printf("Idle activities: %s\n", idleOn ? "ON" : "OFF");
        break;
      case 'z': setAuto(!autoMode); break;
      case '+': setAuto(true); break;
      case '-': setAuto(false); break;
      case '?': printState(); break;
      case 'H': hubSeenAt = millis(); break;   // "I'm here" from the laptop's AI hub (every 10 s)
      case 'V':                          // hands-free voice: always on; V only makes sure it is (an old app's "off" does nothing)
        if (!aiQ) { Serial.println("Voice: hands-free needs MISO's own AI key (MISO_GEMINI_KEY) and Wi-Fi"); break; }
        if (!clipBuf) clipBuf = (int32_t *)ps_malloc(CLIP_MAX * sizeof(int32_t));
        if (!listenOn && clipBuf) { listenOn = true; voiceState = VS_WAIT; }
        Serial.printf("Voice: hands-free listening %s\n", listenOn ? "ON (always) - say \"MISO\" near the robot" : "OFF (no memory for recordings)");
        break;
      default: break;                    // ignore newlines and unknown keys
    }
  }
}

// ================================================================ main
void setup() {
  Serial.setRxBufferSize(1024);
  logRing = (char *)ps_malloc(LOG_SIZE); // the phone's copy of everything MISO prints (in PSRAM)
  setenv("TZ", "KST-9", 1);              // Korea time for exported CSV times (the clock itself stays UTC)
  tzset();
  prefs.begin("miso", false);
  kwLoad();                              // the name MISO was taught (wake word on MISO itself)
  Serial.setRxBufferSize(2048);          // long commands (an AI answer for the phone's voice) arrive in one go
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== MISO: eyes + head + voice ===");

  // GPIO 4 is now the light sensor (the TFT touch chip is not wired), so it is left as an input.
  pinMode(TOUCH_PIN, INPUT_PULLDOWN);    // no touch sensor wired -> reads LOW, never a false head-pat
  pinMode(SHOCK_PIN, INPUT_PULLUP);      // idles HIGH even if the module's + wire is off; a knock pulls it LOW
  attachInterrupt(SHOCK_PIN, onShock, CHANGE);
  pinMode(US_TRIG, OUTPUT); digitalWrite(US_TRIG, LOW);
  pinMode(US_ECHO, INPUT_PULLDOWN);
  attachInterrupt(US_ECHO, onEcho, CHANGE);
  pinMode(DHT_PIN, INPUT_PULLUP);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  xTaskCreatePinnedToCore(analogTask, "analog", 3072, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(micTask, "mic", 4096, nullptr, 1, nullptr, 0);
  if (strlen(MISO_WIFI_SSID) && strlen(MISO_DEVICE_KEY)) {   // Wi-Fi cloud logging (settings in secrets.h)
    cloudQ = xQueueCreate(240, sizeof(CloudReading));
    if (tgOn()) tgQ = xQueueCreate(6, sizeof(TgMsg));   // Telegram alerts
    xTaskCreatePinnedToCore(cloudTask, "cloud", 12288, nullptr, 1, nullptr, 0);
    xTaskCreatePinnedToCore(webTask, "web", 8192, nullptr, 1, nullptr, 0);   // phone control centre
    if (strlen(MISO_GEMINI_KEY)) {                                            // MISO's own AI (no laptop needed)
      aiQ = xQueueCreate(2, sizeof(AiQuestion));
      xTaskCreatePinnedToCore(aiTask, "ai", 16384, nullptr, 1, nullptr, 0);
      if (prefs.isKey("listen")) prefs.remove("listen");                    // (the old saved on/off switch)
      clipBuf = (int32_t *)ps_malloc(CLIP_MAX * sizeof(int32_t));             // hands-free "MISO": always on
      listenOn = clipBuf != nullptr;
    }
  } else {
    Serial.println("WiFi: no settings file, cloud logging only through the laptop");
  }

  // Head: wake the servos one at a time so they don't both pull peak current at once
  bool ok = ledcAttachChannel(PAN_PIN, SERVO_HZ, SERVO_BITS, PAN_CH) &&
            ledcAttachChannel(TILT_PIN, SERVO_HZ, SERVO_BITS, TILT_CH);
  if (!ok) Serial.println("ERROR: could not start PWM on the servo pins");
  writeAxis(pan);
  delay(300);
  writeAxis(tilt);

  // Voice
  if (!ledcAttachChannel(BUZZER_PIN, 2000, BUZZER_BITS, BUZZER_CH)) Serial.println("ERROR: could not start PWM on the buzzer pin");
  buzzerOff();
  voiceQ = xQueueCreate(160, sizeof(Syl));
  xTaskCreatePinnedToCore(voiceTask, "voice", 4096, nullptr, 2, nullptr, 0);

  // Eyes
  SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI);
  tft.begin(26666667);                   // 26.7 MHz SPI: steadier than 40 MHz over long breadboard jumper wires
  tft.setRotation(1);
  tft.fillScreen(ILI9341_BLACK);
  canvas = cvs[0] = new GFXcanvas16(SCREEN_W, SCREEN_H);
  if (!canvas->getBuffer()) {
    Serial.println("ERROR: could not allocate frame buffer");
    while (true) delay(1000);
  }
  Serial.println(lcdDmaInit() ? "Screen: DMA output, double buffered" : "Screen: DMA not available, direct output");
  u8f.begin(*canvas);                    // fonts for the answer text (English + Korean)
  setColor(colorHex);
  randomSeed(esp_random());
  unsigned long now = millis();
  nextBlink = now + 1500;
  nextLook = now + 2500;
  nextMood = now + 6000;

  printHelp();
  printState();
  Serial.println("Ready.");
  emote('g');                            // say hello
}

void loop() {
  unsigned long now = millis();
  static uint32_t lastFrame = 0;         // frame time -> animation step (see gK)
  gK = lastFrame ? constrain((now - lastFrame) / 50.0f, 0.2f, 2.5f) : 1.0f;
  lastFrame = now;
  handleSerial();
  checkTouch();
  readSensors(now);
  checkEvents(now);
  updateAmbient(now);
  static uint32_t lastCloud = 0;         // a reading for the cloud every 30 s (once the internet clock is known)
  if (cloudQ && cloudTimeOk && now - lastCloud >= 30000) {
    lastCloud = now;
    CloudReading r = {time(nullptr), tempC, humid, (float)lightMv, (float)mqMv, distCm,
                      micOk ? (float)noiseDb : NAN, micOk ? (float)noisePeak : NAN,
                      knocks, touchCount, (uint8_t)currentMood, fx, asleep, (int8_t)wifiRssi};
    if (xQueueSend(cloudQ, &r, 0) != pdTRUE) {           // 2 hours queued already: drop the oldest
      CloudReading old; xQueueReceive(cloudQ, &old, 0); xQueueSend(cloudQ, &r, 0);
    }
  }
  if (qrMode) {                          // QR screen: close after 90 s; show the codes once Wi-Fi is up
    if (now > qrUntil) closeQr("timeout");
    else if (!qrSz[1] && WiFi.status() == WL_CONNECTED) openQr();
  }
  if (phoneHello) {                      // a phone opened MISO's page: say hi, close the QR screen
    phoneHello = false;
    closeQr("a phone connected");
    Serial.println("Phone: a phone opened the control centre");
    if (fx == FX_NONE) emote('h');
  }
  // hands-free voice: eye contact while someone talks, the listening face once "MISO" was heard, a glance up while thinking
  static uint8_t seenVoice = VS_WAIT;
  uint8_t vsNow = voiceState;
  if (vsNow != seenVoice) {
    uint8_t was = seenVoice;
    seenVoice = vsNow;
    if (vsNow == VS_LISTEN) listenStart();
    else if (fx == FX_NONE) {
      if (vsNow == VS_HEAR && was == VS_WAIT) { look(0, -6); blink(1); }
      else if (vsNow == VS_THINK) look(-28, -22);
      else if (vsNow == VS_ANSWER || vsNow == VS_WAIT) look(0, 0);
      nextLook = now + 4000;             // hold that look (auto mode waits)
    }
  }
  if (listenGaveUp) {                    // "MISO" and then nothing: a puzzled "hm?", then back to waiting
    listenGaveUp = false;
    if (fx == FX_NONE) { look(30, -20); chirp(1700, 1250, 90, EASE_IN); rest(40); chirp(1300, 1900, 120, EASE_IN); nextLook = now + 1500; }
  }
  if (enrollFeedback) {                  // teaching the name: a "got it" boop, a "try again" droop, a happy "learned!"
    uint8_t f = enrollFeedback; enrollFeedback = 0;
    if (f == 1) { chirp(1500, 2300, 80, EASE_OUT); blink(1); }
    else if (f == 2) chirp(1300, 800, 160, EASE_IN);
    else if (f == 3) emote('h');
    else chirp(900, 600, 220, EASE_IN);
  }
  if (now > uiThinkUntil) uiThinkUntil = 0;
  if (now > uiListenUntil) uiListenUntil = 0;
  if (voiceState == VS_ANSWER && !subActive && (int32_t)(now - voiceStateAt) > 4000) { voiceState = VS_WAIT; micRestUntil = now + 800; }
  subtitleTick(now);
  micHold = lipSync || (subActive && !subEndAt) || uiListenUntil;   // MISO is talking, or the laptop listens: MISO's mic waits
  histTick(now);                         // 24 h of readings in memory (phone app history)
  alertsTick(now);                       // MISO's own alert check (phone app alerts)
  static uint32_t seenLoud = 0;          // a sudden loud sound (not a knock, which has its own reaction)
  if (micLoudAt != seenLoud) {
    seenLoud = micLoudAt;
    // two sensors together: a bang while the shock spring moved = someone knocked on MISO, even if the spring alone
    // was too weak to count (e.g. while the head was moving)
    if (now - lastShockAt < 400) { if (now - lastKnockAt > 400) registerKnock(now, " (felt + heard)"); }
    else if (fx == FX_NONE && now - fxLast[FX_KNOCK] > 1500 && voiceState == VS_WAIT) {   // (not a loud talker)
      char w[24]; snprintf(w, sizeof w, "%.0f dB", (float)micLoudDb);
      startFx(FX_LOUD, false, w);
    }
  }
  if (diagDone) {                        // command D, part 2: digital sensors and Wi-Fi (after the analog part on core 0)
    diagDone = false;
    bool tf = pinFloats(TOUCH_PIN, INPUT_PULLDOWN);
    Serial.printf("DIAG touch GPIO%d %s | now %s, %lu touches counted\n", TOUCH_PIN,
                  tf ? "NOT CONNECTED (pin floats)" : "connected", digitalRead(TOUCH_PIN) ? "HIGH (touched)" : "LOW",
                  (unsigned long)touchCount);
    Serial.printf("DIAG shock GPIO%d idles %s | %lu knocks counted, %lu real contacts, %lu blips ignored\n", SHOCK_PIN,
                  shockIdle ? "HIGH (normal wiring)" : "LOW (S to GND, or a normally-closed spring: works too)",
                  (unsigned long)knocks, (unsigned long)shockContacts,
                  (unsigned long)(shockEdges / 2 > shockContacts ? shockEdges / 2 - shockContacts : 0));
    Serial.printf("DIAG dht   GPIO%d %s\n", DHT_PIN, isnan(tempC) ? "NO READING (check wires)" :
                  (String("OK, ") + String(tempC, 0) + " C, " + String(humid, 0) + " %").c_str());
    Serial.printf("DIAG sonar TRIG %d / ECHO %d: %s\n", US_TRIG, US_ECHO, isnan(distCm) ? "no echo right now (nothing within 2.5 m, or wiring)" :
                  (String("OK, ") + String(distCm, 0) + " cm").c_str());
    Serial.printf("DIAG mic   SCK %d / WS %d / SD %d: %s\n", MIC_SCK, MIC_WS, MIC_SD,
                  micOk ? (String("OK, ") + String((float)noiseDb, 0) + " dB now, background " + String((float)micBg, 0) +
                           " dB, " + (micChannel ? "right" : "left") + " channel").c_str()
                        : "NO SIGNAL (check SD -> 40, WS -> 42, SCK -> 41, L/R -> GND, VDD -> 3V3)");
    wifiCheck();
    Serial.println("DIAG done");
  }
  static uint32_t shookFor = 0;          // dizzy: in its last 0.7 s MISO shakes it off (blink, "brrp", quick head shake)
  if (fx == FX_DIZZY && shookFor != fxStart && (int32_t)(now - fxStart) > (int32_t)fxDur - 700) {
    shookFor = fxStart;
    const float p = PAN_CENTER, t = TILT_CENTER;
    blink(2);
    chirp(1300, 1700, 60, EASE_OUT); rest(30); say(1700, 1500, 220, GLIDE, 25, 40);
    headGesture({{p - 14, t, 350, 0}, {p + 14, t, 350, 0}, {p - 10, t, 350, 0}, {p, t, 250, 0}});
  }
  // A reaction started during THIS frame (a knock found by readSensors, a command, a sensor event) has fxStart later than
  // the frame's `now`: unsigned "now - fxStart" wrapped to ~4 billion and ended it at once - only its sound was left
  // (the "knock makes a sound but no animation" bug). From here on the frame uses a fresh time, compared signed.
  now = millis();
  if (fx != FX_NONE && (int32_t)(now - fxStart) > (int32_t)fxDur) endFx();
  idleRun();
  // talking with someone (listening, thinking, answer on screen): eyes stay on them, no idle activities
  bool talking = subActive || uiListenUntil || uiThinkUntil || lipSync || enrollStep >= 0 ||
                 (voiceState != VS_WAIT && voiceState != VS_HEAR);
  if (talking) { nextLook = max<uint32_t>(nextLook, now + 1500); nextIdle = max<uint32_t>(nextIdle, now + 8000); }
  // someone speaks close by (maybe "MEE-so"): no idle sounds or yawns over their words
  if ((int32_t)(now - userTalkAt) < 1500) nextIdle = max<uint32_t>(nextIdle, now + 4000);
  if (autoMode && idleN == 0 && fx == FX_NONE && !asleep) autoBehaviour(now);
  // (no idle activity while someone sits in front: MISO keeps eye contact, and its idle sounds would hide "MEE-so")
  if (idleOn && fx == FX_NONE && !asleep && !qrMode && !talking && ambNear.cur < 0.3f && voiceState == VS_WAIT && idleN == 0 && !voiceBusy && seqLen == 0 && !headMoving &&
      now > nextIdle && now - lastUserCmd > 6000) {
    idleActivity();
    nextIdle = now + random(20000, 40000); // calm: one little activity every 20-40 s (5-10 s felt restless)
  }
  updateBlink(now);
  headUpdate();
  headFollowUpdate();

  static uint32_t seenSyl = 0;           // bounce the eyes once per chirp
  if (sylCount != seenSyl) { seenSyl = sylCount; talk.cur = 1.0f; }
  if (lipSync) {                         // a device is speaking MISO's words: syllable-like mouth movement + small nods
    if (now > lipUntil) lipSyncSet(false);
    else {
      if (now >= lipNextSyl) {
        talk.cur = 0.45f + random(55) / 100.0f;                 // open the mouth for one syllable
        lipNextSyl = now + random(110, 210) + (random(100) < 15 ? random(120, 260) : 0);   // sometimes a word gap
      }
      if (now >= lipNextNod && !headMoving && fx == FX_NONE) {
        const float p = PAN_CENTER, t = TILT_CENTER;
        headGesture({{p, t + 3, 45, 0}, {p, t, 45, 0}});        // tiny nods while "talking"
        lipNextNod = now + random(1400, 2600);
      }
    }
  }

  static uint32_t nextMicro = 0;         // tiny eye drift every half second or so
  if (now > nextMicro) { microX.target = random(-3, 4); microY.target = random(-2, 3); nextMicro = now + random(500, 1400); }
  microX.step(); microY.step();

  lookX.step(); lookY.step();
  eyeW.step(); eyeH.step(); openness.step();
  lidTired.step(); lidAngry.step(); lidSad.step(); lidHappy.step();
  talk.step();
  colR.step(); colG.step(); colB.step(); winkL.step(); crossEye.step();
  mSmile.step(); mOpen.step(); mWidth.step();
  stepAmbient();
  if (!isnan(distCm) && distCm < 20) closeUntil = now + 1200;    // held a moment: the sonar misses some echoes
  closeK.target = !asleep && !qrMode && (fx == FX_TOOCLOSE || (int32_t)(closeUntil - now) > 0) ? 1 : 0;
  closeK.step();
  bool listening = voiceState == VS_LISTEN || uiListenUntil || enrollStep >= 0;
  bool thinking = !listening && (voiceState == VS_THINK || uiThinkUntil);
  subK.target = subActive ? 1 : 0;
  listenK.target = listening && !subActive ? 1 : 0;
  thinkK.target = thinking && !subActive ? 1 : 0;
  subK.step(); subScroll.step(); listenK.step(); thinkK.step();

  // slow breathing (about 4 s; slower and deeper while asleep), eyes a little bigger while someone is in front
  float breathe = asleep ? 1.0f + 0.04f * sinf(now * 0.0009f) : 1.0f + 0.018f * sinf(now * 0.0016f);
  breathe *= 1.0f + 0.07f * ambNear.cur + 0.12f * closeK.cur;
  // the room tints the face: warm orange when hot, icy blue when cold, sickly green in bad air, dimmer in the dark
  float cr_ = colR.cur, cg_ = colG.cur, cb_ = colB.cur;
  auto tintTo = [&](float k, float r, float g, float b) { cr_ += (r - cr_) * k; cg_ += (g - cg_) * k; cb_ += (b - cb_) * k; };
  tintTo(ambHot.cur * 0.35f, 255, 125, 40);
  tintTo(ambCold.cur * 0.35f, 130, 200, 255);
  tintTo(ambAir.cur * 0.40f, 130, 220, 70);
  float dimK = 1.0f - 0.45f * ambDark.cur;
  if (fx == FX_DARK) {                   // first dimmer and scared, then MISO's own warm "night light" eyes
    float e = now - fxStart, left = (float)fxDur - e;
    float nightK = e > 2900 ? min(1.0f, (e - 2900) / 400.0f) * constrain(left / 800.0f, 0.0f, 1.0f) : 0.0f;
    if (e < 2900) dimK *= 1.0f - 0.3f * min(1.0f, e / 500.0f);
    tintTo(0.5f * nightK, 255, 236, 190);
    dimK += (1.0f - dimK) * nightK;
  }
  cr_ *= dimK; cg_ *= dimK; cb_ *= dimK;
  uint16_t col = rgb(cr_, cg_, cb_);
  uint16_t glow = rgb(cr_ * 0.2f, cg_ * 0.2f, cb_ * 0.2f);
  uint16_t inner = rgb(cr_ * 0.16f, cg_ * 0.16f, cb_ * 0.16f);

  if (qrMode) {                          // the QR screen: drawn once, then left still so phones can read it
    if (qrDirty) { qrDirty = false; drawQrScreen(); lcdShow(); }
    return;
  }
  uint32_t fxE = now - fxStart;
  eyeSquint = 0;                         // too bright: squeeze shut, flutter, then open again behind the sunglasses
  if (fx == FX_BRIGHT) eyeSquint = fxE < 120 ? 0.85f * fxE / 120 : fxE < 1500 ? 0.74f + 0.1f * sinf(fxE * 0.04f) :
                                   fxE < 1900 ? 0.8f * (1.0f - (fxE - 1500) / 400.0f) : 0.0f;
  canvas->fillScreen(ILI9341_BLACK);
  if (fx == FX_DIZZY && fxE < fxDur - 700) {
    drawDizzyFace(now, col);
  } else if (fx == FX_KNOCK && fxE < 170) {
    drawKnockImpact(now, col);
  } else if (fx == FX_KO && now - fxStart < fxDur - 700) {
    drawKOFace(now, col);
  } else {
    int ox = (int)lroundf(lookX.cur + microX.cur);
    int oy = (int)lroundf(lookY.cur + microY.cur - (lipSync ? 1.0f : 3.0f) * talk.cur);   // gentler bounce when lip-syncing
    if (currentMood == HAPPY) oy += (int)(3 * sinf(now * 0.0125f));   // happy eyes bob
    if (currentMood == ANGRY) ox += random(-1, 2);                     // angry eyes tremble
    if (ambCold.cur > 0.3f && (now / 700) % 3 == 0) ox += random(-2, 3);   // cold: shivers now and then
    if (fx == FX_KNOCK) {                 // knocked: the eyes pop open and the face wobbles, then settles
      float e = fxE - 170.0f, a = 22 * expf(-e / 260.0f);
      ox += (int)(a * sinf(e * 0.075f));
      oy += (int)(a * 0.45f * cosf(e * 0.1f));
    }
    if (fx == FX_DARK && fxE > 400 && fxE < 2900) { ox += random(-2, 3); oy += random(-1, 2); }   // trembling
    int cr = (int)(crossEye.cur * (1.0f - 0.6f * closeK.cur) + 4 * closeK.cur);   // close: wide eyes, a little crossed
    // an answer on screen: the eyes move up, shrink a little and come closer; listening: the eyes open a bit wider
    float sk = subK.cur, lk = listenK.cur, tk = thinkK.cur;
    int ey = EYE_CY - (int)lroundf(38 * sk), pull = (int)lroundf(14 * sk);
    float eScale = (1.0f - 0.30f * sk) * (1.0f + 0.08f * lk);
    drawEye(LEFT_CX + ox + cr + pull, ey + oy, true, col, glow, breathe * eScale);
    drawEye(RIGHT_CX + ox - cr - pull, ey + oy, false, col, glow, breathe * eScale);
    int mx = SCREEN_W / 2 + (int)(lookX.cur * 0.5f), my = MOUTH_CY + (int)(lookY.cur * 0.3f);
    float hide = max(max(sk, closeK.cur), max(lk, tk));  // the mouth shrinks away for the bars / dots / words / warning
    if (hide < 0.35f) {
      float w0 = mWidth.cur;
      mWidth.cur = w0 * (1.0f - hide / 0.35f);
      if (mWidth.cur > 4) drawMouth(mx, my, col, inner);
      mWidth.cur = w0;
    }
    if (lk > 0.05f) drawListening(now, lk, mx, my, col);
    if (tk > 0.05f) drawThinking(now, tk, mx, my, col);
    if (fx == FX_NONE) drawMoodDecor(now, ox, oy - (int)(38 * sk));
    if (fx == FX_KNOCK) drawKnockAfter(now);
    if (fx == FX_BRIGHT) {               // the sun, and sunglasses from 1.4 s to the last 0.5 s
      float left = (float)fxDur - fxE;
      float sunK = min(1.0f, fxE / 200.0f) * constrain((left - 600) / 500.0f, 0.0f, 1.0f);
      drawSunGlow(fxE < 1500 ? sunK : sunK * 0.35f);   // warm light floods in from the corner (softer behind the shades)
      drawSun(now, sunK);
      float sl = 0;
      if (fxE > 1400) {
        float u = min(1.0f, (fxE - 1400) / 350.0f) - 1;
        sl = 1 + 2.7f * u * u * u + 1.7f * u * u;   // slides down with a little bounce
      }
      if (left < 900) sl = min(sl, max(0.0f, (left - 500) / 400.0f));
      if (sl > 0.01f) drawShades(LEFT_CX + ox, RIGHT_CX + ox, ey + oy, sl, now);
    }
    if (fx == FX_DARK && fxE > 2900) {   // the night light glows: soft rings spread from the eyes
      float k = min(1.0f, (fxE - 2900) / 400.0f) * constrain(((float)fxDur - fxE) / 800.0f, 0.0f, 1.0f);
      for (int i = 0; i < 2; i++) {
        int r = 62 + (int)((fxE / 12 + i * 40) % 80);
        float f = k * (1.0f - (r - 62) / 80.0f);
        uint16_t c = rgb(255 * f, 220 * f, 150 * f);
        canvas->drawCircle(LEFT_CX + ox, ey + oy, r, c); canvas->drawCircle(RIGHT_CX + ox, ey + oy, r, c);
      }
    }
    // effects: a reaction shows the moment of change, the live readings keep them on screen as long as it lasts
    float fogK = max(fx == FX_FOG ? fxLevel(now, 1200, 1500) : 0.0f, ambFog.cur);
    float fireK = max(fx == FX_FIRE ? fxLevel(now, 400, 800) : 0.0f, ambFire.cur * 0.7f);
    if (fogK > 0.03f) drawFog(now, fogK);
    if (fireK > 0.05f) drawFire(now, fireK);
    if (fx == FX_HOT || ambHot.cur > 0.3f) drawSweat(now);
    if (fx == FX_STINKY || ambAir.cur > 0.3f) drawStink(now);
    if (fx == FX_LOUD || ambNoise.cur > 0.25f) drawSoundWaves(now, fx == FX_LOUD ? 1.0f : ambNoise.cur);
    if (fx == FX_DARK) drawDarkVignette(now);
    if (closeK.cur > 0.05f) drawTooClose(now, closeK.cur);
    // the answer's words come out from just under the eyes (where the mouth was)
    drawSubtitle(now, col, sk, SCREEN_W / 2 + ox, ey + oy + (int)(eyeH.cur * (1.0f - 0.30f * sk) * 0.5f) + 6);
    drawWave(now, col, sk);
    int8_t es = enrollStep;
    if (es >= 0) {                        // teaching the name: what to say, and how many are done
      char t[40];
      u8f.setFont(u8g2_font_helvB14_tf); u8f.setFontMode(1);
      u8f.setForegroundColor(rgb(235, 240, 248));
      const char *l1 = "Say \"MEE-so\"";
      u8f.drawUTF8((SCREEN_W - u8f.getUTF8Width(l1)) / 2, 24, l1);
      snprintf(t, sizeof t, "%d of 5", es + 1);
      u8f.setForegroundColor(col);
      u8f.drawUTF8((SCREEN_W - u8f.getUTF8Width(t)) / 2, 236, t);
    }
  }
  if (listenOn) drawListenIndicator(now);
  if (shotReq) { shotReq = false; dumpScreen(); }   // (before the canvases swap)
  uint32_t t0 = micros();
  lcdShow();
  frPush += micros() - t0;               // command F: how smooth the face is (frame time, time waiting for the screen)
  uint32_t took = millis() - now;
  frN++; frSum += took; frMax = max(frMax, took);
}
