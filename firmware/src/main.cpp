// M5Stack StopWatch に Sony DSC-QX100 のライブビューを表示する。
//
//   コア 0: Wi-Fi 接続 → カメラ発見 → startLiveview → JPEG を受信
//           タップした位置へのピント合わせ
//   コア 1: 最新の JPEG だけをデコードして表示 (loop)、タッチと振動 (uiTask)
//
// タップ: その位置にピントと明るさを合わせる。枠をもう一度タップすると解除
// 黄ボタン: メニューの開閉
// 赤（電源）ボタン: 全画角表示と丸窓表示（左右が切れる）を切り替える。2 回押しは電源オフのまま
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>
#include <esp_jpeg_dec.h>
#include <Preferences.h>

#include <atomic>
#include <vector>

#include "camera_settings.h"
#include "qx_protocol.h"
#include "view.h"

#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#else
#warning "secrets/wifi_secrets.h がありません（firmware/include/wifi_secrets.example.h を参照）"
#define QX_WIFI_SSID ""
#define QX_WIFI_PASSWORD ""
#endif

namespace {

constexpr size_t kJpegCap = 256 * 1024;
constexpr uint32_t kStaleMs = 2000;

// ---- コア間の受け渡し ----
struct Frame {
  uint8_t* data;
  size_t len;
};
Frame frames[4];  // 受信中・待ち・表示中と、入れ替え用
QueueHandle_t freeQ, readyQ;  // Frame* を渡す。readyQ は長さ 1（最新だけ）
std::atomic<const char*> status{"起動中"};

void setStatus(const char* s) {
  if (status.exchange(s) != s) Serial.printf("[status] %s\n", s);
}

// ---- 通信（コア 0） ----
struct ClientSource : qx::Source {
  WiFiClient client;
  int read(uint8_t* buf, size_t len) override {
    const uint32_t start = millis();
    while (client.available() <= 0) {
      if (!client.connected() || millis() - start > 5000) return 0;
      delay(1);
    }
    return client.read(buf, len);
  }
};

bool rpc(const std::string& url, const char* method, JsonDocument& res,
         const char* params = "", bool quiet = false) {
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(10000);
  if (!http.begin(url.c_str())) return false;
  http.addHeader("Content-Type", "application/json");
  String body = String("{\"method\":\"") + method + "\",\"params\":[" + params + "],\"id\":1,\"version\":\"1.0\"}";
  const int code = http.POST(body);
  const String text = code > 0 ? http.getString() : String();
  http.end();
  if (!quiet) Serial.printf("[rpc] %s(%s) -> %d %s\n", method, params, code, text.c_str());
  if (code != 200 || deserializeJson(res, text)) return false;
  return res["error"].isNull();
}


// ---- カメラの操作（コア 0、映像の受信とは別のタスク） ----
enum class AfState : uint8_t { None, Pending, Focused, Failed };
struct AfResult {
  uint32_t seq;
  AfState state;
};
enum class Command : uint8_t { Focus, Release, LoadSetting, ApplySetting, AdjustEv, CycleWB };
struct CameraRequest {
  Command command;
  uint32_t seq;
  float u, v;  // Focus: 映像の中の位置（0〜1）
  int item;    // LoadSetting, ApplySetting
  bool shoot;  // Focus: AF 成功後にシャッターも切る（タッチ撮影）
};
QueueHandle_t cameraQ, afResultQ;
SemaphoreHandle_t cameraMutex;
std::string cameraUrl;  // ライブビュー受信中だけ値が入る。cameraMutex で守る
Choices settings[kSettingCount];              // cameraMutex で守る
std::atomic<bool> settingsChanged{false};     // 画面の描き直しが必要
std::atomic<uint32_t> focusSeq{0};            // 最後のタップの番号
std::atomic<float> spotLuma{0};               // 枠の中の明るさ（描画のたびに更新）
std::atomic<uint32_t> lumaCount{0};           // 上を更新した回数
std::atomic<int> buzzRequest{0};              // 振動の回数
std::atomic<uint32_t> shotFlashAt{0};         // 撮影された時刻（白枠フラッシュ用）

// ライブ画面に出す撮影情報（getEvent から更新）。cameraMutex で守る。
struct HudInfo {
  bool valid = false;
  int zoomPos = -1;  // 0〜100。-1 は不明
  int evComp = 0, evStep = 3, evMin = 0, evMax = 0;  // 露出補正（現在値・段・範囲）
  char mode[24] = "", fnum[12] = "", ss[16] = "", iso[12] = "", wb[40] = "";  // wb は長い名称対応
};
HudInfo hudShared;
inline HudInfo hudRead() {
  xSemaphoreTake(cameraMutex, portMAX_DELAY);
  HudInfo h = hudShared;
  xSemaphoreGive(cameraMutex);
  return h;
}
inline void hudWrite(const HudInfo& h) {
  xSemaphoreTake(cameraMutex, portMAX_DELAY);
  hudShared = h;
  xSemaphoreGive(cameraMutex);
}

// ---- 過去写真の再生 ----
std::atomic<bool> wantPlayback{false};   // 青ボタンで反転。ネットワーク側が見て切り替える
std::atomic<bool> playbackActive{false}; // 実際に再生中（写真を表示している）
std::atomic<int> navRequest{0};          // 左右フリックの送り（+1 次へ / -1 前へ）がたまる
std::atomic<int> pbIndex{0};             // 今見ている写真の番号（0 = 最新）
std::atomic<int> pbTotal{0};             // 写真の枚数
std::atomic<const char*> pbMessage{nullptr}; // 再生中に出す一言（無ければ nullptr）

struct Lock {
  Lock() { xSemaphoreTake(cameraMutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(cameraMutex); }
};

void setCameraUrl(const std::string& url) {
  Lock lock;
  cameraUrl = url;
  for (Choices& c : settings) c = Choices();
}

std::string getCameraUrl() {
  Lock lock;
  return cameraUrl;
}

void sendCamera(Command command, int item = 0, float u = 0, float v = 0, bool shoot = false) {
  const CameraRequest req{command, focusSeq, u, v, item, shoot};
  xQueueSend(cameraQ, &req, 0);
}

// タップした場所の測光。露出補正で枠の中を中くらいの明るさにし、解除したら元に戻す。
// QX100 はタッチ AF でピントを固定している間、設定の変更を拒否する（エラー 40401）。
// そのため、明るさを合わせてからピントを合わせ、変更の前には固定を解除する。
bool touchHeld = false;   // 以下 3 つは cameraTask だけが触る
bool spotActive = false;
int baseEv = 0;           // 測光する前の露出補正

void cancelTouch(const std::string& url) {
  if (!touchHeld) return;
  JsonDocument res;
  if (rpc(url, "cancelTouchAFPosition", res)) touchHeld = false;
}

bool setEv(const std::string& url, int ev) {
  JsonDocument res;
  if (!rpc(url, "setExposureCompensation", res, std::to_string(ev).c_str())) return false;
  Lock lock;
  settings[kEv].loaded = false;
  settingsChanged = true;
  return true;
}

void meterSpot(const std::string& url, uint32_t seq) {
  JsonDocument res;
  if (!rpc(url, "getAvailableExposureCompensation", res, "", true)) return;
  int ev = res["result"][0] | 0;
  const int hi = res["result"][1] | 0, lo = res["result"][2] | 0;
  const int stepsPerEv = (res["result"][3] | 1) == 2 ? 2 : 3;
  if (hi <= lo) {
    Serial.println("[ae] このモードでは明るさを変えられない");
    return;
  }
  if (!spotActive) baseEv = ev;
  for (int i = 0; i < 4; ++i) {
    // 変えた明るさが映像に出るまで待つ。その間に次のタップがあれば譲る
    if (i > 0) delay(500);
    const uint32_t from = lumaCount;
    for (int t = 0; t < 50 && lumaCount - from < 3 && focusSeq == seq; ++t) delay(20);
    if (focusSeq != seq) return;
    const float luma = spotLuma;
    const int next = std::min(hi, std::max(lo, ev + meterSteps(luma, stepsPerEv)));
    Serial.printf("[ae] 枠の明るさ %.0f  露出補正 %d -> %d\n", luma, ev, next);
    if (next == ev) return;
    if (!setEv(url, next)) return;
    spotActive = true;
    ev = next;
  }
}

void releaseSpot(const std::string& url) {
  if (spotActive && setEv(url, baseEv)) spotActive = false;
}

void loadSetting(const std::string& url, int item) {
  JsonDocument res;
  Choices c;
  if (rpc(url, kSettings[item].getter, res, "", true))
    c = parseChoices(item, res["result"].as<JsonArrayConst>());
  c.loaded = true;  // 失敗したときは候補なし = 今は変えられない
  Lock lock;
  settings[item] = std::move(c);
  settingsChanged = true;
}

void applySetting(const std::string& url, int item) {
  std::string param;
  {
    Lock lock;
    const Choices& c = settings[item];
    if (c.current < 0 || c.current >= int(c.params.size())) return;
    param = c.params[c.current];
  }
  JsonDocument res;
  if (!rpc(url, kSettings[item].setter, res, param.c_str())) {
    buzzRequest = 2;
    loadSetting(url, item);  // 表示を実際の値に戻す
    return;
  }
  if (item == kEv) spotActive = false;  // 自分で決めた明るさを優先する
  if (item == kMode) {                  // モードによって、ほかの設定の候補が変わる
    delay(500);
    {
      Lock lock;
      for (int i = 0; i < kSettingCount; ++i)
        if (i != kMode) settings[i].loaded = false;
    }
    settingsChanged = true;
  }
}

void cameraTask(void*) {
  uint32_t seq = 0;       // 今のピントのタップ番号
  bool watching = false;  // カメラ側でピントが解除されるのを見張る
  bool sawSet = false, releasePending = false;
  std::string lastStatus, lastPicture;
  auto post = [](uint32_t n, AfState state) {
    const AfResult result{n, state};
    xQueueSend(afResultQ, &result, portMAX_DELAY);
  };
  while (true) {
    CameraRequest req;
    const bool got = xQueueReceive(cameraQ, &req, pdMS_TO_TICKS(300)) == pdTRUE;
    const std::string url = getCameraUrl();
    if (url.empty()) {
      watching = false;
      releasePending = releasePending || spotActive;
      if (got && req.command == Command::Focus) post(req.seq, AfState::Failed);
      continue;
    }
    if (releasePending) {
      cancelTouch(url);
      releaseSpot(url);
      releasePending = false;
    }
    JsonDocument res;
    if (got) {
      switch (req.command) {
        case Command::Focus: {
          if (req.seq != focusSeq) break;  // もう次の場所をタップしている
          seq = req.seq;
          watching = sawSet = false;
          cancelTouch(url);  // タップはフォーカスのみ（測光はしない）
          char params[32];
          snprintf(params, sizeof(params), "%.1f,%.1f", req.u * 100, req.v * 100);
          const uint32_t t = millis();
          touchHeld = true;  // 失敗しても、固定が残っているとみなして後で解除する
          const bool ok = rpc(url, "setTouchAFPosition", res, params) &&
                          (res["result"][1]["AFResult"] | false);
          Serial.printf("[af] %s %u ms\n", ok ? "合った" : "合わなかった", unsigned(millis() - t));
          if (ok && req.shoot) {  // タッチ撮影: ピントが合ったらそのままシャッター
            JsonDocument sh;
            rpc(url, "actTakePicture", sh, "", true);  // 撮影
            shotFlashAt = millis();  // 白枠フラッシュを即出す
            buzzRequest = 1;
            cancelTouch(url);  // 枠を解除
            touchHeld = false;
            watching = false;
            post(seq, AfState::None);  // 枠を消す
          } else {
            post(seq, ok ? AfState::Focused : AfState::Failed);
            watching = ok;
          }
          break;
        }
        case Command::Release:
          watching = false;
          cancelTouch(url);
          releaseSpot(url);
          break;
        case Command::LoadSetting:
          loadSetting(url, req.item);
          break;
        case Command::ApplySetting:
          if (touchHeld) {
            cancelTouch(url);
            watching = false;
            post(seq, AfState::None);
          }
          applySetting(url, req.item);
          break;
        case Command::AdjustEv: {  // 上下フリックで露出補正を 1 刻み増減
          if (touchHeld) {  // 固定中は露出変更が拒否されるので外す
            cancelTouch(url);
            watching = false;
            post(seq, AfState::None);
          }
          JsonDocument r;
          if (!rpc(url, "getAvailableExposureCompensation", r, "", true)) break;
          const int ev = r["result"][0] | 0, hi = r["result"][1] | 0, lo = r["result"][2] | 0;
          const int st = (r["result"][3] | 1) == 2 ? 2 : 3;
          if (hi <= lo) {  // このモードでは変えられない
            buzzRequest = 2;
            break;
          }
          const int next = std::min(hi, std::max(lo, ev + req.item));
          if (next == ev || setEv(url, next)) {  // HUD へ即反映（getEvent を待たない）
            HudInfo hh = hudRead();
            hh.evComp = next;
            hh.evStep = st;
            hh.evMin = lo;
            hh.evMax = hi;
            hudWrite(hh);
          }
          break;
        }
        case Command::CycleWB: {  // 下フリック: ホワイトバランスを順送り
          if (touchHeld) {
            cancelTouch(url);
            watching = false;
            post(seq, AfState::None);
          }
          JsonDocument r;
          if (!rpc(url, "getAvailableWhiteBalance", r, "", true)) break;
          const std::string cur = r["result"][0]["whiteBalanceMode"] | "";
          std::vector<std::string> modes;  // 色温度は数値指定が要るので順送りから除く
          for (JsonVariantConst v : r["result"][1].as<JsonArrayConst>()) {
            const std::string m = v["whiteBalanceMode"] | "";
            if (!m.empty() && m != "Color Temperature") modes.push_back(m);
          }
          if (modes.empty()) {
            buzzRequest = 2;
            break;
          }
          int idx = 0;
          for (int i = 0; i < int(modes.size()); ++i)
            if (modes[i] == cur) idx = i;
          const std::string nx = modes[(idx + 1) % modes.size()];
          if (rpc(url, "setWhiteBalance", res, ("\"" + nx + "\",false,-1").c_str(), true)) {
            HudInfo hh = hudRead();
            strlcpy(hh.wb, nx.c_str(), sizeof(hh.wb));
            hudWrite(hh);
            buzzRequest = 1;
          }
          break;
        }
      }
      continue;
    }
    // 手が空いたら、カメラの状態を見る
    if (!rpc(url, "getEvent", res, "false", true)) continue;
    bool shot = false, cleared = false;
    HudInfo h = hudRead();  // 画面表示用の値を getEvent から拾って更新する。
    h.fnum[0] = h.ss[0] = h.iso[0] = h.wb[0] = 0;  // 毎回クリア（Auto 等で null の項目は空に）
    h.evComp = 0;                                  // 露出補正は常にスケール表示（既定 -9..+9, 1/3 段）
    h.evMin = -9;
    h.evMax = 9;
    h.evStep = 3;
    for (JsonVariantConst item : res["result"].as<JsonArrayConst>()) {
      const std::string type = item["type"] | "";
      if (type == "cameraStatus") {
        const std::string st = item["cameraStatus"] | "";
        if (st != lastStatus) Serial.printf("[event] 状態 %s\n", st.c_str());
        lastStatus = st;
      } else if (type == "touchAFPosition" && watching) {
        const bool set = item["currentSet"] | false;
        cleared = sawSet && !set;
        sawSet = sawSet || set;
      } else if (type == "zoomInformation") {
        h.zoomPos = item["zoomPosition"] | -1;
      } else if (type == "exposureCompensation") {
        h.evComp = item["currentExposureCompensation"] | 0;
        h.evStep = (item["stepIndexOfExposureCompensation"] | 1) == 2 ? 2 : 3;
        h.evMin = item["minExposureCompensation"] | 0;
        h.evMax = item["maxExposureCompensation"] | 0;
      } else if (type == "exposureMode") {
        strlcpy(h.mode, item["currentExposureMode"] | "", sizeof(h.mode));
      } else if (type == "fNumber") {
        strlcpy(h.fnum, item["currentFNumber"] | "", sizeof(h.fnum));
      } else if (type == "shutterSpeed") {
        strlcpy(h.ss, item["currentShutterSpeed"] | "", sizeof(h.ss));
      } else if (type == "isoSpeedRate") {
        strlcpy(h.iso, item["currentIsoSpeedRate"] | "", sizeof(h.iso));
      } else if (type == "whiteBalance") {
        strlcpy(h.wb, item["currentWhiteBalanceMode"] | "", sizeof(h.wb));
      } else if (item.is<JsonArrayConst>()) {
        for (JsonVariantConst e : item.as<JsonArrayConst>()) {
          const std::string pic = e["takePictureUrl"][0] | "";
          if (!pic.empty() && pic != lastPicture) {
            Serial.printf("[event] 撮った写真 %s\n", pic.c_str());
            lastPicture = pic;
            shot = true;
          }
        }
      }
    }
    h.valid = true;
    hudWrite(h);
    if (shot) shotFlashAt = millis();  // 撮影された: 白枠フラッシュを出す
    // カメラがピントを解除したら、明るさも戻す。
    // ピントが合わず明るさだけ合わせていたときは、撮り終わったら戻す
    if (cleared || (shot && !watching && (spotActive || touchHeld))) {
      watching = false;
      if (cleared) touchHeld = false;
      cancelTouch(url);
      releaseSpot(url);
      post(seq, AfState::None);
    }
  }
}

std::string discover() {
  static const char kSearch[] =
      "M-SEARCH * HTTP/1.1\r\n"
      "HOST: 239.255.255.250:1900\r\n"
      "MAN: \"ssdp:discover\"\r\n"
      "MX: 1\r\n"
      "ST: urn:schemas-sony-com:service:ScalarWebAPI:1\r\n\r\n";
  std::string location;
  WiFiUDP udp;
  udp.begin(50000);
  for (int i = 0; i < 3 && location.empty(); ++i) {
    udp.beginPacket(IPAddress(239, 255, 255, 250), 1900);
    udp.write(reinterpret_cast<const uint8_t*>(kSearch), sizeof(kSearch) - 1);
    udp.endPacket();
    const uint32_t start = millis();
    while (millis() - start < 1500 && location.empty()) {
      if (udp.parsePacket() > 0) {
        char buf[1024];
        int n = udp.read(buf, sizeof(buf));
        if (n > 0) location = qx::headerValue(std::string(buf, n), "LOCATION");
      }
      delay(10);
    }
  }
  udp.stop();

  if (!location.empty()) {
    Serial.printf("[ssdp] %s\n", location.c_str());
    HTTPClient http;
    http.setConnectTimeout(3000);
    if (http.begin(location.c_str()) && http.GET() == 200) {
      std::string url = qx::cameraEndpoint(http.getString().c_str());
      if (!url.empty()) return url;
    }
    http.end();
  }

  // SSDP で見つからないときは、知られているポートを順に試す
  const std::string host = WiFi.gatewayIP().toString().c_str();
  for (const char* tail : {":10000/sony/camera", ":8080/sony/camera"}) {
    JsonDocument res;
    std::string url = "http://" + host + tail;
    if (rpc(url, "getAvailableApiList", res)) return url;
  }
  return "";
}

bool hasApi(const std::string& url, const char* name) {
  JsonDocument res;
  if (!rpc(url, "getAvailableApiList", res)) return false;
  for (JsonVariantConst v : res["result"][0].as<JsonArrayConst>())
    if (v == name) return true;
  return false;
}

void streamLiveview(const std::string& liveviewUrl) {
  qx::Url url;
  if (!qx::parseUrl(liveviewUrl, url)) return;
  ClientSource src;
  if (!src.client.connect(url.host.c_str(), url.port, 3000)) return;
  src.client.setNoDelay(true);
  src.client.print(("GET " + url.path + " HTTP/1.1\r\nHost: " + url.host + ":" +
                    std::to_string(url.port) + "\r\nConnection: close\r\n\r\n").c_str());
  qx::HttpBody body(src);
  const int code = body.begin();
  Serial.printf("[liveview] HTTP %d\n", code);
  if (code != 200) return;
  setStatus("映像を待っています");

  Frame* f = nullptr;
  xQueueReceive(freeQ, &f, portMAX_DELAY);
  uint32_t t0 = millis(), last = t0, n = 0, maxGap = 0, stalls = 0;
  while (true) {
    if (wantPlayback) break;  // 青ボタン: 再生へ切り替えるため映像受信を抜ける
    const qx::Packet p = qx::readPacket(body, f->data, kJpegCap, f->len);
    if (p == qx::Packet::Jpeg) {
      const uint32_t now = millis();
      ++n;
      maxGap = std::max(maxGap, now - last);
      stalls += now - last > 500;
      last = now;
      if (now - t0 >= 5000) {
        Serial.printf("[net] 受信 %.1f fps  最大の空白 %u ms  途切れ %u 回  rssi %d\n",
                      n * 1000.0f / (now - t0), unsigned(maxGap), unsigned(stalls), int(WiFi.RSSI()));
        t0 = now;
        n = maxGap = stalls = 0;
      }
    }
    if (p == qx::Packet::Error) break;
    if (p == qx::Packet::Skipped) continue;
    // まだ表示されていない古いフレームがあれば捨てて、そのバッファを使い回す
    Frame* next = nullptr;
    const bool stale = xQueueReceive(readyQ, &next, 0) == pdTRUE;
    xQueueSend(readyQ, &f, 0);
    if (!stale) xQueueReceive(freeQ, &next, portMAX_DELAY);
    f = next;
  }
  xQueueSend(freeQ, &f, 0);
  Serial.println("[liveview] 切断");
}
// 過去写真の再生機能は、Git 管理外の secrets/ に拡張があるときだけ有効になる。
// 公開ビルドには含まれない（この拡張が無ければ再生は動かない）。
#if __has_include("qx_playback_flow.h")
#include "qx_playback_flow.h"
#endif

std::atomic<int> disconnectReason{0};

// カメラの電波が見えるかを調べ、見えないときは理由を画面に出す
bool cameraVisible() {
  WiFi.disconnect();
  const int n = WiFi.scanNetworks();
  bool found = false, otherQx = false;
  for (int i = 0; i < n; ++i) {
    const String ssid = WiFi.SSID(i);
    if (ssid == QX_WIFI_SSID) {
      found = true;
      Serial.printf("[wifi] カメラを発見 ch=%d rssi=%d auth=%d\n", int(WiFi.channel(i)),
                    int(WiFi.RSSI(i)), int(WiFi.encryptionType(i)));
    } else if (ssid.indexOf("DSC-QX") >= 0) {
      otherQx = true;
    }
  }
  WiFi.scanDelete();
  if (!found) {
    Serial.printf("[wifi] 設定した SSID が見えない（周囲の AP %d、別名の QX %s）\n", n,
                  otherQx ? "あり" : "なし");
    setStatus(otherQx ? "SSID が違います\n設定を確認して\nください"
                      : "QX100 の電波が\n見つかりません\n電源を確認して\nください");
  }
  return found;
}

bool connectWifi() {
  if (!cameraVisible()) {
    delay(1000);
    return false;
  }
  setStatus("カメラの Wi-Fi に\n接続中");
  disconnectReason = 0;
  WiFi.begin(QX_WIFI_SSID, QX_WIFI_PASSWORD);
  for (int i = 0; i < 150 && WiFi.status() != WL_CONNECTED; ++i) delay(100);
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[wifi] ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
  }
  const int reason = disconnectReason;
  Serial.printf("[wifi] 接続失敗 reason=%d\n", reason);
  const bool auth = reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                    reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_AUTH_FAIL;
  setStatus(auth ? "パスワードを\n確認してください" : "Wi-Fi に接続\nできません");
  delay(2000);
  return false;
}

void networkTask(void*) {
  WiFi.onEvent(
      [](WiFiEvent_t, WiFiEventInfo_t info) {
        disconnectReason = info.wifi_sta_disconnected.reason;
        Serial.printf("[wifi] 切断 reason=%d\n", int(info.wifi_sta_disconnected.reason));
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  // 802.11n だと、StopWatch からの受信確認が QX100 に 1〜2 秒届かなくなり、映像が止まる。
  // パケットをまとめて送る機能（A-MPDU）との相性と考えられるので、それを使わない 11g までにする。
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G);
  while (true) {
    if (WiFi.status() != WL_CONNECTED && !connectWifi()) continue;
    setStatus("カメラを探しています");
    const std::string camera = discover();
    if (camera.empty()) {
      delay(1000);
      continue;
    }
    Serial.printf("[camera] %s\n", camera.c_str());
    setStatus("ライブビューを\n開始しています");
    // 機種によっては、先に撮影モードへ入れないと startLiveview が使えない
    if (hasApi(camera, "startRecMode")) {
      JsonDocument res;
      rpc(camera, "startRecMode", res);
      for (int i = 0; i < 10 && !hasApi(camera, "startLiveview"); ++i) delay(500);
    }
    JsonDocument res;
    if (rpc(camera, "startLiveview", res)) {
      for (const char* m : {"getShootMode", "getExposureMode", "getFocusMode",
                            "getAvailableExposureCompensation"}) {
        JsonDocument info;  // 調整の手がかりとしてログに残す
        rpc(camera, m, info);
      }
      setCameraUrl(camera);
      streamLiveview(res["result"][0] | "");
      setCameraUrl("");
      if (wantPlayback) {
#ifdef HAVE_PLAYBACK_FLOW
        runPlayback(camera);  // 実体は secrets/qx_playback_flow.h（公開版には無い）
#endif
        wantPlayback = false;
      }
    } else {
      JsonDocument ignored;
      rpc(camera, "stopLiveview", ignored);
    }
    setStatus("つなぎ直しています");
    delay(1000);
  }
}

// ---- 表示（コア 1） ----
M5Canvas canvas(&M5.Display);  // 文字の画面用（PSRAM）
M5Canvas strip;                // 映像の帯に枠を重ねるため（内蔵 RAM の stripBuf を指す）
bool fillView = false;
bool needClear = true;  // 映像の外側に前の表示が残っている
bool touchShutter = false;  // タッチ撮影（タップでピント→そのままシャッター）。既定 OFF
bool btnSwap = false;       // 黄・青ボタンの割り当てを入れ替える
bool hudForce = true;       // 画面が消えた後など、HUD を必ず描き直す
Preferences prefs;          // 設定の保存（NVS）
void saveSettings() {
  prefs.putBool("ts", touchShutter);
  prefs.putBool("bs", btnSwap);
}
View view;
uint32_t pushUs;  // 転送待ちの合計

// 焼き付き対策
constexpr uint32_t kInk = 0xD8D8D8;                  // UI の文字・線（純白を避け少しグレー）
constexpr int kBright = 160, kDim = 24;              // 通常輝度 / 減光輝度
std::atomic<uint32_t> lastActivityMs{0};             // 最後に画面が変わった時刻（新フレーム・操作）
int burnShiftX = 0, burnShiftY = 0;                  // ステータス静止表示の 1px ずらし

// ピントの枠。loop() だけが触る
struct {
  AfState state = AfState::None;
  float u = 0, v = 0;
} focus;

// 色だけに頼らず、大きさと線の形でも結果がわかるようにする
// 帯の座標に描く。originX, originY は帯の左上の画面座標
void drawFocusFrame(int originX, int originY) {
  if (focus.state == AfState::None) return;
  int cx, cy;
  view.toScreen(focus.u, focus.v, cx, cy);
  cx -= originX;
  cy -= originY;
  if (cy + 46 < 0 || cy - 46 >= strip.height()) return;
  const bool ok = focus.state == AfState::Focused, ng = focus.state == AfState::Failed;
  const int r = ok ? 30 : 42;
  const uint32_t color = ok ? 0x40FF60u : ng ? 0xFF5040u : 0xFFFFFFu;
  auto side = [&](int x, int y, int w, int h) {
    strip.fillRect(x - 2, y - 2, w + 4, h + 4, TFT_BLACK);  // 明るい映像でも見える縁取り
    strip.fillRect(x, y, w, h, color);
  };
  if (ng) {
    for (int i = -r; i < r; i += 24) {
      side(cx + i, cy - r, 12, 4);
      side(cx + i, cy + r - 4, 12, 4);
      side(cx - r, cy + i, 4, 12);
      side(cx + r - 4, cy + i, 4, 12);
    }
  } else {
    strip.drawRect(cx - r - 2, cy - r - 2, 2 * r + 4, 2 * r + 4, TFT_BLACK);
    strip.drawRect(cx - r - 1, cy - r - 1, 2 * r + 2, 2 * r + 2, TFT_BLACK);
    for (int i = 0; i < 4; ++i)
      strip.drawRect(cx - r + i, cy - r + i, 2 * (r - i), 2 * (r - i), color);
    strip.drawRect(cx - r + 4, cy - r + 4, 2 * (r - 4), 2 * (r - 4), TFT_BLACK);
  }
}

// ---- メニュー。1 項目ずつ大きく出し、上下で項目、左右で値を変える ----
M5Canvas menuCanvas;  // 映像に重ねる絵（PSRAM）。kMenuKey の色の所は映像が見える
constexpr uint16_t kMenuKey = 0x0821;
bool menuOpen = false;
bool menuGrid = false;     // true: ハニカム一覧 / false: 詳細（値変更 or 設定）
bool gridDirty = false;    // ハニカムを描き直す
bool settingsOpen = false; // 詳細のうち、設定画面（ボタン割り当て）を開いている
int menuItem = 0;

int menuTop() { return M5.Display.height() * 32 / 100; }

// 上下帯に「矢印＋隣の項目名」を出す（上下で何に移るか分かる）。cy は中心 y、up は上向き
void drawNeighbor(M5Canvas& c, int cy, bool up, const char* name) {
  const int mid = c.width() / 2;
  c.setFont(&fonts::lgfxJapanGothicP_20);
  c.setTextSize(1);
  c.setTextDatum(middle_center);
  const int tw = c.textWidth(name);
  const int pw = tw + 60;
  c.fillRoundRect(mid - pw / 2, cy - 20, pw, 40, 20, TFT_BLACK);
  const int ax = mid - pw / 2 + 26;  // 矢印
  if (up) c.fillTriangle(ax, cy - 9, ax - 12, cy + 7, ax + 12, cy + 7, kInk);
  else c.fillTriangle(ax, cy + 9, ax - 12, cy - 7, ax + 12, cy - 7, kInk);
  c.setTextColor(TFT_LIGHTGREY);
  c.drawString(name, mid + 14, cy);
}

void drawMenu() {
  M5Canvas& c = menuCanvas;
  const int size = c.width(), mid = size / 2;
  const int top = menuTop(), bottom = size - top;
  Choices choice;
  {
    Lock lock;
    choice = settings[menuItem];
  }
  c.fillScreen(kMenuKey);
  c.fillRect(0, top, size, bottom - top, TFT_BLACK);  // 中央帯は不透明

  // 上下: 前／次の項目（映像の上に重なる）
  drawNeighbor(c, top / 2, true, kSettings[(menuItem - 1 + kSettingCount) % kSettingCount].title);
  drawNeighbor(c, size - top / 2, false, kSettings[(menuItem + 1) % kSettingCount].title);

  // 中央帯 上: 今の項目名
  c.setTextDatum(middle_center);
  c.setTextColor(kInk);
  c.setFont(&fonts::lgfxJapanGothicP_28);
  c.setTextSize(1);
  c.drawString(kSettings[menuItem].title, mid, top + 28);

  // 値
  const bool usable = choice.loaded && choice.current >= 0;
  const std::string value = !choice.loaded ? "…"
                            : !choice.labels.empty() && usable ? choice.labels[choice.current]
                                                               : "変更できません";
  c.setTextColor(usable ? TFT_YELLOW : TFT_LIGHTGREY);
  c.setFont(&fonts::lgfxJapanGothicP_40);
  c.setTextSize(1.4f);
  const int room = size - 200;
  if (c.textWidth(value.c_str()) > room) c.setTextSize(1.4f * room / c.textWidth(value.c_str()));
  c.drawString(value.c_str(), mid, mid - 8);
  c.setTextSize(1);

  if (usable) {  // 左右の三角（値変更の向き。端でも循環するので常に有効）
    const int y = mid - 8;
    c.fillTriangle(22, y, 58, y - 28, 58, y + 28, kInk);
    c.fillTriangle(size - 22, y, size - 58, y - 28, size - 58, y + 28, kInk);
  }

  // 位置の表示: 数値連続系（露出補正・F値・ISO）はスライダー、離散系はドット
  if (usable && choice.labels.size() >= 2) {
    const int n = choice.labels.size();
    const int ty = mid + 44;
    const bool slider = menuItem == kEv || menuItem == kFNumber || menuItem == kIso;
    if (!slider) {  // 離散系（撮影モード・WB 等）: 現在値は ●、前後の候補は名前で並べる。
      // 現在値を中央にして左右へ。入りきらない候補は画面外（WB のように多い時はスクロール）。
      c.setFont(&fonts::lgfxJapanGothicP_16);
      c.setTextSize(1);
      c.setTextDatum(middle_center);
      const int gap = 16, dotW = 12;
      std::vector<int> w(n), xs(n);
      for (int i = 0; i < n; ++i) w[i] = i == choice.current ? dotW : c.textWidth(choice.labels[i].c_str());
      xs[choice.current] = mid;
      for (int i = choice.current - 1; i >= 0; --i) xs[i] = xs[i + 1] - (w[i + 1] / 2 + gap + w[i] / 2);
      for (int i = choice.current + 1; i < n; ++i) xs[i] = xs[i - 1] + (w[i - 1] / 2 + gap + w[i] / 2);
      for (int i = 0; i < n; ++i) {
        if (xs[i] + w[i] / 2 < 16 || xs[i] - w[i] / 2 > size - 16) continue;  // 画面外は描かない
        if (i == choice.current) {
          c.fillCircle(xs[i], ty, 5, TFT_YELLOW);
        } else {
          c.setTextColor(TFT_DARKGREY);
          c.drawString(choice.labels[i].c_str(), xs[i], ty);
        }
      }
    } else {  // スライダー: 目盛り＋現在位置。露出補正は 1 段ごとに長い刻み
      const int lx = 100, rx = size - 100;
      c.drawFastHLine(lx, ty, rx - lx, 0x4208);
      for (int i = 0; i < n; ++i) {
        const int x = lx + (rx - lx) * i / (n - 1);
        const bool cur = i == choice.current;
        bool major = false;  // 露出補正: ラベルが整数段（±0 や +1.0）なら長い刻み
        if (menuItem == kEv) {
          const std::string& lb = choice.labels[i];
          major = lb == "±0" || (lb.size() >= 2 && lb.compare(lb.size() - 2, 2, ".0") == 0);
        }
        const int th = cur ? 16 : (major ? 12 : 8);
        const int wdt = cur ? 4 : 2;
        c.fillRect(x - wdt / 2, ty - th / 2, wdt, th, cur ? TFT_YELLOW : TFT_DARKGREY);
      }
      if (menuItem == kEv) {  // 両端に -3 / +3（".0" を省いた段数）
        auto shorten = [](std::string v) {
          const size_t p = v.find(".0");
          if (p != std::string::npos) v.erase(p);
          return v;
        };
        c.setFont(&fonts::lgfxJapanGothicP_16);
        c.setTextColor(kInk);
        c.setTextDatum(middle_right);
        c.drawString(shorten(choice.labels.front()).c_str(), lx - 6, ty);
        c.setTextDatum(middle_left);
        c.drawString(shorten(choice.labels.back()).c_str(), rx + 6, ty);
      }
    }
  }

  // 項目番号（この設定が 6 個中の何番目か）
  c.setFont(&fonts::lgfxJapanGothicP_20);
  c.setTextColor(TFT_DARKGREY);
  c.setTextDatum(middle_center);
  c.drawString((std::to_string(menuItem + 1) + " / " + std::to_string(kSettingCount)).c_str(), mid,
               bottom - 18);
}

// メニュー（詳細・ハニカム）を映像の帯に全面で重ねる。キー以外だけ上書きし、残りは映像
void blendGrid(uint16_t* dst, int y0, int rows) {
  const uint16_t key = __builtin_bswap16(kMenuKey);
  const int size = menuCanvas.width();
  const auto* menu = static_cast<const uint16_t*>(menuCanvas.getBuffer());
  for (int row = 0; row < rows; ++row) {
    const uint16_t* m = menu + (y0 + row) * size + view.left;
    uint16_t* d = dst + row * view.outW;
    for (int x = 0; x < view.outW; ++x)
      if (m[x] != key) d[x] = m[x];
  }
}

void openMenuItem(int item) {
  menuItem = (item + kSettingCount) % kSettingCount;
  sendCamera(Command::LoadSetting, menuItem);
  drawMenu();
}

// 今の項目の値を d（+1/-1）だけ動かす。端は反対端へ循環。左右タップ・左右フリックから呼ぶ
void stepValue(int d) {
  {
    Lock lock;
    Choices& c = settings[menuItem];
    const int n = c.labels.size();
    if (!c.loaded || c.current < 0 || n < 2) return;
    c.current = (c.current + d + n) % n;  // 循環
  }
  sendCamera(Command::ApplySetting, menuItem);
  drawMenu();
}

void tapMenu(int x, int y) {
  if (y < menuTop()) return openMenuItem(menuItem - 1);
  if (y >= M5.Display.height() - menuTop()) return openMenuItem(menuItem + 1);
  stepValue(x < M5.Display.width() / 2 ? -1 : 1);
}

// ---- ハニカム（Apple Watch 風の一覧）。6 個を丸画面にリング配置 ----
constexpr int kTileR = 66;

void tileCenter(int i, int& cx, int& cy) {
  const int w = M5.Display.width();
  const float ang = -M_PI / 2 + i * (2 * M_PI / kSettingCount);  // 上から時計回り
  const int R = 150;
  cx = w / 2 + int(R * cosf(ang));
  cy = w / 2 + int(R * sinf(ang));
}

// 設定ごとの簡単なアイコン。中心 (cx,cy)・白などの色で、与えられた描画先に描く
void drawIcon(lgfx::LGFXBase& d, int id, int cx, int cy, uint32_t col) {
  switch (id) {
    case kMode: {  // カメラ
      d.drawRoundRect(cx - 20, cy - 12, 40, 26, 5, col);
      d.fillRect(cx - 8, cy - 17, 16, 6, col);
      d.fillCircle(cx, cy + 1, 7, col);
      d.fillCircle(cx, cy + 1, 4, TFT_BLACK);
      break;
    }
    case kFNumber: {  // 絞り（円＋羽根）
      d.drawCircle(cx, cy, 17, col);
      for (int k = 0; k < 6; ++k) {
        const float a = k * (2 * M_PI / 6);
        d.drawLine(cx + int(4 * cosf(a)), cy + int(4 * sinf(a)), cx + int(17 * cosf(a + 0.9f)),
                   cy + int(17 * sinf(a + 0.9f)), col);
      }
      break;
    }
    case kIso:  // 文字 ISO
      d.setFont(&fonts::Font0);
      d.setTextSize(2);
      d.setTextDatum(middle_center);
      d.setTextColor(col);
      d.drawString("ISO", cx, cy);
      break;
    case kEv: {  // 露出補正: □を／で分け、左上は空白に +、右下は塗りつぶして − を抜く
      const int s = 11;
      d.fillTriangle(cx + s, cy - s, cx + s, cy + s, cx - s, cy + s, col);  // 右下を塗る
      d.drawRect(cx - s, cy - s, 2 * s, 2 * s, col);                        // 枠
      d.drawFastHLine(cx - 9, cy - 5, 7, col);  // + 横棒（左上・空白側）
      d.drawFastVLine(cx - 6, cy - 8, 7, col);  // + 縦棒
      d.drawFastHLine(cx + 1, cy + 4, 7, 0x18E3);  // − を背景色で抜く（塗り側）
      d.drawFastHLine(cx + 1, cy + 5, 7, 0x18E3);  // 2px 太め
      break;
    }
    case kWhiteBalance:  // 文字 WB
      d.setFont(&fonts::Font0);
      d.setTextSize(2);
      d.setTextDatum(middle_center);
      d.setTextColor(col);
      d.drawString("WB", cx, cy);
      break;
    case kTimer: {  // 時計
      d.drawCircle(cx, cy, 15, col);
      d.fillRect(cx - 4, cy - 20, 8, 4, col);  // 上のボタン
      d.drawLine(cx, cy, cx, cy - 9, col);
      d.drawLine(cx, cy, cx + 7, cy + 3, col);
      break;
    }
  }
  d.setTextSize(1);
}

// ハニカムを menuCanvas に描く。背景は透過キー（kMenuKey）なので、重ねると
// タイル以外は背景のライブ映像が見える。
// 中央タイル（ボタン入替）の半径
constexpr int kCenterR = 56;

// 設定アイコン: 道具箱（取っ手＋本体＋ふたの分割線と持ち手のくぼみ）
void drawSettingsIcon(lgfx::LGFXBase& d, int cx, int cy, uint32_t col) {
  const int bw = 28, bh = 18, bx = cx - bw / 2, by = cy - 4;
  d.drawFastHLine(cx - 6, by - 8, 12, col);  // 取っ手（逆 U 字）
  d.drawFastVLine(cx - 6, by - 8, 8, col);
  d.drawFastVLine(cx + 5, by - 8, 8, col);
  d.fillRoundRect(bx, by, bw, bh, 3, col);              // 本体
  d.drawFastHLine(bx + 1, by + 6, bw - 2, 0x18E3);      // ふたの分割線（背景色で抜く）
  d.fillRect(cx - 4, by + 1, 8, 5, 0x18E3);             // 上段中央の持ち手のくぼみ
}

void drawGrid() {
  M5Canvas& c = menuCanvas;
  c.fillScreen(kMenuKey);
  for (int i = 0; i < kSettingCount; ++i) {
    int cx, cy;
    tileCenter(i, cx, cy);
    c.fillCircle(cx, cy, kTileR, 0x18E3);
    c.drawCircle(cx, cy, kTileR, 0x4208);
    drawIcon(c, i, cx, cy - 20, kInk);
    Choices ch;
    {
      Lock lock;
      ch = settings[i];
    }
    const std::string val = !ch.loaded ? "…"
                            : (ch.current >= 0 && ch.current < int(ch.labels.size()))
                                ? ch.labels[ch.current]
                                : "-";  // 変更できない項目（例: Pモードの F値）
    c.setTextDatum(middle_center);
    c.setFont(&fonts::lgfxJapanGothicP_20);
    c.setTextColor(TFT_YELLOW);
    c.setTextSize(1);
    const int room = kTileR * 2 - 24;
    if (c.textWidth(val.c_str()) > room)
      c.setTextSize(float(room) / c.textWidth(val.c_str()));
    c.drawString(val.c_str(), cx, cy + 28);
    c.setTextSize(1);
  }
  // 中央: 設定（環境設定）タイル
  const int mc = c.width() / 2;
  c.fillCircle(mc, mc, kCenterR, 0x18E3);
  c.drawCircle(mc, mc, kCenterR, 0x4208);
  drawSettingsIcon(c, mc, mc - 14, kInk);
  c.setTextDatum(middle_center);
  c.setTextSize(1);
  c.setFont(&fonts::lgfxJapanGothicP_20);
  c.setTextColor(kInk);
  c.drawString("設定", mc, mc + 24);
}

// タップが当たったタイルを開く。当たれば true
// 設定画面（ボタン割り当て）。menuCanvas に透過キーで描く
void drawSettings() {
  M5Canvas& c = menuCanvas;
  const int size = c.width(), mid = size / 2, top = menuTop(), bottom = size - top;
  const uint16_t kYel = TFT_YELLOW, kBlu = 0x3C1F;  // 実際のボタンの色
  c.fillScreen(kMenuKey);
  c.fillRect(0, top, size, bottom - top, TFT_BLACK);
  drawNeighbor(c, top / 2, true, "戻る");  // 上=戻る
  c.setTextSize(1);
  c.setTextDatum(top_center);
  c.setFont(&fonts::lgfxJapanGothicP_24);
  c.setTextColor(kInk);
  c.drawString("ボタン割り当て", mid, top + 14);
  // 物理ボタンは固定（左=黄・右=青）。タップで、下の白文字（役割）が入れ替わる
  const int r = 30, cl = mid - 70, cr = mid + 70, cyc = mid - 8;
  c.fillCircle(cl, cyc, r, kYel);  // 左: 黄（黒文字）
  c.fillCircle(cr, cyc, r, kBlu);  // 右: 青（白文字）
  c.setTextDatum(middle_center);
  c.setFont(&fonts::lgfxJapanGothicP_28);
  c.setTextColor(TFT_BLACK);
  c.drawString("黄", cl, cyc);
  c.setTextColor(TFT_WHITE);
  c.drawString("青", cr, cyc);
  // 役割（白文字）: 標準=黄:再生 / 青:メニュー。btnSwap で左右が入れ替わる
  c.setFont(&fonts::lgfxJapanGothicP_24);
  c.setTextColor(TFT_WHITE);
  c.drawString(btnSwap ? "メニュー" : "再生", cl, cyc + r + 22);
  c.drawString(btnSwap ? "再生" : "メニュー", cr, cyc + r + 22);
  c.setFont(&fonts::lgfxJapanGothicP_20);
  c.setTextColor(TFT_LIGHTGREY);
  c.setTextDatum(bottom_center);
  c.drawString("タップで入替", mid, bottom - 14);
}

bool tapGrid(int x, int y) {
  const int mc = M5.Display.width() / 2;  // 中央: ボタン割り当ての設定画面へ
  if ((x - mc) * (x - mc) + (y - mc) * (y - mc) <= kCenterR * kCenterR) {
    menuGrid = false;
    settingsOpen = true;
    needClear = true;
    drawSettings();
    return true;
  }
  for (int i = 0; i < kSettingCount; ++i) {
    int cx, cy;
    tileCenter(i, cx, cy);
    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= kTileR * kTileR) {
      menuGrid = false;  // 詳細（値変更）へ
      needClear = true;
      openMenuItem(i);
      return true;
    }
  }
  return false;
}

void openGrid() {  // 一覧を開くときに全項目の現在値を取りにいく
  for (int i = 0; i < kSettingCount; ++i) sendCamera(Command::LoadSetting, i);
}

// JPEG を 8〜16 行ずつデコードし、拡大して 16 行ずつ画面へ送る。
// 途中のデータをすべて内蔵 RAM に置き、遅い PSRAM の往復を避ける。
constexpr int kStripRows = 16, kMaxScreen = 480;
uint16_t* stripBuf[2];   // DMA で送る間、もう一方に描く
uint8_t* blockBuf = nullptr;
int blockCap = 0;

bool render(const Frame& f) {
  jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
  cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
  cfg.block_enable = true;
  jpeg_dec_handle_t dec = nullptr;
  if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) return false;

