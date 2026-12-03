/*
  ESP32-CAM 기말 프로젝트:
  과제 2 (Telegram 챗봇 기반 원격 카메라 관리 시스템) + Firebase Storage 클라우드 백업
  - microSD 1-bit 모드 사용 (GPIO 4 플래시 LED 간섭 방지)
  - Firebase Authentication + Firebase Storage만 사용 (Realtime DB 미사용)
*/

#define ENABLE_USER_AUTH
#define ENABLE_STORAGE
#define ENABLE_FS

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <FirebaseClient.h>
#include <FS.h>
#include <SD_MMC.h>
#include <LittleFS.h>
#include <esp_camera.h>
#include <esp_arduino_version.h>
#include <time.h>
#include <vector>
#include <algorithm>

// ================= 1. 사용자 설정 (실행 시 본인 정보 확인, 제출 시 삭제) =================
#define WIFI_SSID           "IoT_B24G"
#define WIFI_PASSWORD       "indukit00"

#define BOT_TOKEN           "8913389482:AAFjkRYmmeKyt7ESp0C5JZ_NMZFK-6fDs3g"
#define CHAT_ID             "7970903052"

#define API_KEY             "AIzaSyDnLiRVIykFKdmE5F1iQZ_c-TE2VCeDW98"
#define USER_EMAIL          "share7162@naver.com"
#define USER_PASSWORD       "asdf1234"
#define STORAGE_BUCKET_ID   "esp32cam-class-2026.firebasestorage.app"
#define STUDENT_UID         "qb9z3Y3NrtfpQgAoIdR83ZAx6CW2"

// ================= 2. 핀 및 동작 파라미터 정의 =================
#define FLASH_PIN           4
#define LOCAL_PHOTO_PATH    "/photo.jpg"
#define POLL_INTERVAL_MS    2000UL
#define UPLOAD_TIMEOUT_MS   60000UL
#define MAX_UPLOAD_RETRY    2
#define MAX_AUTH_ERRORS     2

// AI-Thinker ESP32-CAM 카메라 핀
#define PWDN_GPIO_NUM       32
#define RESET_GPIO_NUM      -1
#define XCLK_GPIO_NUM        0
#define SIOD_GPIO_NUM       26
#define SIOC_GPIO_NUM       27
#define Y9_GPIO_NUM         35
#define Y8_GPIO_NUM         34
#define Y7_GPIO_NUM         39
#define Y6_GPIO_NUM         36
#define Y5_GPIO_NUM         21
#define Y4_GPIO_NUM         19
#define Y3_GPIO_NUM         18
#define Y2_GPIO_NUM          5
#define VSYNC_GPIO_NUM      25
#define HREF_GPIO_NUM       23
#define PCLK_GPIO_NUM       22

// ================= 3. 전역 객체 및 상태 변수 =================
WebServer server(80);

// Firebase 객체 (Storage + Auth 전용)
void processData(AsyncResult &result);
void fileOperation(File &file, const char *filename, file_operating_mode mode);

File sdUploadFile;
String localUploadPath = "";
String cloudUploadPath = "";
FileConfig mediaFile(LOCAL_PHOTO_PATH, fileOperation);

UserAuth userAuth(API_KEY, USER_EMAIL, USER_PASSWORD, 3000);
FirebaseApp firebaseApp;
WiFiClientSecure authSsl;
AsyncClientClass authClient(authSsl);
WiFiClientSecure uploadSsl;
AsyncClientClass uploadClient(uploadSsl);
Storage cloudStorage;

enum UploadState { UP_IDLE, UP_RUNNING, UP_RETRY_WAIT };
volatile UploadState uploadState = UP_IDLE;

bool sdReady = false;
bool flashState = false;
bool firebaseHalted = false;
int authErrorCount = 0;
int uploadRetry = 0;
unsigned long uploadStartedMs = 0;
unsigned long retryWaitStartMs = 0;
unsigned long lastPollMs = 0;
long tgOffset = 0;

// 통계 및 현재 카메라 설정 상태
int totalShotCount = 0;
int fbSuccessCount = 0;
int fbFailCount = 0;
String curResName = "VGA";
int curQuality = 12;
int curBrightness = 0;
String lastSavedFile = "";

