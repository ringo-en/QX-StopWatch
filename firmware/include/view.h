// 映像と円形画面の座標変換、指の動きの判定。Mac でもテストできる。
#pragma once
#include <math.h>
#include <stdlib.h>

#include <algorithm>

struct View {
  float scale = 1;            // 画面 1 px あたりの拡大率（画面 / 映像）
  int left = 0, top = 0;      // 映像を描く範囲（画面座標）
  int outW = 0, outH = 0;
  float srcX0 = 0, srcY0 = 0; // 範囲の左上にあたる映像の座標
  int srcW = 0, srcH = 0;

  // fill = false: 映像の四隅まで円に入れる / true: 円いっぱいに映す（左右が切れる）
  static View make(int size, int srcW, int srcH, bool fill) {
    View v;
    v.srcW = srcW;
    v.srcH = srcH;
    v.scale = size / (fill ? float(std::min(srcW, srcH)) : hypotf(srcW, srcH));
    // 画面の制約で、描く範囲の位置と大きさは偶数にする
    v.outW = align(std::min<int>(size, srcW * v.scale), size);
    v.outH = align(std::min<int>(size, srcH * v.scale), size);
    v.left = (size - v.outW) / 2;
    v.top = (size - v.outH) / 2;
    v.srcX0 = (srcW - v.outW / v.scale) / 2;
    v.srcY0 = (srcH - v.outH / v.scale) / 2;
    return v;
  }

  // 範囲の中の列・行 → 映像の列・行
  int srcX(int x) const {
    return std::min(srcW - 1, std::max(0, int(srcX0 + (x + 0.5f) / scale)));
  }
  int srcY(int y) const {
    return std::min(srcH - 1, std::max(0, int(srcY0 + (y + 0.5f) / scale)));
  }

  // 画面の点 → 映像の中の割合（0〜1）。映像の外なら false
  bool toImage(int x, int y, float& u, float& v) const {
    if (x < left || y < top || x >= left + outW || y >= top + outH) return false;
    u = std::min(1.0f, std::max(0.0f, (srcX0 + (x - left + 0.5f) / scale) / srcW));
    v = std::min(1.0f, std::max(0.0f, (srcY0 + (y - top + 0.5f) / scale) / srcH));
    return true;
  }

  void toScreen(float u, float v, int& x, int& y) const {
    x = lroundf(left + (u * srcW - srcX0) * scale - 0.5f);
    y = lroundf(top + (v * srcH - srcY0) * scale - 0.5f);
  }

 private:
  // len 以下で、左右の余り (size - len) / 2 が偶数になる長さ
  static int align(int len, int size) { return len - (((len - size) % 4) + 4) % 4; }
};

enum class Gesture { None, Tap, DoubleTap, Drag };

// 指が触れた点から離れた点までの動きで判定する。
// 指が震えてもタップになるように 30 px までは動いてよい。時間は問わない。
// それ以上動いたらドラッグ（送り／パンに使う。向きは dx, dy の符号で呼び出し側が決める）。
inline Gesture classifyGesture(int dx, int dy) {
  if (dx * dx + dy * dy <= 30 * 30) return Gesture::Tap;
  return Gesture::Drag;
}