  jpeg_dec_io_t io = {};
  io.inbuf = f.data;
  io.inbuf_len = f.len;
  jpeg_dec_header_info_t info;
  int blockLen = 0, blocks = 0;
  bool ok = jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK &&
            jpeg_dec_get_outbuf_len(dec, &blockLen) == JPEG_ERR_OK &&
            jpeg_dec_get_process_count(dec, &blocks) == JPEG_ERR_OK && blockLen > 0;
  if (ok && blockLen > blockCap) {
    if (blockBuf) jpeg_free_align(blockBuf);
    blockBuf = static_cast<uint8_t*>(jpeg_calloc_align(blockLen, 16));
    blockCap = blockBuf ? blockLen : 0;
    ok = blockBuf != nullptr;
  }
  if (!ok) {
    jpeg_dec_close(dec);
    return false;
  }
  io.outbuf = blockBuf;

  const int srcW = info.width, srcH = info.height;
  const bool pb = playbackActive.load();
  view = View::make(M5.Display.width(), srcW, srcH, pb ? false : (fillView || menuOpen));
  static uint16_t xmap[kMaxScreen];
  for (int x = 0; x < view.outW; ++x) xmap[x] = view.srcX(x);

  const int fx = focus.u * srcW, fy = focus.v * srcH;
  uint32_t lumaSum = 0, lumaN = 0;

