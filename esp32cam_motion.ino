#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "mbedtls/base64.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

const char* WIFI_SSID = 
const char* WIFI_PASS = 
const char* TG_TOKEN = 
const char* TG_CHAT_ID = 
const char* OPENAI_KEY = 
const char* OPENAI_MODEL = "gpt-4.1-mini";
const char* AI_PROMPT = "보안 카메라가 움직임을 감지해서 찍은 사진입니다. 장면을 한국어 한두 문장으로 설명하세요. 사람이 있으면 인원 수, 옷차림, 위치, 행동을 포함하고 사람이 없으면 움직임의 원인으로 보이는 것을 적으세요.";

#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22
#define FLASH_GPIO_NUM 4

#define GW 40
#define GH 30
#define DET_W 320
#define DET_H 240
#define PIXEL_DIFF 22
#define BG_ALPHA 0.04f
#define CONFIRM_FRAMES 2
#define NIGHT_BRIGHT 45
#define WARMUP_FRAMES 15
#define TG_POLL_MS 2500

struct Settings {
  bool armed = true;
  bool ai = true;
  float threshold = 4.0f;
  uint32_t cooldownSec = 20;
  uint8_t burst = 2;
  uint8_t roi[4] = {0, 0, 100, 100};
  uint8_t night = 0;
} cfg;

struct Shot {
  uint8_t* buf;
  size_t len;
};

static uint8_t* rgbBuf = nullptr;
static uint8_t cur[GW * GH];
static float bg[GW * GH];
static bool bgReady = false;
static int confirmCount = 0;
static int roiGx1 = 0, roiGy1 = 0, roiGx2 = GW, roiGy2 = GH;
static uint32_t lastAlertMs = 0;
static bool hasAlerted = false;
static uint32_t lastPollMs = 0;
static uint32_t lastWifiTryMs = 0;
static long tgOffset = 0;
static float lastPct = 0;
static int lastBright = 0;
static uint32_t detectCount = 0;
static WiFiClientSecure secureClient;

String timeStr(time_t t) {
  if (t < 1700000000) return "시간 미동기";
  struct tm tmv;
  localtime_r(&t, &tmv);
  char b[24];
  strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tmv);
  return String(b);
}

bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;
  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;
  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;
  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;
  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;
  c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM;
  c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_VGA;
  c.jpeg_quality = 12;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  return esp_camera_init(&c) == ESP_OK;
}

void flushFrames(int n) {
  for (int i = 0; i < n; i++) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);
  }
}

void setRes(framesize_t fs) {
  sensor_t* s = esp_camera_sensor_get();
  s->set_framesize(s, fs);
  delay(120);
  flushFrames(3);
}

void updateRoi() {
  roiGx1 = cfg.roi[0] * GW / 100;
  roiGy1 = cfg.roi[1] * GH / 100;
  roiGx2 = (cfg.roi[2] * GW + 99) / 100;
  roiGy2 = (cfg.roi[3] * GH + 99) / 100;
}

inline bool inRoi(int gx, int gy) {
  return gx >= roiGx1 && gx < roiGx2 && gy >= roiGy1 && gy < roiGy2;
}

bool readGrid() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) return false;
  int w = fb->width, h = fb->height;
  bool ok = (w == DET_W && h == DET_H) && fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, rgbBuf);
  esp_camera_fb_return(fb);
  if (!ok) return false;
  const int cw = DET_W / GW;
  const int ch = DET_H / GH;
  for (int gy = 0; gy < GH; gy++) {
    for (int gx = 0; gx < GW; gx++) {
      long s = 0;
      int n = 0;
      for (int y = 0; y < ch; y += 2) {
        for (int x = 0; x < cw; x += 2) {
          const uint8_t* p = rgbBuf + (((gy * ch + y) * DET_W) + gx * cw + x) * 3;
          s += p[0] + 2 * p[1] + p[2];
          n++;
        }
      }
      cur[gy * GW + gx] = (uint8_t)(s / (n * 4));
    }
  }
  return true;
}

