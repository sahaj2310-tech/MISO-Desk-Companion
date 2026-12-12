// MISO device bench: on-device validation on the bare ESP32-S3 (no sensors needed).
// The wake-word code (kwInit, kwFrame, kwPush, kwDtw) and the micTask block front end are copied unchanged from
// miso_bot.ino; BASC is Algorithm 1 of the paper; the Gemini request is the verify-and-answer request of llm_verify.py
// (gemini_req.h, generated). The laptop (experiments/hil_bench.py) streams recorded inputs over USB and compares.
// Commands (one text line, then binary payload):
//   INFO | RST | AUD n (+n int32, 24-bit scale, 16 kHz, n % 400 == 0) | STAT | DTW m n (+m*12 int8, n*12 float)
//   BASC N rho eta s0 smin smax (+N * {float t_h, float ratio, uint8 verdict, uint8 call}) | WIFI | GEM n (+n bytes WAV)
// Secrets come from miso_secrets.h (outside the project) and are never printed.
#include <Arduino.h>
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <HTTPClient.h>
#include <algorithm>
#include "mbedtls/base64.h"
#include "esp_heap_caps.h"
#include "secrets.h"                // MISO_WIFI_SSID, MISO_WIFI_PASS, MISO_GEMINI_KEY (copy miso_bot/secrets.example.h)
#include "gemini_req.h"

// ================================================================ copied from miso_bot.ino (wake word)
const int KW_N = 256, KW_HOP = 100, KW_MEL = 20, KW_CEP = 12, KW_RING = 192, KW_TMAX = 80, KW_TN = 5, KW_WIN = 96;
const float KW_Q = 8.0f;                 // stored templates: int8 = value x 8
float kwWin[KW_N], kwTw[KW_N / 2][2], kwDct[KW_CEP][KW_MEL];
float kwMelLo[KW_MEL], kwMelMid[KW_MEL], kwMelHi[KW_MEL];
float kwHist[KW_N];
int kwHistPos = 0, kwHop = 0;
uint32_t kwHistN = 0, kwFrames = 0;
float (*kwFeat)[KW_CEP] = nullptr, kwLvl[KW_RING];   // (kwFeat in PSRAM, made by kwInit)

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

uint32_t frameUs = 0, frameN = 0;        // (bench: time of kwFrame alone)
void kwFrame(float *out) {               // 12 MFCCs of the last 256 samples
  uint32_t t0 = micros();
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
    lm[b] = logf(e + 1e6f);
  }
  for (int c = 0; c < KW_CEP; c++) { float s = 0; for (int b = 0; b < KW_MEL; b++) s += kwDct[c][b] * lm[b]; out[c] = s; }
  frameUs += micros() - t0; frameN++;
}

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

// ================================================================ micTask block front end (copied arithmetic)
float hpIn = 0, hpOut = 0, bg = NAN, blk[400];
uint32_t blkUs = 0, blkUsMax = 0, blkN = 0;
void frontReset() {
  hpIn = hpOut = 0; bg = NAN;
  kwHistPos = 0; kwHop = 0; kwHistN = 0; kwFrames = 0; kwMeanOk = false;
  memset(kwHist, 0, sizeof kwHist);
  blkUs = blkUsMax = blkN = 0; frameUs = frameN = 0;
}
void frontBlock(const int32_t *s) {      // one 25 ms block of 400 samples at 16 kHz (24-bit scale)
  uint32_t t0 = micros();
  double e = 0;
  for (int i = 0; i < 400; i++) {
    float x = (float)s[i];
    float y = x - hpIn + 0.975f * hpOut;
    hpIn = x; hpOut = y;
    e += (double)y * y;
    blk[i] = y;
  }
  float spl = 20.0f * log10f(max(sqrtf((float)(e / 400)), 1.0f) / 8388608.0f) + 120.0f;
  if (isnan(bg)) bg = spl;
  bg += (spl - bg) * (spl < bg ? 0.1f : 0.003f);
  int32_t d8[200];
  for (int i = 0; i < 200; i++) d8[i] = (int32_t)((blk[2 * i] + blk[2 * i + 1]) * 0.5f);
  float lvl = spl;
  kwPush(d8, 200, lvl, !isnan(bg) && lvl > bg + 6);
  uint32_t dt = micros() - t0;
  blkUs += dt; blkN++; if (dt > blkUsMax) blkUsMax = dt;
}

