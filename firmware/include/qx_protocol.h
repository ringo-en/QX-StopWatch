// Camera Remote API のうち、機種や OS に依存しない部分。
// Arduino に依存しないので、Mac でもテストできる（test/test_protocol）。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>

namespace qx {

// 読めたバイト数を返す。0 以下は切断かタイムアウト。
struct Source {
  virtual ~Source() = default;
  virtual int read(uint8_t* buf, size_t len) = 0;
};

inline bool readExact(Source& src, uint8_t* buf, size_t len) {
  while (len > 0) {
    int n = src.read(buf, len);
    if (n <= 0) return false;
    buf += n;
    len -= n;
  }
  return true;
}

inline bool skip(Source& src, size_t len) {
  uint8_t tmp[256];
  while (len > 0) {
    size_t n = std::min(len, sizeof(tmp));
    if (!readExact(src, tmp, n)) return false;
    len -= n;
  }
  return true;
}

inline std::string lower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return s;
}

inline bool readLine(Source& src, std::string& line) {
  line.clear();
  uint8_t c;
  while (readExact(src, &c, 1)) {
    if (c == '\n') {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      return true;
    }
    if (line.size() >= 1024) return false;
    line += static_cast<char>(c);
  }
  return false;
}

// "Name: value" 形式の行から値を取り出す（名前の大文字小文字は区別しない）
inline std::string headerValue(const std::string& text, const char* name) {
  const std::string key = lower(name) + ":";
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(pos, end - pos);
    if (lower(line.substr(0, key.size())) == key) {
      size_t a = line.find_first_not_of(" \t", key.size());
      if (a == std::string::npos) return "";
      size_t b = line.find_last_not_of(" \t\r");
      return line.substr(a, b - a + 1);
    }
    pos = end + 1;
  }
  return "";
}

// HTTP 応答のヘッダーを読み、本文だけを返す。chunked にも対応する。
class HttpBody : public Source {
 public:
  explicit HttpBody(Source& src) : src_(src) {}

  // ヘッダーを読み終えたらステータスコード、失敗なら -1
  int begin() {
    std::string line;
    if (!readLine(src_, line) || line.compare(0, 5, "HTTP/") != 0) return -1;
    size_t sp = line.find(' ');
    if (sp == std::string::npos) return -1;
    int status = atoi(line.c_str() + sp + 1);
    while (readLine(src_, line)) {
      if (line.empty()) return status;
      if (lower(headerValue(line, "Transfer-Encoding")).find("chunked") != std::string::npos)
        chunked_ = true;
    }
    return -1;
  }

  int read(uint8_t* buf, size_t len) override {
    if (!chunked_) return src_.read(buf, len);
    if (left_ == 0 && !nextChunk()) return 0;
    int n = src_.read(buf, std::min(len, left_));
    if (n > 0) left_ -= n;
    return n;
  }

 private:
  bool nextChunk() {
    std::string line;
    if (!first_ && (!readLine(src_, line) || !line.empty())) return false;
    first_ = false;
    if (!readLine(src_, line)) return false;
    left_ = strtoul(line.c_str(), nullptr, 16);
    return left_ > 0;
  }

  Source& src_;
  bool chunked_ = false;
  bool first_ = true;
  size_t left_ = 0;
};

enum class Packet { Jpeg, Skipped, Error };

// ライブビューのパケットを 1 つ読む。
//   共通ヘッダー 8 バイト: 0xFF, 種類, 連番(2), 時刻(4)
//   ペイロードヘッダー 128 バイト: 24 35 68 79, サイズ(3), パディング(1), ...
//   続いてデータ本体とパディング。数値はすべてビッグエンディアン。
inline Packet readPacket(Source& src, uint8_t* buf, size_t cap, size_t& len) {
  uint8_t h[8 + 128];
  len = 0;
  if (!readExact(src, h, sizeof(h))) return Packet::Error;
  static const uint8_t kStart[4] = {0x24, 0x35, 0x68, 0x79};
  if (h[0] != 0xFF || memcmp(h + 8, kStart, 4) != 0) return Packet::Error;
  const size_t size = (size_t(h[12]) << 16) | (size_t(h[13]) << 8) | h[14];
  const size_t padding = h[15];
  if (h[1] != 0x01 || size == 0 || size > cap)
    return skip(src, size + padding) ? Packet::Skipped : Packet::Error;
  if (!readExact(src, buf, size) || !skip(src, padding)) return Packet::Error;
  len = size;
  return Packet::Jpeg;
}

struct Url {
  std::string host;
  uint16_t port = 80;
  std::string path = "/";
};

inline bool parseUrl(const std::string& url, Url& out) {
  static const std::string kScheme = "http://";
  if (url.compare(0, kScheme.size(), kScheme) != 0) return false;
  size_t slash = url.find('/', kScheme.size());
  std::string host = url.substr(
      kScheme.size(), slash == std::string::npos ? slash : slash - kScheme.size());
  out.path = slash == std::string::npos ? "/" : url.substr(slash);
  out.port = 80;
  size_t colon = host.find(':');
  if (colon != std::string::npos) {
    int port = atoi(host.c_str() + colon + 1);
    if (port <= 0 || port > 65535) return false;
    out.port = static_cast<uint16_t>(port);
    host.resize(colon);
  }
  out.host = host;
  return !host.empty();
}

// デバイス記述 XML から camera サービスの URL（…/sony/camera）を作る
inline std::string cameraEndpoint(const std::string& xml) {
  static const std::string kType = "X_ScalarWebAPI_ServiceType>";
  static const std::string kUrl = "X_ScalarWebAPI_ActionList_URL>";
  size_t p = xml.find(kType + "camera<");
  if (p == std::string::npos) return "";
  p = xml.find(kUrl, p);
  if (p == std::string::npos) return "";
  p += kUrl.size();
  size_t end = xml.find('<', p);
  if (end == std::string::npos) return "";
  std::string url = xml.substr(p, end - p);
  while (!url.empty() && url.back() == '/') url.pop_back();
  return url.empty() ? "" : url + "/camera";
}

}  // namespace qx
