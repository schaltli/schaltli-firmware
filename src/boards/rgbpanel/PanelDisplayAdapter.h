#pragma once
#include <Arduino.h>
#include <U8g2_for_Adafruit_GFX.h>
#include "RgbPanel.h"
#include "../../interfaces/IDisplay.h"
#include "../../ClippedCanvas16.h"

// IDisplay for this board's own status text: the countdown while the setup
// hold is being recognised, a firmware update under way.
//
// Draws into the same canvas the project renderer uses and pushes it to the
// panel, rather than writing to the display directly. Two reasons: the panel
// is only ever updated from one place, so there is no ordering question
// between setup text and a rendered screen; and it is the same split the
// knob makes with CanvasDisplayAdapter, for the same reason recorded there -
// this is throwaway setup UI with no designer-side counterpart, so it
// deliberately does NOT go through ColorScreenRenderer's pixel-exact BDF
// pipeline, which exists to match the designer and has nothing to match here.
//
// It does use the DDF's large font, though, because setup text is read at
// the same distance as everything else and 2.8mm was the problem this
// board's font work set out to fix.
//
// It drew the access point's setup screen too, a WIFI: QR code beside its
// text, until the access point went (2026-11-28, designer
// docs/2026-11-18-device-settings.md decision 1); the device settings
// (settings/DeviceUi.h) draw their own pages.
class PanelDisplayAdapter : public IDisplay {
public:
  PanelDisplayAdapter(ClippedCanvas16 &canvas, RgbPanel &panel, int16_t w, int16_t h)
      : canvas_(&canvas), panel_(panel), width_(w), height_(h)
  {
    u8g2_.begin(*canvas_);
  }

  void showLines(std::initializer_list<String> lines) override
  {
    canvas_->fillRect(0, 0, width_, height_, BACKGROUND);
    u8g2_.setFont(u8g2_font_fur35_tf);
    // AFTER setFont(), never before - u8g2_SetFont() silently resets the
    // mode to solid/opaque on a font change, so the constructor's one-time
    // setFontMode(1) never survived to here.
    //
    // Nothing ever showed on this board: in solid mode each glyph's box is
    // filled with u8g2's own background colour, which is black because
    // nobody set it, and these screens are white on black. The PaperS3
    // inherited this file, flipped to black on white as an e-ink panel
    // wants, and every letter came out in a black box (2026-09-13). Fixed
    // here too rather than only there, because the next board to copy this
    // adapter should not inherit a trap that happens to be invisible.
    u8g2_.setFontMode(1);
    u8g2_.setForegroundColor(FOREGROUND);
    u8g2_.setBackgroundColor(BACKGROUND);

    // Vertically centred as a block, so one line does not sit at the top of
    // an empty panel and four lines do not run off the bottom.
    int16_t lineHeight = 52;
    int16_t ascent = 37;
    // A line wider than the panel takes the next smaller font for all of
    // them: on the 4"'s 480 «loslassen zum Abbrechen» under the setup hold's
    // countdown lost both ends at fur35 (2026-10-31). Where fur35 fits - the
    // 4.3B, every line it shows - nothing here changes.
    int16_t widest = 0;
    for (const String &line : lines) widest = (int16_t)max((int)widest, (int)u8g2_.getUTF8Width(line.c_str()));
    if (widest > width_ - 2 * MARGIN)
    {
      for (int i = 1; i < FONT_COUNT; i++)
      {
        selectFont(i);
        widest = 0;
        for (const String &line : lines) widest = (int16_t)max((int)widest, (int)u8g2_.getUTF8Width(line.c_str()));
        if (widest <= width_ - 2 * MARGIN) break;
      }
      lineHeight = currentLineHeight();
      ascent = (int16_t)u8g2_.getFontAscent();
    }
    const int16_t total = (int16_t)(lines.size() * lineHeight);
    int16_t y = (int16_t)((height_ - total) / 2 + ascent); // +ascent to baseline

    for (const String &line : lines)
    {
      const int16_t textWidth = (int16_t)u8g2_.getUTF8Width(line.c_str());
      u8g2_.setCursor((int16_t)((width_ - textWidth) / 2), y);
      u8g2_.print(line);
      y += lineHeight;
    }
    present();
  }

  // Follows the board when it swaps canvases.
  void setCanvas(ClippedCanvas16 &canvas)
  {
    canvas_ = &canvas;
    u8g2_.begin(*canvas_);
  }

  void clear() override
  {
    canvas_->fillRect(0, 0, width_, height_, BACKGROUND);
    present();
  }

private:
  void present() { panel_.blit(canvas_->getBuffer()); }

  void selectFont(int index)
  {
    // From the largest down; showLines() takes the first its widest line fits.
    static const uint8_t *const FONTS[FONT_COUNT] = {u8g2_font_fur35_tf, u8g2_font_fur30_tf,
                                                     u8g2_font_fur25_tf, u8g2_font_fur20_tf,
                                                     u8g2_font_fur17_tf, u8g2_font_fur14_tf,
                                                     u8g2_font_fur11_tf};
    u8g2_.setFont(FONTS[index]);
    // After setFont(), for the reason showLines() gives.
    u8g2_.setFontMode(1);
    u8g2_.setForegroundColor(FOREGROUND);
    u8g2_.setBackgroundColor(BACKGROUND);
  }

  int16_t currentLineHeight() { return (int16_t)(u8g2_.getFontAscent() - u8g2_.getFontDescent() + 14); }

  static const int FONT_COUNT = 7;
  static const int16_t MARGIN = 32;

  static const uint16_t BACKGROUND = 0x0000;
  static const uint16_t FOREGROUND = 0xFFFF;

  // A pointer rather than a reference, because this board swaps which canvas
  // is current when a screen transition commits. Holding the one handed over
  // at construction meant the setup hold's countdown would be drawn into
  // the canvas that is no longer on the panel, after any swipe.
  ClippedCanvas16 *canvas_;
  RgbPanel &panel_;
  U8G2_FOR_ADAFRUIT_GFX u8g2_;
  int16_t width_;
  int16_t height_;
};