float motionPercent(int& meanBright) {
  float sc = 0, sb = 0;
  int n = 0;
  long sall = 0;
  for (int gy = 0; gy < GH; gy++) {
    for (int gx = 0; gx < GW; gx++) {
      int i = gy * GW + gx;
      sall += cur[i];
      if (!inRoi(gx, gy)) continue;
      sc += cur[i];
      sb += bg[i];
      n++;
    }
  }
  meanBright = sall / (GW * GH);
  if (n == 0) return 0;
  float off = (sc - sb) / n;
  int changed = 0;
  for (int gy = 0; gy < GH; gy++) {
    for (int gx = 0; gx < GW; gx++) {
      if (!inRoi(gx, gy)) continue;
      int i = gy * GW + gx;
      if (fabsf((float)cur[i] - bg[i] - off) > PIXEL_DIFF) changed++;
    }
  }
  return changed * 100.0f / n;
}

void updateBg(float a) {
  for (int i = 0; i < GW * GH; i++) bg[i] += ((float)cur[i] - bg[i]) * a;
}

void rebaseline() {
  flushFrames(2);
  for (int t = 0; t < 5; t++) {
    if (readGrid()) {
      for (int i = 0; i < GW * GH; i++) bg[i] = cur[i];
      bgReady = true;
      break;
    }
  }
  confirmCount = 0;
}

String tgUrl(const char* method) {
  return String("https://api.telegram.org/bot") + TG_TOKEN + "/" + method;
}

String httpsPost(const String& url, const String& ctype, const uint8_t* body, size_t len, int& code, const char* bearer = nullptr, uint32_t timeoutMs = 15000) {
  secureClient.setInsecure();
  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(timeoutMs);
  String resp = "";
  if (!http.begin(secureClient, url)) {
    code = -1;
    return resp;
  }
  http.addHeader("Content-Type", ctype);
  if (bearer) http.addHeader("Authorization", String("Bearer ") + bearer);
  code = http.POST((uint8_t*)body, len);
  if (code > 0) resp = http.getString();
  http.end();
  Serial.printf("POST %d  (heap %u)\n", code, (unsigned)ESP.getFreeHeap());
  return resp;
}

bool tgJson(const char* method, JsonDocument& req, String* respOut = nullptr) {
  String body;
  serializeJson(req, body);
  int code;
  String r = httpsPost(tgUrl(method), "application/json", (const uint8_t*)body.c_str(), body.length(), code);
  if (respOut) *respOut = r;
  return code == 200;
}

bool tgText(const String& t) {
  if (WiFi.status() != WL_CONNECTED) return false;
  JsonDocument d;
  d["chat_id"] = TG_CHAT_ID;
  d["text"] = t;
  return tgJson("sendMessage", d);
}

bool tgEditCaption(long id, const String& cap) {
  JsonDocument d;
  d["chat_id"] = TG_CHAT_ID;
  d["message_id"] = id;
  d["caption"] = cap;
  return tgJson("editMessageCaption", d);
}

bool tgPhoto(const uint8_t* jpg, size_t len, const String& caption, long* msgId = nullptr) {
  const char* B = "----esp32cam7MA4YWxkTrZu0gW";
  String head = String("--") + B + "\r\nContent-Disposition: form-data; name=\"chat_id\"\r\n\r\n" + TG_CHAT_ID + "\r\n";
  head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"caption\"\r\n\r\n" + caption + "\r\n";
  head += String("--") + B + "\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"cam.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
  String tail = String("\r\n--") + B + "--\r\n";
  size_t total = head.length() + len + tail.length();
  uint8_t* buf = (uint8_t*)ps_malloc(total);
  if (!buf) return false;
  memcpy(buf, head.c_str(), head.length());
  memcpy(buf + head.length(), jpg, len);
  memcpy(buf + head.length() + len, tail.c_str(), tail.length());
  int code;
  String r = httpsPost(tgUrl("sendPhoto"), String("multipart/form-data; boundary=") + B, buf, total, code, nullptr, 25000);
  free(buf);
  if (code != 200) return false;
  if (msgId) {
    JsonDocument d;
    if (!deserializeJson(d, r)) *msgId = d["result"]["message_id"] | 0L;
  }
  return true;
}