// ================================================================ helpers
bool readExact(uint8_t *dst, size_t n, uint32_t timeoutMs = 20000) {
  size_t got = 0; uint32_t t0 = millis();
  while (got < n) {
    int a = Serial.available();
    if (a > 0) { got += Serial.readBytes(dst + got, min((size_t)a, n - got)); t0 = millis(); }
    else if (millis() - t0 > timeoutMs) return false;
    else delay(0);
  }
  return true;
}

// ================================================================ BASC (Algorithm 1)
struct __attribute__((packed)) Ev { float t; float r; uint8_t v; uint8_t call; };

// ================================================================ Gemini (verify-and-answer request)
NetworkClientSecure tls;
HTTPClient http;
bool wifiUp() { return WiFi.status() == WL_CONNECTED; }

void setup() {
  Serial.setRxBufferSize(65536);
  Serial.begin(921600);
  kwInit();
  tls.useBuiltinCACertBundle();
  http.setReuse(true);
  delay(200);
  Serial.println("READY device_bench");
}

void loop() {
  if (!Serial.available()) { delay(1); return; }
  String line = Serial.readStringUntil('\n'); line.trim();
  if (!line.length()) return;
  if (line == "INFO") {
    Serial.printf("INFO cpu=%u MHz heap=%u psram=%u chip=%s rev=%d sdk=%s\n", getCpuFrequencyMhz(), ESP.getFreeHeap(),
                  ESP.getFreePsram(), ESP.getChipModel(), ESP.getChipRevision(), ESP.getSdkVersion());
  } else if (line == "RST") {
    frontReset(); Serial.println("OK");
  } else if (line.startsWith("AUD ")) {
    int n = line.substring(4).toInt();
    static int32_t *buf = (int32_t *)ps_malloc(16000 * 4 * 2);
    if (n <= 0 || n > 32000 || n % 400) { Serial.println("ERR aud"); return; }
    if (!readExact((uint8_t *)buf, n * 4)) { Serial.println("ERR timeout"); return; }
    uint32_t f0 = kwFrames, t0 = micros();
    for (int b = 0; b < n / 400; b++) frontBlock(buf + b * 400);
    uint32_t dt = micros() - t0, k = kwFrames - f0;
    Serial.printf("FEA %u %u\n", k, dt);
    for (uint32_t q = f0; q < kwFrames; q++) Serial.write((const uint8_t *)kwFeat[q % KW_RING], sizeof(float) * KW_CEP);
  } else if (line == "STAT") {
    Serial.printf("STAT blocks=%u block_us_mean=%.1f block_us_max=%u frames=%u frame_us_mean=%.1f heap=%u minheap=%u\n",
                  blkN, blkN ? (float)blkUs / blkN : 0, blkUsMax, frameN, frameN ? (float)frameUs / frameN : 0,
                  ESP.getFreeHeap(), ESP.getMinFreeHeap());
  } else if (line.startsWith("DTW ")) {
    int sp = line.indexOf(' ', 4);
    int m = line.substring(4, sp).toInt(), n = line.substring(sp + 1).toInt();
    static int8_t T[KW_TMAX][KW_CEP];
    static float X[128][KW_CEP];
    if (m < 1 || m > KW_TMAX || n < 1 || n > 128) { Serial.println("ERR dtw"); return; }
    if (!readExact((uint8_t *)T, m * KW_CEP) || !readExact((uint8_t *)X, n * KW_CEP * 4)) { Serial.println("ERR timeout"); return; }
    uint32_t t0 = micros();
    float d = kwDtw(T, m, X, n);
    uint32_t dt = micros() - t0;
    Serial.printf("DTWR %.7g %u\n", d, dt);
  } else if (line.startsWith("BASC ")) {
    int N; float rho, eta, s0, smin, smax;
    if (sscanf(line.c_str() + 5, "%d %f %f %f %f %f", &N, &rho, &eta, &s0, &smin, &smax) != 6 || N <= 0 || N > 20000) {
      Serial.println("ERR basc"); return;
    }
    Ev *ev = (Ev *)ps_malloc(N * sizeof(Ev));
    float *trace = (float *)ps_malloc(N * sizeof(float));
    if (!ev || !trace || !readExact((uint8_t *)ev, N * sizeof(Ev))) { Serial.println("ERR timeout"); free(ev); free(trace); return; }
    uint32_t t0 = micros();
    float s = s0, last = 0;                        // Algorithm 1 (single precision, as it would run in the firmware)
    uint32_t rejected = 0, answered = 0, falseAns = 0, low = 0;
    for (int i = 0; i < N; i++) {
      s = min(smax, s + eta * rho * (ev[i].t - last)); last = ev[i].t;   // the budget accrues
      if (ev[i].r < s) {                                                   // stage 1 fires -> one request
        if (ev[i].v) { if (ev[i].call) answered++; else falseAns++; }
        else { rejected++; if (s < smin + eta) low++; s = max(smin, s - eta); }   // a free label
      }
      trace[i] = s;
    }
    uint32_t dt = micros() - t0;
    Serial.printf("BASCR %u %u %u %u %.7g %u\n", rejected, answered, falseAns, low, s, dt);
    Serial.write((const uint8_t *)trace, N * sizeof(float));
    free(ev); free(trace);
  } else if (line == "WIFI") {
    if (!wifiUp()) {
      WiFi.mode(WIFI_STA);
      WiFi.begin(MISO_WIFI_SSID, MISO_WIFI_PASS);
      uint32_t t0 = millis();
      while (!wifiUp() && millis() - t0 < 20000) delay(100);
    }
    if (wifiUp()) Serial.printf("WIFI ok %d %u\n", WiFi.RSSI(), ESP.getFreeHeap());
    else Serial.printf("WIFI fail %d\n", (int)WiFi.status());
  } else if (line.startsWith("GEM ")) {
    int n = line.substring(4).toInt();
    if (n <= 0 || n > 200000) { Serial.println("ERR gem"); return; }
    uint8_t *wav = (uint8_t *)ps_malloc(n);
    if (!wav || !readExact(wav, n)) { Serial.println("ERR timeout"); free(wav); return; }
    if (!wifiUp()) { Serial.println("GEMR -2 0 0 0 0"); free(wav); return; }
    size_t b64n = 0;
    mbedtls_base64_encode(nullptr, 0, &b64n, wav, n);
    size_t total = strlen(GEM_PREFIX) + b64n + strlen(GEM_SUFFIX);
    char *body = (char *)ps_malloc(total + 1);
    size_t off = strlen(GEM_PREFIX), w = 0;
    memcpy(body, GEM_PREFIX, off);
    mbedtls_base64_encode((unsigned char *)body + off, b64n + 1, &w, wav, n);
    memcpy(body + off + w, GEM_SUFFIX, strlen(GEM_SUFFIX) + 1);
    size_t blen = off + w + strlen(GEM_SUFFIX);
    free(wav);
    bool fresh = !tls.connected();
    uint32_t t0 = millis();
    int code = -1; String resp;
    if (http.begin(tls, String("https://generativelanguage.googleapis.com/v1beta/models/") + GEM_MODEL + ":generateContent")) {
      http.addHeader("Content-Type", "application/json");
      http.addHeader("x-goog-api-key", MISO_GEMINI_KEY);
      http.setTimeout(40000);
      code = http.POST((uint8_t *)body, blen);
      if (code > 0) resp = http.getString();
      http.end();
    }
    uint32_t dt = millis() - t0;
    free(body);
    Serial.printf("GEMR %d %u %d %u %u\n", code, dt, fresh ? 1 : 0, ESP.getMinFreeHeap(), resp.length());
    Serial.print(resp);
  } else if (line == "GTXT") {           // diagnostic: a tiny text request through the same HTTPClient path
    if (!wifiUp()) { Serial.println("GTXTR -2 0"); return; }
    const char *b = "{\"contents\":[{\"parts\":[{\"text\":\"Say OK.\"}]}]}";
    uint32_t t0 = millis(); int code = -1;
    if (http.begin(tls, String("https://generativelanguage.googleapis.com/v1beta/models/") + GEM_MODEL + ":generateContent")) {
      http.addHeader("Content-Type", "application/json");
      http.addHeader("x-goog-api-key", MISO_GEMINI_KEY);
      http.setTimeout(20000);
      code = http.POST((uint8_t *)b, strlen(b));
      if (code > 0) http.getString();
      http.end();
    }
    Serial.printf("GTXTR %d %u\n", code, millis() - t0);
  } else if (line.startsWith("GEM2 ")) {   // the same request, written by hand in 4 KB chunks (diagnostics + fallback)
    int n = line.substring(5).toInt();
    if (n <= 0 || n > 200000) { Serial.println("ERR gem"); return; }
    uint8_t *wav = (uint8_t *)ps_malloc(n);
    if (!wav || !readExact(wav, n)) { Serial.println("ERR timeout"); free(wav); return; }
    if (!wifiUp()) { Serial.println("GEMR -2 0 0 0 0"); free(wav); return; }
    size_t b64n = 0;
    mbedtls_base64_encode(nullptr, 0, &b64n, wav, n);
    size_t off = strlen(GEM_PREFIX), sl = strlen(GEM_SUFFIX);
    char *body = (char *)ps_malloc(off + b64n + sl + 1);
    size_t w = 0;
    memcpy(body, GEM_PREFIX, off);
    mbedtls_base64_encode((unsigned char *)body + off, b64n + 1, &w, wav, n);
    memcpy(body + off + w, GEM_SUFFIX, sl + 1);
    size_t blen = off + w + sl;
    free(wav);
    uint32_t t0 = millis();
    while (tls.connected() && tls.available()) tls.read();          // leftovers of a previous answer on a reused connection
    bool fresh = !tls.connected();
    if (fresh && !tls.connect("generativelanguage.googleapis.com", 443)) { Serial.printf("GEMR -1 %u 1 %u 0\n", millis() - t0, ESP.getMinFreeHeap()); free(body); return; }
    uint32_t tConn = millis() - t0;
    String hdr = String("POST /v1beta/models/") + GEM_MODEL + ":generateContent HTTP/1.1\r\nHost: generativelanguage.googleapis.com\r\n"
                 "Content-Type: application/json\r\nx-goog-api-key: " + MISO_GEMINI_KEY + "\r\nContent-Length: " + String(blen) +
                 "\r\nConnection: keep-alive\r\n\r\n";
    size_t sent = tls.write((const uint8_t *)hdr.c_str(), hdr.length());
    hdr = "";
    size_t bs = 0;
    while (bs < blen) {
      size_t k = tls.write((const uint8_t *)body + bs, min((size_t)4096, blen - bs));
      if (k == 0) { delay(20); if (!tls.connected()) break; continue; }
      bs += k;
    }
    uint32_t tSent = millis() - t0;
    free(body);
    // response: status line, headers (Content-Length or chunked), body
    uint32_t tFirst = 0; int code = -11; String resp; long clen = -1; bool chunked = false;
    uint32_t dl = millis() + 90000;
    while (millis() < dl && !tls.available()) delay(5);
    if (tls.available()) {
      tFirst = millis() - t0;
      String st;
      do { st = tls.readStringUntil('\n'); st.trim(); } while (!st.startsWith("HTTP/") && tls.connected() && millis() < dl);
      code = st.substring(9, 12).toInt();
      for (;;) {
        String h = tls.readStringUntil('\n'); h.trim();
        if (!h.length()) break;
        String hl = h; hl.toLowerCase();
        if (hl.startsWith("content-length:")) clen = hl.substring(15).toInt();
        if (hl.startsWith("transfer-encoding:") && hl.indexOf("chunked") >= 0) chunked = true;
      }
      if (chunked) {
        for (;;) {
          String sz = tls.readStringUntil('\n'); long c = strtol(sz.c_str(), nullptr, 16);
          if (c <= 0) { tls.readStringUntil('\n'); break; }
          while (c > 0 && millis() < dl) { int a = tls.available(); if (a <= 0) { delay(2); continue; } char tmp[512]; int r = tls.read((uint8_t *)tmp, min((long)sizeof tmp, (long)min(a, (int)c))); resp.concat(tmp, r); c -= r; }
          tls.readStringUntil('\n');
        }
      } else {
        while (clen > 0 && millis() < dl) { int a = tls.available(); if (a <= 0) { delay(2); continue; } char tmp[512]; int r = tls.read((uint8_t *)tmp, min((long)sizeof tmp, (long)min(a, (int)clen))); resp.concat(tmp, r); clen -= r; }
      }
    }
    uint32_t dt = millis() - t0;
    if (code != 200) tls.stop();         // as the firmware does: a failed exchange -> a fresh connection next time
    Serial.printf("GEM2D conn=%u sent=%u/%u tsent=%u first=%u hdr=%u\n", tConn, (unsigned)bs, (unsigned)blen, tSent, tFirst, (unsigned)sent);
    Serial.printf("GEMR %d %u %d %u %u\n", code, dt, fresh ? 1 : 0, ESP.getMinFreeHeap(), resp.length());
    Serial.print(resp);
  } else {
    Serial.println("ERR unknown");
  }
}
