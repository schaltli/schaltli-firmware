#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>

#include "DeviceSettings.h"

// The /api/device-settings request handling itself, served by
// TestInterfaceServer. A free function over a WebServer because until
// 2026-11-28 a second server shared it - WiFiSetupServer, the access point's
// setup page, gone with the access point (designer
// docs/2026-11-18-device-settings.md decision 1). Two copies of "which
// fields exist, what the bounds are, what an absent field means" would have
// drifted; with one server left it simply stays where it is.
namespace DeviceSettingsEndpoint {

// GET: current values plus the screen list the "return to" dropdown needs.
// `screensJson` is a ready-made JSON array of {"id","name"} - the servers
// have no business knowing what a project is, so they get handed it.
inline String currentJson(const String& screensJson) {
  JsonDocument doc;
  doc["displayOffAfterSeconds"] = DeviceSettings::displayOffAfterSeconds();
  doc["idleScreenId"] = DeviceSettings::idleScreenId();      // «On wake»
  doc["nightScreenId"] = DeviceSettings::nightScreenId();    // «Then»
  doc["idleBrightness"] = DeviceSettings::idleBrightness();  // «Idle brightness»
  doc["wakeMode"] = DeviceSettings::wakeMode();
  doc["pixelClockMHz"] = DeviceSettings::pixelClockMHz();  // 0: the board's own
  // Empty when none is stored: the page then sends the browser's languages.
  doc["keyboardLayout"] = DeviceSettings::keyboardLayout();
  doc["screens"] = serialized(screensJson.isEmpty() ? String("[]") : screensJson);
  String output;
  serializeJson(doc, output);
  return output;
}

// POST. Returns false and fills `messageOut` with the reason on a rejected
// or failed save; true and a short confirmation otherwise.
//
// Every field is optional and is written only when the request actually
// carried it: a caller that knows about one setting must not silently clear
// another by not mentioning it. The HIL suites post displayOffAfterSeconds
// alone all the time, and doing that must not wipe the screen choice.
inline bool save(WebServer& server, String& messageOut) {
  bool touchedAnything = false;

  if (server.hasArg("displayOffAfterSeconds")) {
    const long value = server.arg("displayOffAfterSeconds").toInt();
    if (value < 0 || (unsigned long)value > DeviceSettings::MAX_DISPLAY_OFF_SECONDS) {
      messageOut = "Out of range (0 - 86400)";
      return false;
    }
    if (!DeviceSettings::setDisplayOffAfterSeconds((uint32_t)value)) {
      messageOut = "Could not save";
      return false;
    }
    touchedAnything = true;
    messageOut = value == 0 ? "Saved - display stays on" : "Saved";
  }

  if (server.hasArg("idleScreenId")) {
    const String id = server.arg("idleScreenId");
    if (id.length() > DeviceSettings::MAX_IDLE_SCREEN_ID_LENGTH) {
      messageOut = "Screen id too long";
      return false;
    }
    if (!DeviceSettings::setIdleScreenId(id)) {
      messageOut = "Could not save the screen to wake to";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  // «Then» (designer docs/2026-12-06-night-screen.md): empty is «Display off».
  if (server.hasArg("nightScreenId")) {
    const String id = server.arg("nightScreenId");
    if (id.length() > DeviceSettings::MAX_IDLE_SCREEN_ID_LENGTH) {
      messageOut = "Screen id too long";
      return false;
    }
    if (!DeviceSettings::setNightScreenId(id)) {
      messageOut = "Could not save the night screen";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  if (server.hasArg("idleBrightness")) {
    const long value = server.arg("idleBrightness").toInt();
    if (value < 0 || value > 100 || !DeviceSettings::setIdleBrightness((uint8_t)value)) {
      messageOut = "Unknown idle brightness - expected 10, 25, 50 or 100";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  if (server.hasArg("wakeMode")) {
    const long value = server.arg("wakeMode").toInt();
    if (value < 0 || value >= DeviceSettings::WAKE_MODE_COUNT || !DeviceSettings::setWakeMode((uint8_t)value)) {
      messageOut = "Unknown wake mode - expected 0, 1, 2 or 3";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  // «Pixel clock» (#94): 0 for the board's own. Read only by a board that
  // offers it (the 4.3B), as wakeMode is read only by the RGB boards.
  if (server.hasArg("pixelClockMHz")) {
    const long value = server.arg("pixelClockMHz").toInt();
    if (value < 0 || value > 255 || !DeviceSettings::setPixelClockMHz((uint8_t)value)) {
      messageOut = "Unknown pixel clock - expected 0, 12, 14 or 16";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  // The browser's languages, sent by the page when no layout is stored:
  // the first that maps becomes the layout. Never over a stored one.
  if (server.hasArg("browserLanguages")) {
    if (!DeviceSettings::adoptBrowserLanguages(server.arg("browserLanguages"))) {
      messageOut = "Could not save the keyboard";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  if (server.hasArg("keyboardLayout")) {
    if (!DeviceSettings::setKeyboardLayout(server.arg("keyboardLayout"))) {
      messageOut = "Unknown keyboard - expected de-CH, de-DE or en-US";
      return false;
    }
    touchedAnything = true;
    if (messageOut.isEmpty()) messageOut = "Saved";
  }

  if (!touchedAnything) {
    // Not a silent success: a request naming no known field is a caller
    // bug, and answering "Saved" to it would hide the typo it almost
    // certainly is.
    messageOut = "Nothing to save - expected displayOffAfterSeconds, nightScreenId, idleBrightness, idleScreenId, wakeMode, pixelClockMHz or keyboardLayout";
    return false;
  }
  return true;
}

}  // namespace DeviceSettingsEndpoint