bool describeImage(const uint8_t* jpg, size_t len, String& out) {
  String pre = String("{\"model\":\"") + OPENAI_MODEL + "\",\"max_completion_tokens\":200,\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"" + AI_PROMPT + "\"},{\"type\":\"image_url\",\"image_url\":{\"detail\":\"low\",\"url\":\"data:image/jpeg;base64,";
  const char* suf = "\"}}]}]}";
  size_t b64cap = ((len + 2) / 3) * 4 + 4;
  size_t cap = pre.length() + b64cap + strlen(suf) + 1;
  uint8_t* body = (uint8_t*)ps_malloc(cap);
  if (!body) return false;
  memcpy(body, pre.c_str(), pre.length());
  size_t olen = 0;
  if (mbedtls_base64_encode(body + pre.length(), b64cap, &olen, jpg, len) != 0) {
    free(body);
    return false;
  }
  size_t total = pre.length() + olen;
  memcpy(body + total, suf, strlen(suf));
  total += strlen(suf);
  int code;
  String r = httpsPost("https://api.openai.com/v1/chat/completions", "application/json", body, total, code, OPENAI_KEY, 30000);
  free(body);
  if (code != 200) {
    Serial.printf("OpenAI 오류 %d: %s\n", code, r.c_str());
    return false;
  }
  JsonDocument d;
  if (deserializeJson(d, r)) return false;
  const char* c = d["choices"][0]["message"]["content"] | "";
  out = String(c);
  out.trim();
  return out.length() > 0;
}

bool needFlash() {
  return cfg.night == 1 || (cfg.night == 0 && lastBright < NIGHT_BRIGHT);
}

int captureShots(Shot* shots, int n, bool flash) {
  setRes(FRAMESIZE_VGA);
  if (flash) {
    digitalWrite(FLASH_GPIO_NUM, HIGH);
    delay(250);
    flushFrames(3);
  }
  int got = 0;
  for (int i = 0; i < n; i++) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb) {
      uint8_t* b = (uint8_t*)ps_malloc(fb->len);
      if (b) {
        memcpy(b, fb->buf, fb->len);
        shots[got].buf = b;
        shots[got].len = fb->len;
        got++;
      }
      esp_camera_fb_return(fb);
    }
    if (i < n - 1) delay(500);
  }
  digitalWrite(FLASH_GPIO_NUM, LOW);
  setRes(FRAMESIZE_QVGA);
  return got;
}

void snapAndSend(const char* reason, float pct, int n) {
  bool flash = needFlash();
  Shot shots[5] = {};
  int got = captureShots(shots, n, flash);
  rebaseline();
  if (got == 0) {
    tgText("촬영에 실패했습니다.");
    return;
  }
  String base = String(reason) + "\n" + timeStr(time(nullptr));
  if (pct > 0) base += "\n변화량 " + String(pct, 1) + "%";
  if (flash) base += "\n야간 모드(플래시)";
  long msgId = 0;
  bool ok = WiFi.status() == WL_CONNECTED && tgPhoto(shots[0].buf, shots[0].len, cfg.ai ? base + "\n분석 중..." : base, &msgId);
  if (ok && cfg.ai && msgId != 0) {
    String desc;
    bool d = describeImage(shots[0].buf, shots[0].len, desc);
    tgEditCaption(msgId, base + "\n" + (d ? desc : String("(AI 설명 실패)")));
  }
  for (int i = 1; i < got; i++) {
    String cap = "연속 촬영 " + String(i + 1) + "/" + String(got);
    if (WiFi.status() == WL_CONNECTED) tgPhoto(shots[i].buf, shots[i].len, cap);
  }
  for (int i = 0; i < got; i++) free(shots[i].buf);
}

String onOff(bool v) {
  return v ? "켜짐" : "꺼짐";
}

void sendHelp() {
  tgText(
    "/photo 즉시 촬영\n"
    "/arm /disarm 감시 켜기/끄기\n"
    "/status 상태 확인\n"
    "/sensitivity N 변화 영역 임계값(%), 낮을수록 민감\n"
    "/cooldown N 재알림 대기(초)\n"
    "/burst N 연속 촬영 장수(1~5)\n"
    "/roi x1 y1 x2 y2 감지 영역(0~100%), /roi reset\n"
    "/night auto|on|off 야간 플래시\n"
    "/ai on|off GPT 설명 켜기/끄기");
}

