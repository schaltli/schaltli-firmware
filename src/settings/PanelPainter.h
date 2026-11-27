#pragma once
// Draws the device settings (DeviceUi.h) into a board's canvas: the colour
// frame, and each item the core laid out, in the DDF's own text face
// (DdfFontStore::faceFor) - with no project, so nothing from one.
//
// For the boards that draw into a ClippedCanvas16 (the rgbpanel boards
// first; designer tasks/device-settings-plan.md decision 2). Colours are
// RGB565.

#include <Arduino.h>

#include <vector>

#include "../ClippedCanvas16.h"
#include "../project/DdfFontStore.h"
#include "DeviceUi.h"

namespace panelpainter {

struct Palette {
  uint16_t background;
  uint16_t text;
  uint16_t muted;
  uint16_t good;
  uint16_t alarm;
  uint16_t line;        // separators, empty signal bars
  uint16_t buttonFill;
  uint16_t accent;      // a marked key, a live «Save»
  uint16_t onAccent;
};

inline Palette light() { return {0xFFFF, 0x2104, 0x6B4D, 0x0580, 0xC800, 0xD69A, 0xE71C, 0x333F, 0xFFFF}; }
inline Palette dark() { return {0x0841, 0xE73C, 0x9CF3, 0x47E8, 0xFA8A, 0x3186, 0x2945, 0x5D1F, 0x0000}; }

inline uint16_t toneColor(const Palette& p, deviceui::Tone tone) {
  switch (tone) {
    case deviceui::Tone::Muted: return p.muted;
    case deviceui::Tone::Good: return p.good;
    case deviceui::Tone::Alarm: return p.alarm;
    default: return p.text;
  }
}

// The colour frame (decision 2): bars of the primaries and their mixes, white
// and black, round all four edges, so a shifted picture or swapped colours
// show at once.
inline void drawFrame(ClippedCanvas16& c, int w, int h, int band) {
  if (band <= 0) return;
  static const uint16_t bars[] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0x07FF, 0xF81F, 0xFFFF, 0x0000};
  const int seg = band * 6;
  int i = 0;
  for (int x = 0; x < w; x += seg, i++) {
    const int sw = min(seg, w - x);
    c.fillRect(x, 0, sw, band, bars[i % 8]);
    c.fillRect(w - x - sw, h - band, sw, band, bars[(i + 4) % 8]);
  }
  i = 0;
  for (int y = 0; y < h; y += seg, i++) {
    const int sh = min(seg, h - y);
    c.fillRect(0, y, band, sh, bars[(i + 2) % 8]);
    c.fillRect(w - band, h - y - sh, band, sh, bars[(i + 6) % 8]);
  }
}

enum class Align { Left, Center, Right };

// One line of text in the box, the tallest DDF face whose line is at most
// `fraction` of the box's height, cut at the box's edges. Returns its width.
inline int drawText(ClippedCanvas16& c, DdfFontStore& fonts, const std::string& text, int x, int y, int w, int h,
                    float fraction, bool bold, uint16_t color, Align align) {
  if (text.empty() || w <= 0 || h <= 0) return 0;
  const String id = fonts.faceFor((int)(h * fraction), bold);
  const BdfFont* font = id.length() ? fonts.get(id) : nullptr;
  if (font == nullptr) return 0;
  const String s(text.c_str());
  const int tw = font->textWidth(s);
  const int line = fonts.lineOf(id);
  const int ascent = fonts.ascentOf(id);
  int bx = x;
  if (align == Align::Center) bx = x + (w - tw) / 2;
  else if (align == Align::Right) bx = x + w - tw;
  if (bx < x) bx = x;  // too long: from the left, cut on the right
  const int by = y + (h - line) / 2 + ascent;
  c.setClip(x, y, w, h);
  font->drawText(c, s, (int16_t)bx, (int16_t)by, color);
  c.clearClip();
  return tw;
}

// A row: its name on the left, its value or state on the right, a line under.
inline void drawRow(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const deviceui::Item& it, bool boldName) {
  const int pad = it.h / 5;
  const int nameW = drawText(c, fonts, it.label, it.x + pad, it.y, it.w / 2 - pad, it.h, 0.55f, boldName,
                             toneColor(p, it.tone), Align::Left);
  const int detailX = it.x + pad + nameW + pad;
  drawText(c, fonts, it.detail, detailX, it.y, it.x + it.w - pad - detailX, it.h, 0.5f, false, toneColor(p, it.detailTone),
           Align::Right);
  c.drawFastHLine(it.x, it.y + it.h - 1, it.w, p.line);
}

inline void drawItem(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const deviceui::Item& it) {
  using deviceui::ItemKind;
  switch (it.kind) {
    case ItemKind::Title:
      drawText(c, fonts, it.label, it.x, it.y, it.w, it.h, 0.85f, true, p.text, Align::Center);
      break;
    case ItemKind::Text:
      drawText(c, fonts, it.label, it.x, it.y, it.w, it.h, 0.85f, false, toneColor(p, it.tone), Align::Center);
      break;
    case ItemKind::Corner:
      drawText(c, fonts, it.label, it.x, it.y, it.w, it.h, 0.45f, false, toneColor(p, it.tone), Align::Left);
      break;
    case ItemKind::Entry:
    case ItemKind::Field:
    case ItemKind::Choice:
      drawRow(c, fonts, p, it, it.kind == ItemKind::Entry);
      break;
    case ItemKind::Network: {
      const int bars = atoi(it.detail.c_str());
      const int bw = max(2, it.h / 8), gap = max(1, bw / 2);
      const int right = it.x + it.w - it.h / 5;
      for (int b = 0; b < 4; b++) {
        const int bh = it.h * (b + 1) / 6;
        const int bx = right - (4 - b) * (bw + gap);
        c.fillRect(bx, it.y + it.h * 3 / 4 - bh, bw, bh, b < bars ? p.text : p.line);
      }
      deviceui::Item name = it;
      name.detail.clear();
      name.w = it.w - 4 * (bw + gap) - it.h / 5;
      drawText(c, fonts, it.label, it.x + it.h / 5, it.y, name.w - it.h / 5, it.h, 0.55f, it.marked, p.text, Align::Left);
      c.drawFastHLine(it.x, it.y + it.h - 1, it.w, p.line);
      break;
    }
    case ItemKind::Region:
      break;  // the test pattern's, drawn by TestPattern.h
    case ItemKind::Button:
    case ItemKind::Key: {
      const int inset = max(2, it.h / 12);
      const bool accent = it.marked && (it.kind == ItemKind::Key || it.action == deviceui::Action::Save);
      c.fillRoundRect(it.x + inset, it.y + inset, it.w - 2 * inset, it.h - 2 * inset, it.h / 4,
                      accent ? p.accent : p.buttonFill);
      const bool dead = it.action == deviceui::Action::Save && !it.marked;
      drawText(c, fonts, it.label, it.x + inset, it.y + inset, it.w - 2 * inset, it.h - 2 * inset, 0.55f, false,
               accent ? p.onAccent : dead ? p.muted : p.text, Align::Center);
      break;
    }
  }
}

// A whole page: the background, the frame where it has one, every item.
inline void drawPage(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const std::vector<deviceui::Item>& items,
                     int w, int h, int band) {
  c.clearClip();
  c.fillRect(0, 0, w, h, p.background);
  drawFrame(c, w, h, band);
  for (const auto& it : items) drawItem(c, fonts, p, it);
}

}  // namespace panelpainter
