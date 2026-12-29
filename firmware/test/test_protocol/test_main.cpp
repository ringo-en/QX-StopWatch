#include <unity.h>

#include <vector>

#include "../../include/qx_protocol.h"

using namespace qx;

void setUp() {}
void tearDown() {}

// 1 回の read で最大 step バイトしか返さない（TCP の細切れを再現）
struct MemSource : Source {
  std::string data;
  size_t pos = 0, step;
  MemSource(std::string d, size_t s) : data(std::move(d)), step(s) {}
  int read(uint8_t* buf, size_t len) override {
    size_t n = std::min({len, step, data.size() - pos});
    memcpy(buf, data.data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }
};

static std::string packet(uint8_t type, const std::string& body, uint8_t padding) {
  std::string h(136, '\0');
  h[0] = '\xFF';
  h[1] = static_cast<char>(type);
  memcpy(&h[8], "\x24\x35\x68\x79", 4);
  h[12] = static_cast<char>(body.size() >> 16);
  h[13] = static_cast<char>(body.size() >> 8);
  h[14] = static_cast<char>(body.size());
  h[15] = static_cast<char>(padding);
  return h + body + std::string(padding, '\0');
}

static std::string chunk(const std::string& s, size_t size) {
  std::string out;
  for (size_t i = 0; i < s.size(); i += size) {
    std::string c = s.substr(i, size);
    char head[16];
    snprintf(head, sizeof(head), "%zx\r\n", c.size());
    out += head + c + "\r\n";
  }
  return out + "0\r\n\r\n";
}

static void checkStream(const std::string& http, size_t step) {
  MemSource src(http, step);
  HttpBody body(src);
  TEST_ASSERT_EQUAL(200, body.begin());
  std::vector<uint8_t> buf(70000);
  size_t len;
  TEST_ASSERT_TRUE(readPacket(body, buf.data(), buf.size(), len) == Packet::Jpeg);
  TEST_ASSERT_EQUAL(66000, len);
  TEST_ASSERT_EQUAL('a', buf[65999]);
  TEST_ASSERT_TRUE(readPacket(body, buf.data(), buf.size(), len) == Packet::Skipped);  // 枠情報
  TEST_ASSERT_TRUE(readPacket(body, buf.data(), buf.size(), len) == Packet::Skipped);  // 大きすぎ
  TEST_ASSERT_TRUE(readPacket(body, buf.data(), buf.size(), len) == Packet::Jpeg);
  TEST_ASSERT_EQUAL(5, len);
  TEST_ASSERT_EQUAL_MEMORY("hello", buf.data(), 5);
  TEST_ASSERT_TRUE(readPacket(body, buf.data(), buf.size(), len) == Packet::Error);  // 終端
}

void test_stream() {
  const std::string s = packet(1, std::string(66000, 'a'), 3) + packet(2, "frameinfo", 7) +
                        packet(1, std::string(80000, 'b'), 1) + packet(1, "hello", 0);
  for (size_t step : {1, 7, 1460, 100000}) {
    checkStream("HTTP/1.0 200 OK\r\nContent-Type: image/jpeg\r\n\r\n" + s, step);
    checkStream("HTTP/1.1 200 OK\r\ntransfer-encoding: Chunked\r\n\r\n" + chunk(s, 1000), step);
  }
}

void test_bad_start_code() {
  std::string p = packet(1, "hello", 0);
  p[8] = 0;
  MemSource src(p, 100);
  uint8_t buf[16];
  size_t len;
  TEST_ASSERT_TRUE(readPacket(src, buf, sizeof(buf), len) == Packet::Error);
}

void test_url() {
  Url u;
  TEST_ASSERT_TRUE(parseUrl("http://10.0.0.1:60152/liveview.JPG?%211234%21", u));
  TEST_ASSERT_EQUAL_STRING("10.0.0.1", u.host.c_str());
  TEST_ASSERT_EQUAL(60152, u.port);
  TEST_ASSERT_EQUAL_STRING("/liveview.JPG?%211234%21", u.path.c_str());
  TEST_ASSERT_TRUE(parseUrl("http://10.0.0.1", u));
  TEST_ASSERT_EQUAL(80, u.port);
  TEST_ASSERT_FALSE(parseUrl("https://10.0.0.1/", u));
  TEST_ASSERT_FALSE(parseUrl("", u));
}

void test_discovery() {
  TEST_ASSERT_EQUAL_STRING(
      "http://10.0.0.1:64321/dd.xml",
      headerValue("HTTP/1.1 200 OK\r\nLocation: http://10.0.0.1:64321/dd.xml\r\nX: y\r\n",
                  "LOCATION").c_str());
  const std::string xml =
      "<av:X_ScalarWebAPI_Service><av:X_ScalarWebAPI_ServiceType>guide</av:X_ScalarWebAPI_ServiceType>"
      "<av:X_ScalarWebAPI_ActionList_URL>http://10.0.0.1:1/x</av:X_ScalarWebAPI_ActionList_URL>"
      "</av:X_ScalarWebAPI_Service><av:X_ScalarWebAPI_Service>"
      "<av:X_ScalarWebAPI_ServiceType>camera</av:X_ScalarWebAPI_ServiceType>"
      "<av:X_ScalarWebAPI_ActionList_URL>http://10.0.0.1:10000/sony</av:X_ScalarWebAPI_ActionList_URL>";
  TEST_ASSERT_EQUAL_STRING("http://10.0.0.1:10000/sony/camera", cameraEndpoint(xml).c_str());
  TEST_ASSERT_EQUAL_STRING("", cameraEndpoint("<root/>").c_str());
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_stream);
  RUN_TEST(test_bad_start_code);
  RUN_TEST(test_url);
  RUN_TEST(test_discovery);
  return UNITY_END();
}
