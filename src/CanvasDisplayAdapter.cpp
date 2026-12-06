#include "CanvasDisplayAdapter.h"

#include "BoardProfile.h"

// The panel is round: only the circle inscribed in the square framebuffer
// (360x360 on the knob, 390x390 on the T-Encoder Pro; BoardProfile.h)
// framebuffer can show anything, and the usable width shrinks the further a
// line sits from the vertical centre. Both the text size and the per-line
// safe width account for that - a fixed box would either waste most of the
// screen or push the ends of longer lines (an SSID, a URL) into the bezel.
static const int16_t CENTRE = BOARD_SCREEN_SIZE / 2;
static const int16_t RADIUS = CENTRE - 12; // a margin, so glyphs don't touch the edge

// Adafruit_GFX's built-in font is a fixed 6x8 cell scaled by setTextSize.
static int16_t charWidthFor(uint8_t size) { return (int16_t)(6 * size); }
static int16_t lineHeightFor(uint8_t size) { return (int16_t)(8 * size + 6); }

// Half the chord of the visible circle at a given row - i.e. how much width
// is actually on screen there.
static int16_t halfChordAt(int16_t y) {
  int32_t dy = y - CENTRE;
  int32_t inside = (int32_t)RADIUS * RADIUS - dy * dy;
  if (inside <= 0) return 0;
  return (int16_t)sqrt((double)inside);
}

void CanvasDisplayAdapter::showSaver(uint32_t step) {
  ClippedCanvas16& canvas = presenter_.canvas();
  canvas.fillScreen(0x0000);
  canvas.setTextColor(0x4208);  // a dim grey: lit pixels are what burns
  canvas.setTextWrap(false);
  canvas.setTextSize(2);
  const int16_t w = (int16_t)(13 * charWidthFor(2));
  const int16_t h = (int16_t)(2 * lineHeightFor(2));
  // A place inside the circle, a different one each step: a small grid of
  // spots walked by a step that shares no factor with its size.
  static const int16_t SPOTS = 9;
  const int16_t spot = (int16_t)((step * 5) % SPOTS);
  const int16_t reach = (int16_t)(RADIUS / 2 - h / 2);
  const int16_t cx = (int16_t)(CENTRE + (spot % 3 - 1) * reach);
  const int16_t cy = (int16_t)(CENTRE + (spot / 3 - 1) * reach);
  const char* lines[] = {"Screen saver", "touch to wake"};
  for (int i = 0; i < 2; i++) {
    const int16_t tw = (int16_t)(strlen(lines[i]) * charWidthFor(2));
    canvas.setCursor((int16_t)(cx - tw / 2), (int16_t)(cy - h / 2 + i * lineHeightFor(2)));
    canvas.print(lines[i]);
  }
  (void)w;
  presenter_.present();
  lv_timer_handler();
}

void CanvasDisplayAdapter::clear() {
  ClippedCanvas16& canvas = presenter_.canvas();
  canvas.fillScreen(0x0000);
  presenter_.present();
}

void CanvasDisplayAdapter::showLines(std::initializer_list<String> lines) {
  ClippedCanvas16& canvas = presenter_.canvas();
  canvas.fillScreen(0x0000);
  canvas.setTextColor(0xFFFF);
  canvas.setTextWrap(false);

  int count = (int)lines.size();
  size_t longest = 0;
  for (const String& line : lines) longest = max(longest, (size_t)line.length());

  // Pick the largest size that still fits both ways, rather than a fixed
  // one: a long line needs the small font, while a short two-line
  // status message would be needlessly tiny at that size. Checked
  // against the widest line at the *outermost* row it will occupy, since
  // that is where the circle is narrowest.
  uint8_t size = 3;
  while (size > 1) {
    int16_t blockHeight = (int16_t)(count * lineHeightFor(size));
    int16_t topY = (int16_t)(CENTRE - blockHeight / 2);
    int16_t worstHalfChord = min(halfChordAt(topY), halfChordAt((int16_t)(topY + blockHeight)));
    bool fitsVertically = blockHeight <= 2 * RADIUS;
    bool fitsHorizontally = (int16_t)(longest * charWidthFor(size)) <= 2 * worstHalfChord;
    if (fitsVertically && fitsHorizontally) break;
    size--;
  }
  canvas.setTextSize(size);

  const int16_t lineHeight = lineHeightFor(size);
  const int16_t charWidth = charWidthFor(size);
  // Centred as a block, so a short message does not sit at the top of a
  // round screen with nothing under it.
  int16_t y = (int16_t)(CENTRE - (count * lineHeight) / 2);

  for (const String& line : lines) {
    int16_t textWidth = (int16_t)(line.length() * charWidth);
    int16_t half = halfChordAt((int16_t)(y + lineHeight / 2));
    int16_t safeLeft = (int16_t)(CENTRE - half);
    int16_t x = (int16_t)(CENTRE - textWidth / 2);
    if (x < safeLeft) x = safeLeft;
    // Clip rather than wrap: a line that still does not fit gets cut at the
    // circle instead of spilling into the bezel where nothing is visible.
    canvas.setClip(safeLeft, y, (int16_t)(2 * half), lineHeight);
    canvas.setCursor(x, y);
    canvas.print(line);
    canvas.clearClip();
    y += lineHeight;
  }

  presenter_.present();
  // present() only marks the area dirty - pump LVGL so the message is
  // actually on screen when this returns, since callers show status right
  // before doing something blocking.
  lv_timer_handler();
}
