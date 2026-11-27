#pragma once
// The test pattern (designer docs/2026-11-18-device-settings.md decision 11,
// issue #80): a test picture as on television - the grid and the circle for
// the geometry, colour bars, R/G/B ramps for the data lines, grey steps,
// sharpness stripes - with the old built-in project's boxes, and a circle
// round every finger the touch chip reports, with its number and where it
// lies. Where each part goes is deviceui::layoutTestPattern's.
//
// For the boards that draw into a ClippedCanvas16. Colours are RGB565.

#include <Arduino.h>

#include <vector>

#include "../ClippedCanvas16.h"
#include "../project/DdfFontStore.h"
#include "DeviceUi.h"
#include "PanelPainter.h"

namespace testpattern {

inline uint16_t rgb565(int r, int g, int b) { return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)); }

// One colour per finger, in the order the chip reports them.
inline uint16_t fingerColor(int i) {
  static const uint16_t colors[] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F};
  return colors[i % 5];
}

inline const deviceui::Item* regionOf(const std::vector<deviceui::Item>& items, const char* name) {
  for (const auto& it : items)
    if (it.label == name) return &it;
  return nullptr;
}

// The pattern, without fingers.
inline void drawBase(ClippedCanvas16& c, DdfFontStore& fonts, const std::vector<deviceui::Item>& items, int w, int h) {
  c.clearClip();
  c.fillRect(0, 0, w, h, rgb565(96, 96, 96));
  // The grid over the whole screen, its first and last lines on the edges.
  const int g = deviceui::gridStep(w, h);
  for (int x = 0; x < w; x += g) c.drawFastVLine(x, 0, h, 0xFFFF);
  for (int y = 0; y < h; y += g) c.drawFastHLine(0, y, w, 0xFFFF);
  c.drawFastVLine(w - 1, 0, h, 0xFFFF);
  c.drawFastHLine(0, h - 1, w, 0xFFFF);

  if (const auto* r = regionOf(items, "circle")) {
    const int cx = r->x + r->w / 2, cy = r->y + r->h / 2, rad = r->w / 2;
    for (int t = 0; t < 3; t++) c.drawCircle(cx, cy, rad - t, 0xFFFF);
    c.drawFastHLine(cx - rad, cy, 2 * rad, 0xFFFF);
    c.drawFastVLine(cx, cy - rad, 2 * rad, 0xFFFF);
  }

  // The old built-in project's boxes: red, green over it, blue.
  struct Box {
    const char* name;
    uint16_t fill, stroke;
  };
  const Box boxes[] = {{"box red", rgb565(0xc0, 0x28, 0x28), 0xFFFF},
                       {"box green", rgb565(0x28, 0xa0, 0x28), 0x0000},
                       {"box blue", rgb565(0x28, 0x50, 0xc8), 0xFFFF}};
  for (const Box& b : boxes) {
    if (const auto* r = regionOf(items, b.name)) {
      c.fillRect(r->x, r->y, r->w, r->h, b.stroke);
      c.fillRect(r->x + 3, r->y + 3, r->w - 6, r->h - 6, b.fill);
    }
  }

  if (const auto* r = regionOf(items, "colour bars")) {
    static const uint16_t bars[] = {0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000};
    for (int i = 0; i < 8; i++) {
      const int x0 = r->x + r->w * i / 8, x1 = r->x + r->w * (i + 1) / 8;
      c.fillRect(x0, r->y, x1 - x0, r->h, bars[i]);
    }
  }
  const char* ramps[] = {"ramp red", "ramp green", "ramp blue"};
  for (int k = 0; k < 3; k++) {
    if (const auto* r = regionOf(items, ramps[k])) {
      for (int x = 0; x < r->w; x++) {
        const int v = r->w > 1 ? x * 255 / (r->w - 1) : 255;
        c.drawFastVLine(r->x + x, r->y, r->h, rgb565(k == 0 ? v : 0, k == 1 ? v : 0, k == 2 ? v : 0));
      }
    }
  }
  if (const auto* r = regionOf(items, "grey steps")) {
    for (int i = 0; i < 11; i++) {
      const int x0 = r->x + r->w * i / 11, x1 = r->x + r->w * (i + 1) / 11, v = i * 255 / 10;
      c.fillRect(x0, r->y, x1 - x0, r->h, rgb565(v, v, v));
    }
  }
  if (const auto* r = regionOf(items, "stripes")) {
    // Four groups: stripes 1, 2, 3 and 4 pixels wide, black on white.
    c.fillRect(r->x, r->y, r->w, r->h, 0xFFFF);
    for (int grp = 0; grp < 4; grp++) {
      const int x0 = r->x + r->w * grp / 4, x1 = r->x + r->w * (grp + 1) / 4, sw = grp + 1;
      for (int x = x0; x + sw <= x1; x += 2 * sw) c.fillRect(x, r->y, sw, r->h, 0x0000);
    }
  }
  for (const auto& it : items) {
    if (it.kind != deviceui::ItemKind::Text) continue;
    c.fillRoundRect(it.x, it.y, it.w, it.h, it.h / 4, 0x0000);
    panelpainter::drawText(c, fonts, it.label, it.x, it.y, it.w, it.h, 0.7f, false, 0xFFFF, panelpainter::Align::Center);
  }
}

// A circle round each finger, and «number: x,y» beside it.
inline void drawFingers(ClippedCanvas16& c, DdfFontStore& fonts, const int16_t* xs, const int16_t* ys, int n, int w, int h) {
  const int r = deviceui::fingerRadius(w, h);
  for (int i = 0; i < n; i++) {
    const uint16_t color = fingerColor(i);
    for (int t = 0; t < 3; t++) c.drawCircle(xs[i], ys[i], r - t, color);
    c.drawFastHLine(xs[i] - r / 3, ys[i], 2 * (r / 3), color);
    c.drawFastVLine(xs[i], ys[i] - r / 3, 2 * (r / 3), color);
    // «1: x,y» beside the circle, on the side with room: white on a black
    // plate ringed in the finger's colour, so it reads on any part.
    const std::string where = std::to_string(i + 1) + ": " + std::to_string(xs[i]) + "," + std::to_string(ys[i]);
    const int lw = r * 5, lh = r;
    int lx = xs[i] + r + 4;
    if (lx + lw > w) lx = xs[i] - r - 4 - lw;
    int ly = ys[i] - lh / 2;
    ly = ly < 0 ? 0 : (ly + lh > h ? h - lh : ly);
    c.fillRect(lx, ly, lw, lh, color);
    c.fillRect(lx + 2, ly + 2, lw - 4, lh - 4, 0x0000);
    panelpainter::drawText(c, fonts, where, lx + 2, ly + 2, lw - 4, lh - 4, 0.8f, false, 0xFFFF, panelpainter::Align::Center);
  }
}

}  // namespace testpattern
