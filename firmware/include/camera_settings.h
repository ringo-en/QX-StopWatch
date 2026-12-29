// メニューで変えられるカメラの設定。候補はカメラに聞き、日本語の表示名をつける。
#pragma once
#include <ArduinoJson.h>

#include <string>
#include <vector>

#include "exposure.h"

// メニューの並び順＝この enum の順＝kSettings[] の順（3 つを揃えておく）
enum SettingId { kMode, kFNumber, kIso, kEv, kWhiteBalance, kTimer, kSettingCount };

struct SettingInfo {
  const char* title;
  const char* getter;
  const char* setter;
};
constexpr SettingInfo kSettings[kSettingCount] = {
    {"撮影モード", "getAvailableExposureMode", "setExposureMode"},
    {"F値", "getAvailableFNumber", "setFNumber"},
    {"ISO感度", "getAvailableIsoSpeedRate", "setIsoSpeedRate"},
    {"露出補正", "getAvailableExposureCompensation", "setExposureCompensation"},
    {"ホワイトバランス", "getAvailableWhiteBalance", "setWhiteBalance"},
    {"セルフタイマー", "getAvailableSelfTimer", "setSelfTimer"},
};

struct Choices {
  bool loaded = false;                       // カメラの応答を受け取った
  std::vector<std::string> labels, params;   // 空なら、今は変えられない
  int current = -1;
};

inline std::string displayName(const std::string& v) {
  static const char* const kNames[][2] = {
      {"AUTO", "オート"},
      {"Auto WB", "オート"},
      {"Daylight", "太陽光"},
      {"Shade", "日陰"},
      {"Cloudy", "曇り"},
      {"Incandescent", "電球"},
      {"Fluorescent: Warm White (-1)", "蛍光灯 温白色"},
      {"Fluorescent: Cool White (0)", "蛍光灯 白色"},
      {"Fluorescent: Day White (+1)", "蛍光灯 昼白色"},
      {"Fluorescent: Daylight (+2)", "蛍光灯 昼光色"},
      {"Color Temperature", "色温度"},
      {"Intelligent Auto", "Auto"},
      {"Superior Auto", "Auto+"},
      {"Program Auto", "P"},
      {"Aperture", "A"},
      {"Shutter", "S"},
  };
  for (const auto& n : kNames)
    if (v == n[0]) return n[1];
  return v;
}

// getAvailable〜 の result を読む
inline Choices parseChoices(int id, JsonArrayConst result) {
  Choices c;
  c.loaded = true;
  auto add = [&](std::string label, std::string param, bool selected) {
    if (selected) c.current = c.labels.size();
    c.labels.push_back(std::move(label));
    c.params.push_back(std::move(param));
  };
  if (id == kEv) {  // [今の値, 最大, 最小, 刻みの種類(1 = 1/3 段, 2 = 1/2 段)]
    const int cur = result[0] | 0, hi = result[1] | 0, lo = result[2] | 0;
    const int steps = (result[3] | 1) == 2 ? 2 : 3;
    if (hi > lo && hi - lo < 100)
      for (int i = lo; i <= hi; ++i) add(evLabel(i, steps), std::to_string(i), i == cur);
  } else if (id == kTimer) {
    const int cur = result[0] | 0;
    for (JsonVariantConst v : result[1].as<JsonArrayConst>()) {
      const int s = v | 0;
      add(s ? std::to_string(s) + "秒" : "切", std::to_string(s), s == cur);
    }
  } else if (id == kWhiteBalance) {
    const std::string cur = result[0]["whiteBalanceMode"] | "";
    const int temp = result[0]["colorTemperature"] | -1;
    for (JsonVariantConst v : result[1].as<JsonArrayConst>()) {
      const std::string m = v["whiteBalanceMode"] | "";
      const bool kelvin = m == "Color Temperature";
      if (kelvin && m != cur) continue;  // 数値の指定が要るので、選ばれているときだけ出す
      add(displayName(m), "\"" + m + "\"," + (kelvin ? "true," + std::to_string(temp) : "false,-1"),
          m == cur);
    }
  } else {
    const std::string cur = result[0] | "";
    std::vector<std::string> values;
    for (JsonVariantConst v : result[1].as<JsonArrayConst>()) values.push_back(v | "");
    if (id == kFNumber)  // カメラは順不同で返すことがある
      std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) {
        return atof(a.c_str()) < atof(b.c_str());
      });
    for (const auto& v : values)
      add((id == kFNumber ? "F" : "") + displayName(v), "\"" + v + "\"", v == cur);
  }
  return c;
}
