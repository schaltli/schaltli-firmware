#include "DeviceSettings.h"

#include <Preferences.h>

#include "project/Keyboard.h"
#include "settings/DeviceName.h"

namespace {
const char* NS_DEVICE = "device";
const char* KEY_DISPLAY_OFF = "dispOffS";  // NVS keys are capped at 15 chars
const char* KEY_IDLE_SCREEN = "idleScrId";
const char* KEY_NIGHT_SCREEN = "idleShowId";
const char* KEY_IDLE_BRIGHT = "idleBright";
const char* KEY_TEST_ON = "testOn";
const char* KEY_TEST_PASSWORD = "testPw";
const char* KEY_KEYBOARD = "keyboard";
const char* KEY_DEVICE_NAME = "devname";
const char* KEY_WAKE_MODE = "wakeMode";
const char* KEY_PCLK = "pclkMHz";
}  // namespace

namespace DeviceSettings {

uint32_t displayOffAfterSeconds() {
  Preferences prefs;
  // Read-only: opening a namespace read-write creates it, and a getter
  // should not leave a mark on storage just by being called.
  if (!prefs.begin(NS_DEVICE, true)) return DEFAULT_DISPLAY_OFF_SECONDS;
  const uint32_t value = prefs.getUInt(KEY_DISPLAY_OFF, DEFAULT_DISPLAY_OFF_SECONDS);
  prefs.end();
  return value > MAX_DISPLAY_OFF_SECONDS ? MAX_DISPLAY_OFF_SECONDS : value;
}

bool setDisplayOffAfterSeconds(uint32_t seconds) {
  if (seconds > MAX_DISPLAY_OFF_SECONDS) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  const bool ok = prefs.putUInt(KEY_DISPLAY_OFF, seconds) > 0;
  prefs.end();
  return ok;
}

uint8_t wakeMode() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return 0;
  const uint8_t value = prefs.getUChar(KEY_WAKE_MODE, 0);
  prefs.end();
  return value < WAKE_MODE_COUNT ? value : 0;
}

bool setWakeMode(uint8_t mode) {
  if (mode >= WAKE_MODE_COUNT) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  const bool ok = prefs.putUChar(KEY_WAKE_MODE, mode) > 0;
  prefs.end();
  return ok;
}

uint8_t pixelClockMHz() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return 0;
  const uint8_t value = prefs.getUChar(KEY_PCLK, 0);
  prefs.end();
  for (uint8_t i = 0; i < PIXEL_CLOCK_CHOICE_COUNT; i++)
    if (PIXEL_CLOCK_CHOICES_MHZ[i] == value) return value;
  return 0;
}

bool setPixelClockMHz(uint8_t mhz) {
  bool known = mhz == 0;
  for (uint8_t i = 0; i < PIXEL_CLOCK_CHOICE_COUNT; i++) known = known || PIXEL_CLOCK_CHOICES_MHZ[i] == mhz;
  if (!known) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  const bool ok = mhz == 0 ? (prefs.remove(KEY_PCLK) || !prefs.isKey(KEY_PCLK)) : (prefs.putUChar(KEY_PCLK, mhz) > 0);
  prefs.end();
  return ok;
}

String idleScreenId() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return String();
  const String value = prefs.getString(KEY_IDLE_SCREEN, String());
  prefs.end();
  return value;
}

bool setIdleScreenId(const String& id) {
  if (id.length() > MAX_IDLE_SCREEN_ID_LENGTH) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  // An empty id is how the feature is switched off, and putString("") does
  // not reliably round-trip through NVS - remove the key instead, which
  // getString's default already reads back as empty.
  const bool ok = id.isEmpty() ? (prefs.remove(KEY_IDLE_SCREEN) || !prefs.isKey(KEY_IDLE_SCREEN))
                               : (prefs.putString(KEY_IDLE_SCREEN, id) > 0);
  prefs.end();
  return ok;
}

String nightScreenId() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return String();
  const String value = prefs.getString(KEY_NIGHT_SCREEN, String());
  prefs.end();
  return value;
}

bool setNightScreenId(const String& id) {
  if (id.length() > MAX_IDLE_SCREEN_ID_LENGTH) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  // As setIdleScreenId: empty removes the key.
  const bool ok = id.isEmpty() ? (prefs.remove(KEY_NIGHT_SCREEN) || !prefs.isKey(KEY_NIGHT_SCREEN))
                               : (prefs.putString(KEY_NIGHT_SCREEN, id) > 0);
  prefs.end();
  return ok;
}

