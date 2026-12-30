#pragma once
// The display's own battery (designer docs/2026-12-29-device-battery.md, #97):
// from voltage samples to the two values a project can read - percent and
// charging - and to the settings' line. One piece of code for every board
// that can measure; a board only hands in its samples. Pure C++, tested on
// the PC (test/test_battery_gauge).
//
// Percent from the voltage alone is an estimate, so it is kept calm: the mean
// of the last six readings of ten seconds each, shown in steps of five, a step
// left only when the estimate is well past its edge. A cable plugged in or
// pulled lifts or drops the voltage at once: the readings start afresh then.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

namespace battery {

inline constexpr const char* PERCENT_TOPIC = "device/battery";
inline constexpr const char* CHARGING_TOPIC = "device/charging";

// Percent of an ordinary lithium cell at a voltage, straight between these
// points. Starting values, not measured on ours (the spec's decision 10).
inline float percentAt(float volts) {
  static const struct {
    float v;
    float percent;
  } CURVE[] = {{3.30f, 0},  {3.60f, 10}, {3.70f, 20}, {3.75f, 30}, {3.79f, 40}, {3.83f, 50},
               {3.87f, 60}, {3.92f, 70}, {3.97f, 80}, {4.05f, 90}, {4.15f, 100}};
  const int n = sizeof CURVE / sizeof CURVE[0];
  if (volts <= CURVE[0].v) return 0;
  for (int i = 1; i < n; i++) {
    if (volts > CURVE[i].v) continue;
    const float t = (volts - CURVE[i - 1].v) / (CURVE[i].v - CURVE[i - 1].v);
    return CURVE[i - 1].percent + t * (CURVE[i].percent - CURVE[i - 1].percent);
  }
  return 100;
}

class Gauge {
public:
  static const uint32_t SAMPLE_MS = 50;
  static const uint32_t SPAN_MS = 10000;
  static const int READINGS = 6;
  // A first value after this many samples, not after a whole span.
  static const int FIRST_SAMPLES = 8;
  // The charger's signal has to hold this long: with no cell on the 4" it
  // goes away for some 5 ms every few seconds.
  static const uint32_t CHARGING_HOLD_MS = 2000;
  // With no cell the 4"'s charger keeps swinging the empty connector by 0.4 V
  // and more in ten seconds (measured 2026-12-29); a cell holds it still.
  static constexpr float LOOSE_SWING_V = 0.2f;

  // `mustProve`: this board's connector can be empty, so a battery counts
  // only once the voltage has held still. Else there always is one.
  explicit Gauge(bool mustProve) : mustProve_(mustProve) { reset(); }

  // Whether the next sample is due. Unsigned differences: right across the
  // wrap of millis().
  bool due(uint32_t now) const { return !sampled_ || now - lastSampleMs_ >= SAMPLE_MS; }

  void sample(float volts, bool charging, uint32_t now) {
    // The first sample says at once whether it charges.
    if (!sampled_) {
      charging_ = pendingCharging_ = charging;
      spanStartMs_ = pendingSinceMs_ = now;
    }
    sampled_ = true;
    lastSampleMs_ = now;
    volts_ = volts;

    if (charging != pendingCharging_) {
      pendingCharging_ = charging;
      pendingSinceMs_ = now;
    } else if (charging != charging_ && now - pendingSinceMs_ >= CHARGING_HOLD_MS) {
      charging_ = charging;
      startAfresh();
    }

    low_ = std::min(low_, volts);
    high_ = std::max(high_, volts);
    sum_ += volts;
    count_++;
    // The first value of a fresh start: early, and the span goes on.
    if (readings_ == 0 && count_ == FIRST_SAMPLES) show(percentAt((float)(sum_ / count_)));
    if (now - spanStartMs_ >= SPAN_MS) {
      judge(high_ - low_ >= LOOSE_SWING_V);
      if (count_ >= FIRST_SAMPLES) keep((float)(sum_ / count_));
      spanStartMs_ = now;
      low_ = NONE_LOW;
      high_ = -NONE_LOW;
      sum_ = 0;
      count_ = 0;
    }
  }

  // Unknown (nothing, yet) and none are both «no value»; the settings' line
  // tells them apart.
  bool known() const { return !mustProve_ || verdict_ != Verdict::Unknown; }
  bool present() const { return !mustProve_ || verdict_ == Verdict::Present; }
  std::optional<int> percent() const { return present() && shown_ >= 0 ? std::optional<int>(shown_) : std::nullopt; }
  std::optional<bool> charging() const { return percent() ? std::optional<bool>(charging_) : std::nullopt; }

  // For the settings' main page, a photo when something is wrong. Empty
  // before the first sample.
  std::string line() const {
    if (!sampled_) return "";
    char buf[64];
    if (known() && !present()) snprintf(buf, sizeof buf, "Display battery: none, %.2f V", volts_);
    else if (!percent()) snprintf(buf, sizeof buf, "Display battery: %.2f V", volts_);
    else snprintf(buf, sizeof buf, "Display battery: %.2f V, %d %%%s", volts_, shown_, charging_ ? ", charging" : "");
    return buf;
  }

  void reset() {
    sampled_ = false;
    charging_ = pendingCharging_ = false;
    verdict_ = Verdict::Unknown;
    lastLoose_ = -1;
    volts_ = 0;
    low_ = NONE_LOW;
    high_ = -NONE_LOW;
    startAfresh();
  }

private:
  enum class Verdict { Unknown, Present, Absent };
  static constexpr float NONE_LOW = 1e9f;

  // Two spans in a row that say the same: a cable plugged in is a jump too,
  // and makes one span loose.
  void judge(bool loose) {
    if (lastLoose_ == (loose ? 1 : 0)) verdict_ = loose ? Verdict::Absent : Verdict::Present;
    lastLoose_ = loose ? 1 : 0;
  }

  void startAfresh() {
    readings_ = next_ = 0;
    sum_ = 0;
    count_ = 0;
    shown_ = -1;
  }

  void keep(float volts) {
    kept_[next_] = volts;
    next_ = (next_ + 1) % READINGS;
    readings_ = std::min(readings_ + 1, (int)READINGS);
    float total = 0;
    for (int i = 0; i < readings_; i++) total += kept_[i];
    show(percentAt(total / readings_));
  }

  void show(float estimate) {
    if (shown_ < 0 || std::fabs(estimate - shown_) >= 3.5f) shown_ = (int)std::lround(estimate / 5.0f) * 5;
  }

  const bool mustProve_;
  bool sampled_ = false;
  uint32_t lastSampleMs_ = 0, spanStartMs_ = 0, pendingSinceMs_ = 0;
  float volts_ = 0, low_ = NONE_LOW, high_ = -NONE_LOW;
  double sum_ = 0;
  int count_ = 0;
  bool charging_ = false, pendingCharging_ = false;
  Verdict verdict_ = Verdict::Unknown;
  int lastLoose_ = -1;  // the span before: -1 none yet
  float kept_[READINGS] = {};
  int readings_ = 0, next_ = 0, shown_ = -1;
};

}  // namespace battery
