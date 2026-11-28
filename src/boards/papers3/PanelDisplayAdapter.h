#pragma once
#include <Arduino.h>
#include <U8g2_for_Adafruit_GFX.h>
#include "EpdPanel.h"
#include "../../interfaces/IDisplay.h"
#include "../../ClippedCanvas16.h"

// IDisplay for this board's own status text: the countdown while the setup
// hold is being recognised, a damaged file system, a firmware update under
// way. It drew the access point's setup screen and its QR code too, until
// the access point went (2026-11-28, designer
// docs/2026-11-18-device-settings.md decision 1).
//
// Same split as the 4.3B's adapter of the same name, and for the same
// reason: it draws into the canvas the project renderer uses and pushes
// that, so the panel is only ever updated from one place. This is throwaway
// setup UI with no designer-side counterpart, so it deliberately does NOT go
// through ColorScreenRenderer's pixel-exact BDF pipeline, which exists to
// match the designer and has nothing to match here.
//
// Black on white, unlike the 4.3B's white on black. Not a style choice: an
// e-ink panel at rest is white, and a full-bleed black fill is both the
// slowest thing it can draw and the one that leaves the worst trace behind.
class PanelDisplayAdapter : public IDisplay {
public:
  PanelDisplayAdapter(ClippedCanvas16 &canvas, EpdPanel &panel, int16_t w, int16_t h)
      : canvas_(&canvas), panel_(panel), width_(w), height_(h)
  {
    u8g2_.begin(*canvas_);
  }

  void showLines(std::initializer_list<String> lines) override
  {
    canvas_->fillRect(0, 0, width_, height_, BACKGROUND);
    u8g2_.setFont(u8g2_font_fur35_tf);
    // AFTER setFont(), never before. u8g2_SetFont() silently resets the mode
    // to solid/opaque whenever the font actually changes, so a one-time
    // setFontMode(1) in the constructor holds only until the first
    // setFont() call - which is every call of this method.
    //
    // In solid mode each glyph's whole bounding box is filled with the
    // background colour before the ink is drawn. The 4.3B has carried this
    // same ordering since it was written and nothing showed, because its
    // setup screens are white on black and u8g2's unset background colour is
    // black too. Flip to black on white, as an e-ink panel wants, and every
    // letter gets a black box behind it. Seen on the real PaperS3 on
    // 2026-09-13; the same bug is recorded in the e-paper firmware's
    // ScreenRenderer from 2026-07-20, where it turned a transparent text box
    // into a solid white block.
    u8g2_.setFontMode(1);
    u8g2_.setForegroundColor(FOREGROUND);
    // Belt and braces: if some future font change resets the mode again,
    // filling with the panel's own background is invisible rather than ugly.
    u8g2_.setBackgroundColor(BACKGROUND);

    // Vertically centred as a block, so one line does not sit at the top of
    // an empty panel and four lines do not run off the bottom.
    const int16_t lineHeight = 52;
    const int16_t total = (int16_t)(lines.size() * lineHeight);
    int16_t y = (int16_t)((height_ - total) / 2 + 37); // +ascent to baseline

    for (const String &line : lines)
    {
      const int16_t textWidth = (int16_t)u8g2_.getUTF8Width(line.c_str());
      u8g2_.setCursor((int16_t)((width_ - textWidth) / 2), y);
      u8g2_.print(line);
      y += lineHeight;
    }
    present(true);
  }

  // The setup hold's countdown: a box in the middle of whatever the canvas
  // already shows, painted partially.
  //
  // Not a full screen like the 4.3B's, and not through showLines(), because
  // on e-ink both ways of replacing the whole picture cost something the
  // person holding cannot want: a clean paint flashes the panel black and
  // white a moment into the hold, a partial one leaves the project's ghost
  // under the text. A box over the project changes only its own pixels, and
  // from one second to the next only the digit. Chosen on 2026-09-15 by the
  // user, after holding this board for ten seconds with nothing on the glass
  // and concluding the gesture did not work.
  //
  // Same words as the 4.3B's countdown, so the two boards say the same thing.
  // The caller puts the project back when the hold ends.
  void showHoldCountdown(int secondsLeft)
  {
    const int16_t boxW = 600;
    const int16_t boxH = 220;
    const int16_t boxX = (int16_t)((width_ - boxW) / 2);
    const int16_t boxY = (int16_t)((height_ - boxH) / 2);
    const int16_t border = 4;
    canvas_->fillRect(boxX, boxY, boxW, boxH, FOREGROUND);
    canvas_->fillRect((int16_t)(boxX + border), (int16_t)(boxY + border), (int16_t)(boxW - 2 * border),
                      (int16_t)(boxH - 2 * border), BACKGROUND);

    const String first = "Settings in " + String(secondsLeft) + " s";
    const String second = "Let go to cancel";
    selectFont(0); // fur42
    u8g2_.setCursor((int16_t)(boxX + (boxW - (int16_t)u8g2_.getUTF8Width(first.c_str())) / 2),
                    (int16_t)(boxY + 95));
    u8g2_.print(first);
    selectFont(3); // fur25
    u8g2_.setCursor((int16_t)(boxX + (boxW - (int16_t)u8g2_.getUTF8Width(second.c_str())) / 2),
                    (int16_t)(boxY + 165));
    u8g2_.print(second);

    present(false);
  }

  void setCanvas(ClippedCanvas16 &canvas)
  {
    canvas_ = &canvas;
    u8g2_.begin(*canvas_);
  }

  void clear() override
  {
    canvas_->fillRect(0, 0, width_, height_, BACKGROUND);
    present(true);
  }

private:
  // A screen of text replaces everything, so it is worth a clean paint -
  // and they are rare enough that the second it costs does not matter. The
  // hold's countdown is not: it changes a digit a second over the project.
  void present(bool clean)
  {
    if (clean) panel_.forceFullNext();
    panel_.blit(canvas_->getBuffer());
  }

  void selectFont(int index)
  {
    static const uint8_t *const FONTS[FONT_COUNT] = {u8g2_font_fur42_tf, u8g2_font_fur35_tf,
                                                     u8g2_font_fur30_tf, u8g2_font_fur25_tf,
                                                     u8g2_font_fur20_tf, u8g2_font_fur17_tf};
    u8g2_.setFont(FONTS[index]);
    // After setFont(), for the reason showLines() gives.
    u8g2_.setFontMode(1);
    u8g2_.setForegroundColor(FOREGROUND);
    u8g2_.setBackgroundColor(BACKGROUND);
  }

  static const int FONT_COUNT = 6;

  static const uint16_t BACKGROUND = 0xFFFF;
  static const uint16_t FOREGROUND = 0x0000;

  ClippedCanvas16 *canvas_;
  EpdPanel &panel_;
  U8G2_FOR_ADAFRUIT_GFX u8g2_;
  int16_t width_;
  int16_t height_;
};
