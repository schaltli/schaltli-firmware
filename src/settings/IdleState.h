#pragma once

// The night screen's state machine (designer docs/2026-12-06-night-screen.md,
// «Data model»), with no hardware in it: each board feeds it time, touches
// and commands and does what the Step says - switch the screen, light at
// the idle brightness, go dark, draw the screen saver, wake.
//
//   awake --(idle time, or `idle`)--> night (a screen lit) or dark
//   night --(24 h untouched, AMOLED only)--> saver
//   awake with «Never» --(24 h untouched, AMOLED only)--> saver
//   night, saver, dark --(touch, `display-on`)--> awake on the wake screen
//   any --(`display-off`)--> dark
//
// Times are millis(), compared as differences so the wrap after 49 days is
// harmless.

#include <stdint.h>

namespace idlestate {

enum class State : uint8_t { Awake, Night, Saver, Dark };

struct Config {
  uint32_t idleAfterMs = 15000;  // «Idle after»; 0: «Never»
  int nightIndex = -1;           // «Then»: a screen, or -1 for «Display off» (also a missing one)
  int wakeIndex = -1;            // «On wake»: a screen, or -1 for «Last screen»
  bool amoled = false;           // protects itself with the screen saver
  uint32_t saverAfterMs = 24UL * 3600UL * 1000UL;
};

enum class Kind : uint8_t {
  None,
  ShowNight,  // switch to `screen`, lit at the idle brightness
  GoDark,     // the light off (the PaperS3: nothing), the screen stays
  ShowSaver,  // black with the moving «Screen saver · touch to wake»
  Wake,       // normal brightness on `screen` (-1: stay); the wake mode only if fromDark
};

struct Step {
  Kind kind = Kind::None;
  int screen = -1;
  // Wake: the light was off, so the board's «Wake mode» applies.
  bool fromDark = false;
  // A touch that only woke: the board drops the rest of the gesture.
  bool swallow = false;
};

// The screen to boot on: «On wake» if chosen, else the project's start.
inline int bootScreen(const Config& c, int projectStart) { return c.wakeIndex >= 0 ? c.wakeIndex : projectStart; }

class IdleState {
 public:
  explicit IdleState(const Config& c = Config()) : config_(c) {}

  // New settings: the state stays, the next transition uses them.
  void configure(const Config& c) { config_ = c; }
  const Config& config() const { return config_; }

  void start(uint32_t now) {
    state_ = State::Awake;
    lastTouch_ = now;
    before_ = -1;
  }

  // Activity the board counts itself (lastHumanInputMs: a key, the ring, a
  // question answered) - the idle time runs from the latest. Only awake:
  // asleep, only a touch counts, and that wakes.
  void touchedAt(uint32_t at) {
    if (state_ == State::Awake) lastTouch_ = at;
  }

  State state() const { return state_; }
  // The panel is lit (awake, night, saver) - what the display state says.
  bool lit() const { return state_ != State::Dark; }

  // The loop, with the screen shown now.
  Step tick(uint32_t now, int current) {
    const uint32_t untouched = now - lastTouch_;
    if (state_ == State::Awake) {
      if (config_.idleAfterMs > 0 && untouched >= config_.idleAfterMs) return idle(current);
      if (config_.idleAfterMs == 0 && config_.amoled && untouched >= config_.saverAfterMs) return saver(current);
    } else if (state_ == State::Night) {
      if (config_.amoled && untouched >= config_.saverAfterMs) return saver(-1);
    }
    return Step();
  }

  // A finger (or the knob's ring). Awake: activity. Otherwise: wakes only.
  Step touch(uint32_t now, int current) {
    lastTouch_ = now;
    if (state_ == State::Awake) return Step();
    Step s = wake(current);
    s.swallow = true;
    return s;
  }

  // The command `idle`: «Then» at once.
  Step idleNow(uint32_t now, int current) {
    (void)now;
    if (state_ == State::Awake) return idle(current);
    if (state_ == State::Dark && config_.nightIndex >= 0) {
      state_ = State::Night;
      Step s;
      s.kind = Kind::ShowNight;
      s.screen = config_.nightIndex;
      return s;
    }
    return Step();
  }

  // `display-off`: dark from anywhere.
  Step displayOff(uint32_t now) {
    (void)now;
    if (state_ == State::Dark) return Step();
    state_ = State::Dark;
    Step s;
    s.kind = Kind::GoDark;
    return s;
  }

  // `display-on`: as a touch, nothing to swallow.
  Step displayOn(uint32_t now, int current) {
    lastTouch_ = now;
    if (state_ == State::Awake) return Step();
    return wake(current);
  }

 private:
  Step idle(int current) {
    before_ = current;
    Step s;
    if (config_.nightIndex >= 0) {
      state_ = State::Night;
      s.kind = Kind::ShowNight;
      s.screen = config_.nightIndex;
    } else {
      state_ = State::Dark;
      s.kind = Kind::GoDark;
    }
    return s;
  }

  Step saver(int current) {
    if (state_ == State::Awake) before_ = current;
    state_ = State::Saver;
    Step s;
    s.kind = Kind::ShowSaver;
    return s;
  }

  Step wake(int current) {
    Step s;
    s.kind = Kind::Wake;
    s.fromDark = state_ == State::Dark;
    // «Last screen»: back to the screen before only while the night screen
    // is still what shows. Dark leaves the screen as it is, so a screen
    // switched to meanwhile (over HTTP, a command) is where it wakes.
    const bool onNight = config_.nightIndex >= 0 && current == config_.nightIndex;
    s.screen = config_.wakeIndex >= 0 ? config_.wakeIndex : (onNight && before_ >= 0 ? before_ : current);
    state_ = State::Awake;
    return s;
  }

  Config config_;
  State state_ = State::Awake;
  uint32_t lastTouch_ = 0;
  int before_ = -1;  // the screen shown when it went idle: «Last screen»
};

}  // namespace idlestate
