#pragma once
#include "esp_cache.h"
#include <Arduino.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_lcd_panel_ops.h>

// The RGB panel, owned directly rather than through Arduino_GFX, for one
// reason: a second framebuffer.
//
// Why (2026-09-10). The panel scans its framebuffer continuously at 39Hz,
// 25.6ms a pass, while composing one frame of a follow-the-finger transition
// takes 68ms. The scan therefore crosses the write two and a half times, and
// what reaches the glass is part old frame and part new - with the seam
// between the two screens standing about 50px apart on either side of the
// tear line. On a black-to-green boundary that reads as sawteeth marching
// down the screen, which is exactly what it was reported as.
//
// A second, separate thing, recorded here so it is not investigated from
// scratch again (2026-09-14):
//
// During a test run the picture rolls and repeats, like an old television
// losing sync. It is this panel starting up. A project install ends with a
// deliberate reboot - TestInterfaceServer.cpp restarts so the new
// project.json is picked up fresh rather than rebuilt live - and a
// conformance run installs thirteen times, so the panel is brought up
// thirteen times, each with a framebuffer that is not yet what anyone
// intends.
//
// Caught by uptime rather than by argument. At the moment the flicker was
// reported the device answered "uptime 122 s", and polling it through the
// rest of the run showed the same thing repeatedly: 10s, then 97s, 112s,
// then 5s again - a reboot every couple of minutes, matching the install
// cadence exactly.
//
// This replaces an earlier note here, written the day before, which blamed
// flash writes suspending the cache and starving the bounce buffer. That is
// a real mechanism and it may well contribute, but nothing measured it and
// the reboots explain the whole of what was reported: "only ever during the
// tests, never in operation" is exactly true of installs, which are the only
// thing that reboots a running device.
//
// Nothing to fix, therefore. A panel coming up looks like a panel coming up.
// The one case outside a test run is a deploy, which reboots for the same
// reason and will look the same for a second or two.

// Nothing about the writing can fix that. The only fix is to never show a
// half-written frame: build it in a buffer nobody is looking at, and hand it
// over between two refreshes. The silicon supports up to three framebuffers
// and the driver switches them on VSYNC. Arduino_GFX hardcodes num_fbs = 1
// with no way to ask for more.
//
// Owning the panel here costs little, because this board used Arduino_GFX for
// only four things - start the panel, fill it once, hand out the framebuffer
// pointer, and blit a bitmap. Every pixel that matters is drawn into a
// ClippedCanvas16 by the shared renderer and arrives here as one block. The
// pin map and the timings were already in main.cpp; the configuration below
// is otherwise the same recipe Arduino_GFX builds, kept deliberately close to
// it so a difference in behaviour cannot be blamed on a rewrite.
//
// Three of them, not two, and that is not greed. The driver switches at the
// next VSYNC but does not wait for it: handing a buffer over returned in 2ms
// where a wait would have cost up to 25.6. So the buffer just released is
// still on the glass for up to one refresh, and drawing into it immediately
// would tear the top of the screen - the same artefact in a smaller band.
// With a third buffer the one we draw into was released two flips ago and
// has certainly been replaced, because composing a frame takes 68ms and a
// refresh is 25.6. No waiting, no tearing, 750KB.
//
// Fewer are accepted if the driver refuses - the interaction between bounce
// buffers and multiple framebuffers is documented nowhere this was written
// from - and begin() says which it got. With one, the board behaves exactly
// as it did before, tearing included, rather than not at all.
class RgbPanel {
public:
  struct Pins {
    int de, vsync, hsync, pclk;
    int r[5];
    int g[6];
    int b[5];
  };

  struct Timing {
    uint32_t pclkHz;
    uint16_t hPulse, hBack, hFront;
    uint16_t vPulse, vBack, vFront;
    // Idle levels and the clock edge. The defaults are the 4.3B's ST7262;
    // the 4"'s ST7701 wants all three the other way (its BoardProfile.h).
    bool hsyncIdleLow = true;
    bool vsyncIdleLow = true;
    bool pclkActiveNeg = true;
  };