static bool isIdleBrightnessStep(uint8_t percent) {
  for (uint8_t i = 0; i < IDLE_BRIGHTNESS_STEP_COUNT; i++)
    if (IDLE_BRIGHTNESS_STEPS[i] == percent) return true;
  return false;
}

uint8_t idleBrightness() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return DEFAULT_IDLE_BRIGHTNESS;
  const uint8_t value = prefs.getUChar(KEY_IDLE_BRIGHT, DEFAULT_IDLE_BRIGHTNESS);
  prefs.end();
  return isIdleBrightnessStep(value) ? value : DEFAULT_IDLE_BRIGHTNESS;
}

bool setIdleBrightness(uint8_t percent) {
  if (!isIdleBrightnessStep(percent)) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  const bool ok = prefs.putUChar(KEY_IDLE_BRIGHT, percent) > 0;
  prefs.end();
  return ok;
}

bool testInterfaceOn() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return false;
  const bool on = prefs.getBool(KEY_TEST_ON, false) && prefs.getString(KEY_TEST_PASSWORD, String()).length() >= MIN_TEST_PASSWORD_LENGTH;
  prefs.end();
  return on;
}

String testInterfacePassword() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return String();
  const String value = prefs.getString(KEY_TEST_PASSWORD, String());
  prefs.end();
  return value;
}

bool setTestInterface(bool on, const String& password) {
  if (on && (password.length() < MIN_TEST_PASSWORD_LENGTH || password.length() > MAX_TEST_PASSWORD_LENGTH)) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  bool ok;
  if (on) {
    ok = prefs.putString(KEY_TEST_PASSWORD, password) > 0 && prefs.putBool(KEY_TEST_ON, true) > 0;
  } else {
    prefs.remove(KEY_TEST_PASSWORD);
    ok = prefs.putBool(KEY_TEST_ON, false) > 0;
  }
  prefs.end();
  return ok;
}

String keyboardLayout() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return String();
  const String value = prefs.getString(KEY_KEYBOARD, String());
  prefs.end();
  keyboard::Layout layout;
  return keyboard::parseLayout(value.c_str(), layout) ? value : String();
}

String keyboardLayoutOrDefault() {
  const String stored = keyboardLayout();
  return stored.isEmpty() ? String(keyboard::layoutName(keyboard::Layout::EnUS)) : stored;
}

bool setKeyboardLayout(const String& name) {
  keyboard::Layout layout;
  if (!keyboard::parseLayout(name.c_str(), layout)) return false;
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  const bool ok = prefs.putString(KEY_KEYBOARD, name) > 0;
  prefs.end();
  return ok;
}

bool adoptBrowserLanguages(const String& languages) {
  if (!keyboardLayout().isEmpty()) return true;
  return setKeyboardLayout(keyboard::layoutName(keyboard::fromBrowserLanguages(languages.c_str())));
}

String deviceName() {
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, true)) return String();
  const String value = prefs.getString(KEY_DEVICE_NAME, String());
  prefs.end();
  // A value that no longer passes (written by hand, a rule tightened) reads
  // as none rather than announcing an address the designer would refuse.
  return devicename::check(value.c_str()) == devicename::Problem::None ? value : String();
}

bool setDeviceName(const String& name, const String& clientId) {
  if (devicename::check(name.c_str()) != devicename::Problem::None) return false;
  const bool isDefault = name.isEmpty() || name == String(devicename::defaultFor(clientId.c_str()).c_str());
  Preferences prefs;
  if (!prefs.begin(NS_DEVICE, false)) return false;
  // As with the idle screen: putString("") does not round-trip, remove it.
  const bool ok = isDefault ? (prefs.remove(KEY_DEVICE_NAME) || !prefs.isKey(KEY_DEVICE_NAME))
                            : (prefs.putString(KEY_DEVICE_NAME, name) > 0);
  prefs.end();
  return ok;
}

String effectiveDeviceName(const String& clientId) {
  return String(devicename::effective(deviceName().c_str(), clientId.c_str()).c_str());
}

}  // namespace DeviceSettings
