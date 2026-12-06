// A flip card (device contract §2.17, «transition»): a clock text drawn on its
// card, at rest and in the eight frames of a change. The port of the
// designer's lib/flip-raster.ts, integer for integer, so the two land on the
// same pixels. The card without text is the baked face's; the caller has
// just blitted it.
#pragma once

#include <stdint.h>

#include "NeedleRaster.h"
#include "Readout.h"

namespace flipraster {

struct Card {
  bool on = false;
  int32_t x = 0, y = 0, w = 0, h = 0;  // in the object's box
  uint16_t top = 0, bottom = 0, line = 0;  // RGB565
};

static const int32_t FRAMES = 8;
static const int32_t MS = 300;

// `frame` 0-6 of a change from `oldText` to `newText`, FRAMES-1 or more at
// rest. The face under the card must already be in `t`.
void draw(needleraster::Target& t, const readout::Description& d, const uint8_t* alpha, int32_t stripWidth,
          int32_t stripHeight, const Card& card, const char* oldText, const char* newText, int32_t frame);

}  // namespace flipraster