void sendStatus() {
  String s = "감시: " + onOff(cfg.armed);
  s += "\nAI 설명: " + onOff(cfg.ai);
  s += "\n임계값: " + String(cfg.threshold, 1) + "%";
  s += "\n쿨다운: " + String(cfg.cooldownSec) + "초";
  s += "\n연속 촬영: " + String(cfg.burst) + "장";
  s += "\n감지 영역: " + String(cfg.roi[0]) + "," + String(cfg.roi[1]) + " ~ " + String(cfg.roi[2]) + "," + String(cfg.roi[3]) + " (%)";
  s += "\n야간 모드: " + String(cfg.night == 0 ? "자동" : (cfg.night == 1 ? "항상 켜짐" : "꺼짐"));
  s += "\n현재 밝기: " + String(lastBright);
  s += "\n마지막 변화량: " + String(lastPct, 1) + "%";
  s += "\n누적 감지: " + String(detectCount) + "회";
  s += "\nWi-Fi: " + String(WiFi.RSSI()) + " dBm";
  uint32_t up = millis() / 1000;
  s += "\n가동 시간: " + String(up / 3600) + "시간 " + String((up % 3600) / 60) + "분";
  s += "\n현재 시각: " + timeStr(time(nullptr));
  tgText(s);
}

void handleCommand(String t) {
  t.trim();
  Serial.printf("명령 수신: %s\n", t.c_str());
  int sp = t.indexOf(' ');
  String cmd = sp < 0 ? t : t.substring(0, sp);
  String arg = sp < 0 ? String("") : t.substring(sp + 1);
  arg.trim();
  int at = cmd.indexOf('@');
  if (at > 0) cmd = cmd.substring(0, at);
  cmd.toLowerCase();
  arg.toLowerCase();

  if (cmd == "/photo") {
    snapAndSend("수동 촬영", 0, 1);
  } else if (cmd == "/arm") {
    cfg.armed = true;
    rebaseline();
    tgText("감시를 시작합니다.");
  } else if (cmd == "/disarm") {
    cfg.armed = false;
    tgText("감시를 중지합니다.");
  } else if (cmd == "/status") {
    sendStatus();
  } else if (cmd == "/sensitivity") {
    float v = arg.toFloat();
    if (v > 0 && v <= 100) {
      cfg.threshold = v;
      tgText("임계값을 " + String(v, 1) + "%로 설정했습니다.");
    } else {
      tgText("0보다 크고 100 이하인 숫자를 입력하세요.");
    }
  } else if (cmd == "/cooldown") {
    int v = arg.toInt();
    if (v >= 0 && v <= 3600) {
      cfg.cooldownSec = v;
      tgText("쿨다운을 " + String(v) + "초로 설정했습니다.");
    } else {
      tgText("0~3600 사이 숫자를 입력하세요.");
    }
  } else if (cmd == "/burst") {
    int v = arg.toInt();
    if (v >= 1 && v <= 5) {
      cfg.burst = v;
      tgText("연속 촬영을 " + String(v) + "장으로 설정했습니다.");
    } else {
      tgText("1~5 사이 숫자를 입력하세요.");
    }
  } else if (cmd == "/roi") {
    if (arg == "reset") {
      cfg.roi[0] = 0; cfg.roi[1] = 0; cfg.roi[2] = 100; cfg.roi[3] = 100;
      updateRoi();
      rebaseline();
      tgText("감지 영역을 전체로 되돌렸습니다.");
    } else {
      int a, b, c, d;
      if (sscanf(arg.c_str(), "%d %d %d %d", &a, &b, &c, &d) == 4 && a >= 0 && b >= 0 && c <= 100 && d <= 100 && a < c && b < d) {
        cfg.roi[0] = a; cfg.roi[1] = b; cfg.roi[2] = c; cfg.roi[3] = d;
        updateRoi();
        rebaseline();
        tgText("감지 영역: " + String(a) + "," + String(b) + " ~ " + String(c) + "," + String(d) + " (%)");
      } else {
        tgText("형식: /roi x1 y1 x2 y2 (0~100, 왼쪽 위가 0,0)");
      }
    }
  } else if (cmd == "/night") {
    if (arg == "auto") cfg.night = 0;
    else if (arg == "on") cfg.night = 1;
    else if (arg == "off") cfg.night = 2;
    else {
      tgText("형식: /night auto|on|off");
      return;
    }
    tgText("야간 모드를 " + arg + "로 설정했습니다.");
  } else if (cmd == "/ai") {
    if (arg == "on") cfg.ai = true;
    else if (arg == "off") cfg.ai = false;
    else {
      tgText("형식: /ai on|off");
      return;
    }
    tgText("AI 설명을 " + onOff(cfg.ai) + "으로 설정했습니다.");
  } else if (cmd == "/help" || cmd == "/start") {
    sendHelp();
  } else {
    tgText("알 수 없는 명령어입니다. /help 를 확인하세요.");
  }
}