  bool begin(int16_t w, int16_t h, const Pins &pins, const Timing &t, size_t bounceBufferPx)
  {
    w_ = w;
    h_ = h;

    // Most first, fewest last. Every attempt is reported, because "it works"
    // and "it works with the thing we built this for" are different claims
    // and only one of them is worth having.
    for (size_t want = 3; want >= 1; want--)
    {
      if (create(pins, t, bounceBufferPx, want)) return true;
      Serial.printf("[panel] %u framebuffers refused, trying fewer\n", (unsigned)want);
    }
    return false;
  }

  int16_t width() const { return w_; }
  int16_t height() const { return h_; }
  size_t bufferCount() const { return count_; }

  // The buffer to draw into. With one framebuffer this is also the one being
  // displayed, which is the old behaviour and the old tearing.
  uint16_t *back() { return fb_[backIndex_]; }

  // The buffer handed over last - what is on the glass after the next VSYNC.
  // For a test reading the glass mid-gesture (/panel.bmp), not for drawing.
  const uint16_t *front() const { return count_ < 2 ? fb_[0] : fb_[(backIndex_ + count_ - 1) % count_]; }

  // Changes the pixel clock live. Exists because the parallel bus's emissions
  // slow this board's own WiFi and which clock is kindest depends on the
  // channel (?set=pclk=<hz>, 2026-09-14; a restart goes back to the setting);
  // since #94 also for the 4.3B's «Pixel clock» on the Display page. 8 MHz
  // showed no picture at all on the 4.3B.
  bool setPixelClock(uint32_t hz)
  {
    return handle_ && esp_lcd_rgb_panel_set_pclk(handle_, hz) == ESP_OK;
  }

  // Hands the finished buffer to the panel and moves on to the next one in
  // the ring. The driver makes the switch at the next VSYNC, so nothing
  // half-written is ever scanned out.
  void flip()
  {
    if (!handle_ || count_ < 2) return;  // nothing to switch to
    esp_lcd_panel_draw_bitmap(handle_, 0, 0, w_, h_, fb_[backIndex_]);
    backIndex_ = (backIndex_ + 1) % count_;
  }

  // One finished picture from elsewhere - a rendered canvas - shown whole.
  void blit(const uint16_t *src)
  {
    if (!handle_ || src == nullptr) return;
    for (size_t i = 0; i < count_; i++) dirtyAll_[i] = true;
    present(src);
  }

  // Just the rectangle that changed.
  //
  // Worth 68ms of the 69 a full blit costs, and it is the whole reason a
  // value arriving over MQTT can stop costing a fifth of a second. The
  // bookkeeping exists because of the third framebuffer: the one being
  // drawn into was released two flips ago and is missing everything that
  // happened since, so copying only today's rectangle into it would show
  // the day before yesterday everywhere else.
  //
  // Each buffer therefore carries the list of rectangles it still owes. A
  // present applies that buffer's whole list, not just the newest entry,
  // and a list that overflows becomes "owes everything" rather than a
  // silently wrong picture.
  void blitRegion(const uint16_t *src, int16_t x, int16_t y, int16_t rw, int16_t rh)
  {
    if (!handle_ || src == nullptr) return;
    owe(x, y, rw, rh);
    present(src);
  }

  // Every buffer owes the whole screen, without a present: for something that
  // wrote into the buffers past this bookkeeping (a swipe's frames). Each
  // buffer then takes the canvas whole at its next present - three full
  // copies spread over the next three, instead of a slide frame coming back
  // around every rectangle presented from then on.
  void oweEverything()
  {
    for (size_t i = 0; i < count_; i++) dirtyAll_[i] = true;
  }