  M5.Display.startWrite();
  if (needClear) {
    M5.Display.fillScreen(TFT_BLACK);
    needClear = false;
  }
  int outY = 0, blockTop = 0, buf = 0;
  for (int i = 0; i < blocks && ok; ++i) {
    ok = jpeg_dec_process(dec, &io) == JPEG_ERR_OK;
    if (!ok) break;
    const auto* px = reinterpret_cast<const uint16_t*>(blockBuf);
    const int rows = io.out_size / (srcW * 2);
    if (!pb)  // 再生中は測光しない
      for (int y = std::max(blockTop, fy - 24); y < std::min(blockTop + rows, fy + 24); y += 2)
        for (int x = std::max(0, fx - 24); x < std::min(srcW, fx + 24); x += 2) {
          const uint16_t p = __builtin_bswap16(px[(y - blockTop) * srcW + x]);
          lumaSum += ((p >> 11) * 8 * 77 + ((p >> 5) & 63) * 4 * 150 + (p & 31) * 8 * 29) >> 8;
          ++lumaN;
        }
    while (outY < view.outH) {
      const int sy = view.srcY(outY) - blockTop;
      if (sy >= rows) break;
      const int screenY = view.top + outY;
      // 詳細メニューの中央帯だけは映像を描かない（不透明カードが乗るため）。
      // ハニカム一覧は映像を全面に描き、その上にタイルを重ねる
      const bool detailBand = menuOpen && !menuGrid && screenY >= menuTop() &&
                              screenY < M5.Display.height() - menuTop();
      if (!detailBand) {
        const uint16_t* src = px + sy * srcW;
        uint16_t* dst = stripBuf[buf] + (outY % kStripRows) * view.outW;
        for (int x = 0; x < view.outW; ++x) dst[x] = src[xmap[x]];
      }
      ++outY;
      const int n = (outY - 1) % kStripRows + 1;
      if (n == kStripRows || outY == view.outH) {
        strip.setBuffer(stripBuf[buf], view.outW, n, 16);
        drawFocusFrame(view.left, view.top + outY - n);
        if (menuOpen) blendGrid(stripBuf[buf], view.top + outY - n, n);
        const uint32_t t = micros();
        M5.Display.pushImageDMA(view.left, view.top + outY - n, view.outW, n,
                                reinterpret_cast<const lgfx::swap565_t*>(stripBuf[buf]));
        pushUs += micros() - t;
        buf ^= 1;
      }
    }
    blockTop += rows;
  }
  M5.Display.endWrite();
  jpeg_dec_close(dec);