void flushOldUpdates() {
  if (WiFi.status() != WL_CONNECTED) return;
  secureClient.setInsecure();
  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(8000);
  if (!http.begin(secureClient, tgUrl("getUpdates") + "?offset=-1&timeout=0")) return;
  int code = http.GET();
  if (code == 200) {
    JsonDocument d;
    if (!deserializeJson(d, http.getString())) {
      JsonArray arr = d["result"].as<JsonArray>();
      if (arr.size() > 0) tgOffset = arr[arr.size() - 1]["update_id"].as<long>() + 1;
    }
  }
  http.end();
}

void pollTelegram() {
  String url = tgUrl("getUpdates") + "?timeout=0&limit=5&allowed_updates=%5B%22message%22%5D";
  if (tgOffset) url += "&offset=" + String(tgOffset);
  secureClient.setInsecure();
  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(8000);
  if (!http.begin(secureClient, url)) return;
  int code = http.GET();
  if (code != 200) {
    http.end();
    return;
  }
  String r = http.getString();
  http.end();
  JsonDocument d;
  if (deserializeJson(d, r)) return;
  for (JsonObject u : d["result"].as<JsonArray>()) {
    tgOffset = u["update_id"].as<long>() + 1;
    JsonObject m = u["message"];
    if (m.isNull()) continue;
    char idb[24];
    snprintf(idb, sizeof idb, "%lld", m["chat"]["id"].as<long long>());
    if (String(idb) != String(TG_CHAT_ID)) continue;
    const char* txt = m["text"] | "";
    if (*txt) handleCommand(String(txt));
  }
}

void maintainWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWifiTryMs < 10000) return;
  lastWifiTryMs = millis();
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);
  pinMode(FLASH_GPIO_NUM, OUTPUT);
  digitalWrite(FLASH_GPIO_NUM, LOW);

  rgbBuf = (uint8_t*)ps_malloc(DET_W * DET_H * 3);
  if (!rgbBuf || !initCamera()) {
    Serial.println("카메라 또는 PSRAM 초기화 실패");
    delay(2000);
    ESP.restart();
  }
  setRes(FRAMESIZE_QVGA);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(300);
  Serial.printf("WiFi 상태 %d, IP %s, RSSI %d\n", (int)WiFi.status(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
  configTzTime("KST-9", "pool.ntp.org", "time.google.com");
  t0 = millis();
  while (time(nullptr) < 1700000000 && millis() - t0 < 8000) delay(200);
  Serial.printf("시각: %s\n", timeStr(time(nullptr)).c_str());

  updateRoi();
  flushFrames(WARMUP_FRAMES);
  rebaseline();
  flushOldUpdates();
  bool started = tgText("ESP32-CAM이 시작되었습니다. /help 로 명령어를 확인하세요.");
  Serial.printf("시작 메시지 전송: %s\n", started ? "성공" : "실패");
}

void loop() {
  maintainWifi();
  uint32_t now = millis();
  bool online = WiFi.status() == WL_CONNECTED;

  if (online && now - lastPollMs >= TG_POLL_MS) {
    lastPollMs = now;
    pollTelegram();
  }

  if (!readGrid()) {
    delay(20);
    return;
  }
  int bright;
  float pct = motionPercent(bright);
  lastBright = bright;
  lastPct = pct;

  static uint32_t lastLogMs = 0;
  if (millis() - lastLogMs >= 10000) {
    lastLogMs = millis();
    Serial.printf("동작 중 wifi=%d 밝기=%d 변화량=%.1f%% heap=%u\n", (int)WiFi.status(), lastBright, lastPct, (unsigned)ESP.getFreeHeap());
  }

  if (!bgReady) {
    rebaseline();
    return;
  }
  if (!cfg.armed) {
    updateBg(0.3f);
    return;
  }

  bool cooling = hasAlerted && (millis() - lastAlertMs) < cfg.cooldownSec * 1000UL;
  if (cooling) {
    updateBg(0.1f);
    confirmCount = 0;
    return;
  }

  if (pct >= cfg.threshold) {
    confirmCount++;
    if (confirmCount >= CONFIRM_FRAMES) {
      confirmCount = 0;
      detectCount++;
      snapAndSend("움직임 감지", pct, cfg.burst);
      lastAlertMs = millis();
      hasAlerted = true;
    }
  } else {
    confirmCount = 0;
    updateBg(BG_ALPHA);
  }
}
