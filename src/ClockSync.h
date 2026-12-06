#pragma once
// The board's clock (schaltli-designer docs/2026-12-06-clock.md, device
// contract «The clock»). A board has no clock of its own: it follows
// `schaltli/clock` - an RFC 3339 string with the offset to local time,
// written every minute by the VanPi bridge, the recorder or any other
// source, not retained - and runs on from the last message on the 64-bit
// esp_timer (millis() wraps after 49 days). After every connect it asks on
// `schaltli/clock/get`, so a source that answers sets it at once.
//
// Without a message since the start the board has no time and a Clock
// shows that (no hands, «--:--»). Once set it runs on until the next
// restart; every message corrects it, a step back included (decided
// 2026-12-06).
//
// For the HIL: /api/debug?set=clock describes it; clock=pin:<payload> sets
// it and ignores the broker until clock=unpin; clock=none pins «no time»;
// clock=ask asks again as after a connect. Parallel lanes share one
// broker, so a test pins what it checks.

#include <Arduino.h>
#include <esp_timer.h>

#include "DeviceInfo.h"
#include "MqttClient.h"
#include "project/ClockTime.h"
#include "project/ProjectTypes.h"

class ClockSync {
 public:
  explicit ClockSync(MqttClient& client) : client_(client) {}

  static String timeTopic() { return String(TOPIC_PREFIX) + "/clock"; }
  static String askTopic() { return String(TOPIC_PREFIX) + "/clock/get"; }

  // Once, before the first connect: the client replays it on every reconnect.
  void subscribe() { client_.subscribe(timeTopic()); }

  // From the message callback; true when the topic was the clock's.
  bool onMessage(const String& topic, const String& payload) {
    if (topic != timeTopic()) return false;
    received_++;
    if (pinned_) return true;
    clocktime::Parsed p;
    if (clocktime::parse(payload.c_str(), p)) {
      clock_.set(p, monoMs());
      changed_ = true;
    } else {
      dropped_++;
    }
    return true;
  }

  // From loop(): asks after each new connection (publishing from inside the
  // message or connect callback corrupts PubSubClient's shared buffer).
  void service() {
    const uint32_t connects = client_.connectCount();
    if (connects != seenConnects_ && client_.isConnected()) {
      seenConnects_ = connects;
      askNow_ = true;
    }
    if (askNow_ && client_.isConnected()) {
      askNow_ = false;
      if (client_.publish(askTopic(), "", false)) asked_++;
    }
  }

  // Local seconds now; false without a time.
  bool now(int64_t& local) const { return clock_.now(monoMs(), local); }
  bool hasTime() const { return clock_.has(); }

  // True once after the time was set from outside (a message or a pin): a
  // Clock on screen redraws.
  bool takeChanged() {
    const bool c = changed_;
    changed_ = false;
    return c;
  }

  // The Clocks among `objects` (a screen's, top level) that must be drawn
  // again now (§2.17): one with seconds each second, the others when the
  // minute turns, every one when the time was set or lost. Each one's box
  // goes to `redraw`; true when there was any. Call from loop().
  template <class F>
  bool due(const std::vector<ScreenObject>& objects, F redraw) {
    int64_t local = 0;
    const bool has = now(local);
    const bool changed = takeChanged();
    const int64_t sec = has ? local : -1;
    if (sec == lastSec_ && !changed) return flipping(objects, redraw);
    const bool minute = sec < 0 || lastSec_ < 0 || sec / 60 != lastSec_ / 60;
    lastSec_ = sec;
    bool any = false;
    for (const ScreenObject& o : objects) {
      if (o.type != "clock" || !o.clock.on) continue;
      if (!changed && !minute && !(o.clock.seconds && seconds_)) continue;
      redraw(o.x, o.y, o.width, o.height);
      any = true;
      for (const ClockText& t : o.clock.texts)
        if (t.flip && flipFrames_) flipFrom_ = monoMs();
    }
    return any;
  }

  // Flip cards keep changing for flipraster::MS after a redraw: their cards
  // only, a frame's time apart (§2.17, «transition»).
  template <class F>
  bool flipping(const std::vector<ScreenObject>& objects, F redraw) {
    if (flipFrom_ < 0) return false;
    const int64_t now = monoMs();
    if (now - flipFrom_ > flipraster::MS + 60) {
      flipFrom_ = -1;
      return false;
    }
    if (now - lastFlipMs_ < flipraster::MS / flipraster::FRAMES) return false;
    lastFlipMs_ = now;
    bool any = false;
    for (const ScreenObject& o : objects) {
      if (o.type != "clock" || !o.clock.on) continue;
      for (const ClockText& t : o.clock.texts) {
        if (!t.flip) continue;
        redraw(o.x + t.card.x, o.y + t.card.y, t.card.w, t.card.h);
        any = true;
      }
    }
    return any;
  }

  // E-paper: no frames, a card switches at once (§2.17).
  void setFlipFrames(bool on) { flipFrames_ = on; }
  // E-paper: a redraw a minute, never a second (§2.17).
  void setSeconds(bool on) { seconds_ = on; }

  // The test interface's ?set=clock...; empty when `arg` is not the clock's.
  String debug(const String& arg) {
    if (arg == "clock=unpin") {
      pinned_ = false;
    } else if (arg == "clock=none") {
      pinned_ = true;
      clock_.clear();
      changed_ = true;
    } else if (arg.startsWith("clock=pin:")) {
      clocktime::Parsed p;
      if (!clocktime::parse(arg.substring(10).c_str(), p)) return String("{\"error\":\"not a clock payload\"}");
      pinned_ = true;
      clock_.set(p, monoMs());
      changed_ = true;
    } else if (arg == "clock=ask") {
      askNow_ = true;
    } else if (arg != "clock") {
      return String();
    }
    return describe();
  }

  String describe() const {
    String out = "{\"has\":";
    out += clock_.has() ? "true" : "false";
    int64_t local = 0;
    if (clock_.now(monoMs(), local)) {
      const clocktime::Fields f = clocktime::fields(local);
      char b[24];
      snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d", f.year, f.month, f.day, f.hour, f.minute, f.second);
      out += ",\"local\":\"";
      out += b;
      out += "\"";
    }
    out += ",\"pinned\":";
    out += pinned_ ? "true" : "false";
    out += ",\"received\":" + String(received_) + ",\"dropped\":" + String(dropped_) + ",\"asked\":" + String(asked_) + "}";
    return out;
  }

 private:
  static int64_t monoMs() { return esp_timer_get_time() / 1000; }

  MqttClient& client_;
  clocktime::Clock clock_;
  uint32_t seenConnects_ = 0;
  bool askNow_ = false;
  bool changed_ = false;
  bool pinned_ = false;
  uint32_t received_ = 0, dropped_ = 0, asked_ = 0;
  int64_t lastSec_ = -1;
  int64_t flipFrom_ = -1;
  int64_t lastFlipMs_ = 0;
  bool flipFrames_ = true;
  bool seconds_ = true;
};
