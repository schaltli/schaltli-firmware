#pragma once
#include <Arduino.h>

// Settings that belong to the *device*, not to the project it happens to be
// showing - the same class as its WiFi and MQTT credentials, and stored the
// same way, in NVS.
//
// The alternative, carrying them in the project, was considered and
// rejected on 2026-08-23: deploying a project would then silently
// reconfigure the device it landed on, including a project built for
// somewhere else entirely. A screen timeout is a property of where the
// device hangs, not of what it displays.
//
// They are also deliberately not declared in the DDF. A DDF-declared,
// typed property system was designed far enough to see what it would cost -
// a small type vocabulary the designer must render and validate, tolerance
// rules for types it does not know, a registry for portable naming - and
// all of it for one setting. The device already has a page of its own for
// exactly this kind of thing.
namespace DeviceSettings {

// Seconds of no *human* input after which the display turns off, backlight
// included. 0 means never.
//
// MQTT traffic deliberately does not count as activity. A screen showing
// values that change every few seconds would otherwise never sleep, which
// is exactly the case this exists for; and nobody is looking at a display
// because a number arrived.
uint32_t displayOffAfterSeconds();
bool setDisplayOffAfterSeconds(uint32_t seconds);

// 15s out of the box. Chosen for a device that hangs on a wall and is
// looked at deliberately, not one that is watched - a display that stays
// lit all night is the behaviour this feature exists to end, so defaulting
// it to "never" would ship the feature switched off.
static const uint32_t DEFAULT_DISPLAY_OFF_SECONDS = 15;
// An upper bound so a typo cannot mean "effectively never" while claiming
// to be a timeout; 0 is how you actually say never.
static const uint32_t MAX_DISPLAY_OFF_SECONDS = 86400;

// How the display goes dark and comes back (#86): 0 Normal, 1 Panel restart,
// 2 Keep backlight - deviceui::WakeMode, kept a number here so this file
// needs nothing from the settings UI. Normal out of the box, which is what
// every board did before; only the RGB boards read it.
uint8_t wakeMode();
bool setWakeMode(uint8_t mode);
static const uint8_t WAKE_MODE_COUNT = 4;

// «Pixel clock» in MHz, the RGB panel's (#94): 0 until chosen, which means
// the board's own (PCLK_HZ in its BoardProfile.h, 12 on the 4.3B). Offered
// only where the board profile says so - the 4.3B; a 7" crashed at 12 MHz.
// One 4.3B in the field shows the ST7262's colour cycle on some starts, and
// 16 is what Waveshare's example runs; a faster clock slows this board's
// WiFi, so the choice is the owner's, at the board, not a build of ours.
// Choosing the board's own value removes the key, so a later firmware with
// another default is followed.
uint8_t pixelClockMHz();
bool setPixelClockMHz(uint8_t mhz);
static const uint8_t PIXEL_CLOCK_CHOICES_MHZ[] = {12, 14, 16};
static const uint8_t PIXEL_CLOCK_CHOICE_COUNT = 3;

// The screen the device shows at boot, and the one it returns to when the
// display goes dark. Empty means neither happens: boot renders screen 0 and
// blanking leaves whatever was on screen, which is what every device did
// before this existed.
//
// The point is not convenience, it is which screen a person finds when they
// walk up. A panel that switches heating and air conditioning should not sit
// waiting on those; it should sit on the light, where a mistaken touch costs
// nothing, and the critical screens should have to be navigated to
// deliberately. Leaving the device wherever the last visitor left it makes
// that a matter of luck.
//
// Stored as the project's own screen *id*, not an index. An index survives
// nothing: reorder the screens in the designer, redeploy, and the device
// would return to a different screen while still reporting the same setting -
// silently landing on the critical page this feature exists to keep it off.
// An id that a redeploy removes resolves to nothing, and nothing is the safe
// answer: the feature switches itself off rather than guessing.
String idleScreenId();
bool setIdleScreenId(const String& id);

// NVS values are not unbounded and neither are designer screen ids; a value
// longer than this is a caller error rather than something to truncate.
static const size_t MAX_IDLE_SCREEN_ID_LENGTH = 64;

// Since the night screen (designer docs/2026-12-06-night-screen.md, #91) the
// id above is «On wake»: the screen a device wakes to and boots on, empty
// for «Last screen». Its key stays idleScrId, so a start screen set before
// keeps doing what a person saw it do.
//
// «Then»: the screen shown, lit, when the device has been idle - empty for
// «Display off», which is what every device did before. An id the project
// no longer has means «Display off» as well, and stays stored.
String nightScreenId();
bool setNightScreenId(const String& id);

// «Idle brightness», in percent: how bright a night screen is on a device
// that dims. One of IDLE_BRIGHTNESS_STEPS; 25 until set.
uint8_t idleBrightness();
bool setIdleBrightness(uint8_t percent);
static const uint8_t IDLE_BRIGHTNESS_STEPS[] = {10, 25, 50, 100};
static const uint8_t IDLE_BRIGHTNESS_STEP_COUNT = 4;
static const uint8_t DEFAULT_IDLE_BRIGHTNESS = 25;

// The test interface (TestInterfaceServer): off from the factory, switched on
// at the device with a password, kept across restarts (designer repo,
// docs/device-contract.md §6, #70, 2026-10-14). Until then it was open on
// port 80 in every firmware, without a login: anyone on the van's WiFi
// could install a project or a firmware, move the board to another broker
// or tap its screen. It is for HIL, and a person turns it on knowingly -
// over USB only since 2026-11-27 (designer docs/2026-11-18-device-settings.md
// decision 15; the setup portal's switch sat behind an AP whose password is
// in every firmware). Off also from the device settings' main page.
bool testInterfaceOn();
String testInterfacePassword();
// Off clears the password too. On needs one of MIN..MAX characters.
bool setTestInterface(bool on, const String& password);
static const size_t MIN_TEST_PASSWORD_LENGTH = 4;
static const size_t MAX_TEST_PASSWORD_LENGTH = 64;

// The layout of the keyboard a text field opens (designer
// tasks/ha-text-plan.md, decision 3): "de-CH", "de-DE" or "en-US". A
// device's, not the project's, for the reason at the top of this file - a
// project made in Zurich deployed to a board in Hamburg must not change the
// keys under a German finger.
//
// Empty until set. Its default is the browser's language: the setup portal
// and the settings page send navigator.languages, and a device with
// nothing stored keeps the first that maps (adoptBrowserLanguages). A board
// that has not seen a browser since types en-US (keyboardLayoutOrDefault).
String keyboardLayout();
String keyboardLayoutOrDefault();
// One of the three names, or false.
bool setKeyboardLayout(const String& name);
// Stores the layout `languages` maps to - only when none is stored yet.
bool adoptBrowserLanguages(const String& languages);

// The device's own name (designer docs/2026-12-02-device-name-and-commands.md,
// #87): its DHCP hostname and the address of its commands. Empty when none
// is stored, which means the default (settings/DeviceName.h). Stored only
// when it passes devicename::check; storing the default itself, or "",
// removes the key.
String deviceName();
bool setDeviceName(const String& name, const String& clientId);
// The name in force: the stored one or the default for `clientId`.
String effectiveDeviceName(const String& clientId);

}  // namespace DeviceSettings