// ================= 4. 내장 웹 갤러리 HTML (보드 로컬 확인용) =================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM 원격 관리 및 갤러리</title>
<style>
  body{font-family:sans-serif;margin:16px;background:#121212;color:#eee}
  h2{margin-bottom:8px}
  .grid{display:flex;gap:10px;flex-wrap:wrap;margin:12px 0}
  .card{background:#1e1e1e;padding:10px 14px;border-radius:8px;min-width:110px;border:1px solid #333}
  .card span{font-size:12px;color:#aaa}
  .card b{display:block;font-size:18px;margin-top:4px}
  img{max-width:100%;max-height:480px;border-radius:8px;background:#222;display:block;margin-top:10px}
  button{padding:10px 16px;border:0;border-radius:6px;background:#0b8457;color:#fff;font-size:14px;cursor:pointer}
</style>
</head>
<body>
  <h2>ESP32-CAM 상태 및 최신 사진</h2>
  <div class="grid">
    <div class="card"><span>상태</span><b id="st">온라인</b></div>
    <div class="card"><span>해상도/품질</span><b id="cfg">-</b></div>
    <div class="card"><span>SD 저장</span><b id="shots">0</b></div>
    <div class="card"><span>Firebase 백업</span><b id="fb">0 / 0</b></div>
    <div class="card"><span>Wi-Fi RSSI</span><b id="rssi">-</b></div>
  </div>
  <button onclick="location.href='/capture'">웹에서 즉시 촬영 + 백업</button>
  <p style="font-size:13px;color:#aaa">최신 파일: <span id="fname">없음</span></p>
  <img id="preview" alt="최신 촬영 사진이 여기에 표시됩니다">
<script>
let lastFile = "";
async function refresh() {
  try {
    const r = await fetch('/api/status');
    const d = await r.json();
    document.getElementById('cfg').textContent = d.res + ' / Q' + d.quality;
    document.getElementById('shots').textContent = d.shots + '장';
    document.getElementById('fb').textContent = d.fb_ok + '성공 / ' + d.fb_fail + '실패';
    document.getElementById('rssi').textContent = d.rssi + ' dBm';
    document.getElementById('fname').textContent = d.last_file || '없음';
    if (d.last_file && d.last_file !== lastFile) {
      lastFile = d.last_file;
      document.getElementById('preview').src = '/latest.jpg?t=' + Date.now();
    }
  } catch (e) {
    document.getElementById('st').textContent = '연결 끊김';
  }
}
refresh();
setInterval(refresh, 3000);
</script>
</body>
</html>
)rawliteral";

// ================= 5. SD_MMC 파일 입출력 콜백 (Firebase 업로드용) =================
void fileOperation(File &file, const char *filename, file_operating_mode mode) {
  switch (mode) {
    case file_mode_open_read:
      if (sdUploadFile) sdUploadFile.close();
      sdUploadFile = LittleFS.open(filename, "r");
      if (!sdUploadFile) Serial.printf("[오류] 업로드 파일 열기 실패: %s\n", filename);
      break;
    case file_mode_open_write:
      if (sdUploadFile) sdUploadFile.close();
      sdUploadFile = LittleFS.open(filename, "w");
      break;
    case file_mode_open_append:
      if (sdUploadFile) sdUploadFile.close();
      sdUploadFile = LittleFS.open(filename, "a");
      break;
    case file_mode_remove:
      LittleFS.remove(filename);
      break;
    default:
      break;
  }
  file = sdUploadFile;
}

// ================= 6. 카메라 및 SD(1-bit) 초기화 =================
bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
#else
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
#endif
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_VGA;
  config.jpeg_quality = curQuality;
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_LATEST;

  if (psramFound()) {
    config.fb_location = CAMERA_FB_IN_PSRAM;
  } else {
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.frame_size = FRAMESIZE_QVGA;
    curResName = "QVGA";
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[오류] 카메라 초기화 실패: 0x%x\n", err);
    return false;
  }
  Serial.println("[정상] 카메라 초기화 완료");
  return true;
}

bool initSDCard1Bit() {
  // 두 번째 인자 true = 1-bit 모드 활성화 (GPIO 4 플래시 LED 핀 충돌 방지)
  if (!SD_MMC.begin("/sdcard", true)) {
    Serial.println("[오류] microSD(1-bit) 마운트 실패");
    return false;
  }
  if (SD_MMC.cardType() == CARD_NONE) {
    Serial.println("[오류] microSD 카드가 삽입되지 않음");
    return false;
  }
  // 1-bit 마운트 직후 GPIO 4를 출력 LOW로 재확정하여 LED 점등 방지
  pinMode(FLASH_PIN, OUTPUT);
  digitalWrite(FLASH_PIN, flashState ? HIGH : LOW);

  if (!SD_MMC.exists("/photos")) {
    SD_MMC.mkdir("/photos");
  }
  Serial.println("[정상] microSD(1-bit 모드) 초기화 완료");
  return true;
}

// ================= 7. NTP 시간 동기화 및 파일명 생성 =================
void initNTP() {
  configTime(9 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  Serial.print("[대기] NTP(KST) 시간 동기화");
  struct tm timeinfo;
  int retry = 0;
  while (!getLocalTime(&timeinfo) && retry < 15) {
    Serial.print(".");
    delay(300);
    retry++;
  }
  Serial.println(retry < 15 ? "\n[정상] NTP 동기화 완료" : "\n[경고] NTP 실패(millis 대체)");
}

String generatePhotoFilename() {
  struct tm timeinfo;
  char buf[32];
  if (getLocalTime(&timeinfo)) {
    strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &timeinfo);
    return "photo_" + String(buf) + ".jpg";
  } else {
    snprintf(buf, sizeof(buf), "photo_%08lu.jpg", millis());
    return String(buf);
  }
}

// ================= 8. Firebase Storage 업로드 및 콜백 =================
void startFirebaseUpload() {
  if (!sdReady || localUploadPath.length() == 0) return;
  if (firebaseHalted || !firebaseApp.ready()) {
    Serial.println("[경고] Firebase 미준비 상태 - 클라우드 백업 건너뜀");
    fbFailCount++;
    return;
  }

  uploadClient.stopAsync(true);
  delay(50);

  uploadState = UP_RUNNING;
  uploadStartedMs = millis();

  Serial.println("[시작] Firebase Storage 백업: " + cloudUploadPath);
  cloudStorage.upload(uploadClient,
                      FirebaseStorage::Parent(STORAGE_BUCKET_ID, cloudUploadPath.c_str()),
                      getFile(mediaFile), "image/jpeg", processData, "uploadTask");
}

void processData(AsyncResult &result) {
  if (!result.isResult()) return;
  bool isUpload = (result.uid() == "uploadTask");

  if (result.isEvent()) {
    Serial.printf("[Firebase 이벤트] %s (코드=%d)\n",
                  result.appEvent().message().c_str(), result.appEvent().code());
  }

  if (result.isError()) {
    String msg = result.error().message();
    int code = result.error().code();
    Serial.printf("[Firebase 오류] %s (코드=%d)\n", msg.c_str(), code);

    if (isUpload) {
      if (uploadRetry < MAX_UPLOAD_RETRY) {
        uploadRetry++;
        uploadState = UP_RETRY_WAIT;
        retryWaitStartMs = millis();
        Serial.printf("[재시도 대기] 3초 후 재업로드 (%d/%d)\n", uploadRetry, MAX_UPLOAD_RETRY);
      } else {
        uploadState = UP_IDLE;
        fbFailCount++;
        Serial.println("[실패] Firebase Storage 백업 최대 재시도 초과");
      }
    } else {
      authErrorCount++;
      if (msg.indexOf("TOO_MANY_ATTEMPTS") >= 0 || authErrorCount >= MAX_AUTH_ERRORS) {
        firebaseHalted = true;
        Serial.println("[중단] Firebase 인증 오류 누적으로 재로그인 중단");
      }
    }
  }

  if (result.uploadProgress()) {
    uploadStartedMs = millis();
    if (result.uploadInfo().total == result.uploadInfo().uploaded) {
      uploadState = UP_IDLE;
      fbSuccessCount++;
      Serial.println("[완료] Firebase Storage 백업 성공: " + cloudUploadPath);
    }
  }
}

// ================= 9. Telegram 통신 및 파일 전송 함수 =================
String jsonEscape(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') continue;
    else out += c;
  }
  return out;
}

String tgHttp(const String &req) {
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(10);
  if (!client.connect("api.telegram.org", 443)) return "";
  client.print(req);
  String resp;
  unsigned long start = millis();
  while (millis() - start < 10000 && resp.length() < 4096 && (client.connected() || client.available())) {
    while (client.available() && resp.length() < 4096) resp += (char)client.read();
    delay(5);
  }
  client.stop();
  return resp;
}

bool tgSendTextTo(const String &targetChatId, const String &text) {
  if (WiFi.status() != WL_CONNECTED) return false;
  String body = "{\"chat_id\":\"" + targetChatId + "\",\"text\":\"" + jsonEscape(text) + "\"}";
  String req = "POST /bot" + String(BOT_TOKEN) + "/sendMessage HTTP/1.1\r\n";
  req += "Host: api.telegram.org\r\n";
  req += "Content-Type: application/json\r\n";
  req += "Content-Length: " + String(body.length()) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += body;
  return tgHttp(req).indexOf("\"ok\":true") >= 0;
}

bool tgSendText(const String &text) {
  return tgSendTextTo(String(CHAT_ID), text);
}

// 메모리 버퍼를 Telegram으로 직접 전송
bool tgSendPhotoBuffer(const uint8_t *data, size_t len, const String &filename, const String &caption) {
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15);
  if (!client.connect("api.telegram.org", 443)) return false;

  String boundary = "----esp32camBoundary7MA4YWxk";
  String head = "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"chat_id\"\r\n\r\n" + String(CHAT_ID) + "\r\n";
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"caption\"\r\n\r\n" + caption + "\r\n";
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"photo\"; filename=\"" + filename + "\"\r\n";
  head += "Content-Type: image/jpeg\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";

  size_t total = head.length() + len + tail.length();

  client.print("POST /bot" + String(BOT_TOKEN) + "/sendPhoto HTTP/1.1\r\n");
  client.print("Host: api.telegram.org\r\n");
  client.print("Content-Type: multipart/form-data; boundary=" + boundary + "\r\n");
  client.print("Content-Length: " + String(total) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(head);

  size_t sent = 0;
  while (sent < len) {
    size_t n = min((size_t)1024, len - sent);
    size_t w = client.write(data + sent, n);
    if (w == 0) { client.stop(); return false; }
    sent += w;
  }
  client.print(tail);

  String resp;
  unsigned long start = millis();
  while (millis() - start < 10000 && (client.connected() || client.available())) {
    while (client.available()) {
      resp += (char)client.read();
      if (resp.length() > 2048) break;
    }
    if (resp.indexOf("\"ok\":") >= 0) break;
    delay(10);
  }
  client.stop();
  return resp.indexOf("\"ok\":true") >= 0;
}

// microSD 저장 파일을 스트리밍으로 Telegram 재전송 (/get 명령용)
bool tgSendPhotoFromSD(const String &sdPath, const String &caption) {
  if (!sdReady) return false;
  File f = SD_MMC.open(sdPath, FILE_READ);
  if (!f) return false;

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15);
  if (!client.connect("api.telegram.org", 443)) { f.close(); return false; }

  String fname = sdPath.substring(sdPath.lastIndexOf('/') + 1);
  String boundary = "----esp32camBoundary7MA4YWxk";
  String head = "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"chat_id\"\r\n\r\n" + String(CHAT_ID) + "\r\n";
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"caption\"\r\n\r\n" + caption + "\r\n";
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"photo\"; filename=\"" + fname + "\"\r\n";
  head += "Content-Type: image/jpeg\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";

  size_t fileSize = f.size();
  size_t total = head.length() + fileSize + tail.length();

  client.print("POST /bot" + String(BOT_TOKEN) + "/sendPhoto HTTP/1.1\r\n");
  client.print("Host: api.telegram.org\r\n");
  client.print("Content-Type: multipart/form-data; boundary=" + boundary + "\r\n");
  client.print("Content-Length: " + String(total) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(head);

  uint8_t buf[1024];
  while (f.available()) {
    size_t r = f.read(buf, sizeof(buf));
    if (r > 0 && client.write(buf, r) == 0) {
      f.close();
      client.stop();
      return false;
    }
  }
  f.close();
  client.print(tail);

  String resp;
  unsigned long start = millis();
  while (millis() - start < 10000 && (client.connected() || client.available())) {
    while (client.available()) {
      resp += (char)client.read();
      if (resp.length() > 2048) break;
    }
    if (resp.indexOf("\"ok\":") >= 0) break;
    delay(10);
  }
  client.stop();
  return resp.indexOf("\"ok\":true") >= 0;
}

// ================= 10. SD 파일 목록 조회 유틸리티 (/list, /get) =================
std::vector<String> getSortedPhotoList() {
  std::vector<String> files;
  if (!sdReady) return files;

  File root = SD_MMC.open("/photos");
  if (!root || !root.isDirectory()) return files;

  File entry = root.openNextFile();
  while (entry) {
    if (!entry.isDirectory()) {
      String name = String(entry.name());
      int slash = name.lastIndexOf('/');
      if (slash >= 0) name = name.substring(slash + 1);
      if (name.endsWith(".jpg") || name.endsWith(".JPG")) {
        files.push_back(name);
      }
    }
    entry.close();
    entry = root.openNextFile();
  }
  root.close();

  // 최신 파일이 앞에 오도록 내림차순 정렬
  std::sort(files.begin(), files.end(), std::greater<String>());
  return files;
}

// ================= 11. 촬영 + SD 저장 + Telegram 전송 + Firebase 백업 통합 실행 =================
bool captureSaveAndSend(bool sendToTelegram) {
  unsigned long tStart = millis();

  // 설정 변경 직후 첫 프레임 반영 및 노출 안정화를 위해 1프레임 버림
  camera_fb_t *discard = esp_camera_fb_get();
  if (discard) esp_camera_fb_return(discard);
  delay(80);

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb || fb->len == 0) {
    if (fb) esp_camera_fb_return(fb);
    return false;
  }

  String filename = generatePhotoFilename();
  String fullSdPath = "/photos/" + filename;

  // 1) microSD 저장
  bool savedOk = false;
  if (sdReady) {
    File f = SD_MMC.open(fullSdPath, FILE_WRITE);
    if (f) {
      size_t written = f.write(fb->buf, fb->len);
      f.close();
      savedOk = (written == fb->len);
    }
    // 1-bit 모드 SD 접근 후 플래시 LED 상태 재보장
    digitalWrite(FLASH_PIN, flashState ? HIGH : LOW);
  }

  if (savedOk) {
    lastSavedFile = fullSdPath;
    totalShotCount++;
    Serial.printf("[SD 저장] %s (%u bytes)\n", fullSdPath.c_str(), (unsigned)fb->len);
  }

  // 2) Telegram 전송 (측정용 소요 시간 포함)
  if (sendToTelegram) {
    String caption = "파일명: " + filename + "\n";
    caption += "해상도: " + curResName + " / 품질: " + String(curQuality) + "\n";
    caption += "크기: " + String(fb->len) + " bytes\n";
    caption += "SD 저장: " + String(savedOk ? "성공" : "실패");

    unsigned long tSendStart = millis();
    bool tgOk = tgSendPhotoBuffer(fb->buf, fb->len, filename, caption);
    unsigned long tgElapsed = millis() - tSendStart;
    Serial.printf("[Telegram] 전송 %s (크기=%u bytes, 전송시간=%lu ms)\n",
                  tgOk ? "성공" : "실패", (unsigned)fb->len, tgElapsed);
  }

  bool lfsOk = false;
  if (savedOk && uploadState == UP_IDLE) {
    if (sdUploadFile) sdUploadFile.close();
    File lf = LittleFS.open(LOCAL_PHOTO_PATH, "w");
    if (lf) {
      lfsOk = (lf.write(fb->buf, fb->len) == fb->len);
      lf.close();
    }
  }

  esp_camera_fb_return(fb);

  // 3) Firebase Storage 백업 예약 (/students/<UID>/<filename>)
  if (savedOk && lfsOk) {
    String uid = firebaseApp.getUid();
    if (uid.length() == 0) uid = STUDENT_UID;

    localUploadPath = fullSdPath;
    cloudUploadPath = "/students/" + uid + "/" + filename;
    uploadRetry = 0;

    if (uploadState == UP_IDLE) {
      startFirebaseUpload();
    }
  }

  Serial.printf("[총 처리시간] %lu ms\n", millis() - tStart);
  return true;
}

// ================= 12. Telegram 명령어 파서 및 실행 (과제 2 전체 명령어) =================
String buildStatusText() {
  unsigned long up = millis() / 1000;
  String s = "[장치 상태 조회]\n";
  s += "- Wi-Fi RSSI: " + String(WiFi.RSSI()) + " dBm\n";
  s += "- 가동시간: " + String(up / 3600) + "시간 " + String((up % 3600) / 60) + "분 " + String(up % 60) + "초\n";
  s += "- Free Heap: " + String(ESP.getFreeHeap()) + " bytes\n";
  s += "- Free PSRAM: " + String(ESP.getFreePsram()) + " bytes\n";
  if (sdReady) {
    uint64_t totalMB = SD_MMC.totalBytes() / (1024 * 1024);
    uint64_t usedMB = SD_MMC.usedBytes() / (1024 * 1024);
    s += "- SD 사용량: " + String((unsigned long)usedMB) + " / " + String((unsigned long)totalMB) + " MB\n";
  } else {
    s += "- SD 상태: 미인식\n";
  }
  s += "- 현재 설정: " + curResName + ", Q=" + String(curQuality) + ", Bright=" + String(curBrightness) + ", Flash=" + String(flashState ? "ON" : "OFF") + "\n";
  s += "- Firebase 백업: 성공 " + String(fbSuccessCount) + " / 실패 " + String(fbFailCount) + "\n";
  s += "- 웹 갤러리: http://" + WiFi.localIP().toString();
  return s;
}

String buildHelpText() {
  return "[사용 가능한 명령어 목록]\n"
         "/photo : 즉시 촬영, SD 저장 및 Firebase 백업\n"
         "/flash <on|off> : 플래시 LED 제어\n"
         "/res <qvga|vga|svga|uxga> : 해상도 변경\n"
         "/quality <10~63> : JPEG 품질 변경(작을수록 고화질)\n"
         "/bright <-2~2> : 밝기 변경\n"
         "/status : 장치 상태 및 메모리/SD 조회\n"
         "/list : 최근 저장 파일 10개 목록\n"
         "/get <번호> : 목록 번호의 SD 사진 재전송\n"
         "/help : 명령어 안내";
}

void handleCommand(String rawCmd) {
  rawCmd.trim();
  int atPos = rawCmd.indexOf('@');
  int spPos = rawCmd.indexOf(' ');
  if (atPos > 0 && (spPos < 0 || atPos < spPos)) {
    rawCmd = rawCmd.substring(0, atPos) + (spPos > 0 ? rawCmd.substring(spPos) : "");
  }

  String cmd = rawCmd;
  String arg = "";
  spPos = rawCmd.indexOf(' ');
  if (spPos > 0) {
    cmd = rawCmd.substring(0, spPos);
    arg = rawCmd.substring(spPos + 1);
    arg.trim();
  }
  cmd.toLowerCase();
  arg.toLowerCase();

  Serial.printf("[명령 수신] cmd='%s', arg='%s'\n", cmd.c_str(), arg.c_str());

  if (cmd == "/help" || cmd == "/start") {
    tgSendText(buildHelpText());

  } else if (cmd == "/photo") {
    if (!captureSaveAndSend(true)) {
      tgSendText("[오류] 카메라 촬영에 실패했습니다.");
    }

  } else if (cmd == "/flash") {
    if (arg == "on") {
      flashState = true;
      digitalWrite(FLASH_PIN, HIGH);
      tgSendText("플래시 LED: ON");
    } else if (arg == "off") {
      flashState = false;
      digitalWrite(FLASH_PIN, LOW);
      tgSendText("플래시 LED: OFF");
    } else {
      tgSendText("[사용법 오류] /flash on 또는 /flash off 를 입력하세요.");
    }

  } else if (cmd == "/res") {
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { tgSendText("[오류] 카메라 센서를 찾을 수 없습니다."); return; }

    if (arg == "qvga") {
      s->set_framesize(s, FRAMESIZE_QVGA);
      curResName = "QVGA";
      tgSendText("해상도 변경 완료: QVGA (320x240)");
    } else if (arg == "vga") {
      s->set_framesize(s, FRAMESIZE_VGA);
      curResName = "VGA";
      tgSendText("해상도 변경 완료: VGA (640x480)");
    } else if (arg == "svga") {
      s->set_framesize(s, FRAMESIZE_SVGA);
      curResName = "SVGA";
      tgSendText("해상도 변경 완료: SVGA (800x600)");
    } else if (arg == "uxga") {
      if (!psramFound()) {
        tgSendText("[오류] PSRAM이 없어 UXGA를 지원하지 않습니다.");
        return;
      }
      s->set_framesize(s, FRAMESIZE_UXGA);
      curResName = "UXGA";
      tgSendText("해상도 변경 완료: UXGA (1600x1200)");
    } else {
      tgSendText("[사용법 오류] /res qvga | vga | svga | uxga 중 하나를 입력하세요.");
    }

  } else if (cmd == "/quality") {
    if (arg.length() == 0) {
      tgSendText("[사용법 오류] /quality 10~63 범위의 숫자를 입력하세요.");
      return;
    }
    int q = arg.toInt();
    if (q < 10 || q > 63) {
      tgSendText("[범위 오류] JPEG 품질은 10~63 사이여야 합니다. (작을수록 고화질)");
      return;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
      s->set_quality(s, q);
      curQuality = q;
      tgSendText("JPEG 품질 변경 완료: " + String(q));
    }

  } else if (cmd == "/bright") {
    if (arg.length() == 0) {
      tgSendText("[사용법 오류] /bright -2~2 범위의 정수를 입력하세요.");
      return;
    }
    int b = arg.toInt();
    if (b < -2 || b > 2 || (b == 0 && arg != "0")) {
      tgSendText("[범위 오류] 밝기는 -2 ~ 2 사이의 정수여야 합니다.");
      return;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
      s->set_brightness(s, b);
      curBrightness = b;
      tgSendText("밝기 변경 완료: " + String(b));
    }

  } else if (cmd == "/status") {
    tgSendText(buildStatusText());

  } else if (cmd == "/list") {
    std::vector<String> files = getSortedPhotoList();
    if (files.empty()) {
      tgSendText("microSD에 저장된 사진이 없습니다.");
      return;
    }
    int limit = min((int)files.size(), 10);
    String msg = "[최근 저장 사진 목록 (최대 10개)]\n";
    for (int i = 0; i < limit; i++) {
      msg += String(i + 1) + ". " + files[i] + "\n";
    }
    msg += "\n재전송: /get <번호>";
    tgSendText(msg);

  } else if (cmd == "/get") {
    int idx = arg.toInt();
    std::vector<String> files = getSortedPhotoList();
    if (idx < 1 || idx > (int)files.size() || idx > 10) {
      tgSendText("[오류] 올바른 파일 번호가 아닙니다. 먼저 /list 로 번호를 확인하세요.");
      return;
    }
    String targetName = files[idx - 1];
    String targetPath = "/photos/" + targetName;
    if (!tgSendPhotoFromSD(targetPath, "[SD 재전송 #" + String(idx) + "] " + targetName)) {
      tgSendText("[오류] 사진 전송에 실패했습니다: " + targetName);
    }

  } else {
    tgSendText("[알 수 없는 명령어] /help 를 입력해 사용 가능한 명령어를 확인하세요.");
  }
}

// ================= 13. Telegram 폴링 및 Chat ID 화이트리스트 검증 =================
String readNumber(const String &s, int pos) {
  String n;
  while (pos < (int)s.length() && (isdigit(s[pos]) || (n.length() == 0 && s[pos] == '-'))) {
    n += s[pos++];
  }
  return n;
}

String readText(const String &s) {
  const String key = "\"text\":\"";
  int p = s.indexOf(key);
  if (p < 0) return "";
  p += key.length();
  String t;
  while (p < (int)s.length()) {
    char c = s[p];
    if (c == '"' && (p == 0 || s[p - 1] != '\\')) break;
    t += c;
    p++;
  }
  return t;
}

void skipOldUpdates() {
  String req = "GET /bot" + String(BOT_TOKEN) + "/getUpdates?timeout=0&limit=1&offset=-1 HTTP/1.1\r\n";
  req += "Host: api.telegram.org\r\nConnection: close\r\n\r\n";
  String resp = tgHttp(req);
  int p = resp.indexOf("\"update_id\":");
  if (p >= 0) tgOffset = readNumber(resp, p + 12).toInt() + 1;
}

void pollTelegram() {
  String path = "/bot" + String(BOT_TOKEN) + "/getUpdates?timeout=0&limit=1&allowed_updates=%5B%22message%22%5D";
  if (tgOffset) path += "&offset=" + String(tgOffset);
  String req = "GET " + path + " HTTP/1.1\r\nHost: api.telegram.org\r\nConnection: close\r\n\r\n";
  String resp = tgHttp(req);

  int p = resp.indexOf("\"update_id\":");
  if (p < 0) return;
  tgOffset = readNumber(resp, p + 12).toInt() + 1;

  const String chatKey = "\"chat\":{\"id\":";
  int c = resp.indexOf(chatKey);
  if (c < 0) return;

  String senderId = readNumber(resp, c + chatKey.length());

  // Chat ID 화이트리스트 권한 검증 (과제 2 요구사항)
  if (senderId != String(CHAT_ID)) {
    Serial.printf("[보안 경고] 미등록 Chat ID 접근 차단: %s\n", senderId.c_str());
    tgSendTextTo(senderId, "권한 없음");
    return;
  }

  String text = readText(resp);
  if (text.length() > 0 && text[0] == '/') {
    handleCommand(text);
  }
}

// ================= 14. 내장 웹 서버 라우트 핸들러 =================
void handleWebRoot() {
  server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}

void handleWebStatus() {
  String j = "{";
  j += "\"res\":\"" + curResName + "\",";
  j += "\"quality\":" + String(curQuality) + ",";
  j += "\"shots\":" + String(totalShotCount) + ",";
  j += "\"fb_ok\":" + String(fbSuccessCount) + ",";
  j += "\"fb_fail\":" + String(fbFailCount) + ",";
  j += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"last_file\":\"" + lastSavedFile + "\"";
  j += "}";
  server.send(200, "application/json", j);
}

void handleWebLatestPhoto() {
  if (!sdReady || lastSavedFile.length() == 0 || !SD_MMC.exists(lastSavedFile)) {
    server.send(404, "text/plain", "No photo");
    return;
  }
  File f = SD_MMC.open(lastSavedFile, FILE_READ);
  if (!f) {
    server.send(500, "text/plain", "File open error");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.streamFile(f, "image/jpeg");
  f.close();
}

void handleWebCapture() {
  captureSaveAndSend(true);
  server.sendHeader("Location", "/");
  server.send(303);
}

// ================= 15. setup() & loop() =================
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== ESP32-CAM 원격 카메라 관리 + Firebase Storage 백업 시작 ===");

  pinMode(FLASH_PIN, OUTPUT);
  digitalWrite(FLASH_PIN, LOW);

  if (!LittleFS.begin(true)) {
    Serial.println("[오류] LittleFS 마운트 실패");
  }

  if (!initCamera()) {
    delay(3000);
    ESP.restart();
  }

  sdReady = initSDCard1Bit();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[대기] Wi-Fi 연결");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 25000UL) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[오류] Wi-Fi 연결 실패 - 재부팅");
    delay(2000);
    ESP.restart();
  }
  Serial.print("[정상] IP 주소: ");
  Serial.println(WiFi.localIP());

  initNTP();

  // Firebase Auth + Storage 초기화 (Realtime DB 미사용)
  authSsl.setInsecure();
  uploadSsl.setInsecure();
  initializeApp(authClient, firebaseApp, getAuth(userAuth), processData, "authTask");
  firebaseApp.getApp<Storage>(cloudStorage);

  unsigned long authWaitStart = millis();
  while (!firebaseApp.ready() && !firebaseHalted && millis() - authWaitStart < 40000UL) {
    firebaseApp.loop();
    delay(10);
  }

  // 웹 서버 시작
  server.on("/", handleWebRoot);
  server.on("/api/status", handleWebStatus);
  server.on("/latest.jpg", handleWebLatestPhoto);
  server.on("/capture", handleWebCapture);
  server.begin();

  skipOldUpdates();
  tgSendText("ESP32-CAM 원격 관리 시스템 가동 완료\n" + buildHelpText());
}

void loop() {
  server.handleClient();

  if (!firebaseHalted) {
    firebaseApp.loop();
  }

  // Firebase 업로드 재시도 및 타임아웃 감시
  if (uploadState == UP_RETRY_WAIT && millis() - retryWaitStartMs >= 3000UL) {
    startFirebaseUpload();
  }
  if (uploadState == UP_RUNNING && millis() - uploadStartedMs > UPLOAD_TIMEOUT_MS) {
    Serial.println("[오류] Firebase 업로드 타임아웃");
    uploadClient.stopAsync(true);
    if (uploadRetry < MAX_UPLOAD_RETRY) {
      uploadRetry++;
      startFirebaseUpload();
    } else {
      uploadState = UP_IDLE;
      fbFailCount++;
    }
  }

  // Telegram 명령 폴링
  if (WiFi.status() == WL_CONNECTED && uploadState == UP_IDLE &&
      (firebaseApp.ready() || firebaseHalted || millis() > 60000UL) &&
      millis() - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = millis();
    pollTelegram();
  }

  delay(10);
}