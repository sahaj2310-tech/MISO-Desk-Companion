// ================================================================ the full web app on phones (served by MISO itself)
// MISO serves the SAME app as the laptop (gzipped in flash, app_page.h made by tools/embed_app.py). The app talks to
// these endpoints exactly as it talks to the laptop's bridge (/log, /cmd) and AI hub (/health, /cloud, /history,
// /alerts ...), so every control works from a phone, with or without the laptop. Without the laptop MISO provides
// the data itself: its own 24 h memory of readings and a small alert check of its own. (app_page.h is included at the
// top of miso_bot.ino.)

// ---------------------------------------------------------------- 24 hours of readings in memory (one per 30 s)
// (HistPt and MAlert are defined in miso_bot.ino's type section: Arduino's auto-prototypes need them early)
HistPt *histBuf = nullptr;
const int HIST_N = 2880;
int histHead = 0, histCount = 0;

void histTick(uint32_t now) {
  static uint32_t last = 0;
  if (!histBuf) histBuf = (HistPt *)ps_malloc(sizeof(HistPt) * HIST_N);
  if (!histBuf || time(nullptr) < 1700000000 || (last && now - last < 30000)) return;
  last = now;
  histBuf[histHead] = {(uint32_t)time(nullptr), tempC, humid, lightMv < 0 ? NAN : (float)lightMv,
                       mqMv < 0 ? NAN : (float)mqMv, distCm, micOk ? (float)noiseDb : NAN, knocks};
  histHead = (histHead + 1) % HIST_N;
  if (histCount < HIST_N) histCount++;
}

const HistPt &histAt(int k) { return histBuf[(histHead - histCount + k + HIST_N) % HIST_N]; }   // k = 0 oldest

// ---------------------------------------------------------------- MISO's own alert check (when no laptop answers)
// Thresholds, several sensors together (discomfort index) and sensor failures; each opens once, closes when back to
// normal. Response: MISO's face and sound (only when the laptop's hub isn't connected: then the hub responds).
enum { R_HOT, R_COLD, R_HUMID, R_DRY, R_LOUD, R_DISCOMFORT, R_DHT, R_LIGHT, R_AIRS, R_MIC, R_TEST, R_COUNT };
const int MAL_N = 24;
MAlert mal[MAL_N];
int malCount = 0;
uint32_t malSeq = 0, rOn[R_COUNT], rOff[R_COUNT], lastAlertReact = 0;
int8_t rAct[R_COUNT];                    // slot + 1 of the open alert for each rule (0 = none)

void alertOpen(uint8_t r, const char *kind, const char *level, const char *sensor, const char *title, const char *msg) {
  int slot = malCount % MAL_N;
  for (int i = 0; i < R_COUNT; i++) if (rAct[i] == slot + 1) rAct[i] = 0;   // (reusing the oldest slot)
  MAlert &a = mal[slot];
  a.id = ++malSeq; a.rule = r; a.kind = kind; a.level = level; a.sensor = sensor;
  strlcpy(a.title, title, sizeof a.title); strlcpy(a.msg, msg, sizeof a.msg);
  a.started = time(nullptr); a.ended = 0; a.active = true; a.acked = false;
  rAct[r] = slot + 1;
  malCount++;
  Serial.printf("Alert: %s - %s\n", level, title);
  if (!hubOk() && strcmp(level, "info")) {   // Telegram (when the laptop's hub is connected, the hub sends it)
    char tb[360];
    snprintf(tb, sizeof tb, "%s MISO %s: %s\n%s", !strcmp(level, "critical") ? "\xF0\x9F\x9A\xA8" : "\xE2\x9A\xA0\xEF\xB8\x8F", level, title, msg);
    tgPush(tb);
  }  if (!hubOk() && strcmp(level, "info") && millis() - lastAlertReact > 45000) {   // the laptop's hub responds itself
    lastAlertReact = millis();
    webPush(!strcmp(kind, "sensor_failure") ? "*s" : !strcmp(level, "critical") ? "*u" : "*q");
  }
}

void alertClose(uint8_t r) {
  if (!rAct[r]) return;
  MAlert &a = mal[rAct[r] - 1];
  a.active = false; a.ended = time(nullptr);
  rAct[r] = 0;
  Serial.printf("Alert closed: %s\n", a.title);
}

