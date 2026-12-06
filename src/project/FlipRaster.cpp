#include "FlipRaster.h"

#include <string.h>

namespace flipraster {

namespace {

// The clip as needleraster::draw() takes it (-1: the whole picture): a board
// redrawing one card restores the face only there, so nothing may be drawn
// outside it (readout::draw does the same).
struct Clip {
  int32_t x0, y0, x1, y1;
};
Clip clipOf(const needleraster::Target& t) {
  Clip c;
  c.x0 = t.clipX0 < 0 ? 0 : t.clipX0;
  c.y0 = t.clipY0 < 0 ? 0 : t.clipY0;
  c.x1 = (t.clipX1 < 0 || t.clipX1 > t.width) ? t.width : t.clipX1;
  c.y1 = (t.clipY1 < 0 || t.clipY1 > t.height) ? t.height : t.clipY1;
  return c;
}

struct Rows {
  int32_t y0, y1;
  // Target row -> strip row source (target rows); a straight copy when scale is off.
  int32_t mode;  // 0 same, 1 squashed toward the hinge from above, 2 grown from the hinge below
  int32_t hinge, full, fh;
  int32_t src(int32_t y) const {
    if (mode == 1) return hinge - 1 - ((hinge - 1 - y) * full) / fh;
    if (mode == 2) return hinge + ((y - hinge) * full) / fh;
    return y;
  }
};

void drawRows(needleraster::Target& t, const readout::Description& d, const uint8_t* alpha, int32_t stripWidth,
              int32_t stripHeight, const char* text, const Rows& rows) {
  int32_t pen = readout::start(text, d);
  const Clip clip = clipOf(t);
  const int32_t y0 = rows.y0 < clip.y0 ? clip.y0 : rows.y0;
  const int32_t y1 = rows.y1 > clip.y1 ? clip.y1 : rows.y1;
  for (const char* c = text; *c; c++) {
    const size_t i = d.chars.find(*c);
    if (i == std::string::npos || i >= d.cells.size()) continue;
    const readout::Cell& cell = d.cells[i];
    const int32_t ox = pen - d.pad;
    pen += cell.advance;
    if (cell.sx < 0 || cell.sx + cell.w > stripWidth) continue;
    for (int32_t ty = y0; ty < y1; ty++) {
      const int32_t sy = rows.src(ty) - d.y;
      if (sy < 0 || sy >= d.height || sy >= stripHeight) continue;
      const uint8_t* src = alpha + (size_t)sy * stripWidth + cell.sx;
      uint16_t* row = t.pixels + (ptrdiff_t)ty * t.stride;
      for (int32_t x = 0; x < cell.w; x++) {
        const int32_t tx = ox + x;
        if (tx < clip.x0 || tx >= clip.x1) continue;
        const int32_t a8 = src[x];
        if (a8 == 0) continue;
        const int32_t a = a8 + (a8 >> 7);
        row[tx] = needleraster::blend565(row[tx], d.color, a);
      }
    }
  }
}

void fill(needleraster::Target& t, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint16_t color) {
  const Clip c = clipOf(t);
  if (x0 < c.x0) x0 = c.x0;
  if (y0 < c.y0) y0 = c.y0;
  if (x1 > c.x1) x1 = c.x1;
  if (y1 > c.y1) y1 = c.y1;
  for (int32_t y = y0; y < y1; y++)
    for (int32_t x = x0; x < x1; x++) t.pixels[(ptrdiff_t)y * t.stride + x] = color;
}

}  // namespace

void draw(needleraster::Target& t, const readout::Description& d, const uint8_t* alpha, int32_t stripWidth,
          int32_t stripHeight, const Card& card, const char* oldText, const char* newText, int32_t frame) {
  if (!t.pixels || !alpha) return;
  const int32_t top = card.y;
  const int32_t bottom = card.y + card.h;
  const int32_t hinge = card.y + (card.h >> 1);
  Rows same{top, bottom, 0, hinge, 0, 1};
  if (frame >= FRAMES - 1 || strcmp(oldText, newText) == 0) {
    drawRows(t, d, alpha, stripWidth, stripHeight, newText, same);
  } else {
    drawRows(t, d, alpha, stripWidth, stripHeight, newText, Rows{top, hinge, 0, hinge, 0, 1});
    drawRows(t, d, alpha, stripWidth, stripHeight, oldText, Rows{hinge, bottom, 0, hinge, 0, 1});
    if (frame < 4) {
      const int32_t h1 = hinge - top;
      const int32_t fh = (h1 * (3 - frame)) >> 2;
      if (fh > 0) {
        fill(t, card.x, hinge - fh, card.x + card.w, hinge, card.top);
        drawRows(t, d, alpha, stripWidth, stripHeight, oldText, Rows{hinge - fh, hinge, 1, hinge, h1, fh});
      }
    } else {
      const int32_t h2 = bottom - hinge;
      const int32_t fh = (h2 * (frame - 3)) >> 2;
      if (fh > 0) {
        fill(t, card.x, hinge, card.x + card.w, hinge + fh, card.bottom);
        drawRows(t, d, alpha, stripWidth, stripHeight, newText, Rows{hinge, hinge + fh, 2, hinge, h2, fh});
      }
    }
  }
  fill(t, card.x + 2, hinge, card.x + card.w - 2, hinge + 1, card.line);
}

}  // namespace flipraster
