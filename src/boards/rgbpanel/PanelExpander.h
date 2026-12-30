#pragma once
#include <Wire.h>

// What the shared RGB-board firmware needs from a board's IO expander.
//
// On both Waveshare RGB boards the expander, not a GPIO, owns the backlight
// and the touch controller's reset line: a CH422G on the 4.3B, a CH32V003 on
// the 4". The chips speak different protocols but are asked the same few
// things, so main.cpp and Gt911.h see only this and each board's
// BoardProfile.h names the chip (using BoardExpander = ...).
class PanelExpander {
public:
  virtual ~PanelExpander() {}

  // Brings the expander up with every line in its power-on state. False when
  // the chip does not answer.
  virtual bool begin(TwoWire &wire) = 0;

  virtual bool setBacklight(bool on) = 0;

  // Whether the backlight lights at levels between off and full (DDF
  // feature `dimming`, designer docs/2026-12-02-device-name-and-commands.md).
  // The CH422G's is a line, the CH32V003's a PWM.
  virtual bool canDim() const { return false; }
  // 1-100 percent; a chip that cannot dim lights at full.
  virtual bool setBrightness(int percent) { return setBacklight(percent > 0); }

  // The touch controller's reset line: false holds it in reset, true
  // releases it.
  virtual bool setTouchReset(bool released) = 0;

  // Whether the expander owns the panel's reset line (the 4.3B's and the
  // 7"'s LCD_RST, #94).
  virtual bool hasPanelReset() const { return false; }
  // The panel dark and reset: the backlight (on the 4.3B also the panel's
  // DISP) off, the reset line pulsed, the time the panel wants before DISP
  // comes up again waited out. The caller restarts the RGB output and
  // lights the panel. False when there is no line or the chip did not answer.
  virtual bool resetPanel() { return false; }

  // Whether the board measures its own battery (DDF `deviceTopics`), and one
  // sample of it: the voltage, and whether the charger says it is charging.
  // False when a read failed.
  virtual bool canReadBattery() const { return false; }
  virtual bool readBattery(float &volts, bool &charging) { return false; }

  // The chip's name, for serial lines.
  virtual const char *name() const = 0;
};