  if (lumaN) {
    spotLuma = float(lumaSum) / lumaN;
    ++lumaCount;
  }
  return ok;
}

void showMessage(const char* text) {
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextColor(kInk);
  canvas.setTextDatum(middle_center);
  canvas.setFont(&fonts::lgfxJapanGothicP_32);
  int lines = 1;
  for (const char* p = text; *p; ++p) lines += *p == '\n';
  int y = canvas.height() / 2 - (lines - 1) * 22 + burnShiftY;  // 焼き付き対策の 1px ずらし
  String rest = text;
  while (rest.length()) {
    int nl = rest.indexOf('\n');
    canvas.drawString(nl < 0 ? rest : rest.substring(0, nl), canvas.width() / 2 + burnShiftX, y);
    rest = nl < 0 ? String() : rest.substring(nl + 1);
    y += 44;
  }
  canvas.pushSprite(0, 0);
  needClear = true;
}

// ---- 再生の拡大・回転の状態（表示コア＝loop / uiTask が触る） ----
std::atomic<int> pbRotate{0};       // 画面の向き（時計回り 0 / 90 / 180 / 270 度）
std::atomic<bool> pbRedraw{false};  // 向きや拡大が変わったので今の写真を描き直す
float pbZoom = 1.0f;                 // 拡大率（1 = 全体表示）
float pbCx = 0.5f, pbCy = 0.5f;     // 表示の中心（回転後の画像内の割合 0〜1）
// 直近の renderPhoto が使った値（タップ位置→画像座標の変換に使う）
float pbLastScale = 1;
int pbLastEW = 1, pbLastEH = 1;
float pbLastCxPx = 0, pbLastCyPx = 0;

