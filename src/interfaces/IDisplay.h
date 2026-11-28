#pragma once
#include <Arduino.h>
#include <initializer_list>

/**
 * Interface for display operations
 * Allows display implementations to be swapped without affecting business logic
 */
class IDisplay {
public:
  virtual ~IDisplay() = default;
  
  /**
   * Display multiple lines of text
   */
  virtual void showLines(std::initializer_list<String> lines) = 0;
  
  /**
   * Clear the display
   */
  virtual void clear() = 0;

  // There was a showQrScreen() here until 2026-11-28: the access point's
  // setup screen, a WIFI: QR code to join it. The access point went
  // (designer docs/2026-11-18-device-settings.md decision 1) - every board
  // sets itself up on its own screen now (settings/DeviceUi.h) - and the
  // QR code with it.
};


