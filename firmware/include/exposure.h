// タップした場所の明るさから、露出補正をどれだけ動かすかを決める。Mac でもテストできる。
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <string>

// luma: 枠の中の平均の明るさ（0〜255）、stepsPerEv: 1 段あたりの刻み数（1/3 段なら 3）
// 中くらいの明るさに近づける方向の刻み数を返す。十分近ければ 0。
inline int meterSteps(float luma, int stepsPerEv) {
  constexpr float kTarget = 118;  // sRGB の 18% グレー
  const float ev = 2.2f * log2f(kTarget / std::max(4.0f, luma));
  if (fabsf(ev) < 0.3f) return 0;
  // 映像の階調は単純なガンマより急なので、控えめに動かして繰り返す
  const float move = std::min(1.7f, std::max(-1.7f, ev * 0.6f));
  const int steps = lroundf(move * stepsPerEv);
  return steps != 0 ? steps : (ev > 0 ? 1 : -1);
}

inline std::string evLabel(int index, int stepsPerEv) {
  if (index == 0) return "±0";
  char buf[16];
  snprintf(buf, sizeof(buf), "%+.1f", float(index) / stepsPerEv);
  return buf;
}