// 加速度から画面の向きを決める。正立で ax≈-1。90°時計で ay≈-1、さかさまで ax≈+1、
// 反時計で ay≈+1（実機で確認）。水平や境目では今の向きを保つ（ばたつき防止）。
void updateOrientation() {
  float ax = 0, ay = 0, az = 0;
  if (!M5.Imu.getAccel(&ax, &ay, &az)) return;
  const float ax_ = fabsf(ax), ay_ = fabsf(ay);
  if (ax_ < 0.4f && ay_ < 0.4f) return;              // ほぼ水平: 判定しない
  if (fabsf(ax_ - ay_) < 0.2f) return;               // 斜め 45°付近: 今の向きを保つ
  int r;
  if (ax_ >= ay_) r = ax < 0 ? 0 : 180;
  else r = ay < 0 ? 270 : 90;  // 実機で ±90°の回り方が逆だったため入れ替え
  if (r != pbRotate.load()) {
    pbRotate = r;
    pbRedraw = true;
  }
}

// ---- タッチと振動（コア 1、描画より優先） ----
struct TouchEvent {
  Gesture gesture;
  int x, y;    // 押し始めの位置
  int dx, dy;  // 離すまでの移動量（ドラッグで使う）
};
QueueHandle_t touchQ;
std::atomic<bool> redPressed{false}, yellowPressed{false}, bluePressed{false};

// 青ボタン KEYB は G1 につながっている。押すと LOW。M5Unified のボタンとは別に直接読む
constexpr int kBlueGpio = 1;

// 赤ボタンは ESP32 ではなく電源管理チップ M5PM1 につながっている。
// 標準では 1 回押すと本体がリセットされるので、それだけを無効にして普通のボタンとして読む。
// レジスタは M5Stack 公開の M5PM1 ライブラリによる。
constexpr uint8_t kPm1Addr = 0x6E, kPm1BtnStatus = 0x48, kPm1BtnCfg1 = 0x49;
constexpr uint32_t kPm1Freq = 100000;

void beginRedButton() {
  const bool ok = M5.In_I2C.bitOn(kPm1Addr, kPm1BtnCfg1, 0x01, kPm1Freq);
  M5.In_I2C.readRegister8(kPm1Addr, kPm1BtnStatus, kPm1Freq);  // 起動時に押した分を捨てる
  Serial.printf("[button] 赤ボタンの設定 %s\n", ok ? "OK" : "失敗");
}

bool redWasPressed() {
  uint8_t v = 0;  // bit7: 前回読んでから押された（読むと消える）
  return M5.In_I2C.readRegister(kPm1Addr, kPm1BtnStatus, &v, 1, kPm1Freq) && (v & 0x80);
}

