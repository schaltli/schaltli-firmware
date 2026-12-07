#pragma once
#include <Arduino.h>
#include <functional>
#include "ClippedCanvas16.h"

// The test interface switched over USB (DeviceSettings.h): one line on the
// serial port, 115200 baud -
//
//   hil-on <password>   on, with that password, then a restart
//   hil-off             off, then a restart
//   hil?                says whether it is on
//   hil-diag            WiFi, memory and whatever the board adds (setDiag)
//   hil-tap x y         a finger down and up again, 100 ms later
//   hil-hold x y ms     a finger held that long
//   hil-touch x1 y1 ... up to five fingers, held until hil-release
//   hil-release         every finger up
//   hil-ui              what the device settings show, as JSON (setUi)
//   hil-turn n          the ring turned n detents, right for n > 0 (setTurn)
//   hil-press           the ring's key pressed (setPress)
//   hil-snap            what the screen shows, row by row (setFrame)
//   hil-snap-rows a b   rows a to b of that same picture again
//
// The touch lines need no password and no test interface switched on
// (designer docs/2026-11-18-device-settings.md, tests): whoever is on USB
// can flash the device anyway, or switch the test interface on with a
// password of their own. A tap meets a PIN pad as a finger does. They are
// how HIL drives a first setup, before the device has a network.
//
// hil-diag answers while the network does not: the loop keeps running when
// a board loses its network, so this is how to look at it then.
//
// The only way to switch the test interface on (designer
// docs/2026-11-18-device-settings.md decision 15): USB needs the device in
// someone's hands, and the bench's boards hang on it anyway
// (hil/test-interface.js in the designer repo).
class TestInterfaceSwitch {
public:
  // From loop(). Reads what has arrived, never waits.
  void service();

  // A line of the board's own for hil-diag - its MQTT state, say.
  void setDiag(std::function<String()> diag) { diag_ = diag; }

  // Where the touch lines go: the fingers (1 to MAX_FINGERS) and whether
  // they are down. Called again every TOUCH_REFRESH_MS while they are held,
  // so a board's injection window never runs out under a long press.
  static const uint8_t MAX_FINGERS = 5;
  static const unsigned long TOUCH_REFRESH_MS = 300;
  using TouchFn = std::function<void(const int16_t *xs, const int16_t *ys, uint8_t n, bool down)>;
  void setTouch(TouchFn touch) { touch_ = touch; }

  // What hil-ui prints: the open settings page (deviceui::describe), or ""
  // when none is open. Answers with no network, as hil-diag does.
  void setUi(std::function<String()> ui) { ui_ = ui; }

  // Where hil-turn and hil-press go, on a board with a ring or a key: as
  // the hardware's detents and press would, wake and all.
  void setTurn(std::function<void(int detents)> turn) { turn_ = turn; }
  void setPress(std::function<void()> press) { press_ = press; }

  // What hil-snap reads: the canvas being shown, or null when there is none
  // yet. A function, not the canvas, because a board that swaps canvases
  // for its transitions would otherwise read the one that just left.
  //
  // hil-snap is /snapshot.bmp for a device with no network: how a first
  // setup is filmed and checked from an erased chip on (designer
  // docs/video/installation-drehbuch.md, 2026-12-07). No password, as the
  // touch lines: whoever holds the cable sees the glass anyway. It answers
  //
  //   [hil] snap <width> <height> copy|live
  //   [hil] px <y> <crc32> <row>        one line a row, top first
  //   [hil] snap end
  //
  // where <row> is the row's RGB565 pixels, little-endian, in base64, and
  // <crc32> the zlib CRC-32 of those bytes in eight hex digits. A line per
  // row with its own check, because a byte goes missing on the S3's own USB
  // now and then: the reader keeps the rows whose check holds and asks for
  // the others with hil-snap-rows, which answers «[hil] snap rows <a> <b>
  // copy|live», the rows, «[hil] snap end».
  //
  // «copy»: hil-snap copied the canvas into PSRAM first and hil-snap-rows
  // sends from that copy, so rows asked for again belong to the same
  // picture even if the screen has moved on (a cursor blinks). «live»: no
  // PSRAM for a copy (the knob), the rows come from the canvas as it is, and
  // a reader asks for the whole picture again instead. «[hil] snap none»
  // when there is no canvas. The loop stands still while it is sent, some
  // three seconds for 480 x 480.
  void setFrame(std::function<const ClippedCanvas16 *()> frame) { frame_ = frame; }

private:
  void run(const String &line);
  void serviceTouch();
  void down(uint8_t n, unsigned long liftAt);
  void up();
  String line_;
  std::function<String()> diag_;
  TouchFn touch_;
  std::function<String()> ui_;
  std::function<void(int)> turn_;
  std::function<void()> press_;
  std::function<const ClippedCanvas16 *()> frame_;
  void snap(int from, int to);  // from < 0: a new picture, all rows
  uint16_t *frozen_ = nullptr;  // hil-snap's copy, in PSRAM
  int frozenW_ = 0, frozenH_ = 0;
  int16_t xs_[MAX_FINGERS] = {0};
  int16_t ys_[MAX_FINGERS] = {0};
  uint8_t fingers_ = 0;        // 0: none down
  unsigned long liftAt_ = 0;   // 0: held until hil-release
  unsigned long refreshAt_ = 0;
};
