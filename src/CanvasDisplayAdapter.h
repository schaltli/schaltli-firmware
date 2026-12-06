#pragma once
#include "interfaces/IDisplay.h"
#include "CanvasPresenter.h"

// IDisplay for the device's own status text (the setup hold's countdown,
// "Connecting to WiFi", a firmware update under way), drawn with
// Adafruit_GFX's own built-in font into the shared canvas and pushed
// through the compositor. It drew the access point's setup screen and its
// QR code too, until the access point went (2026-11-28, designer
// docs/2026-11-18-device-settings.md decision 1).
//
// Deliberately NOT going through ColorScreenRenderer/u8g2's pixel-perfect
// BDF pipeline: that exists to match the designer's rendering of a real
// authored project exactly, and this is throwaway setup UI with no
// designer-side counterpart to match. Same split the M5 Dial makes with
// M5DisplayAdapter.
//
// It shares the project canvas rather than drawing straight to the panel
// because LVGL owns the display: a direct gfx-> write would be overwritten
// by the next LVGL flush. Going through CanvasPresenter means setup text
// composes the same way rendered screens do.
class CanvasDisplayAdapter : public IDisplay {
public:
  explicit CanvasDisplayAdapter(CanvasPresenter& presenter) : presenter_(presenter) {}

  void showLines(std::initializer_list<String> lines) override;
  void clear() override;
  // The AMOLED's screen saver (designer docs/2026-12-06-night-screen.md,
  // decision 8): black, «Screen saver» / «touch to wake» small and dim, at
  // a place `step` picks - the caller moves it every minute.
  void showSaver(uint32_t step);

private:
  CanvasPresenter& presenter_;
};
