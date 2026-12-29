#include <unity.h>

#include "../../include/view.h"

void setUp() {}
void tearDown() {}

void test_round_trip() {
  for (bool fill : {false, true}) {
    const View w = View::make(466, 640, 480, fill);
    for (int x = w.left; x < w.left + w.outW; x += 13)
      for (int y = w.top; y < w.top + w.outH; y += 13) {
        float u, v;
        int sx, sy;
        TEST_ASSERT_TRUE(w.toImage(x, y, u, v));
        w.toScreen(u, v, sx, sy);
        TEST_ASSERT_INT_WITHIN(1, x, sx);
        TEST_ASSERT_INT_WITHIN(1, y, sy);
      }
  }
}

void test_edges() {
  float u, v;
  const View whole = View::make(466, 640, 480, false);
  TEST_ASSERT_FALSE(whole.toImage(233, 20, u, v));  // 上の黒い部分
  TEST_ASSERT_TRUE(whole.toImage(233, 233, u, v));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0.5, u);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0.5, v);
  const View round = View::make(466, 640, 480, true);
  TEST_ASSERT_TRUE(round.toImage(0, 233, u, v));  // 左右 1/8 ずつ切れる
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0.125, u);
}

void test_alignment() {
  for (int size : {466, 468})
    for (int h : {360, 424, 480})
      for (bool fill : {false, true}) {
        const View w = View::make(size, 640, h, fill);
        TEST_ASSERT_EQUAL(0, (w.left | w.top | w.outW | w.outH) & 1);
        TEST_ASSERT_TRUE(w.outW <= size && w.outH <= size && w.left >= 0 && w.top >= 0);
        TEST_ASSERT_TRUE(w.srcY(w.outH - 1) < h && w.srcX(w.outW - 1) < 640);
      }
}

void test_gesture() {
  TEST_ASSERT_TRUE(classifyGesture(0, 0) == Gesture::Tap);
  TEST_ASSERT_TRUE(classifyGesture(15, -20) == Gesture::Tap);
  TEST_ASSERT_TRUE(classifyGesture(20, -120) == Gesture::Drag);  // 大きく動けばドラッグ
  TEST_ASSERT_TRUE(classifyGesture(0, 120) == Gesture::Drag);
  TEST_ASSERT_TRUE(classifyGesture(-120, 30) == Gesture::Drag);
  TEST_ASSERT_TRUE(classifyGesture(40, 0) == Gesture::Drag);
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_round_trip);
  RUN_TEST(test_edges);
  RUN_TEST(test_alignment);
  RUN_TEST(test_gesture);
  return UNITY_END();
}
