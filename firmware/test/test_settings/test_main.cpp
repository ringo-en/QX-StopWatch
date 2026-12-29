#include <unity.h>

#include "../../include/camera_settings.h"

void setUp() {}
void tearDown() {}

static Choices parse(int id, const char* json) {
  JsonDocument d;
  deserializeJson(d, json);
  return parseChoices(id, d.as<JsonArrayConst>());
}

void test_meter() {
  TEST_ASSERT_EQUAL(0, meterSteps(118, 3));
  TEST_ASSERT_EQUAL(0, meterSteps(110, 3));
  TEST_ASSERT_GREATER_THAN(0, meterSteps(50, 3));
  TEST_ASSERT_LESS_THAN(0, meterSteps(230, 3));
  TEST_ASSERT_EQUAL(5, meterSteps(0, 3));
  // 階調が急な映像でも、行き過ぎずに収まる
  for (float gain : {1.0f, 1.8f})
    for (float start : {20.0f, 60.0f, 180.0f, 240.0f}) {
      float ev = 0, luma = start;
      for (int i = 0; i < 6; ++i) {
        ev += meterSteps(luma, 3) / 3.0f;
        luma = std::min(255.0f, start * powf(2, ev * gain / 2.2f));
      }
      TEST_ASSERT_FLOAT_WITHIN(30, 118, luma);
    }
}

void test_choices() {
  Choices c = parse(kEv, "[0,9,-9,1]");
  TEST_ASSERT_EQUAL(19, c.labels.size());
  TEST_ASSERT_EQUAL_STRING("±0", c.labels[c.current].c_str());
  TEST_ASSERT_EQUAL_STRING("+0.3", c.labels[c.current + 1].c_str());
  TEST_ASSERT_EQUAL_STRING("-3.0", c.labels[0].c_str());
  TEST_ASSERT_TRUE(parse(kEv, "[0,0,0,0]").labels.empty());

  c = parse(kTimer, "[2,[0,2,10]]");
  TEST_ASSERT_EQUAL_STRING("2秒", c.labels[c.current].c_str());
  TEST_ASSERT_EQUAL_STRING("0", c.params[0].c_str());

  c = parse(kFNumber, "[\"1.8\",[\"2.2\",\"11\",\"1.8\",\"2.0\"]]");
  TEST_ASSERT_EQUAL(0, c.current);
  TEST_ASSERT_EQUAL_STRING("F11", c.labels[3].c_str());
  TEST_ASSERT_EQUAL_STRING("\"1.8\"", c.params[0].c_str());

  c = parse(kWhiteBalance,
            "[{\"colorTemperature\":-1,\"whiteBalanceMode\":\"Daylight\"},"
            "[{\"whiteBalanceMode\":\"Auto WB\"},{\"whiteBalanceMode\":\"Daylight\"},"
            "{\"whiteBalanceMode\":\"Color Temperature\"}]]");
  TEST_ASSERT_EQUAL(2, c.labels.size());
  TEST_ASSERT_EQUAL_STRING("太陽光", c.labels[c.current].c_str());
  TEST_ASSERT_EQUAL_STRING("\"Daylight\",false,-1", c.params[1].c_str());
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_meter);
  RUN_TEST(test_choices);
  return UNITY_END();
}
