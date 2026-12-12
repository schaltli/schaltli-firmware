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
  uint16_t alarmFill;   // a button row that warns (the test interface on)
};

inline Palette light() { return {0xFFFF, 0x2104, 0x6B4D, 0x0580, 0xC800, 0xD69A, 0xE71C, 0x333F, 0xFFFF, 0xFE79}; }
inline Palette dark() { return {0x0841, 0xE73C, 0x9CF3, 0x47E8, 0xFA8A, 0x3186, 0x2945, 0x5D1F, 0x0000, 0x4000}; }
// E-paper (the PaperS3, P1): black on white in its 16 greys - a colour there
// is only a lighter grey, so state lines are told apart by their words, a
// marked key and a live «Save» by black.
inline Palette paper() { return {0xFFFF, 0x0000, 0x632C, 0x0000, 0x0000, 0xA514, 0xDEFB, 0x0000, 0xFFFF, 0xBDF7}; }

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

// The face a text of one line is drawn in: the tallest at most `lineH` high,
// or the next smaller ones until it fits `w`. nullptr without any.
inline const BdfFont* fitFace(DdfFontStore& fonts, const String& s, int w, int lineH, bool bold, String& id, int& tw) {
  id = fonts.faceFor(lineH, bold);
  const BdfFont* font = id.length() ? fonts.get(id) : nullptr;
  if (font == nullptr) return nullptr;
  tw = font->textWidth(s);
  // Too wide for its box: the next smaller face, until it fits - a device
  // name and IP on the 4"'s 480 px were cut mid-address (2026-11-28). Cut on
  // the right only where even the smallest face is too wide.
  while (tw > w) {
    const String smaller = fonts.faceFor(fonts.lineOf(id) - 1, bold);
    const BdfFont* next = smaller.length() && smaller != id ? fonts.get(smaller) : nullptr;
    if (next == nullptr) break;
    id = smaller;
    font = next;
    tw = font->textWidth(s);
  }
  return font;
}

