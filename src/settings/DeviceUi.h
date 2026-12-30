#pragma once
// The device's own settings (designer docs/2026-11-18-device-settings.md,
// tasks/device-settings-plan.md decision 1): one piece of code for every
// board - which page is open, what each entry says for the device's state,
// where everything lies in the rectangle a board gives it, what a tap there
// does, the WiFi list, the PIN pad and its lock, the test pattern's long
// press. Drawing, touch, the ring and the clock are the boards'.
//
// The main page is the status screen of #80: «Schaltli is running», the
// device's name, IP and firmware, the entries «WiFi», «MQTT», «Display» and
// «Test pattern», then «Restart» and «Close». English on every device
// (decision 12). Pure C++ with UTF-8 strings, no Arduino types, so it is
// tested on the PC (test/test_device_ui).

#include <cstdint>
#include <string>
#include <vector>

#include "../project/Keyboard.h"

namespace deviceui {

// --- What the device is in (the boards fill this in)

enum class WifiState { NotSetUp, Connecting, Up, Lost };
enum class MqttState { NotSetUp, Connecting, Up, Unreachable };

struct Status {
  std::string deviceName;  // the MQTT client id the designer shows
  std::string firmware;    // FIRMWARE_BUILD
  // What the board is made of, as far as it can tell: the chip and its
  // revision, flash and PSRAM, and the touch controller where its driver
  // can read it. On the main page so a report from the field can carry it
  // in a photo (#86: a 4.3B fault never seen on the bench's).
  std::string hardware;
  // Starts from power, crashes and brownouts, and where the last crash was
  // (settings/RestartLog.h): under the hardware line, for the same photo.
  std::string restarts;
  // The voltage and what is read from it (BatteryGauge.h), on a board that can
  // measure its own battery: a third small line, for the same photo.
  std::string battery;
  bool hasProject = false;
  WifiState wifi = WifiState::NotSetUp;
  std::string ssid;  // the stored network, also while it does not answer
  int rssi = 0;      // dBm, while up
  std::string ip;    // while up
  MqttState mqtt = MqttState::NotSetUp;
  std::string mqttHost;
  int mqttPort = 1883;
  bool testInterfaceOn = false;  // decision 15: a red line while it is on
  // Another device that is online carries deviceName (designer
  // docs/2026-12-02-device-name-and-commands.md): the name in the alarm tone
  // with NAME_TAKEN_LINE.
  bool nameTaken = false;
};

// How a line is drawn: the painters map these to their colours.
enum class Tone { Normal, Muted, Good, Alarm };

struct Line {
  std::string text;
  Tone tone = Tone::Normal;
};

extern const char* const HEADLINE;          // "Schaltli is running"
extern const char* const NO_PROJECT_LINE;   // what to do with no project
extern const char* const TEST_PATTERN_HINT; // "Long press to go back"
extern const char* const NAME_TAKEN_LINE;   // "Another device is named the same"
extern const char* const NAME_TITLE;        // "Device name"

// The state lines the WiFi and MQTT entries show under their names.
Line wifiLine(const Status& s);
Line mqttLine(const Status& s);

// 0 to 4 bars for a signal in dBm, as a phone shows them.
int signalBars(int rssi);

// --- Pages, and what lies on them

enum class Page { Main, Wifi, WifiPassword, Mqtt, MqttField, Display, TestPattern, Pin, Name };

enum class ItemKind {
  Title,   // a page's heading
  Text,    // a line that does nothing
  Entry,   // a row with a name and a state line; tapping it acts
  Button,  // a labelled button
  Corner,  // the firmware, small in a corner
  Field,   // a value that opens the keyboard
  Choice,  // a value that a tap moves to the next one
  Network, // a row of the WiFi list
  Key,     // a key of the PIN pad
  Region,  // a part of the test pattern: drawn by its painter, described for HIL
};

enum class Action {
  None,
  OpenWifi,
  OpenMqtt,
  OpenDisplay,
  OpenTestPattern,
  Restart,
  Close,
  TestInterfaceOff,
  Back,
  Rescan,
  PickNetwork,     // index: the network's
  PreviousPage,    // the WiFi list's
  NextPage,
  EditField,       // index: the field's
  ToggleMore,      // the MQTT page's user, password and TLS
  NextChoice,      // index: the choice's
  Save,
  PinDigit,        // index: the digit
  PinBackspace,
  PinOk,
  KeyPress,        // index: the key's, in keyboard::layoutKeys' order
  EditName,        // the device's name on the main page: its keyboard page
  TestWake,        // the Display page's «Test wake-up»: dark a moment, then lit
};

struct Item {
  ItemKind kind;
  Action action = Action::None;
  int index = 0;
  int x = 0, y = 0, w = 0, h = 0;
  std::string label;   // the name or the text
  std::string detail;  // an entry's state line, a field's value, a network's bars
  Tone tone = Tone::Normal;
  Tone detailTone = Tone::Muted;
  bool marked = false; // the current network; a live OK; a Text that is the line typed into
  int lines = 1;       // a Text broken over this many lines, each h / lines tall (round screens)
  int back = 0;        // the line typed into: characters after its cursor
  bool focused = false; // where the ring has moved to (K2): the key or a tap acts on it
};

// Where the content goes: a rectangular screen keeps a margin inside the
// colour frame; a round one (the Knob) uses the square inside the circle.
struct Area {
  int x, y, w, h;
};
Area contentArea(int width, int height, bool round);

// The colour frame of the main page: a band this many pixels wide along
// every edge (painters draw the bars in it). 0 on a round screen, whose
// edge the bezel hides.
int frameBand(int width, int height, bool round);

// The main page for the device's state.
std::vector<Item> layoutMain(const Status& s, int width, int height, bool round);

// --- The WiFi page

struct Network {
  std::string ssid;
  int rssi = -100;
  bool secure = true;
};

// What a scan found, for the list: hidden networks left out, one row per
// name (the strongest), the current one first, then by signal.
std::vector<Network> listNetworks(const std::vector<Network>& scan, const std::string& current);

struct WifiPage {
  std::vector<Network> networks;  // listNetworks' result
  std::string current;
  int first = 0;                  // the first row shown
  bool scanning = false;
  bool failed = false;            // the search itself did not run
  Line message;                   // «Connecting to …», «Could not connect to …»
};

// How many rows of the list fit.
int networkRows(int width, int height, bool round);
std::vector<Item> layoutWifi(const WifiPage& p, int width, int height, bool round);

// --- The keyboard as a page (the WiFi password, the MQTT fields)

// The keyboard of Keyboard.h laid out on a page of its own: `title` at the
// top, the text so far in the line, every key a Key item acting KeyPress
// with its index. Keys that draw a shape elsewhere are named here: «Shift»,
// «Del», «Space». OK is marked while it can send, Shift while it holds.
std::vector<Item> layoutKeyboard(const keyboard::State& state, const std::string& title, bool hidden, int width,
                                 int height, bool round);
// The key a KeyPress item stands for, or nullptr.
const keyboard::Key* keyOf(const keyboard::State& state, int index, int width, int height, bool round);

// --- The device's name (designer docs/2026-12-02-device-name-and-commands.md)

// What the name's keyboard opens with: the current name, small letters, at
// most 31 characters (the rules themselves are settings/DeviceName.h's).
keyboard::State editName(const std::string& name, keyboard::Layout layout);
// The keyboard page «Device name»; with `refusal` (a devicename::reason) the
// title says why the last OK did not take, in the alarm tone.
std::vector<Item> layoutName(const keyboard::State& state, const std::string& refusal, int width, int height,
                             bool round);

// --- The MQTT page

enum class MqttField { Host, Port, User, Password, Count };

struct MqttForm {
  std::string host;
  std::string port = "1883";
  std::string user;
  std::string password;
  // No TLS: a board has no TLS client, and offering mqtts:// that then talks
  // in the clear is what #70 took out of the old setup page (2026-10-14).
  bool more = false;  // user and password shown
  std::string message;  // «Could not connect …», after a Save that failed
};

// A field's name on the page («Host», «Port», «User», «Password»).
const char* fieldName(MqttField field);
// The bounds a field's keyboard takes: a port is 1 to 5 characters.
textfield::Bounds fieldBounds(MqttField field);
// What the keyboard opens with for a field, and where its text goes back.
keyboard::State editField(const MqttForm& form, MqttField field, keyboard::Layout layout);
void takeField(MqttForm& form, MqttField field, const std::string& text);
// Whether «Save» is live: a host, and a port of 1 to 65535.
bool canSave(const MqttForm& form);
std::vector<Item> layoutMqtt(const MqttForm& form, int width, int height, bool round);

// --- The Display page

// How the display goes dark and comes back (#86, 2026-12-05). One 4.3B in
// the field woke to the panel's own colour bars - no picture arriving -
// where the bench's never did, so the ways around it are offered on the
// board rather than guessed at in the firmware:
//   Normal        backlight off, and on again: what every board did before
//   PanelRestart  as Normal, and the RGB output restarted after waking -
//                 the panel finds the picture's start anew
//   KeepBacklight the backlight stays on and the panel shows black: on the
//                 4.3B the backlight line is also the panel's enable (DISP),
//                 so this never switches the panel off at all
// SystemRestart: the hammer - waking restarts the whole board, which then
// needs its WiFi and broker again before it shows live values.
enum class WakeMode : uint8_t { Normal = 0, PanelRestart = 1, KeepBacklight = 2, SystemRestart = 3 };
constexpr uint8_t WAKE_MODE_COUNT = 4;
const char* wakeModeLabel(WakeMode mode);

struct DisplayForm {
  uint32_t displayOffSeconds = 15;  // «Idle after»; 0: never
  std::vector<std::string> screenIds;    // the project's screens, in order
  std::vector<std::string> screenNames;
  // «On wake» (designer docs/2026-12-06-night-screen.md): the screen it wakes
  // to and boots on; empty, or one the project lacks: «Last screen».
  std::string idleScreenId;
  // «Then»: the night screen; empty, or one the project lacks: «Display off».
  std::string nightScreenId;
  // «Idle brightness», on a light that dims, with a night screen.
  bool dims = false;
  uint8_t idleBrightness = 25;
  keyboard::Layout layout = keyboard::Layout::EnUS;
  // «Wake mode» and «Test wake-up» (#86): the RGB boards', whose backlight
  // and panel the firmware drives itself.
  bool offersWakeMode = false;
  WakeMode wakeMode = WakeMode::Normal;
  // «Pixel clock» (#94), in MHz: the 4.3B's. One of pixelClockChoices();
  // the board's own is marked «recommended».
  bool offersPixelClock = false;
  uint8_t pixelClockMHz = 12;
  uint8_t recommendedPixelClockMHz = 12;
};

// The clocks «Pixel clock» steps through, and how a value reads on the page:
// «12 MHz (recommended)» for the board's own, «16 MHz» otherwise.
const std::vector<uint8_t>& pixelClockChoices();
std::string pixelClockLabel(uint8_t mhz, uint8_t recommendedMHz);

// Whether «Then» names a screen of the project - what the page shows and
// the device does; a missing one is «Display off».
bool nightScreenShown(const DisplayForm& form);

// The choices «Idle after» steps through.
const std::vector<uint32_t>& displayOffChoices();
std::string displayOffLabel(uint32_t seconds);
// A tap on choice `index`: the next value, round.
void nextChoice(DisplayForm& form, int index);
std::vector<Item> layoutDisplay(const DisplayForm& form, int width, int height, bool round);

// --- The PIN pad (decision 8)

constexpr int PIN_TRIES = 3;
constexpr uint32_t PIN_LOCK_MS = 60000;

struct PinPad {
  std::string entered;
  int wrong = 0;
  uint32_t lockedUntil = 0;  // millis; 0 when not locked
  bool locked(uint32_t now) const { return lockedUntil != 0 && (int32_t)(lockedUntil - now) > 0; }
  // From loop(), whatever page shows: forgets a lock that is over. Left
  // standing until the next key, its end would lie in the future again after
  // 24.8 days (half of what millis() counts) and lock the pad for as long.
  void tick(uint32_t now) {
    if (lockedUntil != 0 && !locked(now)) lockedUntil = 0;
  }
};

enum class PinOutcome { None, Accepted, Wrong, Locked };

// A digit, the backspace, or OK against `pin`. Three wrong lock the pad for
// a minute; while locked nothing is taken. A right one clears the count.
PinOutcome pressPin(PinPad& pad, Action key, int digit, const std::string& pin, uint32_t now);
std::vector<Item> layoutPin(const PinPad& pad, uint32_t now, int width, int height, bool round);

// --- The test pattern (decision 11)

// Where its parts lie: Region items named "colour bars", "ramp red", "ramp
// green", "ramp blue", "grey steps", "stripes", "circle" (its bounding
// square, drawn over all the rest), and the Text TEST_PATTERN_HINT. The old
// built-in project's boxes were here too until the user dropped them
// (2026-11-27). The grid runs over the whole
// screen every gridStep pixels.
std::vector<Item> layoutTestPattern(int width, int height, bool round);
int gridStep(int width, int height);
// The radius of the circle drawn round each finger.
int fingerRadius(int width, int height);

// --- The test pattern's way back (decision 11)

constexpr uint32_t LONG_PRESS_MS = 2000;
constexpr int LONG_PRESS_DRIFT = 40;

// One finger held still this long anywhere goes back; one that moves further
// than the drift, or lifts before, does not - nor does a press that had more
// than one finger at any moment: the pattern is for laying fingers on it and
// watching them, and several held a while must not close it (2026-11-27).
struct LongPress {
  bool down = false;
  bool fired = false;
  int x = 0, y = 0;
  uint32_t since = 0;
  // Feed every touch sample: how many fingers, the first one's place. True
  // once, when the press is long enough.
  bool sample(int fingers, int px, int py, uint32_t now);
};

// The cursor at the end of the line typed into: it blinks, and stands still
// for one beat after every key, so it never vanishes under the typing.
struct CaretBlink {
  static constexpr uint32_t BEAT_MS = 530;
  bool on = true;
  uint32_t since = 0;
  void restart(uint32_t now) { on = true, since = now; }
  // True when it changed and has to be drawn.
  bool tick(uint32_t now) {
    if (now - since < BEAT_MS) return false;
    on = !on;
    since = now;
    return true;
  }
};

// The line typed into, or nullptr on a page without one.
const Item* typedLine(const std::vector<Item>& items);

// Whether a finger landing at (px, py) takes the cursor: on the line, or up
// to a quarter of its height above it, short of a tap on the title. Below it the keys' reach begins.
bool takesCaret(const Item& line, int px, int py);

// A finger on the line: it lands the cursor roughly, then every STEP px
// along moves it one character - by how far the finger went, not where it
// is, so it may slide off the line and uncover it.
struct CaretDrag {
  static constexpr int STEP = 12;
  bool active = false;
  int x = 0;
  int from = 0;
  void begin(int px, int back) { active = true, x = px, from = back; }
  // The characters after the cursor now, of `length`.
  int at(int px, int length) {
    const int steps = (px - x) / STEP;
    int back = from - steps;
    if (back >= 0 && back <= length) return back;
    // Past an end: the way back counts from here, not from where it ran to.
    back = back < 0 ? 0 : length;
    from = back;
    x = px;
    return back;
  }
};

// --- Hit testing and description

// The item a tap at (px, py) acts on, or nullptr: only items with an action.
// Beside a keyboard's key the nearest one counts, up to half a key away, as
// on the project's keyboard (keyboard::keyAt): on the 4" taps 1 to 10 px off
// a key were lost, and typing a WiFi password felt stuck (2026-12-12).
const Item* itemAt(const std::vector<Item>& items, int px, int py);

// A keyboard's key acts when the finger lands; everything else when it lifts
// on the item it went down on.
bool actsOnPress(const Item& item);

// What the log may say about an item acted on: its label, but never which
// key - a password or the PIN would stand in the serial log.
std::string logLabel(const Item& item);

// Pages where the places touched spell out what is typed: their coordinates
// stay out of the log as well.
bool typing(Page page);

// The ring's focus (K2): an index into the page's items, -1 for none.
// `detents` steps over the items with an action, wrapping round; from none,
// right lands on the first and left on the last. A focus no longer on an
// item with an action (the page drawn anew) moves to the next one that is.
int moveFocus(const std::vector<Item>& items, int focus, int detents);
// Marks the item at `focus` focused, every other one not.
void applyFocus(std::vector<Item>& items, int focus);

// The page as JSON, for a test to tap by labels (and "focused":true on the
// item the ring is on):
// {"page":"main","items":[{"kind","action","index","label","detail","tone","detailTone","marked","x","y","w","h"}]}
std::string describe(Page page, const std::vector<Item>& items);
const char* pageName(Page page);

}  // namespace deviceui
