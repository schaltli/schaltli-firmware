// The display's own battery (src/BatteryGauge.h, designer
// docs/2026-12-29-device-battery.md): the curve, the calm of the shown
// value, and telling an empty connector from a cell - against the series
// measured on a 4" without one.
#include <unity.h>

#include "BatteryGauge.h"
#include "no_cell.h"

using battery::Gauge;
using battery::percentAt;

void setUp() {}
void tearDown() {}

static const uint32_t STEP = Gauge::SAMPLE_MS;

// `ms` of one voltage, from `t` on; `t` ends after it.
static void hold(Gauge& g, uint32_t& t, uint32_t ms, float volts, bool charging = false) {
  for (uint32_t end = t + ms; t != end; t += STEP) g.sample(volts, charging, t);
}

// The measured series once, failed reads dropped as the driver drops them.
static void noCell(Gauge& g, uint32_t& t) {
  for (const auto& s : NO_CELL) {
    if (s[0] <= 1023) g.sample(s[0] * 3.3f / 1023 * 3, s[1] == 0, t);
    TEST_ASSERT_FALSE(g.percent().has_value());
    TEST_ASSERT_FALSE(g.charging().has_value());
    t += STEP;
  }
}

void test_curve() {
  TEST_ASSERT_EQUAL_FLOAT(0, percentAt(2.9f));
  TEST_ASSERT_EQUAL_FLOAT(0, percentAt(3.30f));
  TEST_ASSERT_FLOAT_WITHIN(0.05f, 5, percentAt(3.45f));
  TEST_ASSERT_FLOAT_WITHIN(0.05f, 50, percentAt(3.83f));
  TEST_ASSERT_FLOAT_WITHIN(0.1f, 65, percentAt(3.895f));
  TEST_ASSERT_EQUAL_FLOAT(100, percentAt(4.15f));
  TEST_ASSERT_EQUAL_FLOAT(100, percentAt(4.3f));
}

void test_first_value_comes_at_once_in_steps_of_five() {
  Gauge g(false);
  TEST_ASSERT_EQUAL_STRING("", g.line().c_str());
  uint32_t t = 1000;
  hold(g, t, (Gauge::FIRST_SAMPLES - 1) * STEP, 3.86f);
  TEST_ASSERT_FALSE(g.percent().has_value());
  hold(g, t, STEP, 3.86f);
  TEST_ASSERT_EQUAL(60, *g.percent());  // 57.5
  TEST_ASSERT_FALSE(*g.charging());
  TEST_ASSERT_EQUAL_STRING("Display battery: 3.86 V, 60 %", g.line().c_str());
}

// Noise around an edge between two steps never flips it back and forth.
void test_steps_are_calm() {
  Gauge g(false);
  uint32_t t = 0;
  hold(g, t, 60000, 3.83f);
  TEST_ASSERT_EQUAL(50, *g.percent());
  int changes = 0, last = 50;
  for (int i = 0; i < 40; i++) {
    hold(g, t, 10000, i % 2 ? 3.836f : 3.844f);  // 51.5 and 53.5, the edge is 52.5
    if (*g.percent() != last) changes++;
    last = *g.percent();
  }
  TEST_ASSERT_EQUAL(0, changes);
  // It does follow a real change, down to the next steps, never up again.
  for (float v = 3.83f; v > 3.70f; v -= 0.002f) {
    hold(g, t, 10000, v);
    TEST_ASSERT_LESS_OR_EQUAL(last, *g.percent());
    last = *g.percent();
  }
  TEST_ASSERT_LESS_OR_EQUAL(30, last);
}