void uiTask(void*) {
  int startX = 0, startY = 0, pulses = 0;
  bool motorOn = false;
  uint32_t nextChange = 0, nextRed = 0, blueDebounce = 0, nextDiag = 0, lastTapMs = 0;
  int blueLevel = HIGH, lastTapX = 0, lastTapY = 0;
  beginRedButton();
  pinMode(kBlueGpio, INPUT_PULLUP);
  while (true) {
    M5.update();
    if (int32_t(millis() - nextDiag) >= 0) {  // 姿勢（BMI270）から画面の向きを決める
      nextDiag = millis() + 200;
      updateOrientation();
    }
    if (int32_t(millis() - nextRed) >= 0) {
      if (redWasPressed()) {
        redPressed = true;
        lastActivityMs = millis();
      }
      nextRed = millis() + 50;
    }
    const int bl = digitalRead(kBlueGpio);  // 青ボタン: HIGH→LOW の変化で 1 回押し
    if (bl != blueLevel && int32_t(millis() - blueDebounce) >= 0) {
      blueDebounce = millis() + 40;
      blueLevel = bl;
      if (bl == LOW) {
        bluePressed = true;
        lastActivityMs = millis();
      }
    }
    if (M5.BtnA.wasPressed()) {
      yellowPressed = true;
      lastActivityMs = millis();
    }
    const auto t = M5.Touch.getDetail();
    if (t.wasPressed() || t.wasReleased()) lastActivityMs = millis();  // 操作で焼き付きタイマーを戻す
    if (t.wasPressed()) {
      startX = t.x;
      startY = t.y;
    } else if (t.wasReleased()) {
      const int dx = t.x - startX, dy = t.y - startY;
      Gesture g = classifyGesture(dx, dy);
      if (g == Gesture::Tap) {
        // 直前のタップと近い時間・位置なら 2 回たたき（ダブルタップ）
        const bool dbl = int32_t(millis() - lastTapMs) < 320 && abs(startX - lastTapX) < 50 &&
                         abs(startY - lastTapY) < 50;
        if (dbl) {
          g = Gesture::DoubleTap;
          lastTapMs = 0;
        } else {
          lastTapMs = millis();
          lastTapX = startX;
          lastTapY = startY;
        }
      }
      if (g != Gesture::None) {
        const TouchEvent e{g, startX, startY, dx, dy};
        xQueueSend(touchQ, &e, 0);
      }
    }
    if (const int n = buzzRequest.exchange(0)) pulses = n;
    if ((pulses > 0 || motorOn) && int32_t(millis() - nextChange) >= 0) {
      motorOn = !motorOn;
      if (motorOn) --pulses;
      M5.Power.setVibration(motorOn ? 180 : 0);
      nextChange = millis() + (motorOn ? 80 : 120);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

[[noreturn]] void halt(const char* message) {
  Serial.println(message);
  M5.Display.setTextSize(2);
  M5.Display.drawCenterString(message, M5.Display.width() / 2, M5.Display.height() / 2);
  while (true) delay(1000);
}

}  // namespace

// リセット理由を読みやすく（USB 切断・再起動の原因究明用）
const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "電源投入";
    case ESP_RST_SW: return "ソフトリセット";
    case ESP_RST_PANIC: return "パニック（クラッシュ）";
    case ESP_RST_INT_WDT: return "割り込みウォッチドッグ";
    case ESP_RST_TASK_WDT: return "タスクウォッチドッグ";
    case ESP_RST_WDT: return "その他ウォッチドッグ";
    case ESP_RST_BROWNOUT: return "電圧低下（ブラウンアウト）";
    case ESP_RST_DEEPSLEEP: return "ディープスリープ復帰";
    case ESP_RST_EXT: return "外部リセット";
    default: return "不明";
  }
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  const esp_reset_reason_t rr = esp_reset_reason();
  Serial.printf("[boot] リセットの理由 %d (%s)\n", int(rr), resetReasonName(rr));
  M5.Display.setBrightness(kBright);
  lastActivityMs = millis();

  prefs.begin("qxsw", false);  // 保存した設定を読み込む
  touchShutter = prefs.getBool("ts", false);
  btnSwap = prefs.getBool("bs", false);

  canvas.setPsram(true);
  canvas.setColorDepth(16);
  for (auto& b : stripBuf)
    b = static_cast<uint16_t*>(heap_caps_aligned_alloc(16, kMaxScreen * kStripRows * 2, MALLOC_CAP_DMA));
  menuCanvas.setPsram(true);
  menuCanvas.setColorDepth(16);
  if (M5.Display.width() > kMaxScreen || !stripBuf[0] || !stripBuf[1] ||
      !canvas.createSprite(M5.Display.width(), M5.Display.width()) ||
      !menuCanvas.createSprite(M5.Display.width(), M5.Display.width()))
    halt("Memory error");

  freeQ = xQueueCreate(4, sizeof(Frame*));
  readyQ = xQueueCreate(1, sizeof(Frame*));
  for (Frame& f : frames) {
    f.data = static_cast<uint8_t*>(ps_malloc(kJpegCap));
    if (!f.data) halt("Memory error");
    Frame* p = &f;
    xQueueSend(freeQ, &p, 0);
  }

  cameraQ = xQueueCreate(16, sizeof(CameraRequest));
  afResultQ = xQueueCreate(4, sizeof(AfResult));
  touchQ = xQueueCreate(4, sizeof(TouchEvent));
  cameraMutex = xSemaphoreCreateMutex();

  if (strlen(QX_WIFI_SSID) == 0) {
    showMessage("Wi-Fi の設定が\nありません");
    while (true) delay(1000);
  }
  xTaskCreatePinnedToCore(networkTask, "net", 12 * 1024, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(cameraTask, "camera", 10 * 1024, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(uiTask, "ui", 4 * 1024, nullptr, 3, nullptr, 1);
}

// ボタン、タッチ、カメラの応答を反映する。描き直しが必要なら true
bool handleInput(bool live) {
  bool dirty = false;
  // ボタン割り当て（btnSwap で黄・青を入れ替える）。標準=青:メニュー/黄:再生
  const bool yb = yellowPressed.exchange(false), bb = bluePressed.exchange(false);
  const bool playBtn = btnSwap ? bb : yb;  // 再生の出入り
  const bool menuBtn = btnSwap ? yb : bb;  // メニュー
  if (playBtn) {
    Serial.println("[button] 再生");
    wantPlayback = !wantPlayback;
  }
  if (playbackActive) {
    const int size = M5.Display.width();
    TouchEvent e;
    while (xQueueReceive(touchQ, &e, 0) == pdTRUE) {
      if (e.gesture == Gesture::DoubleTap) {
        if (pbZoom > 1.0f) {  // 拡大中 → 全体に戻す
          pbZoom = 1.0f;
          pbCx = pbCy = 0.5f;
        } else {  // タップした位置を中心に 2 倍へ
          pbCx = (pbLastCxPx + (e.x - size / 2) / pbLastScale) / pbLastEW;
          pbCy = (pbLastCyPx + (e.y - size / 2) / pbLastScale) / pbLastEH;
          pbZoom = 2.0f;
        }
        pbRedraw = true;
      } else if (e.gesture == Gesture::Drag) {
        if (pbZoom > 1.0f) {  // 拡大中 → ドラッグで位置を動かす（パン）
          pbCx -= (e.dx / pbLastScale) / pbLastEW;
          pbCy -= (e.dy / pbLastScale) / pbLastEH;
          pbRedraw = true;
        } else if (abs(e.dx) >= 50 && abs(e.dx) >= abs(e.dy)) {
          navRequest += e.dx < 0 ? -1 : 1;  // スワイプは直感に合わせる（左へ払う=新しい方）
        }
      } else if (e.gesture == Gesture::Tap && pbZoom <= 1.0f) {
        const int mid = size / 2;  // 左右端の矢印タップで送る（循環。フリックと同じ向き）
        if (abs(e.y - mid) < size / 3) {
          if (e.x < size * 0.30f) navRequest += 1;       // 左矢印: 古い方へ（番号↓）
          else if (e.x > size * 0.70f) navRequest -= 1;  // 右矢印: 新しい方へ（番号↑）
        }
      }
    }
    return false;
  }
  if (redPressed.exchange(false) && live) {
    Serial.println("[button] 赤");
    fillView = !fillView;
    needClear = true;
    dirty = true;
  }
  if (menuBtn && (live || menuOpen)) {
    Serial.println("[button] メニュー");
    if (!menuOpen) {  // 閉 → ハニカム一覧を開く
      if (focus.state != AfState::None) {  // タップのピント/測光の固定を外してから読む
        focus.state = AfState::None;       // （固定中は getAvailable* が失敗して全部 - になる）
        ++focusSeq;
        sendCamera(Command::Release);
      }
      menuOpen = menuGrid = gridDirty = true;
      settingsOpen = false;
      openGrid();
    } else if (settingsOpen) {  // 設定 → 一覧へ戻る
      settingsOpen = false;
      menuGrid = gridDirty = true;
    } else if (!menuGrid) {  // 詳細 → 一覧へ戻る（撮影モード変更後など、全項目を取り直す）
      menuGrid = gridDirty = true;
      openGrid();
    } else {  // 一覧 → 閉じる
      menuOpen = false;
    }
    needClear = true;
    dirty = true;
  }
  TouchEvent e;
  while (xQueueReceive(touchQ, &e, 0) == pdTRUE) {
    if (!live) continue;
    if (menuOpen) {
      if (settingsOpen) {  // 設定画面: 上=戻る / それ以外のタップ=入替
        if (e.gesture == Gesture::Tap) {
          dirty = true;
          if (e.y < menuTop()) {  // 上=戻る
            settingsOpen = false;
            menuGrid = gridDirty = true;
            needClear = true;
          } else {  // タップで黄・青を入替
            btnSwap = !btnSwap;
            saveSettings();
            drawSettings();
          }
        }
        continue;
      }
      if (e.gesture == Gesture::Tap) {
        dirty = true;
        if (menuGrid) tapGrid(e.x, e.y);
        else tapMenu(e.x, e.y);
      } else if (e.gesture == Gesture::Drag && !menuGrid) {  // 詳細: 左右で値 / 上下で項目
        dirty = true;
        if (abs(e.dx) >= abs(e.dy)) stepValue(e.dx > 0 ? 1 : -1);  // 右=増加（ライブ・タップと同じ）
        else openMenuItem(menuItem + (e.dy < 0 ? -1 : 1));  // 上=前 / 下=次
      }
      continue;
    }
    if (e.gesture == Gesture::Drag) {  // ライブ: 左右=露出補正 / 上下=タッチ撮影 ON・OFF
      if (abs(e.dx) > abs(e.dy) && abs(e.dx) >= 40) {
        if (focus.state != AfState::None) {  // ピント枠は消す（露出変更のため固定も外す）
          focus.state = AfState::None;
          ++focusSeq;
        }
        sendCamera(Command::AdjustEv, e.dx > 0 ? 1 : -1);  // 右=明るく / 左=暗く
        dirty = true;
      } else if (abs(e.dy) > abs(e.dx) && abs(e.dy) >= 40) {
        if (e.dy < 0) {  // 上: タッチ撮影 ON/OFF トグル
          touchShutter = !touchShutter;
          saveSettings();
          hudForce = true;  // 上段中央の表示を更新
        } else {  // 下: ホワイトバランス順送り
          sendCamera(Command::CycleWB);
        }
        dirty = true;
      }
      continue;
    }
    if (e.gesture != Gesture::Tap) continue;
    dirty = true;
    if (focus.state == AfState::Focused || focus.state == AfState::Failed) {
      int x, y;
      view.toScreen(focus.u, focus.v, x, y);
      if (abs(e.x - x) <= 45 && abs(e.y - y) <= 45) {
        focus.state = AfState::None;
        ++focusSeq;
        sendCamera(Command::Release);
        continue;
      }
    }
    if (view.toImage(e.x, e.y, focus.u, focus.v)) {
      focus.state = AfState::Pending;
      ++focusSeq;
      sendCamera(Command::Focus, 0, focus.u, focus.v, touchShutter);  // ON ならそのまま撮影
    }
  }
  AfResult r;
  while (xQueueReceive(afResultQ, &r, 0) == pdTRUE) {
    if (r.seq != focusSeq) continue;  // もう次の場所をタップしている
    focus.state = r.state;
    if (r.state == AfState::Focused) buzzRequest = 1;
    if (r.state == AfState::Failed) buzzRequest = 2;
    dirty = true;
  }
  if (settingsChanged.exchange(false) && menuOpen && !settingsOpen) {
    if (menuGrid) {
      gridDirty = true;  // 現在値がそろったら一覧を描き直す
    } else {
      bool loaded;
      {
        Lock lock;
        loaded = settings[menuItem].loaded;
      }
      if (loaded) drawMenu();
      else sendCamera(Command::LoadSetting, menuItem);
    }
    dirty = true;
  }
  return dirty && (live || menuGrid);
}

// 再生用: 写真を全体デコード（任意サイズ可）して、縮小し全体を収めて表示する。
// esp_new_jpeg はブロックモードだと縦横が 8 の倍数でないと扱えないため、ここは
// ブロックを使わず一度に全体をデコードして、自前で縮小する。
uint8_t* photoBuf = nullptr;
int photoCap = 0;

// JPEG の EXIF から撮影時の向き（Orientation）を読み、正立に必要な時計回り角を返す。
// 6=時計90, 8=反時計90, 3=180, それ以外=0。縦撮り写真を最初から縦に出すのに使う。
int exifBaseRotation(const uint8_t* d, size_t n) {
  const size_t lim = n < 65536 ? n : 65536;
  size_t i = 0;
  for (; i + 6 < lim; ++i)
    if (d[i] == 'E' && d[i + 1] == 'x' && d[i + 2] == 'i' && d[i + 3] == 'f' && d[i + 4] == 0 &&
        d[i + 5] == 0)
      break;
  if (i + 6 >= lim) return 0;
  const uint8_t* t = d + i + 6;  // TIFF ヘッダの先頭
  const uint8_t* end = d + lim;
  const bool be = t[0] == 'M' && t[1] == 'M';
  auto u16 = [&](const uint8_t* p) { return be ? (p[0] << 8 | p[1]) : (p[1] << 8 | p[0]); };
  auto u32 = [&](const uint8_t* p) {
    return be ? (uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3])
              : (uint32_t(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0]);
  };
  const uint8_t* dir = t + u32(t + 4);
  if (dir + 2 > end || dir < t) return 0;
  const int cnt = u16(dir);
  for (int k = 0; k < cnt; ++k) {
    const uint8_t* e = dir + 2 + k * 12;
    if (e + 12 > end) break;
    if (u16(e) == 0x0112) {
      switch (u16(e + 8)) {
        case 3: return 180;
        case 6: return 90;
        case 8: return 270;
        default: return 0;
      }
    }
  }
  return 0;
}

bool renderPhoto(const Frame& f) {
  jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
  cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
  cfg.block_enable = false;
  jpeg_dec_handle_t dec = nullptr;
  if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) return false;
  jpeg_dec_io_t io = {};
  io.inbuf = f.data;
  io.inbuf_len = f.len;
  jpeg_dec_header_info_t info;
  int outLen = 0;
  bool ok = jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK &&
            jpeg_dec_get_outbuf_len(dec, &outLen) == JPEG_ERR_OK && outLen > 0;
  if (ok && outLen > photoCap) {
    if (photoBuf) heap_caps_free(photoBuf);
    photoBuf = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, outLen, MALLOC_CAP_SPIRAM));
    photoCap = photoBuf ? outLen : 0;
    ok = photoBuf != nullptr;
  }
  if (!ok) {
    jpeg_dec_close(dec);
    return false;
  }
  io.outbuf = photoBuf;
  ok = jpeg_dec_process(dec, &io) == JPEG_ERR_OK;
  jpeg_dec_close(dec);
  if (!ok) return false;

  const int srcW = info.width, srcH = info.height;
  // 撮影時の向き（EXIF）で正立にし、さらに本体の姿勢ぶん回す（iPhone のように）
  const int r = (exifBaseRotation(f.data, f.len) + pbRotate.load()) % 360;
  const bool swap = (r == 90 || r == 270);  // 回転後の見かけの縦横
  const int eW = swap ? srcH : srcW, eH = swap ? srcW : srcH;
  const int size = M5.Display.width();

  // 拡大率と表示範囲。zoom=1 は全体が収まる基準（View と同じく対角で合わせる）
  const float base = size / hypotf(eW, eH);
  if (pbZoom < 1.0f) pbZoom = 1.0f;
  const float scale = base * pbZoom;
  const float visW = size / scale, visH = size / scale;  // 画面に写る実効ソースの幅・高さ
  // 画面が丸いので、四隅は円の外に来て見えない。画像の端や角を画面中央まで
  // 寄せられるよう、中心は画像内（0〜eW / 0〜eH）まで動かせるようにする（外側は黒）。
  float cx = pbCx * eW, cy = pbCy * eH;
  cx = visW >= eW ? eW * 0.5f : std::min(float(eW), std::max(0.0f, cx));
  cy = visH >= eH ? eH * 0.5f : std::min(float(eH), std::max(0.0f, cy));
  pbCx = cx / eW;
  pbCy = cy / eH;
  pbLastScale = scale;
  pbLastEW = eW;
  pbLastEH = eH;
  pbLastCxPx = cx;
  pbLastCyPx = cy;

  // 画面の各列・各行に対応する実効ソース座標（固定小数 Q16）
  static int32_t exmap[kMaxScreen], eymap[kMaxScreen];
  for (int o = 0; o < size; ++o) {
    exmap[o] = int32_t((cx + (o - size / 2) / scale) * 65536.0f);
    eymap[o] = int32_t((cy + (o - size / 2) / scale) * 65536.0f);
  }
  const auto* px = reinterpret_cast<const uint16_t*>(photoBuf);

  M5.Display.startWrite();
  needClear = false;
  int buf = 0;
  for (int oy = 0; oy < size;) {
    const int32_t ey = eymap[oy];
    const int dy = ey >> 16;
    uint16_t* dst = stripBuf[buf] + (oy % kStripRows) * size;
    if (dy < 0 || dy >= eH) {
      for (int ox = 0; ox < size; ++ox) dst[ox] = 0;  // 画像の外は黒
    } else {
      for (int ox = 0; ox < size; ++ox) {
        const int dx = exmap[ox] >> 16;
        if (dx < 0 || dx >= eW) {
          dst[ox] = 0;
          continue;
        }
        int sx, sy;  // 回転後(dx,dy)→元画像(sx,sy)
        switch (r) {
          case 90: sx = dy; sy = srcH - 1 - dx; break;
          case 180: sx = srcW - 1 - dx; sy = srcH - 1 - dy; break;
          case 270: sx = srcW - 1 - dy; sy = dx; break;
          default: sx = dx; sy = dy; break;
        }
        dst[ox] = px[sy * srcW + sx];
      }
    }
    ++oy;
    const int n = (oy - 1) % kStripRows + 1;
    if (n == kStripRows || oy == size) {
      M5.Display.pushImageDMA(0, oy - n, size, n,
                              reinterpret_cast<const lgfx::swap565_t*>(stripBuf[buf]));
      buf ^= 1;
    }
  }
  M5.Display.endWrite();
  return true;
}