void alertRule(uint8_t r, bool on, bool off, uint32_t holdMs, uint32_t clearMs, const char *kind, const char *level,
               const char *sensor, const char *title, const char *msg) {
  uint32_t now = millis();
  if (on) { if (!rOn[r]) rOn[r] = now; } else rOn[r] = 0;
  if (off) { if (!rOff[r]) rOff[r] = now; } else rOff[r] = 0;
  if (!rAct[r] && on && now - rOn[r] >= holdMs) alertOpen(r, kind, level, sensor, title, msg);
  else if (rAct[r] && on) strlcpy(mal[rAct[r] - 1].msg, msg, sizeof mal[0].msg);      // keep the numbers current
  else if (rAct[r] && off && now - rOff[r] >= clearMs) alertClose(r);
}

void alertsTick(uint32_t now) {
  static uint32_t last = 0;
  if (now - last < 2000 || time(nullptr) < 1700000000 || now < 60000) return;
  last = now;
  char m[160];
  float t = tempC, h = humSteady;
  if (!isnan(t)) {
    snprintf(m, sizeof m, "%.0f C (comfortable is 20-26 C). Open a window or turn on the AC.", t);
    alertRule(R_HOT, t >= 30, t <= 29, 60000, 120000, "threshold", t >= 35 ? "critical" : "warning", "t", "Too hot", m);
    snprintf(m, sizeof m, "%.0f C (comfortable is 20-26 C). Close the window or wear a jacket.", t);
    alertRule(R_COLD, t <= 18, t >= 19, 60000, 120000, "threshold", "warning", "t", "Too cold", m);
  }
  if (!isnan(h)) {
    snprintf(m, sizeof m, "%.0f %% (comfortable is 30-60 %%). Air the room; mould grows if it stays this humid.", h);
    alertRule(R_HUMID, h >= 70, h <= 66, 120000, 120000, "threshold", "warning", "h", "Very humid", m);
    snprintf(m, sizeof m, "%.0f %% (comfortable is 30-60 %%). Drink some water; a humidifier helps.", h);
    alertRule(R_DRY, h <= 25, h >= 28, 120000, 120000, "threshold", "info", "h", "Very dry air", m);
  }
  if (!isnan(t) && !isnan(h)) {
    float di = 0.81f * t + 0.01f * h * (0.99f * t - 14.3f) + 46.3f;
    snprintf(m, sizeof m, "Discomfort index %.0f from %.0f C and %.0f %% (above 75 most people feel uncomfortable).", di, t, h);
    alertRule(R_DISCOMFORT, di >= 75, di <= 73, 120000, 120000, "multi_sensor", "warning", "h", "Hot and humid: uncomfortable", m);
  }
  float nz = micOk ? (float)noiseDb : NAN;
  if (!isnan(nz)) {
    snprintf(m, sizeof m, "About %.0f dB (a quiet study room is 40-55 dB). Ask people to talk more quietly.", nz);
    alertRule(R_LOUD, nz >= 70, nz <= 62, 60000, 60000, "threshold", nz >= 80 ? "critical" : "warning", "noise", "Too loud to study", m);
  }
  alertRule(R_DHT, isnan(tempC), !isnan(tempC), 60000, 10000, "sensor_failure", "warning", "t",
            "Temperature/humidity sensor not responding", "No reading for over a minute. Check its wires (GPIO 38).");
  alertRule(R_LIGHT, lightMv < 0, lightMv >= 0, 60000, 10000, "sensor_failure", "warning", "light",
            "Light sensor not responding", "No reading for over a minute. Check its signal wire (GPIO 4).");
  alertRule(R_AIRS, mqMv < 0, mqMv >= 0, 60000, 10000, "sensor_failure", "warning", "air",
            "Air sensor not responding", "No reading for over a minute. Check its wires (GPIO 6, 10k divider, 5 V).");
  alertRule(R_MIC, !micOk, micOk, 60000, 10000, "sensor_failure", "warning", "noise",
            "Microphone not responding", "No sound signal for over a minute. Check SD 40, WS 42, SCK 41, L/R to GND, VDD to 3V3.");
  if (rAct[R_TEST] && time(nullptr) - mal[rAct[R_TEST] - 1].started > 60) alertClose(R_TEST);
}