// The cable lifts the voltage: the old readings do not drag the new value.
void test_charging_starts_afresh() {
  Gauge g(false);
  uint32_t t = 0;
  hold(g, t, 60000, 3.83f);
  hold(g, t, 1900, 4.05f, true);
  TEST_ASSERT_FALSE(*g.charging());  // not held long enough yet
  hold(g, t, 1000, 4.05f, true);
  TEST_ASSERT_TRUE(*g.charging());
  TEST_ASSERT_EQUAL(90, *g.percent());
  TEST_ASSERT_EQUAL_STRING("Display battery: 4.05 V, 90 %, charging", g.line().c_str());
  hold(g, t, 3000, 3.83f, false);
  TEST_ASSERT_FALSE(*g.charging());
  TEST_ASSERT_EQUAL(50, *g.percent());
  // A blink of the signal is not a change.
  hold(g, t, STEP, 3.83f, true);
  hold(g, t, 5000, 3.83f, false);
  TEST_ASSERT_FALSE(*g.charging());
}

void test_charging_from_the_start() {
  Gauge g(false);
  uint32_t t = 0;
  hold(g, t, 1000, 4.05f, true);
  TEST_ASSERT_TRUE(*g.charging());
}

// The measured series over and over, for an hour: never a value.
void test_no_cell_never_shows_a_value() {
  Gauge g(true);
  uint32_t t = 0;
  for (int i = 0; i < 180; i++) noCell(g, t);
  TEST_ASSERT_TRUE(g.known());
  TEST_ASSERT_FALSE(g.present());
  TEST_ASSERT_EQUAL_STRING_LEN("Display battery: none, ", g.line().c_str(), 23);
}

void test_a_cell_is_known_after_two_still_spans() {
  Gauge g(true);
  uint32_t t = 0;
  hold(g, t, 15000, 3.92f);
  TEST_ASSERT_FALSE(g.known());
  TEST_ASSERT_FALSE(g.percent().has_value());
  TEST_ASSERT_EQUAL_STRING("Display battery: 3.92 V", g.line().c_str());
  hold(g, t, 6000, 3.92f);
  TEST_ASSERT_TRUE(g.present());
  TEST_ASSERT_EQUAL(70, *g.percent());
}

// One jump - the cable - makes one span loose, not two: the cell stays.
void test_one_jump_is_not_a_missing_cell() {
  Gauge g(true);
  uint32_t t = 0;
  hold(g, t, 25000, 3.80f);
  TEST_ASSERT_TRUE(g.present());
  hold(g, t, 60000, 4.10f, true);
  TEST_ASSERT_TRUE(g.present());
  TEST_ASSERT_TRUE(*g.charging());
}

// The cell taken out: the value goes. Put back: it returns.
void test_taken_out_and_put_back() {
  Gauge g(true);
  uint32_t t = 0;
  hold(g, t, 25000, 3.80f);
  TEST_ASSERT_TRUE(g.percent().has_value());
  for (int i = 0; i < 2; i++)
    for (const auto& s : NO_CELL) {
      if (s[0] <= 1023) g.sample(s[0] * 3.3f / 1023 * 3, s[1] == 0, t);
      t += STEP;
    }
  TEST_ASSERT_FALSE(g.percent().has_value());
  hold(g, t, 31000, 3.80f);
  TEST_ASSERT_TRUE(g.percent().has_value());
}

void test_across_the_wrap() {
  Gauge g(true);
  uint32_t t = 0xFFFFFFFFu - 12000;
  t -= t % STEP;
  hold(g, t, 25000, 3.83f);
  TEST_ASSERT_TRUE(t < 20000);
  TEST_ASSERT_EQUAL(50, *g.percent());
  TEST_ASSERT_FALSE(g.due(t - STEP + 10));
  TEST_ASSERT_TRUE(g.due(t));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_curve);
  RUN_TEST(test_first_value_comes_at_once_in_steps_of_five);
  RUN_TEST(test_steps_are_calm);
  RUN_TEST(test_charging_starts_afresh);
  RUN_TEST(test_charging_from_the_start);
  RUN_TEST(test_no_cell_never_shows_a_value);
  RUN_TEST(test_a_cell_is_known_after_two_still_spans);
  RUN_TEST(test_one_jump_is_not_a_missing_cell);
  RUN_TEST(test_taken_out_and_put_back);
  RUN_TEST(test_across_the_wrap);
  return UNITY_END();
}