  // Several rectangles, one present: something that moves in many small
  // places at once (the energy diagram's dots, 2026-10-11) would otherwise
  // flip a buffer per rectangle.
  void blitRegions(const uint16_t *src, const int16_t *xs, const int16_t *ys, const int16_t *ws,
                   const int16_t *hs, size_t n)
  {
    if (!handle_ || src == nullptr || n == 0) return;
    for (size_t k = 0; k < n; k++) owe(xs[k], ys[k], ws[k], hs[k]);
    present(src);
  }

  // The framebuffers themselves, for something that paints the same pixels
  // into every one of them at once rather than owing them a copy (the
  // energy diagram's wave, 2026-10-11): what is painted so is owed by no
  // buffer, so no present - a tap's feedback included - pays for it.
  uint16_t *buffer(size_t i) const { return i < count_ ? fb_[i] : nullptr; }
  // Rows y0..y1 of a buffer out of the CPU's cache into PSRAM, where the
  // panel's DMA reads them - after painting straight into a buffer.
  void writeBack(size_t i, int16_t y0, int16_t y1)
  {
    if (i >= count_ || y1 < y0) return;
    esp_cache_msync(fb_[i] + (size_t)y0 * (size_t)w_, (size_t)(y1 - y0 + 1) * (size_t)w_ * sizeof(uint16_t),
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
  }

  // What the last present actually had to copy, in pixels. Diagnostic:
  // "the partial path is running" and "the partial path is copying the
  // whole screen anyway" look identical from outside without it.
  uint32_t lastPresentPixels() const { return lastPresentPixels_; }

private:
  // Notes a rectangle every buffer still owes. One already owed is not noted
  // twice - a region redrawn in place every step would otherwise be copied
  // once for each of the steps a buffer missed.
  void owe(int16_t x, int16_t y, int16_t rw, int16_t rh)
  {
    if (x < 0) { rw += x; x = 0; }
    if (y < 0) { rh += y; y = 0; }
    if (x + rw > w_) rw = w_ - x;
    if (y + rh > h_) rh = h_ - y;
    if (rw <= 0 || rh <= 0) return;
    for (size_t i = 0; i < count_; i++)
    {
      if (dirtyAll_[i]) continue;
      bool owed = false;
      for (uint8_t n = 0; n < dirtyCount_[i] && !owed; n++)
      {
        const Rect &o = dirty_[i][n];
        owed = o.x == x && o.y == y && o.w == rw && o.h == rh;
      }
      if (owed) continue;
      if (dirtyCount_[i] >= MAX_DIRTY) { dirtyAll_[i] = true; continue; }
      Rect &r = dirty_[i][dirtyCount_[i]++];
      r.x = x; r.y = y; r.w = rw; r.h = rh;
    }
  }

  // Copies whatever the buffer about to be shown still owes, then shows it.
  // Muted, nothing: what was owed stays owed, for the present after unmute.
  void present(const uint16_t *src)
  {
    if (muted_) return;
    const size_t i = backIndex_;
    uint16_t *dst = fb_[i];
    lastPresentPixels_ = 0;

    if (dirtyAll_[i] || count_ < 2)
    {
      memcpy(dst, src, (size_t)w_ * (size_t)h_ * sizeof(uint16_t));
      lastPresentPixels_ = (uint32_t)w_ * (uint32_t)h_;
    }
    else
    {
      for (uint8_t n = 0; n < dirtyCount_[i]; n++)
      {
        const Rect &r = dirty_[i][n];
        for (int16_t row = 0; row < r.h; row++)
        {
          const size_t off = (size_t)(r.y + row) * (size_t)w_ + (size_t)r.x;
          memcpy(dst + off, src + off, (size_t)r.w * sizeof(uint16_t));
        }
        lastPresentPixels_ += (uint32_t)r.w * (uint32_t)r.h;
      }
    }

    dirtyAll_[i] = false;
    dirtyCount_[i] = 0;
    flip();
  }

public:
  void fill(uint16_t colour)
  {
    if (!handle_) return;
    const size_t pixels = (size_t)w_ * (size_t)h_;
    const uint8_t hi = (uint8_t)(colour >> 8);
    const uint8_t lo = (uint8_t)(colour & 0xFF);
    // Every buffer, so a flip cannot reveal whatever the allocator left in
    // one of the others.
    for (size_t pass = 0; pass < count_; pass++)
    {
      if (hi == lo) memset(back(), lo, pixels * sizeof(uint16_t));
      else { uint16_t *b = back(); for (size_t i = 0; i < pixels; i++) b[i] = colour; }
      flip();
    }
  }

  // Black on the glass, and nothing else until unmute(): a display that goes
  // dark with its backlight left on (Wake mode «Keep backlight», #86). Every
  // present while muted is skipped and its rectangles stay owed; the energy
  // diagram's and the camera's direct writes into the buffers stop on their
  // own while the display is dark.
  void mute()
  {
    if (muted_) return;
    fill(0x0000);
    muted_ = true;
  }
  // Every buffer owes the whole screen afterwards, so the next present -
  // the wake's render - puts the picture back whole.
  void unmute()
  {
    if (!muted_) return;
    muted_ = false;
    oweEverything();
  }
  bool muted() const { return muted_; }

  // Restarts the RGB output: the driver begins the next frame from its first
  // line, and the panel finds the frame's start anew (Wake mode «Panel
  // restart», #86; the ESP-FAQ's remedy for a panel that lost the frame).
  bool restartOutput()
  {
    return handle_ && esp_lcd_rgb_panel_restart(handle_) == ESP_OK;
  }

  String report() const
  {
    String out = "  panel " + String(w_) + "x" + String(h_) + ", " + String(count_) +
                 " framebuffer" + (count_ == 1 ? "" : "s");
    out += count_ >= 3 ? " (no tearing, no waiting)"
                       : (count_ == 2 ? " (no tearing while it keeps up)" : " (tearing)");
    out += "\n";
    return out;
  }

private:
  bool create(const Pins &pins, const Timing &t, size_t bounceBufferPx, size_t numFbs)
  {
    // Field by field rather than a designated initializer: the struct carries
    // nested flag words and a deprecated union, and the order rules for those
    // are a compile error waiting to happen on the next IDF bump.
    esp_lcd_rgb_panel_config_t config = {};
    config.clk_src = LCD_CLK_SRC_DEFAULT;
    config.timings.pclk_hz = t.pclkHz;
    config.timings.h_res = (uint32_t)w_;
    config.timings.v_res = (uint32_t)h_;
    config.timings.hsync_pulse_width = t.hPulse;
    config.timings.hsync_back_porch = t.hBack;
    config.timings.hsync_front_porch = t.hFront;
    config.timings.vsync_pulse_width = t.vPulse;
    config.timings.vsync_back_porch = t.vBack;
    config.timings.vsync_front_porch = t.vFront;
    // Both idle low, as Waveshare's own example and Arduino_GFX's translation
    // of a zero polarity argument have it.
    config.timings.flags.hsync_idle_low = t.hsyncIdleLow;
    config.timings.flags.vsync_idle_low = t.vsyncIdleLow;
    config.timings.flags.de_idle_high = 0;
    config.timings.flags.pclk_active_neg = t.pclkActiveNeg;
    config.timings.flags.pclk_idle_high = 0;

    config.data_width = 16;
    config.bits_per_pixel = 16;
    config.num_fbs = numFbs;
    config.bounce_buffer_size_px = bounceBufferPx;
    config.psram_trans_align = 64;
    config.hsync_gpio_num = pins.hsync;
    config.vsync_gpio_num = pins.vsync;
    config.de_gpio_num = pins.de;
    config.pclk_gpio_num = pins.pclk;
    config.disp_gpio_num = GPIO_NUM_NC;

    // DATA0..DATA15 is B, G, R on this board - the low-endian order
    // Arduino_GFX uses when it is not told otherwise.
    config.data_gpio_nums[0] = pins.b[0];
    config.data_gpio_nums[1] = pins.b[1];
    config.data_gpio_nums[2] = pins.b[2];
    config.data_gpio_nums[3] = pins.b[3];
    config.data_gpio_nums[4] = pins.b[4];
    config.data_gpio_nums[5] = pins.g[0];
    config.data_gpio_nums[6] = pins.g[1];
    config.data_gpio_nums[7] = pins.g[2];
    config.data_gpio_nums[8] = pins.g[3];
    config.data_gpio_nums[9] = pins.g[4];
    config.data_gpio_nums[10] = pins.g[5];
    config.data_gpio_nums[11] = pins.r[0];
    config.data_gpio_nums[12] = pins.r[1];
    config.data_gpio_nums[13] = pins.r[2];
    config.data_gpio_nums[14] = pins.r[3];
    config.data_gpio_nums[15] = pins.r[4];

    config.flags.disp_active_low = true;
    config.flags.refresh_on_demand = false;
    config.flags.fb_in_psram = true;

    esp_err_t err = esp_lcd_new_rgb_panel(&config, &handle_);
    if (err != ESP_OK)
    {
      Serial.printf("[panel] esp_lcd_new_rgb_panel(num_fbs=%u) failed: %s\n", (unsigned)numFbs,
                    esp_err_to_name(err));
      handle_ = nullptr;
      return false;
    }

    err = esp_lcd_panel_reset(handle_);
    if (err == ESP_OK) err = esp_lcd_panel_init(handle_);
    if (err != ESP_OK)
    {
      Serial.printf("[panel] init failed: %s\n", esp_err_to_name(err));
      esp_lcd_panel_del(handle_);
      handle_ = nullptr;
      return false;
    }

    void *fb0 = nullptr, *fb1 = nullptr, *fb2 = nullptr;
    if (numFbs >= 3) err = esp_lcd_rgb_panel_get_frame_buffer(handle_, 3, &fb0, &fb1, &fb2);
    else if (numFbs == 2) err = esp_lcd_rgb_panel_get_frame_buffer(handle_, 2, &fb0, &fb1);
    else err = esp_lcd_rgb_panel_get_frame_buffer(handle_, 1, &fb0);
    if (err != ESP_OK || fb0 == nullptr)
    {
      Serial.printf("[panel] get_frame_buffer failed: %s\n", esp_err_to_name(err));
      esp_lcd_panel_del(handle_);
      handle_ = nullptr;
      return false;
    }

    fb_[0] = (uint16_t *)fb0;
    fb_[1] = (uint16_t *)fb1;
    fb_[2] = (uint16_t *)fb2;
    count_ = numFbs;
    // fb0 is the one the driver starts scanning, so the first frame is drawn
    // into the next one along.
    backIndex_ = count_ > 1 ? 1 : 0;

    Serial.printf("[panel] %u framebuffer(s) at %p %p %p, psram free %u KB\n", (unsigned)numFbs,
                  fb_[0], fb_[1], fb_[2], (unsigned)(ESP.getFreePsram() / 1024));
    return true;
  }

  struct Rect { int16_t x, y, w, h; };
  // Enough for the energy diagram's dots - two small boxes a dot, a few
  // dozen dots, three steps a buffer can miss - before "owes everything".
  static const uint8_t MAX_DIRTY = 255;

  esp_lcd_panel_handle_t handle_ = nullptr;
  uint16_t *fb_[3] = {nullptr, nullptr, nullptr};
  Rect dirty_[3][MAX_DIRTY];
  uint8_t dirtyCount_[3] = {0, 0, 0};
  // A fresh buffer owes everything until it has been presented once.
  bool dirtyAll_[3] = {true, true, true};
  uint32_t lastPresentPixels_ = 0;
  bool muted_ = false;
  size_t count_ = 0;
  size_t backIndex_ = 0;
  int16_t w_ = 0, h_ = 0;
};
