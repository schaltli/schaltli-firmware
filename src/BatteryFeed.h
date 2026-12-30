#pragma once
#include <Arduino.h>
#include <functional>
#include <optional>

#include "BatteryGauge.h"
#include "project/ProjectLoader.h"

// The display's own battery on a board: reads it, and keeps the project's two
// device topics (designer contract 2.18) at what it is. They are compared
// with the project rather than sent when they change, so a deploy, a reload
// and a battery taken out need no case of their own.
//
// POST /api/battery puts made-up values in the place of the measured ones, so
// that a test needs no battery (contract §6).
class BatteryFeed {
public:
  // One sample: false where the read failed, which is then left out.
  using Read = std::function<bool(float &volts, bool &charging)>;
  // A value for a topic of the project, or none any more.
  using Apply = std::function<void(const String &topic, const std::optional<String> &value)>;

  // `mustProve`: the connector can be empty (BatteryGauge.h).
  BatteryFeed(bool mustProve, Read read) : measured_(mustProve), madeUp_(false), read_(read) {}

  void tick(const ProjectLoader &loader, const Apply &apply)
  {
    const uint32_t now = millis();
    float volts = 0;
    bool charging = false;
    if (source_ == Source::MadeUp)
    {
      if (madeUp_.due(now)) madeUp_.sample(madeUpVolts_, madeUpCharging_, now);
    }
    else if (source_ == Source::Measured && measured_.due(now) && now - triedMs_ >= battery::Gauge::SAMPLE_MS)
    {
      triedMs_ = now;
      const uint32_t t0 = micros();
      if (read_(volts, charging)) measured_.sample(volts, charging, now);
      else failed_++;
      worstReadUs_ = max(worstReadUs_, (uint32_t)(micros() - t0));
    }

    if (now - comparedMs_ < 100 || !loader.isLoaded()) return;
    comparedMs_ = now;
    for (const auto &topic : loader.getProject().topics)
    {
      if (!topic.device) continue;
      const std::optional<String> value = valueOf(topic.topic);
      if (value ? topic.arrived && topic.currentValue == *value : !topic.arrived) continue;
      // One a pass: `apply` changes the list this goes through.
      const String name = topic.topic;
      apply(name, value);
      return;
    }
  }

  // Volts empty: no battery. `measured`: back to the real one.
  void pretend(bool measured, const String &volts, bool charging)
  {
    madeUp_.reset();
    madeUpVolts_ = volts.toFloat();
    madeUpCharging_ = charging;
    source_ = measured ? Source::Measured : volts.isEmpty() ? Source::None : Source::MadeUp;
  }

  // The settings' line (DeviceUi.h Status::battery).
  std::string line() const
  {
    return source_ == Source::Measured ? measured_.line() : source_ == Source::MadeUp ? madeUp_.line() : "Display battery: none";
  }

  // For /api/debug: hil/device-battery.js reads it.
  String debugLine() const
  {
    return String("battery: ") + line().c_str() + (source_ == Source::Measured ? "" : " (made up)") + ", measured «" +
           measured_.line().c_str() + "», reads failed " + String(failed_) + ", worst " + String(worstReadUs_) + " us\n";
  }

private:
  enum class Source { Measured, MadeUp, None };

  std::optional<String> valueOf(const String &topic) const
  {
    if (source_ == Source::None) return std::nullopt;
    const battery::Gauge &gauge = source_ == Source::MadeUp ? madeUp_ : measured_;
    if (topic == battery::PERCENT_TOPIC)
    {
      const auto percent = gauge.percent();
      return percent ? std::optional<String>(String(*percent)) : std::nullopt;
    }
    if (topic == battery::CHARGING_TOPIC)
    {
      const auto charging = gauge.charging();
      return charging ? std::optional<String>(*charging ? "true" : "false") : std::nullopt;
    }
    return std::nullopt;  // one this firmware does not know
  }

  battery::Gauge measured_, madeUp_;
  Read read_;
  Source source_ = Source::Measured;
  float madeUpVolts_ = 0;
  bool madeUpCharging_ = false;
  uint32_t triedMs_ = 0, comparedMs_ = 0, failed_ = 0, worstReadUs_ = 0;
};