void alertJson(String &o, const MAlert &a) {
  char b[96];
  o += "{\"id\":\"m"; o += a.id; o += "\",\"key\":\""; o += a.rule; o += "\",\"kind\":\""; o += a.kind;
  o += "\",\"level\":\""; o += a.level; o += "\",\"sensor\":"; if (a.sensor) { o += "\""; o += a.sensor; o += "\""; } else o += "null";
  o += ",\"title\":\""; jsonEsc(o, a.title); o += "\",\"message\":\""; jsonEsc(o, a.msg);
  snprintf(b, sizeof b, "\",\"active\":%s,\"acked\":%s,\"started\":%llu,\"ended\":", a.active ? "true" : "false",
           a.acked ? "true" : "false", (unsigned long long)a.started * 1000ULL);
  o += b;
  if (a.ended) { snprintf(b, sizeof b, "%llu", (unsigned long long)a.ended * 1000ULL); o += b; } else o += "null";
  o += ",\"responses\":[\"MISO (face + sound)\",\"phone\"]}";
}

// ---------------------------------------------------------------- endpoints the app uses
void sendLog() {                         // like the bridge: {"next":N,"text":"...","port":"...","portOpen":true}
  static char *tmp = (char *)ps_malloc(LOG_SIZE);
  if (!tmp || !logRing) { web.send(503, "text/plain", "no log"); return; }
  uint32_t since = strtoul(web.arg("since").c_str(), nullptr, 10), total, from, n;
  portENTER_CRITICAL(&logMux);
  total = logTotal;
  from = since > total ? 0 : since;
  if (total - from > LOG_SIZE - 1024) from = total - (LOG_SIZE - 1024);
  n = total - from;
  uint32_t at = from % LOG_SIZE, first = min(n, LOG_SIZE - at);
  memcpy(tmp, logRing + at, first);
  if (first < n) memcpy(tmp + first, logRing, n - first);
  portEXIT_CRITICAL(&logMux);
  String o;
  o.reserve(n + n / 8 + 96);
  o += "{\"next\":"; o += total; o += ",\"port\":\"MISO (Wi-Fi)\",\"portOpen\":true,\"text\":\"";
  for (uint32_t i = 0; i < n; i++) {
    char c = tmp[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if ((uint8_t)c >= 0x20) o += c;
  }
  o += "\"}";
  web.send(200, "application/json", o);
}

void cloudJson(String &o) {
  uint32_t now = millis();
  bool logging = cloudOkAt && now - cloudOkAt < 120000;
  char b[256];
  time_t lu = cloudOkAt ? time(nullptr) - (now - cloudOkAt) / 1000 : 0;
  char hhmm[24] = "";
  if (lu > 1700000000) { struct tm g; localtime_r(&lu, &g); strftime(hhmm, sizeof hhmm, "%Y-%m-%dT%H:%M:%S", &g); }
  snprintf(b, sizeof b, "{\"status\":\"%s\",\"backend\":\"firestore\",\"url\":null,\"logger\":\"MISO over Wi-Fi\","
           "\"readings\":%lu,\"waiting\":%d,\"last_upload\":%s%s%s,\"error\":%s}",
           logging ? "logging" : wifiUp ? "waiting to upload" : "no Wi-Fi", (unsigned long)cloudSent,
           cloudQ ? (int)uxQueueMessagesWaiting(cloudQ) : 0, *hhmm ? "\"" : "", *hhmm ? hhmm : "null", *hhmm ? "\"" : "",
           cloudCode && cloudCode != 200 ? "\"the cloud refused an upload\"" : "null");
  o += b;
}

void appRoutes() {
  web.on("/log", HTTP_GET, sendLog);
  web.on("/cmd", HTTP_POST, []() {
    String c = postBody();
    if (c.length() && c.length() < 400) webPush(c);
    web.send(200, "text/plain", "ok");
  });
  web.on("/quit", HTTP_POST, []() { web.send(200, "text/plain", "MISO doesn't use the bridge"); });
  web.on("/health", HTTP_GET, []() {
    String o = "{\"ok\":"; o += strcmp(aiVia(), "none") ? "true" : "false";
    o += ",\"model\":\""; o += !strcmp(aiVia(), "laptop") ? "via the laptop" : !strcmp(aiVia(), "miso") ? "Gemini on MISO" : "offline";
    o += "\",\"bridge\":true,\"sensor_data_age_s\":0,\"cloud\":"; cloudJson(o); o += "}";
    web.send(200, "application/json", o);
  });
  web.on("/reset", HTTP_POST, []() { for (int i = 0; i < 3; i++) aiHistQ[i] = aiHistA[i] = ""; web.send(200, "application/json", "{\"ok\":true}"); });
  web.on("/cloud", HTTP_GET, []() {
    String o = "{\"cloud\":"; cloudJson(o);
    char b[200];
    snprintf(b, sizeof b, ",\"esp\":{\"wifi\":%d,\"rssi\":%d,\"cloudAge\":%ld,\"cloudQ\":%d,\"cloudCode\":%d}",
             (int)wifiUp, (int)wifiRssi, cloudOkAt ? (long)((millis() - cloudOkAt) / 1000) : -1L,
             cloudQ ? (int)uxQueueMessagesWaiting(cloudQ) : -1, (int)cloudCode);
    o += b;
    int act = 0; for (int i = 0; i < R_COUNT; i++) if (rAct[i] && i != R_TEST) act++;
    snprintf(b, sizeof b, ",\"first_reading\":null,\"loaded\":false,\"streak_days\":-1,\"goal_days\":7,\"days\":[],"
             "\"readings_24h\":%d,\"coverage_24h\":%d,\"alerts_active\":%d,\"alerts_7d\":%d,", histCount, histCount * 100 / HIST_N, act,
             min(malCount, MAL_N));
    o += b;
    o += "\"note\":\"MISO's own memory since it was switched on. The full 7 days are in the cloud: open the laptop app for them.\"}";
    web.send(200, "application/json", o);
  });
  web.on("/history", HTTP_GET, []() {
    String r = web.arg("range");
    if (r != "1h" && r != "7d") r = "24h";
    uint32_t step = r == "1h" ? 30 : r == "7d" ? 3600 : 300, span = r == "1h" ? 3600 : r == "7d" ? 7 * 86400 : 86400;
    uint32_t nowS = time(nullptr), start = ((nowS - span) / step + 1) * step;
    int nb = span / step;
    web.setContentLength(CONTENT_LENGTH_UNKNOWN);
    web.send(200, "application/json", "");
    char b[700];
    String chunk;                         // sent in ~4 KB pieces: one tiny packet per point made 24 h take 12 s
    chunk.reserve(4600);
    snprintf(b, sizeof b, "{\"range\":\"%s\",\"step_s\":%lu,\"start\":%llu,\"end\":%llu,\"source\":\"MISO's memory (since it was switched on)\",\"points\":[",
             r.c_str(), (unsigned long)step, (unsigned long long)start * 1000ULL, (unsigned long long)nowS * 1000ULL);
    chunk += b;
    int k = 0;
    uint32_t prevKn = 0; bool havePrev = false;
    for (int i = 0; i < nb; i++) {
      uint32_t bs = start + i * step, be = bs + step;
      float sum[5] = {0}, mn[5], mx[5]; int cnt[5] = {0}; float dsum = 0; int dn = 0, near = 0, n = 0; long kn = 0;
      for (int j = 0; j < 5; j++) { mn[j] = 1e9; mx[j] = -1e9; }
      while (histBuf && k < histCount && histAt(k).ts < be) {
        const HistPt &p = histAt(k++);
        if (havePrev) kn += p.knocks >= prevKn ? p.knocks - prevKn : p.knocks;
        prevKn = p.knocks; havePrev = true;
        if (p.ts < bs) { kn = 0; continue; }
        n++;
        float v[5] = {p.t, p.h, p.light, p.air, p.noise};
        for (int j = 0; j < 5; j++) if (!isnan(v[j])) { sum[j] += v[j]; cnt[j]++; mn[j] = min(mn[j], v[j]); mx[j] = max(mx[j], v[j]); }
        if (!isnan(p.dist)) { dsum += p.dist; dn++; if (p.dist < 100) near++; }
      }
      const char *K[5] = {"t", "h", "light", "air", "noise"};
      int o = snprintf(b, sizeof b, "%s{\"ts\":%llu,\"n\":%d", i ? "," : "", (unsigned long long)bs * 1000ULL, n);
      for (int j = 0; j < 5; j++) {
        if (cnt[j]) o += snprintf(b + o, sizeof b - o, ",\"%s\":%.1f,\"%s_min\":%.1f,\"%s_max\":%.1f", K[j], sum[j] / cnt[j], K[j], mn[j], K[j], mx[j]);
        else o += snprintf(b + o, sizeof b - o, ",\"%s\":null,\"%s_min\":null,\"%s_max\":null", K[j], K[j], K[j]);
      }
      if (dn) o += snprintf(b + o, sizeof b - o, ",\"dist\":%.1f", dsum / dn); else o += snprintf(b + o, sizeof b - o, ",\"dist\":null");
      if (n) o += snprintf(b + o, sizeof b - o, ",\"present\":%.3f,\"knocks\":%ld}", (float)near / n, kn);
      else o += snprintf(b + o, sizeof b - o, ",\"present\":null,\"knocks\":null}");
      chunk += b;
      if (chunk.length() > 4000) { web.sendContent(chunk); chunk = ""; }
    }
    if (chunk.length()) web.sendContent(chunk);
    String al = "],\"alerts\":[";
    bool first = true;
    for (int i = 0; i < min(malCount, MAL_N); i++)
      if (mal[i].started >= start && mal[i].rule != R_TEST) { if (!first) al += ","; first = false; alertJson(al, mal[i]); }
    al += "]}";
    web.sendContent(al);
    web.sendContent("");
  });
  web.on("/alerts", HTTP_GET, []() {
    String o = "{\"discord\":false,\"active\":[";
    bool first = true;
    for (int r = 0; r < R_COUNT; r++) if (rAct[r]) { if (!first) o += ","; first = false; alertJson(o, mal[rAct[r] - 1]); }
    o += "],\"recent\":[";
    first = true;
    int n = min(malCount, MAL_N);
    for (int i = 0; i < n; i++) {                          // newest first
      const MAlert &a = mal[(malCount - 1 - i) % MAL_N];
      if (!first) o += ","; first = false; alertJson(o, a);
    }
    o += "]}";
    web.send(200, "application/json", o);
  });
  web.on("/alerts/test", HTTP_POST, []() {
    if (!rAct[R_TEST]) alertOpen(R_TEST, "test", "warning", nullptr, "Test alert",
                                 "Sent from the app to check the responses: MISO's face and sound, and this phone. Closes by itself after a minute.");
    web.send(200, "application/json", "{\"ok\":true}");
  });
  web.on("/export.csv", HTTP_GET, []() {
    String r = web.arg("range");
    web.sendHeader("Content-Disposition", String("attachment; filename=\"miso_") + (r == "alerts" ? "alerts" : "readings_24h") + ".csv\"");
    web.setContentLength(CONTENT_LENGTH_UNKNOWN);
    web.send(200, "text/csv", "");
    char b[220];
    if (r == "alerts") {
      web.sendContent("started,ended,level,method,sensor,title,message\n");
      for (int i = 0; i < min(malCount, MAL_N); i++) {
        const MAlert &a = mal[i];
        time_t s = a.started, e = a.ended; struct tm g; char ss[24] = "", es[24] = "";
        localtime_r(&s, &g); strftime(ss, sizeof ss, "%Y-%m-%d %H:%M:%S", &g);
        if (e) { localtime_r(&e, &g); strftime(es, sizeof es, "%Y-%m-%d %H:%M:%S", &g); }
        String line = String(ss) + "," + es + "," + a.level + "," + a.kind + "," + (a.sensor ? a.sensor : "") + ",\"" + a.title + "\",\"" + a.msg + "\"\n";
        web.sendContent(line);
      }
    } else {
      String chunk = "time,t,h,light,air,dist,noise,knocks\n";
      for (int k = 0; histBuf && k < histCount; k++) {
        const HistPt &p = histAt(k);
        time_t s = p.ts; struct tm g; char ss[24];
        localtime_r(&s, &g); strftime(ss, sizeof ss, "%Y-%m-%d %H:%M:%S", &g);
        auto f = [](float v) { return isnan(v) ? String("") : String(v, 1); };
        chunk += String(ss) + "," + f(p.t) + "," + f(p.h) + "," + f(p.light) + "," + f(p.air) + "," + f(p.dist) + "," + f(p.noise) + "," + p.knocks + "\n";
        if (chunk.length() > 4000) { web.sendContent(chunk); chunk = ""; }
      }
      if (chunk.length()) web.sendContent(chunk);
    }
    web.sendContent("");
  });
}

String postBody() {                      // the request body, whether sent as plain text or (mistakenly) as a form
  if (web.hasArg("plain")) return web.arg("plain");
  if (web.args() > 0) return web.arg(0).length() ? web.arg(0) : web.argName(0);
  return "";
}

bool appNotFound() {                     // /alerts/<id>/ack
  String u = web.uri();
  if (u.startsWith("/alerts/m") && u.endsWith("/ack")) {
    uint32_t id = u.substring(9, u.length() - 4).toInt();
    for (auto &a : mal) if (a.id == id) a.acked = true;
    web.send(200, "application/json", "{\"ok\":true}");
    return true;
  }
  return false;
}