// 画面の中央そろえで黒い丸帯に短い文字を出す（再生の番号・露出補正の共通表示）
void drawPill(const std::string& text, int y) {
  M5.Display.setFont(&fonts::lgfxJapanGothicP_24);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  const int w = M5.Display.width();
  const int tw = M5.Display.textWidth(text.c_str());
  M5.Display.fillRoundRect(w / 2 - tw / 2 - 16, y - 18, tw + 32, 36, 18, TFT_BLACK);
  M5.Display.setTextColor(kInk);
  M5.Display.drawString(text.c_str(), w / 2, y);
}

// 再生中、写真の左右に送り矢印を出す（循環するので常に両方。タップでも移動。拡大中は出さない）
void drawPbArrows() {
  if (pbZoom > 1.0f || pbTotal.load() <= 1) return;
  auto& d = M5.Display;
  const int size = d.width(), mid = size / 2;
  const int ew = 28, eh = 110;  // 縦長の帯でタップしやすく
  {  // 左: 古い方へ（◄）
    const int cx = 28;
    d.fillRoundRect(cx - ew / 2, mid - eh / 2, ew, eh, ew / 2, TFT_BLACK);
    d.fillTriangle(cx + 8, mid - 16, cx + 8, mid + 16, cx - 9, mid, kInk);
  }
  {  // 右: 新しい方へ（►）
    const int cx = size - 28;
    d.fillRoundRect(cx - ew / 2, mid - eh / 2, ew, eh, ew / 2, TFT_BLACK);
    d.fillTriangle(cx - 8, mid - 16, cx - 8, mid + 16, cx + 9, mid, kInk);
  }
}

// 再生中、写真の下の帯に「今の番号 / 枚数」を出す
void drawPbOverlay() {
  // 内部 index は 0=最新。表示は最新を総数、最古を 1 にする（撮った順の番号）
  drawPill(std::to_string(pbTotal.load() - pbIndex.load()) + " / " + std::to_string(pbTotal.load()),
           M5.Display.height() - 30);
  drawPbArrows();
}

// ---- ライブ画面の情報表示（HUD） ----
int swBatt = -1;        // StopWatch の電池残量（%）。loop で更新

const char* modeCode(const char* m) {  // 撮影モードを短い記号に（メニュー表記とそろえる）
  if (!strcmp(m, "Aperture")) return "A";
  if (!strcmp(m, "Shutter")) return "S";
  if (!strcmp(m, "Program Auto")) return "P";
  if (!strcmp(m, "Manual")) return "M";
  if (!strcmp(m, "Intelligent Auto")) return "Auto";
  if (!strcmp(m, "Superior Auto")) return "Auto+";
  return m;
}

// その高さ y における円の中心からの左右の余地（半弦長）
int circleHalfChord(int y) {
  const float R = M5.Display.width() / 2.0f;
  const float dy = y - R;
  const float v = R * R - dy * dy;
  return v > 0 ? int(sqrtf(v)) : 0;
}

// 露出補正を目盛りだけのインジケーターで出す（中心 cx、上端 y）。横幅いっぱい・数値なし。
// すべて白。1 段ごとに長い刻み、1/3 段ごとに短い刻み。現在位置は線の上に下向き ▼。
void drawEvIndicator(int cx, int y, const HudInfo& h) {
  auto& d = M5.Display;
  const int step = h.evStep > 0 ? h.evStep : 3;
  char lo[6], hi[6];  // 端の段数（例 -3 / +3）
  snprintf(lo, sizeof(lo), "%d", h.evMin / step);
  snprintf(hi, sizeof(hi), "%+d", h.evMax / step);
  d.setFont(&fonts::lgfxJapanGothicP_16);
  d.setTextSize(1);
  const int lw = d.textWidth(lo), hw = d.textWidth(hi), gap = 7;
  const int avail = 2 * circleHalfChord(y + 12) - 24;  // その高さの円幅いっぱい
  const int scaleW = avail - lw - hw - 2 * gap;
  if (scaleW < 40) return;
  const int total = lw + gap + scaleW + gap + hw;
  const int x0 = cx - total / 2;
  d.fillRoundRect(x0 - 8, y - 2, total + 16, 26, 6, TFT_BLACK);
  const int sy = y + 12;
  d.setTextColor(kInk);
  d.setTextDatum(middle_left);
  d.drawString(lo, x0, sy);  // 左端 -3
  d.setTextDatum(middle_right);
  d.drawString(hi, x0 + total, sy);  // 右端 +3
  const int sx = x0 + lw + gap;
  d.drawFastHLine(sx, sy, scaleW, kInk);
  const int range = h.evMax - h.evMin;
  for (int i = h.evMin; i <= h.evMax; ++i) {
    const int tx = sx + scaleW * (i - h.evMin) / range;
    const int th = (i % step) == 0 ? 10 : 5;  // 線から下へ
    d.drawFastVLine(tx, sy, th, kInk);
  }
  const int kx = sx + scaleW * (h.evComp - h.evMin) / range;
  d.fillTriangle(kx, sy - 2, kx - 5, sy - 11, kx + 5, sy - 11, kInk);  // 下向き ▼
}

// 下段 1 段目（モード・SS・F値・露出補正値・ISO）。各値を「最大幅のスロット」に入れて
// 中央表示するので、値が変わっても位置がずれない。横幅が足りなければ一定比率で縮小。
void drawRow1(int cx, int y, const HudInfo& h) {
  auto& d = M5.Display;
  d.setFont(&fonts::lgfxJapanGothicP_20);
  d.setTextSize(1);
  const char* samp[5] = {"Auto+", "1/8000", "F22", "-9.9", "ISO 12800"};  // 各欄の最大幅の目安
  // 自動モードなどで値が取れない欄は "--"（空欄でのっぺらぼうにしない）
  std::string vals[5] = {
      modeCode(h.mode),
      h.ss[0] ? std::string(h.ss) : "AUTO",
      h.fnum[0] ? std::string("F") + h.fnum : "AUTO",
      evLabel(h.evComp, h.evStep),            // 露出補正は常に表示（Auto は ±0）
      h.iso[0] ? std::string("ISO ") + h.iso : "ISO AUTO",  // ISO はラベル付きで一貫
  };
  int sw[5], sumSlots = 0;
  for (int i = 0; i < 5; ++i) {
    sw[i] = d.textWidth(samp[i]);
    sumSlots += sw[i];
  }
  // 間隔は、円に収まる最大幅まで広げて左右いっぱいに使う（縮小はしない）
  const int avail = 2 * circleHalfChord(y + 11) - 12;
  const int gap = std::max(10, (avail - sumSlots) / 4);
  const int total = std::min(avail, sumSlots + gap * 4);
  const int left = cx - total / 2;
  d.fillRoundRect(left - 8, y - 2, total + 16, 26, 6, TFT_BLACK);  // 背景を先に
  d.setTextColor(kInk);
  int x = left;
  for (int i = 0; i < 5; ++i) {
    // 両端は端寄せ（端の余白を使う）、中間は中央寄せ。スロット幅は固定なので位置はずれない
    if (i == 0) {
      d.setTextDatum(top_left);
      d.drawString(vals[i].c_str(), x, y);
    } else if (i == 4) {
      d.setTextDatum(top_right);
      d.drawString(vals[i].c_str(), x + sw[i], y);
    } else {
      d.setTextDatum(top_center);
      d.drawString(vals[i].c_str(), x + sw[i] / 2, y);
    }
    x += sw[i] + gap;
  }
}