// One line of text in the box, the tallest DDF face whose line is at most
// `fraction` of the box's height, cut at the box's edges. Returns its width.
inline int drawText(ClippedCanvas16& c, DdfFontStore& fonts, const std::string& text, int x, int y, int w, int h,
                    float fraction, bool bold, uint16_t color, Align align) {
  if (text.empty() || w <= 0 || h <= 0) return 0;
  const String s(text.c_str());
  String id;
  int tw = 0;
  const BdfFont* font = fitFace(fonts, s, w, (int)(h * fraction), bold, id, tw);
  if (font == nullptr) return 0;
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

// The «›» at a button row's right end: two strokes, in the muted colour.
inline void drawChevron(ClippedCanvas16& c, int cx, int cy, int size, uint16_t color) {
  for (int t = 0; t < 2; t++) {
    c.drawLine(cx - size / 2 + t, cy - size, cx + size / 2 + t, cy, color);
    c.drawLine(cx + size / 2 + t, cy, cx - size / 2 + t, cy + size, color);
  }
}

// A tappable row, drawn as a button (the user, 2026-11-27): a rounded face,
// its name on the left, its value or state on the right, «›» at the end.
// Rows of the same page stand a little apart, so each reads as its own.
inline void drawRow(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const deviceui::Item& it, bool boldName) {
  const int gap = max(2, it.h / 10);
  const int fy = it.y + gap / 2, fh = it.h - gap;
  c.fillRoundRect(it.x, fy, it.w, fh, max(4, fh / 4), it.tone == deviceui::Tone::Alarm ? p.alarmFill : p.buttonFill);
  const int pad = fh / 3;
  const int chevron = max(4, fh / 6);
  const int right = it.x + it.w - pad - chevron;
  drawChevron(c, right, fy + fh / 2, chevron, p.muted);
  const int nameW = drawText(c, fonts, it.label, it.x + pad, fy, it.w / 2 - pad, fh, 0.6f, boldName,
                             toneColor(p, it.tone), Align::Left);
  const int detailX = it.x + pad + nameW + pad;
  drawText(c, fonts, it.detail, detailX, fy, right - chevron - pad / 2 - detailX, fh, 0.55f, false,
           toneColor(p, it.detailTone), Align::Right);
}

// The line typed into (deviceui::typedLine): its text and the cursor, which
// always stays in view - a text longer than the line slides under it.
struct Box {
  int x = 0, y = 0, w = 0, h = 0;
};
struct TypedLine {
  const BdfFont* font = nullptr;
  int left = 0, room = 0;  // the text's window
  int textX = 0, baseY = 0;
  Box caret;
};
inline TypedLine typedGeometry(DdfFontStore& fonts, const deviceui::Item& it) {
  TypedLine g;
  g.caret.w = max(2, it.h / 16);
  g.caret.h = it.h * 6 / 10;
  g.caret.y = it.y + (it.h - g.caret.h) / 2;
  const int pad = it.h / 3;
  g.left = it.x + pad;
  g.room = it.w - 2 * pad - g.caret.w - 2;
  g.textX = g.left;
  int before = 0;
  if (!it.label.empty()) {
    String id;
    int tw = 0;
    g.font = fitFace(fonts, String(it.label.c_str()), g.room, (int)(it.h * 0.6f), false, id, tw);
    if (g.font != nullptr) {
      before = g.font->textWidth(String(it.label.substr(0, keyboard::caretByte(it.label, it.back)).c_str()));
      if (tw > g.room) g.textX = g.left - min(tw - g.room, max(0, before - g.room / 2));
      g.baseY = it.y + (it.h - fonts.lineOf(id)) / 2 + fonts.ascentOf(id);
    }
  }
  // A little after the last character; between two, right on their border.
  g.caret.x = g.textX + before + (it.back ? 0 : 2);
  return g;
}
inline void drawTypedLine(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const deviceui::Item& it, bool caretOn) {
  const int r = max(4, it.h / 5);
  c.fillRoundRect(it.x, it.y, it.w, it.h, r, p.accent);
  c.fillRoundRect(it.x + 2, it.y + 2, it.w - 4, it.h - 4, max(2, r - 2), p.background);
  const TypedLine g = typedGeometry(fonts, it);
  if (g.font != nullptr) {
    c.setClip(g.left, it.y, g.room, it.h);
    g.font->drawText(c, String(it.label.c_str()), (int16_t)g.textX, (int16_t)g.baseY, p.text);
    c.clearClip();
  }
  if (caretOn) c.fillRect(g.caret.x, g.caret.y, g.caret.w, g.caret.h, p.text);
}
// The place between two characters nearest to `px`, as the characters after it.
inline int caretAt(DdfFontStore& fonts, const deviceui::Item& it, int px) {
  const TypedLine g = typedGeometry(fonts, it);
  if (g.font == nullptr) return 0;
  const int n = textfield::textLength(it.label);
  int best = 0, bestOff = INT32_MAX;
  for (int back = 0; back <= n; back++) {
    const int x = g.textX + g.font->textWidth(String(it.label.substr(0, keyboard::caretByte(it.label, back)).c_str()));
    const int off = abs(px - x);
    if (off < bestOff) best = back, bestOff = off;
  }
  return best;
}

inline void drawItem(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const deviceui::Item& it) {
  using deviceui::ItemKind;
  switch (it.kind) {
    case ItemKind::Title:
      drawText(c, fonts, it.label, it.x, it.y, it.w, it.h, 0.85f, true, p.text, Align::Center);
      break;
    case ItemKind::Text:
      if (it.marked) {
        // The cursor shown: on paper, which never blinks, it stays so.
        drawTypedLine(c, fonts, p, it, true);
        break;
      }
      if (it.lines == 2) {
        // Broken at the space nearest the middle, a line in each half.
        const std::string& t = it.label;
        size_t cut = std::string::npos;
        for (size_t i = 0; i < t.size(); i++)
          if (t[i] == ' ' && (cut == std::string::npos || (i > t.size() / 2 ? i - t.size() / 2 : t.size() / 2 - i) <
                                                              (cut > t.size() / 2 ? cut - t.size() / 2 : t.size() / 2 - cut)))
            cut = i;
        if (cut != std::string::npos) {
          const int half = it.h / 2;
          drawText(c, fonts, t.substr(0, cut), it.x, it.y, it.w, half, 0.85f, false, toneColor(p, it.tone), Align::Center);
          drawText(c, fonts, t.substr(cut + 1), it.x, it.y + half, it.w, it.h - half, 0.85f, false, toneColor(p, it.tone),
                   Align::Center);
          break;
        }
      }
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
      const int rowGap = max(2, it.h / 10);
      c.fillRoundRect(it.x, it.y + rowGap / 2, it.w, it.h - rowGap, max(4, (it.h - rowGap) / 4), p.buttonFill);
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

// Where the ring stands (K2): the item outlined in the accent colour, thick
// enough to find on a key 20 px wide.
inline void drawFocus(ClippedCanvas16& c, const Palette& p, const deviceui::Item& it) {
  const int t = max(2, min(it.w, it.h) / 10);
  const int r = max(4, it.h / 4);
  for (int k = 0; k < t; k++) c.drawRoundRect(it.x + k, it.y + k, it.w - 2 * k, it.h - 2 * k, max(2, r - k), p.accent);
}

// A whole page: the background, the frame where it has one, every item.
inline void drawPage(ClippedCanvas16& c, DdfFontStore& fonts, const Palette& p, const std::vector<deviceui::Item>& items,
                     int w, int h, int band) {
  c.clearClip();
  c.fillRect(0, 0, w, h, p.background);
  drawFrame(c, w, h, band);
  for (const auto& it : items) drawItem(c, fonts, p, it);
  for (const auto& it : items)
    if (it.focused) drawFocus(c, p, it);
}

}  // namespace panelpainter