void drawHud(const HudInfo& h, int batt) {
  auto& d = M5.Display;
  const int w = d.width(), cx = w / 2;
  const int rectT = view.top, rectB = view.top + view.outH;
  const int topY = std::max(22, rectT - 3);                // 上の文字の下端
  const int botY = std::min(d.height() - 84, rectB + 3);   // 下 3 段の 1 段目の上端

  // 下段 1 段目（モード・SS・F値・露出補正値・ISO）と 3 段目（WB）の文字列
  std::string l1, wb;
  if (h.valid) {
    l1 = modeCode(h.mode);
    if (h.ss[0]) l1 += std::string("  ") + h.ss;
    if (h.fnum[0]) l1 += std::string("  F") + h.fnum;
    l1 += std::string("  ") + evLabel(h.evComp, h.evStep);
    if (h.iso[0]) l1 += std::string("  ISO ") + h.iso;
    wb = std::string("WB:") + (h.wb[0] ? displayName(h.wb) : "オート");  // 例 WB:太陽光 / WB:オート
  }

  // 内容が変わっていなければ描き直さない（毎フレームの黒塗りによるチラつき防止）
  static int lT = -1, lB = -1, lBatt = -2, lZoom = -2, lEv = -999, lEvR = -999;
  static std::string lL1, lWb;
  if (!hudForce && rectT == lT && rectB == lB && batt == lBatt && h.zoomPos == lZoom &&
      h.evComp == lEv && (h.evMax - h.evMin) == lEvR && l1 == lL1 && wb == lWb)
    return;
  lT = rectT; lB = rectB; lBatt = batt; lZoom = h.zoomPos; lEv = h.evComp;
  lEvR = h.evMax - h.evMin; lL1 = l1; lWb = wb;
  hudForce = false;

  // 前の HUD を消す（上下の黒帯を黒で塗り直す。見た目は変わらず、残り文字だけ消える）
  if (rectT > 2) d.fillRect(0, 0, w, rectT, TFT_BLACK);
  if (rectB < d.height() - 2) d.fillRect(0, rectB, w, d.height() - rectB, TFT_BLACK);

  d.setTextSize(1);
  // 上帯 左: 焦点距離（35mm 換算 28〜100mm）を上段、下段に W—T のズーム目盛り。
  // 現在位置は太い縦線、代表的な焦点距離（28/35/50/70/100mm）は細い縦線。
  const int hcTop = circleHalfChord(topY - 12);  // 右（電池）の配置に使う
  if (h.zoomPos >= 0) {
    const int pos = std::max(0, std::min(100, h.zoomPos));
    char buf[16];
    snprintf(buf, sizeof(buf), "%dmm", 28 + int(lroundf(0.72f * pos)));
    // 上段: 焦点距離（1 段上）。その高さの円幅に合わせて左端を決める
    d.setFont(&fonts::lgfxJapanGothicP_20);
    const int focalW = d.textWidth(buf);
    const int focalTop = std::max(6, topY - 42);
    const int xText = cx - circleHalfChord(focalTop + 11) + 10;
    d.fillRoundRect(xText - 6, focalTop - 2, focalW + 12, 24, 6, TFT_BLACK);
    d.setTextDatum(top_left);
    d.setTextColor(kInk);
    d.drawString(buf, xText, focalTop);
    // 下段: W—T 目盛り（円の広い高さなので、より左（円縁側）へ。右端は 28mm の右端）
    const int iy = topY - 8;
    const int iLeft = cx - circleHalfChord(iy) + 8;
    const int iRight = xText + focalW;
    d.fillRoundRect(iLeft - 6, iy - 11, (iRight - iLeft) + 12, 22, 6, TFT_BLACK);
    d.setFont(&fonts::lgfxJapanGothicP_16);
    const int wW = d.textWidth("W"), wT = d.textWidth("T");
    d.setTextColor(kInk);
    d.setTextDatum(middle_left);
    d.drawString("W", iLeft, iy);
    d.setTextDatum(middle_right);
    d.drawString("T", iRight, iy);
    const int tx0 = iLeft + wW + 5, txEnd = iRight - wT - 5, trackW = txEnd - tx0;
    if (trackW > 10) {
      d.drawFastHLine(tx0, iy, trackW, kInk);
      for (int f : {28, 35, 50, 70, 100}) {  // 代表的な焦点距離: 細い縦線
        const int tx = tx0 + trackW * (f - 28) / 72;
        d.drawFastVLine(tx, iy - 4, 9, kInk);
      }
      const int kx = tx0 + trackW * pos / 100;  // 現在位置: 太い縦線
      d.fillRect(kx - 1, iy - 7, 3, 15, kInk);
    }
  }
  // 上帯 右: StopWatch の電池（QX100 側は API から取れないので出さない）
  if (batt >= 0) {
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", batt);
    d.setFont(&fonts::lgfxJapanGothicP_20);
    d.setTextDatum(bottom_right);
    const int tw = d.textWidth(buf);
    const int rx = cx + hcTop - 10;
    const uint32_t col = batt <= 15 ? TFT_RED : kInk;
    d.fillRoundRect(rx - tw - 30, topY - 24, tw + 36, 26, 6, TFT_BLACK);
    const int bx = rx - tw - 24, by = topY - 18;  // 電池アイコン
    d.drawRect(bx, by, 18, 11, kInk);
    d.fillRect(bx + 18, by + 3, 2, 5, kInk);
    d.fillRect(bx + 1, by + 1, 16 * std::max(0, std::min(100, batt)) / 100, 9, col);
    d.setTextColor(col);
    d.drawString(buf, rx, topY);
  }
  // 上帯 中央: タッチ撮影（上フリックで切替）。点灯=ON / 減光=OFF
  {
    const char* st = touchShutter ? "タッチON" : "タッチOFF";
    const uint32_t col = touchShutter ? TFT_YELLOW : 0xAD55;  // OFF は厳密な無彩色グレー（R=B, G=2R）
    d.setFont(&fonts::lgfxJapanGothicP_20);
    d.setTextSize(1);
    const int sw = d.textWidth(st);
    const int aw = 13, gap = 4;  // 上向き矢印（上フリックのヒント）
    const int total = aw + gap + sw;
    const int x = cx - total / 2;
    d.fillRoundRect(x - 8, topY - 22, total + 16, 24, 6, TFT_BLACK);
    const int axc = x + aw / 2, ymid = topY - 8;  // ↑
    d.fillTriangle(axc - 6, ymid + 6, axc + 6, ymid + 6, axc, ymid - 6, col);
    d.setTextColor(col);
    d.setTextDatum(bottom_left);
    d.drawString(st, x + aw + gap, topY);
  }
  // 下段: 3 段（1 モード/絞り/SS/ISO、2 露出補正インジケーター、3 WB）。円幅に合わせ縮小
  // arrow: 0=なし / 1=↑ / 2=↓（フリック操作のヒント）
  auto centerLine = [&](const std::string& s, int y, int arrow) {
    if (s.empty()) return;
    d.setFont(&fonts::lgfxJapanGothicP_20);
    d.setTextSize(1);
    const int aw = arrow ? 15 : 0, agap = arrow ? 4 : 0;
    const int avail = 2 * circleHalfChord(y + 11) - 20 - aw - agap;
    const int full = d.textWidth(s.c_str());
    if (full > avail) d.setTextSize(float(avail) / full);
    const int tw = d.textWidth(s.c_str());
    const int all = aw + agap + tw, gx = cx - all / 2;
    d.fillRoundRect(gx - 6, y - 2, all + 12, 26, 6, TFT_BLACK);
    d.setTextColor(kInk);
    if (arrow) {
      const int axc = gx + aw / 2, ym = y + 11;  // ↑ / ↓
      if (arrow == 1) d.fillTriangle(axc - 6, ym + 6, axc + 6, ym + 6, axc, ym - 6, kInk);
      else d.fillTriangle(axc - 6, ym - 6, axc + 6, ym - 6, axc, ym + 6, kInk);
    }
    d.setTextDatum(top_left);
    d.drawString(s.c_str(), gx + aw + agap, y);
    d.setTextSize(1);
  };
  if (h.valid) drawRow1(cx, botY, h);  // 1 段目は固定スロットで描く（l1 は変化検出用）
  if (h.valid) drawEvIndicator(cx, botY + 28, h);
  centerLine(wb, botY + 56, 2);  // WB は下フリックで順送り → ↓ を付ける
  d.setTextSize(1);
}

// 撮影された直後: ライブビュー矩形の最外周 1 px を白枠にして一瞬囲う。
// 映像と同じ範囲（円の内側）に収まるので、はみ出さない。
void drawShotFrame() {  // 撮影の確認（白枠 2px）
  M5.Display.drawRect(view.left, view.top, view.outW, view.outH, kInk);
  M5.Display.drawRect(view.left + 1, view.top + 1, view.outW - 2, view.outH - 2, kInk);
}

void drawLiveOverlays() {  // ライブ描画の後に重ねる（露出補正は HUD 上段中央に常時）
  drawHud(hudRead(), swBatt);
}

void loop() {
  static uint32_t lastFrame = 0, statStart = 0, count = 0, busyMs = 0;
  static const char* shown = nullptr;
  static Frame* current = nullptr;  // 枠だけを描き直せるように、最後の 1 枚を取っておく
  static bool wasPlayback = false;

  // USB 切断・再起動の調査: 30 秒ごとに稼働時間と空きメモリを残す（メモリ枯渇や時刻の手がかり）
  static uint32_t nextHealth = 0;
  if (int32_t(millis() - nextHealth) >= 0) {
    nextHealth = millis() + 30000;
    swBatt = M5.Power.getBatteryLevel();  // StopWatch の電池残量（%）
    Serial.printf("[health] 稼働 %lus  空きヒープ %u(最小 %u)  空き PSRAM %u  rssi %d\n",
                  (unsigned long)(millis() / 1000), unsigned(ESP.getFreeHeap()),
                  unsigned(ESP.getMinFreeHeap()), unsigned(ESP.getFreePsram()),
                  WiFi.status() == WL_CONNECTED ? int(WiFi.RSSI()) : 0);
  }

  // 焼き付き対策: 2 分間、画面が変わらず操作も無ければ減光（操作・新映像で戻す）
  static bool dimmed = false;
  if (millis() - lastActivityMs.load() > 120000) {
    if (!dimmed) {
      M5.Display.setBrightness(kDim);
      dimmed = true;
    }
  } else if (dimmed) {
    M5.Display.setBrightness(kBright);
    dimmed = false;
  }

  const bool pb = playbackActive.load();
  if (pb != wasPlayback) {  // 再生の出入りで画面と状態をきれいにする
    needClear = true;
    menuOpen = false;
    focus.state = AfState::None;
    shown = nullptr;
    pbZoom = 1.0f;  // 拡大は毎回リセット
    pbCx = pbCy = 0.5f;
    wasPlayback = pb;
  }

  const bool dirty = handleInput(!pb && lastFrame != 0 && shown == nullptr);
  const bool redraw = pb && pbRedraw.exchange(false);  // 姿勢・拡大・パンの変化
  if (needClear) hudForce = true;  // 画面が消えるなら HUD を描き直す

  if (menuOpen && menuGrid && gridDirty) {  // 現在値がそろったら一覧の絵を作り直す
    drawGrid();
    gridDirty = false;
  }

  // 撮影直後は約 1.8 秒ライブを止めて白枠を見せる（撮影の確認＋チラつき回避）
  static uint32_t drawnFlash = 0;
  if (!pb && !menuOpen && lastFrame != 0 && int32_t(millis() - shotFlashAt.load()) < 1800) {
    Frame* fr = nullptr;  // 受信は続けるが描画は止める（最後の映像を保持）
    while (xQueueReceive(readyQ, &fr, 0) == pdTRUE) {
      if (current) xQueueSend(freeQ, &current, 0);
      current = fr;
    }
    if (shotFlashAt.load() != drawnFlash) {  // この撮影の枠をまだ描いていなければ描く
      drawnFlash = shotFlashAt.load();
      drawShotFrame();
    }
    delay(10);
    return;
  }

  Frame* f = nullptr;
  if (xQueueReceive(readyQ, &f, (dirty || redraw) ? 0 : pdMS_TO_TICKS(20)) == pdTRUE) {
    if (current) xQueueSend(freeQ, &current, 0);
    current = f;
    if (pb) needClear = true;  // 写真ごとに一度消して、前の帯の表示を残さない
    const uint32_t t = millis();
    if (pb ? renderPhoto(*current) : render(*current)) {
      lastFrame = millis();
      lastActivityMs = millis();  // 新しい映像/写真が出た = 画面が変わった
      shown = nullptr;
      ++count;
      busyMs += lastFrame - t;
      if (pb) drawPbOverlay();
      else if (!menuOpen) drawLiveOverlays();
    }
    if (millis() - statStart >= 5000) {
      if (count && !pb)
        Serial.printf("[fps] %.1f  %dx%d  %u bytes  処理 %u ms/枚（うち転送待ち %u）\n",
                      count * 1000.0f / (millis() - statStart), view.srcW, view.srcH,
                      unsigned(current->len), unsigned(busyMs / count),
                      unsigned(pushUs / count / 1000));
      statStart = millis();
      count = busyMs = pushUs = 0;
    }
  } else if (redraw && current) {
    // 新しい写真は来ていないが、姿勢・拡大・パンが変わったので今の写真を描き直す
    if (renderPhoto(*current)) {
      drawPbOverlay();
      shown = nullptr;
    }
  } else if (dirty && current) {
    render(*current);
    if (!pb && !menuOpen) drawLiveOverlays();
  } else if (pb) {
    // 再生中は写真を残す。一言メッセージがあれば出す
    const char* m = pbMessage.load();
    if (m && m != shown) {
      showMessage(m);
      shown = m;
    }
  } else if (lastFrame == 0 || millis() - lastFrame > kStaleMs) {
    // 映像が止まったら、古い映像を残さずに状態を表示する。
    // 焼き付き対策として、30 秒ごとに表示を 1px ずつ（上→右→下→左）動かす
    const char* s = status.load();
    const int ph = int(millis() / 30000) % 4;
    static int lastPh = -1;
    if (s != shown || ph != lastPh) {
      if (s != shown) {
        ++focusSeq;  // 途中のピント合わせの結果は捨てる
        focus.state = AfState::None;
        menuOpen = false;
      }
      lastPh = ph;
      burnShiftX = (ph == 1) - (ph == 3);  // 右 / 左
      burnShiftY = (ph == 2) - (ph == 0);  // 下 / 上
      showMessage(s);
      shown = s;
    }
  }
}
