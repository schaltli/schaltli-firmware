// The device's own settings (settings/DeviceUi.h), on the PC:
//
//   pio test -e native -f test_device_ui
//
// Designer docs/2026-11-18-device-settings.md, tasks/device-settings-todo.md
// F1: the state lines, every page laid out on every screen the boards have,
// taps finding what they hit, the WiFi list, the MQTT form, the Display
// choices, the PIN pad and its lock, the test pattern's long press.

#include <unity.h>

#include <cstdio>
#include <string>

#include "settings/DeviceUi.h"

using namespace deviceui;

void setUp() {}
void tearDown() {}

struct Screen {
  int w, h;
  bool round;
};
// The 4.3B and 7", the 4", the Knob and T-Encoder, the PaperS3.
static const Screen SCREENS[] = {{800, 480, false}, {480, 480, false}, {360, 360, true}, {390, 390, true}, {960, 540, false}};

// The longest a board writes: an RGB board with its touch controller (#86).
static const char* const HARDWARE = "ESP32-S3 v0.2, 16 MB flash, 8 MB PSRAM, touch GT911 fw 1060 cfg 65";

// And the longest restart line: counts and the last crash (#86).
static const char* const RESTARTS = "Starts: 1234 power-on, 56 crashes, 78 brownouts - last crash 0x4202c81a, elf 3fa2b1c0";

static const char* const BATTERY = "Display battery: 4.05 V, 100 %, charging";

static Status fullStatus() {
  Status s;
  s.deviceName = "waveshare-touch-lcd-4v3b-a1b2c3";
  s.firmware = "fw-2026.11.27.1";
  s.hardware = HARDWARE;
  s.restarts = RESTARTS;
  s.hasProject = true;
  s.wifi = WifiState::Up;
  s.ssid = "Camper";
  s.ip = "192.168.1.117";
  s.rssi = -60;
  s.mqtt = MqttState::Up;
  s.mqttHost = "192.168.1.10";
  s.mqttPort = 1883;
  s.testInterfaceOn = true;
  return s;
}

static const Item* find(const std::vector<Item>& items, const std::string& label) {
  for (const Item& i : items)
    if (i.label == label) return &i;
  return nullptr;
}

// Every item inside the screen, every item with an action at least 12 px
// tall, no two of those overlapping, and a tap in each one's middle finds it.
static void checkLayout(const std::vector<Item>& items, const Screen& sc) {
  for (const Item& i : items) {
    TEST_ASSERT_TRUE_MESSAGE(i.x >= 0 && i.y >= 0, i.label.c_str());
    TEST_ASSERT_TRUE_MESSAGE(i.x + i.w <= sc.w && i.y + i.h <= sc.h, i.label.c_str());
    TEST_ASSERT_TRUE_MESSAGE(i.w > 0 && i.h > 0, i.label.c_str());
  }
  for (size_t a = 0; a < items.size(); a++) {
    const Item& p = items[a];
    if (p.action == Action::None) continue;
    TEST_ASSERT_TRUE_MESSAGE(p.h >= 12, p.label.c_str());
    for (size_t b = a + 1; b < items.size(); b++) {
      const Item& q = items[b];
      if (q.action == Action::None) continue;
      const bool apart = p.x + p.w <= q.x || q.x + q.w <= p.x || p.y + p.h <= q.y || q.y + q.h <= p.y;
      TEST_ASSERT_TRUE_MESSAGE(apart, (p.label + " / " + q.label).c_str());
    }
    TEST_ASSERT_EQUAL_PTR(&p, itemAt(items, p.x + p.w / 2, p.y + p.h / 2));
  }
}

// On a round screen every corner of every item inside the circle (the
// main page's own layout, K1).
static void checkInsideCircle(const std::vector<Item>& items, const Screen& sc) {
  if (!sc.round) return;
  const double r = sc.w / 2.0;
  for (const Item& i : items) {
    for (int cx : {i.x, i.x + i.w}) {
      for (int cy : {i.y, i.y + i.h}) {
        const double dx = cx - r, dy = cy - r;
        TEST_ASSERT_TRUE_MESSAGE(dx * dx + dy * dy <= r * r, i.label.c_str());
      }
    }
  }
}

// --- State lines

void test_wifi_lines() {
  Status s;
  TEST_ASSERT_EQUAL_STRING("Not set up", wifiLine(s).text.c_str());
  TEST_ASSERT_TRUE(wifiLine(s).tone == Tone::Alarm);
  s.ssid = "Camper";
  s.wifi = WifiState::Connecting;
  TEST_ASSERT_EQUAL_STRING("Connecting to Camper", wifiLine(s).text.c_str());
  s.wifi = WifiState::Up;
  s.ip = "192.168.1.117";
  TEST_ASSERT_EQUAL_STRING("Camper - 192.168.1.117", wifiLine(s).text.c_str());
  TEST_ASSERT_TRUE(wifiLine(s).tone == Tone::Good);
  s.wifi = WifiState::Lost;
  TEST_ASSERT_EQUAL_STRING("Camper does not answer", wifiLine(s).text.c_str());
  TEST_ASSERT_TRUE(wifiLine(s).tone == Tone::Alarm);
}

void test_mqtt_lines() {
  Status s;
  TEST_ASSERT_EQUAL_STRING("Not set up", mqttLine(s).text.c_str());
  s.mqttHost = "192.168.1.10";
  s.mqtt = MqttState::Unreachable;
  TEST_ASSERT_EQUAL_STRING("192.168.1.10:1883 - not reachable", mqttLine(s).text.c_str());
  TEST_ASSERT_TRUE(mqttLine(s).tone == Tone::Alarm);
  s.mqtt = MqttState::Up;
  TEST_ASSERT_EQUAL_STRING("192.168.1.10:1883 - connected", mqttLine(s).text.c_str());
  TEST_ASSERT_TRUE(mqttLine(s).tone == Tone::Good);
}

void test_signal_bars() {
  TEST_ASSERT_EQUAL(4, signalBars(-50));
  TEST_ASSERT_EQUAL(3, signalBars(-60));
  TEST_ASSERT_EQUAL(2, signalBars(-70));
  TEST_ASSERT_EQUAL(1, signalBars(-85));
  TEST_ASSERT_EQUAL(0, signalBars(-95));
  TEST_ASSERT_EQUAL(0, signalBars(0));
}

// --- The main page

void test_main_page_with_a_project() {
  Status s = fullStatus();
  for (const Screen& sc : SCREENS) {
    // No round board measures its battery yet; there the third small line would
    // not fit beside a taken name.
    s.battery = sc.round ? "" : BATTERY;
    const auto items = layoutMain(s, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    checkInsideCircle(items, sc);
    TEST_ASSERT_NOT_NULL(find(items, HEADLINE));
    if (!sc.round) TEST_ASSERT_NOT_NULL(find(items, BATTERY));
    TEST_ASSERT_NULL(find(items, NO_PROJECT_LINE));
    const Item* wifi = find(items, "WiFi");
    TEST_ASSERT_NOT_NULL(wifi);
    TEST_ASSERT_EQUAL_STRING("Camper - 192.168.1.117", wifi->detail.c_str());
    TEST_ASSERT_TRUE(wifi->action == Action::OpenWifi);
    TEST_ASSERT_TRUE(find(items, "MQTT")->action == Action::OpenMqtt);
    TEST_ASSERT_TRUE(find(items, "Display")->action == Action::OpenDisplay);
    TEST_ASSERT_TRUE(find(items, "Test pattern")->action == Action::OpenTestPattern);
    TEST_ASSERT_TRUE(find(items, "Restart")->action == Action::Restart);
    TEST_ASSERT_TRUE(find(items, "Close")->action == Action::Close);
    TEST_ASSERT_TRUE(find(items, "Test interface on")->action == Action::TestInterfaceOff);
    TEST_ASSERT_TRUE(find(items, "Test interface on")->tone == Tone::Alarm);
    TEST_ASSERT_NOT_NULL(find(items, "Version: fw-2026.11.27.1"));
    TEST_ASSERT_NOT_NULL(find(items, HARDWARE));
    TEST_ASSERT_NOT_NULL(find(items, RESTARTS));
  }
}

// The same on the rectangular ones, with every line there is: no entry reaches
// into the bottom row, neither its buttons nor the version. With the battery's
// line «Test pattern» did on the PaperS3 (2026-12-30).
void test_main_page_rectangular_worst_case() {
  Status s = fullStatus();
  s.hasProject = false;
  s.battery = BATTERY;
  for (const Screen& sc : SCREENS) {
    if (sc.round) continue;
    for (bool taken : {false, true}) {
      s.nameTaken = taken;
      const auto items = layoutMain(s, sc.w, sc.h, sc.round);
      checkLayout(items, sc);
      const Item* last = find(items, "Test pattern");
      const Item* version = find(items, "Version: fw-2026.11.27.1");
      TEST_ASSERT_NOT_NULL(last);
      TEST_ASSERT_NOT_NULL(version);
      TEST_ASSERT_LESS_OR_EQUAL(version->y, last->y + last->h);
    }
  }
}

// A round screen in the worst case - no project, the test interface on, the
// long version of a build of one's own: everything still inside the circle,
// the version on two lines.
void test_main_page_round_worst_case() {
  Status s = fullStatus();
  s.hasProject = false;
  s.firmware = "fw-2026.11.24.1-13-g03f0dc4ca7-dirty";
  for (const Screen& sc : SCREENS) {
    if (!sc.round) continue;
    const auto items = layoutMain(s, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    checkInsideCircle(items, sc);
    TEST_ASSERT_EQUAL(2, find(items, "Version: fw-2026.11.24.1-13-g03f0dc4ca7-dirty")->lines);
    TEST_ASSERT_EQUAL_STRING(s.deviceName.c_str(), find(items, "Change name")->detail.c_str());
    TEST_ASSERT_NOT_NULL(find(items, HARDWARE));
    TEST_ASSERT_EQUAL(2, find(items, RESTARTS)->lines);  // in one, cut at the right on the Knob (2026-12-12)
  }
}

void test_main_page_with_no_project_and_no_wifi() {
  Status s;
  s.deviceName = "waveshare-touch-lcd-4v3b-a1b2c3";
  s.firmware = "fw-2026.11.27.1";
  for (const Screen& sc : SCREENS) {
    const auto items = layoutMain(s, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    checkInsideCircle(items, sc);
    TEST_ASSERT_NOT_NULL(find(items, NO_PROJECT_LINE));
    TEST_ASSERT_NULL(find(items, "Close"));  // nothing to go back to
    TEST_ASSERT_NULL(find(items, "Test interface on"));
    TEST_ASSERT_TRUE(find(items, "WiFi")->detailTone == Tone::Alarm);
    TEST_ASSERT_TRUE(find(items, "MQTT")->detailTone == Tone::Alarm);
  }
}

void test_frame_band() {
  TEST_ASSERT_EQUAL(8, frameBand(800, 480, false));
  TEST_ASSERT_EQUAL(0, frameBand(360, 360, true));
  const Area a = contentArea(800, 480, false);
  TEST_ASSERT_TRUE(a.x > frameBand(800, 480, false));
}

// --- The WiFi page

void test_network_list() {
  const std::vector<Network> scan = {
      {"Neighbour", -80, true}, {"", -40, true}, {"Camper", -70, true}, {"Camper", -55, true}, {"Cafe", -60, false}};
  const auto list = listNetworks(scan, "Camper");
  TEST_ASSERT_EQUAL(3, (int)list.size());
  TEST_ASSERT_EQUAL_STRING("Camper", list[0].ssid.c_str());  // current first
  TEST_ASSERT_EQUAL(-55, list[0].rssi);                       // its strongest
  TEST_ASSERT_EQUAL_STRING("Cafe", list[1].ssid.c_str());
  TEST_ASSERT_EQUAL_STRING("Neighbour", list[2].ssid.c_str());
}

void test_wifi_page_pages_through_a_long_list() {
  for (const Screen& sc : SCREENS) {
    WifiPage p;
    p.current = "Net 0";
    for (int i = 0; i < 30; i++) p.networks.push_back({"Net " + std::to_string(i), -50 - i, true});
    auto items = layoutWifi(p, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    const int rows = networkRows(sc.w, sc.h, sc.round);
    int shown = 0;
    for (const Item& i : items) shown += i.kind == ItemKind::Network;
    TEST_ASSERT_EQUAL(rows, shown);
    TEST_ASSERT_TRUE(find(items, "Net 0")->marked);
    TEST_ASSERT_NULL(find(items, "Previous"));
    TEST_ASSERT_NOT_NULL(find(items, "Next"));
    p.first = 30 - rows;
    items = layoutWifi(p, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_NOT_NULL(find(items, "Previous"));
    TEST_ASSERT_NULL(find(items, "Next"));
    TEST_ASSERT_TRUE(find(items, "Net 29")->action == Action::PickNetwork);
    TEST_ASSERT_EQUAL(29, find(items, "Net 29")->index);
  }
}

void test_wifi_page_tells_a_failed_search_from_an_empty_one() {
  for (const Screen& sc : SCREENS) {
    WifiPage p;
    auto items = layoutWifi(p, sc.w, sc.h, sc.round);
    TEST_ASSERT_NOT_NULL(find(items, "No network found"));
    p.failed = true;
    items = layoutWifi(p, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_NULL(find(items, "No network found"));
    TEST_ASSERT_TRUE(find(items, "Search failed - tap Scan")->tone == Tone::Alarm);
    TEST_ASSERT_TRUE(find(items, "Scan")->action == Action::Rescan);
    p.scanning = true;  // the next search says only that it runs
    items = layoutWifi(p, sc.w, sc.h, sc.round);
    TEST_ASSERT_NOT_NULL(find(items, "Looking for networks..."));
    TEST_ASSERT_NULL(find(items, "Search failed - tap Scan"));
  }
}

// --- The keyboard as a page

// Types `text` by tapping keys found by their labels, through Shift and the
// digits as a finger - or HIL over USB - would.
static void typeByLabels(keyboard::State& st, const Screen& sc, const std::string& text) {
  for (char ch : text) {
    const std::string want(1, ch);
    bool typed = false;
    for (int attempt = 0; attempt < 4 && !typed; attempt++) {
      const auto items = layoutKeyboard(st, "Password for Camper", false, sc.w, sc.h, sc.round);
      const Item* key = find(items, want);
      if (key != nullptr) {
        keyboard::press(st, *keyOf(st, key->index, sc.w, sc.h, sc.round));
        typed = true;
        break;
      }
      // Not on this layer: upper case through Shift, else the other layer.
      const bool upper = ch >= 'A' && ch <= 'Z';
      const Item* sw = find(items, upper && st.layer == keyboard::Layer::Lower ? "Shift"
                                    : st.layer == keyboard::Layer::Symbols   ? "ABC"
                                                                             : "123");
      TEST_ASSERT_NOT_NULL_MESSAGE(sw, want.c_str());
      keyboard::press(st, *keyOf(st, sw->index, sc.w, sc.h, sc.round));
    }
    TEST_ASSERT_TRUE_MESSAGE(typed, want.c_str());
  }
}

void test_keyboard_page() {
  for (const Screen& sc : SCREENS) {
    keyboard::State st;
    st.layout = keyboard::Layout::EnUS;
    st.bounds = textfield::bounds(8, 63);
    auto items = layoutKeyboard(st, "Password for Camper", false, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    checkInsideCircle(items, sc);
    if (sc.round) {
      // Each row as wide as the circle there (K2): «Shift» and «Cancel» wide
      // enough for their names in the LiliGo's smallest face (13 px).
      const Item* letter = find(items, "q");
      printf("round %d: q %d, Shift %d, Cancel %d, Space %d\n", sc.w, letter->w, find(items, "Shift")->w,
             find(items, "Cancel")->w, find(items, "Space")->w);
      TEST_ASSERT_TRUE(find(items, "Shift")->w >= sc.w * 24 * 5 / 1000 + 6);
      TEST_ASSERT_TRUE(find(items, "Cancel")->w >= sc.w * 24 * 6 / 1000 + 6);
      TEST_ASSERT_TRUE(letter->w >= sc.w * 7 / 100);
    }
    TEST_ASSERT_NOT_NULL(find(items, "Password for Camper"));
    TEST_ASSERT_FALSE(find(items, "OK")->marked);  // under eight characters
    typeByLabels(st, sc, "Van2026!x");
    TEST_ASSERT_EQUAL_STRING("Van2026!x", st.text.c_str());
    items = layoutKeyboard(st, "Password for Camper", false, sc.w, sc.h, sc.round);
    TEST_ASSERT_TRUE(find(items, "OK")->marked);
    TEST_ASSERT_NOT_NULL(find(items, "Van2026!x"));  // the line shows what is typed
    TEST_ASSERT_NOT_NULL(find(layoutKeyboard(st, "t", true, sc.w, sc.h, sc.round), "*********"));
    TEST_ASSERT_NOT_NULL(find(items, "Del"));
    TEST_ASSERT_NOT_NULL(find(items, "Cancel"));
  }
}

// Taps beside a key of the 4"'s keyboard, as a finger made them while a WiFi
// password was typed (2026-12-12): four of six did nothing.
void test_a_tap_beside_a_key_types_it() {
  keyboard::State st;
  st.layout = keyboard::Layout::EnUS;
  auto items = layoutKeyboard(st, "Password for Camper", true, 480, 480, false);
  const int taps[][2] = {{34, 477}, {34, 472}, {26, 468}, {24, 458}};
  for (const auto& t : taps) {
    const Item* hit = itemAt(items, t[0], t[1]);
    TEST_ASSERT_NOT_NULL(hit);
    TEST_ASSERT_EQUAL_STRING("123", hit->label.c_str());
    TEST_ASSERT_TRUE(actsOnPress(*hit));
  }
  st.layer = keyboard::Layer::Symbols;
  items = layoutKeyboard(st, "Password for Camper", true, 480, 480, false);
  const int edge[][2] = {{8, 327}, {9, 325}, {14, 330}};
  for (const auto& t : edge) TEST_ASSERT_EQUAL_STRING("1", itemAt(items, t[0], t[1])->label.c_str());
  // Not from anywhere, and no other page's items reach beyond themselves.
  TEST_ASSERT_NULL(itemAt(items, 240, 60));
  Item row;
  row.action = Action::OpenWifi;
  row.x = 10, row.y = 10, row.w = 100, row.h = 40;
  TEST_ASSERT_NULL(itemAt({row}, 10, 52));
  TEST_ASSERT_FALSE(actsOnPress(row));
}

void test_the_cursor_blinks() {
  keyboard::State st;
  const auto items = layoutKeyboard(st, "Name", false, 480, 480, false);
  TEST_ASSERT_NOT_NULL(typedLine(items));  // with nothing typed yet as well
  TEST_ASSERT_NULL(typedLine(layoutWifi(WifiPage(), 480, 480, false)));
  CaretBlink caret;
  caret.restart(1000);
  TEST_ASSERT_FALSE(caret.tick(1529));
  TEST_ASSERT_TRUE(caret.tick(1530));
  TEST_ASSERT_FALSE(caret.on);
  caret.restart(1600);  // a key: shown again at once, for a whole beat
  TEST_ASSERT_TRUE(caret.on);
  TEST_ASSERT_FALSE(caret.tick(2129));
  TEST_ASSERT_TRUE(caret.tick(2130));
}

void test_the_cursor_moves() {
  keyboard::State st;
  st.layout = keyboard::Layout::EnUS;
  st.bounds = textfield::bounds(0, 63);
  st.text = "c\xC3\xBCmper";  // «cümper»
  st.back = 4;
  const Screen sc{480, 480, false};
  auto items = layoutKeyboard(st, "t", false, sc.w, sc.h, sc.round);
  TEST_ASSERT_EQUAL_INT(4, typedLine(items)->back);
  TEST_ASSERT_TRUE(describe(Page::Name, items).find("\"back\":4") != std::string::npos);
  keyboard::press(st, *keyOf(st, find(items, "a")->index, sc.w, sc.h, sc.round));
  TEST_ASSERT_EQUAL_STRING("c\xC3\xBC" "amper", st.text.c_str());
  keyboard::press(st, *keyOf(st, find(items, "Del")->index, sc.w, sc.h, sc.round));
  keyboard::press(st, *keyOf(st, find(items, "Del")->index, sc.w, sc.h, sc.round));
  TEST_ASSERT_EQUAL_STRING("cmper", st.text.c_str());  // the ü whole
  st.back = 5;  // at the start Del has nothing to take
  keyboard::press(st, *keyOf(st, find(items, "Del")->index, sc.w, sc.h, sc.round));
  TEST_ASSERT_EQUAL_STRING("cmper", st.text.c_str());

  CaretDrag drag;
  drag.begin(100, 3);
  TEST_ASSERT_EQUAL_INT(3, drag.at(111, 5));
  TEST_ASSERT_EQUAL_INT(2, drag.at(112, 5));
  TEST_ASSERT_EQUAL_INT(4, drag.at(88, 5));
  TEST_ASSERT_EQUAL_INT(0, drag.at(300, 5));  // past the end
  TEST_ASSERT_EQUAL_INT(1, drag.at(288, 5));  // and at once back again
  TEST_ASSERT_EQUAL_INT(5, drag.at(10, 5));

  const Item* line = typedLine(items);
  TEST_ASSERT_TRUE(takesCaret(*line, line->x + 5, line->y - line->h / 4));
  TEST_ASSERT_FALSE(takesCaret(*line, line->x + 5, line->y - line->h / 2));
  TEST_ASSERT_FALSE(takesCaret(*line, line->x + 5, line->y + line->h));
}

void test_the_log_names_no_key() {
  Item key;
  key.label = "7";
  key.action = Action::KeyPress;
  TEST_ASSERT_EQUAL_STRING("(a key)", logLabel(key).c_str());
  key.action = Action::PinDigit;
  TEST_ASSERT_EQUAL_STRING("(a key)", logLabel(key).c_str());
  key.action = Action::OpenWifi;
  TEST_ASSERT_EQUAL_STRING("7", logLabel(key).c_str());
  TEST_ASSERT_TRUE(typing(Page::WifiPassword));
  TEST_ASSERT_FALSE(typing(Page::Wifi));
}

void test_wifi_page_message() {
  WifiPage p;
  p.networks = {{"Camper", -60, true}};
  p.message = {"Could not connect to Camper", Tone::Alarm};
  for (const Screen& sc : SCREENS) {
    const auto items = layoutWifi(p, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_TRUE(find(items, "Could not connect to Camper")->tone == Tone::Alarm);
    TEST_ASSERT_NOT_NULL(find(items, "Camper"));
  }
}

// --- The MQTT page

void test_mqtt_form() {
  MqttForm f;
  TEST_ASSERT_FALSE(canSave(f));  // no host
  takeField(f, MqttField::Host, "192.168.1.10");
  TEST_ASSERT_TRUE(canSave(f));
  takeField(f, MqttField::Port, "70000");
  TEST_ASSERT_FALSE(canSave(f));
  takeField(f, MqttField::Port, "123456");  // cut to five
  TEST_ASSERT_EQUAL_STRING("12345", f.port.c_str());
  takeField(f, MqttField::Port, "1883");
  TEST_ASSERT_TRUE(canSave(f));
  const keyboard::State k = editField(f, MqttField::Host, keyboard::Layout::DeCH);
  TEST_ASSERT_EQUAL_STRING("192.168.1.10", k.text.c_str());
  TEST_ASSERT_EQUAL(1, k.bounds.minLength);
  // The port's keyboard opens on the layer with the digits.
  const keyboard::State kp = editField(f, MqttField::Port, keyboard::Layout::DeCH);
  bool digits = false;
  for (const auto& row : keyboard::rows(kp.layout, kp.layer))
    for (const auto& key : row) digits = digits || key.text == "1";
  TEST_ASSERT_TRUE(digits);
  for (const Screen& sc : SCREENS) {
    auto items = layoutMqtt(f, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_NULL(find(items, "Password"));
    TEST_ASSERT_TRUE(find(items, "Save")->marked);
    f.more = true;
    f.password = "geheim";
    f.message = "Could not connect to 192.168.1.10:1883";
    items = layoutMqtt(f, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_EQUAL_STRING("******", find(items, "Password")->detail.c_str());
    TEST_ASSERT_NULL(find(items, "TLS"));  // no TLS client on a board (#70)
    TEST_ASSERT_TRUE(find(items, "Could not connect to 192.168.1.10:1883")->tone == Tone::Alarm);
    TEST_ASSERT_NOT_NULL(find(items, "Less"));
    f.more = false;
    f.message.clear();
  }
}

// --- The Display page

void test_display_choices() {
  DisplayForm f;
  f.displayOffSeconds = 15;
  nextChoice(f, 0);
  TEST_ASSERT_EQUAL(30, (int)f.displayOffSeconds);
  f.displayOffSeconds = 3600;
  nextChoice(f, 0);
  TEST_ASSERT_EQUAL(0, (int)f.displayOffSeconds);
  TEST_ASSERT_EQUAL_STRING("Never", displayOffLabel(0).c_str());
  nextChoice(f, 0);
  TEST_ASSERT_EQUAL(15, (int)f.displayOffSeconds);
  f.displayOffSeconds = 42;  // set elsewhere: the first choice
  nextChoice(f, 0);
  TEST_ASSERT_EQUAL(15, (int)f.displayOffSeconds);
  TEST_ASSERT_EQUAL_STRING("5 min", displayOffLabel(300).c_str());

  f.screenIds = {"s1", "s2"};
  f.screenNames = {"Home", "Licht"};
  nextChoice(f, 1);
  TEST_ASSERT_EQUAL_STRING("s1", f.idleScreenId.c_str());
  nextChoice(f, 1);
  TEST_ASSERT_EQUAL_STRING("s2", f.idleScreenId.c_str());
  nextChoice(f, 1);
  TEST_ASSERT_EQUAL_STRING("", f.idleScreenId.c_str());

  f.layout = keyboard::Layout::EnUS;
  nextChoice(f, 2);
  TEST_ASSERT_TRUE(f.layout == keyboard::Layout::DeCH);

  f.idleScreenId = "s2";
  for (const Screen& sc : SCREENS) {
    const auto items = layoutDisplay(f, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_EQUAL_STRING("Licht", find(items, "On wake")->detail.c_str());
    TEST_ASSERT_EQUAL_STRING("de-CH", find(items, "Keyboard")->detail.c_str());
    TEST_ASSERT_NULL(find(items, "Display off after"));
    TEST_ASSERT_NULL(find(items, "Start screen"));
  }
}

// The night screen (designer docs/2026-12-06-night-screen.md): «Idle after»,
// «Then», «Idle brightness», «On wake», in that order on the page.
void test_display_night_screen() {
  DisplayForm f;
  f.screenIds = {"s1", "s2"};
  f.screenNames = {"Home", "Nacht"};
  // Nothing chosen: «Display off» and «Last screen», as every device did.
  auto items = layoutDisplay(f, 800, 480, false);
  TEST_ASSERT_EQUAL_STRING("15 s", find(items, "Idle after")->detail.c_str());
  TEST_ASSERT_EQUAL_STRING("Display off", find(items, "Then")->detail.c_str());
  TEST_ASSERT_EQUAL_STRING("Last screen", find(items, "On wake")->detail.c_str());
  TEST_ASSERT_EQUAL(0, find(items, "Idle after")->index);
  TEST_ASSERT_EQUAL(4, find(items, "Then")->index);
  TEST_ASSERT_EQUAL(1, find(items, "On wake")->index);
  TEST_ASSERT_TRUE(find(items, "Idle after")->y < find(items, "Then")->y);
  TEST_ASSERT_TRUE(find(items, "Then")->y < find(items, "On wake")->y);
  // No brightness without a night screen, even where the light dims.
  f.dims = true;
  TEST_ASSERT_NULL(find(layoutDisplay(f, 480, 480, false), "Idle brightness"));

  // «Then» steps Display off, each screen, Display off.
  nextChoice(f, 4);
  TEST_ASSERT_EQUAL_STRING("s1", f.nightScreenId.c_str());
  nextChoice(f, 4);
  TEST_ASSERT_EQUAL_STRING("s2", f.nightScreenId.c_str());
  for (const Screen& sc : SCREENS) {
    items = layoutDisplay(f, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_EQUAL_STRING("Nacht", find(items, "Then")->detail.c_str());
    const Item* bright = find(items, "Idle brightness");
    TEST_ASSERT_NOT_NULL(bright);
    TEST_ASSERT_EQUAL(5, bright->index);
    TEST_ASSERT_EQUAL_STRING("25 %", bright->detail.c_str());
    TEST_ASSERT_TRUE(find(items, "Then")->y < bright->y && bright->y < find(items, "On wake")->y);
  }
  // A light that knows only on and off (4.3B, 7"), or none (PaperS3): no row.
  f.dims = false;
  TEST_ASSERT_NULL(find(layoutDisplay(f, 800, 480, false), "Idle brightness"));
  f.dims = true;
  nextChoice(f, 4);
  TEST_ASSERT_EQUAL_STRING("", f.nightScreenId.c_str());

  // «Idle brightness» steps 10, 25, 50, 100.
  f.nightScreenId = "s2";
  nextChoice(f, 5);
  TEST_ASSERT_EQUAL(50, f.idleBrightness);
  nextChoice(f, 5);
  TEST_ASSERT_EQUAL(100, f.idleBrightness);
  nextChoice(f, 5);
  TEST_ASSERT_EQUAL(10, f.idleBrightness);
  TEST_ASSERT_EQUAL_STRING("10 %", find(layoutDisplay(f, 480, 480, false), "Idle brightness")->detail.c_str());

  // «Never» idles never: no «Then», no brightness; «On wake» stays (boot).
  f.displayOffSeconds = 0;
  items = layoutDisplay(f, 480, 480, false);
  TEST_ASSERT_NULL(find(items, "Then"));
  TEST_ASSERT_NULL(find(items, "Idle brightness"));
  TEST_ASSERT_NOT_NULL(find(items, "On wake"));
}

// A screen the project no longer has: the fallback is shown, the id stays.
void test_display_missing_screen() {
  DisplayForm f;
  f.dims = true;
  f.screenIds = {"s1"};
  f.screenNames = {"Home"};
  f.nightScreenId = "gone";
  f.idleScreenId = "gone too";
  const auto items = layoutDisplay(f, 480, 480, false);
  TEST_ASSERT_EQUAL_STRING("Display off", find(items, "Then")->detail.c_str());
  TEST_ASSERT_EQUAL_STRING("Last screen", find(items, "On wake")->detail.c_str());
  TEST_ASSERT_NULL(find(items, "Idle brightness"));
  TEST_ASSERT_EQUAL_STRING("gone", f.nightScreenId.c_str());
  // A tap from a missing screen goes to the first.
  nextChoice(f, 4);
  TEST_ASSERT_EQUAL_STRING("s1", f.nightScreenId.c_str());
  TEST_ASSERT_TRUE(nightScreenShown(f));
}

// «Wake mode» and «Test wake-up» (#86): only on a board that offers them.
void test_display_wake_mode() {
  DisplayForm f;
  for (const Screen& sc : SCREENS) {
    const auto items = layoutDisplay(f, sc.w, sc.h, sc.round);
    TEST_ASSERT_NULL(find(items, "Wake mode"));
    TEST_ASSERT_NULL(find(items, "Test wake-up"));
  }
  f.offersWakeMode = true;
  f.screenIds = {"s1"};
  f.screenNames = {"A screen with a long name"};
  f.idleScreenId = "s1";
  // The RGB boards: the 4.3B and 7", and the 4".
  for (const Screen& sc : {Screen{800, 480, false}, Screen{480, 480, false}}) {
    const auto items = layoutDisplay(f, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    const Item* mode = find(items, "Wake mode");
    TEST_ASSERT_NOT_NULL(mode);
    TEST_ASSERT_EQUAL(3, mode->index);
    TEST_ASSERT_EQUAL_STRING("Normal", mode->detail.c_str());
    const Item* test = find(items, "Test wake-up");
    TEST_ASSERT_NOT_NULL(test);
    TEST_ASSERT_TRUE(test->action == Action::TestWake);
    TEST_ASSERT_TRUE(test->y >= mode->y + mode->h);
    TEST_ASSERT_TRUE(test->y + test->h <= sc.h);
  }

  nextChoice(f, 3);
  TEST_ASSERT_TRUE(f.wakeMode == WakeMode::PanelRestart);
  TEST_ASSERT_EQUAL_STRING("Panel restart", find(layoutDisplay(f, 800, 480, false), "Wake mode")->detail.c_str());
  nextChoice(f, 3);
  TEST_ASSERT_TRUE(f.wakeMode == WakeMode::KeepBacklight);
  TEST_ASSERT_EQUAL_STRING("Keep backlight", wakeModeLabel(f.wakeMode));
  nextChoice(f, 3);
  TEST_ASSERT_TRUE(f.wakeMode == WakeMode::SystemRestart);
  TEST_ASSERT_EQUAL_STRING("System restart", find(layoutDisplay(f, 800, 480, false), "Wake mode")->detail.c_str());
  nextChoice(f, 3);
  TEST_ASSERT_TRUE(f.wakeMode == WakeMode::Normal);

  // The fullest page: a 4" with a night screen at its brightness.
  f.dims = true;
  f.nightScreenId = "s1";
  const auto full = layoutDisplay(f, 480, 480, false);
  checkLayout(full, Screen{480, 480, false});
  TEST_ASSERT_TRUE(find(full, "Test wake-up")->y >= find(full, "Wake mode")->y + find(full, "Wake mode")->h);
}

// «Pixel clock» (#94): only where the board offers it, the 4.3B; it steps
// 12, 14, 16 and round, the board's own marked «recommended».
void test_display_pixel_clock() {
  DisplayForm f;
  f.offersWakeMode = true;
  TEST_ASSERT_NULL(find(layoutDisplay(f, 800, 480, false), "Pixel clock"));
  f.offersPixelClock = true;
  f.screenIds = {"s1"};
  f.screenNames = {"A screen with a long name"};
  // The 4.3B's fullest page: a night screen, and no dimming (its backlight
  // is on or off) - every row and «Test wake-up» still on the glass.
  f.nightScreenId = "s1";
  const auto items = layoutDisplay(f, 800, 480, false);
  checkLayout(items, Screen{800, 480, false});
  const Item* clock = find(items, "Pixel clock");
  TEST_ASSERT_NOT_NULL(clock);
  TEST_ASSERT_EQUAL(6, clock->index);
  TEST_ASSERT_TRUE(clock->action == Action::NextChoice);
  TEST_ASSERT_EQUAL_STRING("12 MHz (recommended)", clock->detail.c_str());
  TEST_ASSERT_TRUE(clock->y >= find(items, "Wake mode")->y + find(items, "Wake mode")->h);
  const Item* test = find(items, "Test wake-up");
  TEST_ASSERT_TRUE(test->y >= clock->y + clock->h);
  TEST_ASSERT_TRUE(test->y + test->h <= 480);

  nextChoice(f, 6);
  TEST_ASSERT_EQUAL(14, f.pixelClockMHz);
  TEST_ASSERT_EQUAL_STRING("14 MHz", find(layoutDisplay(f, 800, 480, false), "Pixel clock")->detail.c_str());
  nextChoice(f, 6);
  TEST_ASSERT_EQUAL(16, f.pixelClockMHz);
  TEST_ASSERT_EQUAL_STRING("16 MHz", pixelClockLabel(16, 12).c_str());
  nextChoice(f, 6);
  TEST_ASSERT_EQUAL(12, f.pixelClockMHz);
  // A board whose own clock is 16 would say so; a value off the list steps
  // to the first.
  TEST_ASSERT_EQUAL_STRING("16 MHz (recommended)", pixelClockLabel(16, 16).c_str());
  f.pixelClockMHz = 20;
  nextChoice(f, 6);
  TEST_ASSERT_EQUAL(12, f.pixelClockMHz);
  // Other choices leave it alone.
  nextChoice(f, 3);
  TEST_ASSERT_EQUAL(12, f.pixelClockMHz);
}

// --- The PIN pad

static PinOutcome typePin(PinPad& pad, const std::string& digits, uint32_t now) {
  for (char c : digits) pressPin(pad, Action::PinDigit, c - '0', "4711", now);
  return pressPin(pad, Action::PinOk, 0, "4711", now);
}

void test_pin_right_and_wrong() {
  PinPad pad;
  TEST_ASSERT_TRUE(typePin(pad, "1234", 1000) == PinOutcome::Wrong);
  TEST_ASSERT_TRUE(typePin(pad, "4711", 1000) == PinOutcome::Accepted);
  TEST_ASSERT_EQUAL(0, pad.wrong);  // a right one clears the count
  pressPin(pad, Action::PinDigit, 4, "4711", 1000);
  pressPin(pad, Action::PinDigit, 7, "4711", 1000);
  pressPin(pad, Action::PinBackspace, 0, "4711", 1000);
  TEST_ASSERT_EQUAL_STRING("4", pad.entered.c_str());
  TEST_ASSERT_TRUE(pressPin(pad, Action::PinOk, 0, "4711", 1000) == PinOutcome::Wrong);
  TEST_ASSERT_TRUE(pressPin(pad, Action::PinOk, 0, "4711", 1000) == PinOutcome::None);  // nothing typed
}

void test_pin_locks_for_a_minute_after_three_wrong() {
  PinPad pad;
  TEST_ASSERT_TRUE(typePin(pad, "0000", 5000) == PinOutcome::Wrong);
  TEST_ASSERT_TRUE(typePin(pad, "0000", 5000) == PinOutcome::Wrong);
  TEST_ASSERT_TRUE(typePin(pad, "0000", 5000) == PinOutcome::Locked);
  // Even the right PIN is not taken while locked.
  TEST_ASSERT_TRUE(typePin(pad, "4711", 5000 + 59999) == PinOutcome::Locked);
  TEST_ASSERT_TRUE(pad.entered.empty());
  for (const Screen& sc : SCREENS) {
    const auto items = layoutPin(pad, 5000 + 30000, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    TEST_ASSERT_NOT_NULL(find(items, "Locked - try again in 30 s"));
  }
  TEST_ASSERT_TRUE(typePin(pad, "4711", 5000 + 60000) == PinOutcome::Accepted);
}

// Locked, then nobody at the pad: the lock's end must not come round again
// when millis() has counted half its range on (24.8 days).
void test_pin_lock_does_not_come_back() {
  const uint32_t day = 24UL * 3600UL * 1000UL;
  PinPad pad;
  for (int i = 0; i < 3; i++) typePin(pad, "0000", 5000);
  pad.tick(5000 + 59999);
  TEST_ASSERT_TRUE(pad.locked(5000 + 59999));  // not a moment early
  pad.tick(5000 + 60000);
  for (uint32_t d = 1; d < 50; d++) {
    pad.tick(5000 + d * day);
    TEST_ASSERT_FALSE(pad.locked(5000 + d * day));
  }
  TEST_ASSERT_TRUE(typePin(pad, "4711", 5000 + 25 * day) == PinOutcome::Accepted);
}

// The minute runs across the wrap of millis() after 49.7 days.
void test_pin_lock_across_the_wrap() {
  const uint32_t start = 0xFFFFFFFFUL - 20000;
  PinPad pad;
  for (int i = 0; i < 3; i++) typePin(pad, "0000", start);
  pad.tick(start + 30000);  // millis() has wrapped
  TEST_ASSERT_TRUE(typePin(pad, "4711", start + 30000) == PinOutcome::Locked);
  pad.tick(start + 60000);
  TEST_ASSERT_TRUE(typePin(pad, "4711", start + 60000) == PinOutcome::Accepted);
}

void test_pin_pad_layout() {
  PinPad pad;
  for (const Screen& sc : SCREENS) {
    const auto items = layoutPin(pad, 0, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    int keys = 0;
    for (const Item& i : items) keys += i.kind == ItemKind::Key;
    TEST_ASSERT_EQUAL(12, keys);
    TEST_ASSERT_TRUE(find(items, "0")->action == Action::PinDigit);
    TEST_ASSERT_EQUAL(0, find(items, "0")->index);
    TEST_ASSERT_EQUAL(7, find(items, "7")->index);
    TEST_ASSERT_TRUE(find(items, "Del")->action == Action::PinBackspace);
    TEST_ASSERT_TRUE(find(items, "OK")->action == Action::PinOk);
  }
}

// --- The long press

void test_long_press() {
  LongPress lp;
  TEST_ASSERT_FALSE(lp.sample(1, 100, 100, 0));
  TEST_ASSERT_FALSE(lp.sample(1, 110, 105, 1999));
  TEST_ASSERT_TRUE(lp.sample(1, 110, 105, 2000));
  TEST_ASSERT_FALSE(lp.sample(1, 110, 105, 5000));  // once
  lp.sample(0, 0, 0, 5100);
  // A short tap does nothing.
  TEST_ASSERT_FALSE(lp.sample(1, 50, 50, 6000));
  TEST_ASSERT_FALSE(lp.sample(0, 0, 0, 6300));
  // A finger that moves away does not go back, however long it stays.
  TEST_ASSERT_FALSE(lp.sample(1, 50, 50, 7000));
  TEST_ASSERT_FALSE(lp.sample(1, 100, 50, 7200));
  TEST_ASSERT_FALSE(lp.sample(1, 100, 50, 10000));
  lp.sample(0, 0, 0, 10100);
  // Three fingers held a long while: watched, not closed - nor once two lift.
  TEST_ASSERT_FALSE(lp.sample(3, 200, 200, 11000));
  TEST_ASSERT_FALSE(lp.sample(3, 200, 200, 15000));
  TEST_ASSERT_FALSE(lp.sample(1, 200, 200, 18000));
}

// --- The test pattern

void test_test_pattern_layout() {
  const char* names[] = {"colour bars", "ramp red", "ramp green", "ramp blue", "grey steps", "stripes", "circle"};
  for (const Screen& sc : SCREENS) {
    const auto items = layoutTestPattern(sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    for (const char* n : names) {
      const Item* r = find(items, n);
      TEST_ASSERT_NOT_NULL_MESSAGE(r, n);
      TEST_ASSERT_TRUE(r->kind == ItemKind::Region);
      TEST_ASSERT_TRUE(r->action == Action::None);  // a tap on the pattern does nothing
    }
    TEST_ASSERT_NOT_NULL(find(items, TEST_PATTERN_HINT));
    // The ramps, greys and stripes one under the other, none overlapping.
    const char* stack[] = {"colour bars", "ramp red", "ramp green", "ramp blue", "grey steps", "stripes", TEST_PATTERN_HINT};
    for (int i = 0; i + 1 < 7; i++) TEST_ASSERT_TRUE_MESSAGE(find(items, stack[i])->y + find(items, stack[i])->h <= find(items, stack[i + 1])->y, stack[i]);
    // The circle round, centred.
    const Item* c = find(items, "circle");
    TEST_ASSERT_EQUAL(c->w, c->h);
    TEST_ASSERT_TRUE(abs(c->x + c->w / 2 - sc.w / 2) <= 1 && abs(c->y + c->h / 2 - sc.h / 2) <= 1);
  }
  TEST_ASSERT_EQUAL(48, gridStep(800, 480));
  TEST_ASSERT_EQUAL(34, fingerRadius(800, 480));
}

// --- Description

void test_describe() {
  Status s;
  s.firmware = "fw \"x\"";
  const auto items = layoutMain(s, 800, 480, false);
  const std::string json = describe(Page::Main, items);
  TEST_ASSERT_TRUE(json.rfind("{\"page\":\"main\",\"items\":[", 0) == 0);
  TEST_ASSERT_TRUE(json.find("\"label\":\"WiFi\"") != std::string::npos);
  TEST_ASSERT_TRUE(json.find("\"action\":\"open-test-pattern\"") != std::string::npos);
  TEST_ASSERT_TRUE(json.find("fw \\\"x\\\"") != std::string::npos);
  TEST_ASSERT_TRUE(json.find("\"label\":\"WiFi\",\"detail\":\"Not set up\",\"tone\":\"normal\",\"detailTone\":\"alarm\"") != std::string::npos);
}

// The ring's focus (K2): over the items that act, round and round, from none
// right to the first and left to the last; marked and described.
void test_focus() {
  std::vector<Item> items(5);
  items[0].kind = ItemKind::Title;
  items[1].kind = ItemKind::Button;
  items[1].action = Action::Back;
  items[2].kind = ItemKind::Text;
  items[3].kind = ItemKind::Field;
  items[3].action = Action::EditField;
  items[4].kind = ItemKind::Button;
  items[4].action = Action::Save;
  TEST_ASSERT_EQUAL(-1, moveFocus(items, -1, 0));
  TEST_ASSERT_EQUAL(1, moveFocus(items, -1, 1));
  TEST_ASSERT_EQUAL(4, moveFocus(items, -1, -1));
  TEST_ASSERT_EQUAL(3, moveFocus(items, 1, 1));
  TEST_ASSERT_EQUAL(4, moveFocus(items, 1, 2));
  TEST_ASSERT_EQUAL(1, moveFocus(items, 4, 1));
  TEST_ASSERT_EQUAL(4, moveFocus(items, 1, -1));
  TEST_ASSERT_EQUAL(1, moveFocus(items, 1, 3));
  TEST_ASSERT_EQUAL(1, moveFocus(items, 1, 0));
  // Off an item that acts (the page drawn anew): the next one, or back to the one before.
  TEST_ASSERT_EQUAL(3, moveFocus(items, 2, 0));
  TEST_ASSERT_EQUAL(3, moveFocus(items, 2, 1));
  TEST_ASSERT_EQUAL(1, moveFocus(items, 2, -1));
  TEST_ASSERT_EQUAL(1, moveFocus(items, 9, 1));
  TEST_ASSERT_EQUAL(4, moveFocus(items, 9, -1));
  applyFocus(items, 3);
  TEST_ASSERT_TRUE(items[3].focused);
  TEST_ASSERT_FALSE(items[1].focused);
  const std::string json = describe(Page::Mqtt, items);
  const size_t at = json.find("\"focused\":true");
  TEST_ASSERT_TRUE(at != std::string::npos);
  TEST_ASSERT_TRUE(json.find("\"focused\":true", at + 1) == std::string::npos);
  TEST_ASSERT_TRUE(json.rfind("\"label\":\"\"", at) != std::string::npos);
  // A keyboard on the round screen: the ring goes round every key once.
  keyboard::State keys;
  const auto kb = layoutKeyboard(keys, "Host", false, 360, 360, true);
  int keyCount = 0;
  for (const auto& it : kb) keyCount += it.kind == ItemKind::Key;
  TEST_ASSERT_TRUE(keyCount > 30);
  const int first = moveFocus(kb, -1, 1);
  int f = first, steps = 0;
  do {
    TEST_ASSERT_EQUAL((int)ItemKind::Key, (int)kb[f].kind);
    f = moveFocus(kb, f, 1);
    steps++;
  } while (f != first && steps < 200);
  TEST_ASSERT_EQUAL(keyCount, steps);
}


// --- The device's name (designer docs/2026-12-02-device-name-and-commands.md)

void test_name_on_the_main_page_opens_its_keyboard() {
  for (const Screen& sc : SCREENS) {
    Status s = fullStatus();
    const std::vector<Item> items = layoutMain(s, sc.w, sc.h, sc.round);
    const Item* name = nullptr;
    for (const Item& i : items)
      if (i.action == Action::EditName) name = &i;
    TEST_ASSERT_NOT_NULL(name);
    TEST_ASSERT_TRUE(name->kind == ItemKind::Entry);  // a button, as WiFi and MQTT
    TEST_ASSERT_EQUAL_STRING("Change name", name->label.c_str());
    TEST_ASSERT_EQUAL_STRING(s.deviceName.c_str(), name->detail.c_str());
    TEST_ASSERT_TRUE(name->detailTone == Tone::Muted);
    TEST_ASSERT_NULL(find(items, NAME_TAKEN_LINE));
  }
}

void test_a_name_another_device_carries() {
  for (const Screen& sc : SCREENS) {
    Status s = fullStatus();
    s.deviceName = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    s.nameTaken = true;
    const std::vector<Item> items = layoutMain(s, sc.w, sc.h, sc.round);
    checkLayout(items, sc);
    checkInsideCircle(items, sc);
    const Item* name = nullptr;
    for (const Item& i : items)
      if (i.action == Action::EditName) name = &i;
    TEST_ASSERT_NOT_NULL(name);
    TEST_ASSERT_TRUE(name->detailTone == Tone::Alarm);
    bool said = false;
    for (const Item& i : items)
      if (i.label == NAME_TAKEN_LINE && i.tone == Tone::Alarm) said = true;
    TEST_ASSERT_TRUE(said);
    TEST_ASSERT_NOT_NULL(find(items, "Restart"));
  }
}

void test_name_keyboard_page() {
  keyboard::State st = editName("kueche", keyboard::Layout::DeCH);
  TEST_ASSERT_EQUAL_STRING("kueche", st.text.c_str());
  TEST_ASSERT_EQUAL_UINT(31, st.bounds.maxLength);
  for (const Screen& sc : SCREENS) {
    std::vector<Item> items = layoutName(st, "", sc.w, sc.h, sc.round);
    const Item* title = find(items, NAME_TITLE);
    TEST_ASSERT_NOT_NULL(title);
    TEST_ASSERT_TRUE(title->tone != Tone::Alarm);
    items = layoutName(st, "Only a-z, 0-9 and -", sc.w, sc.h, sc.round);
    title = find(items, "Only a-z, 0-9 and -");
    TEST_ASSERT_NOT_NULL(title);
    TEST_ASSERT_TRUE(title->tone == Tone::Alarm);
  }
  TEST_ASSERT_EQUAL_STRING("name", pageName(Page::Name));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_wifi_lines);
  RUN_TEST(test_mqtt_lines);
  RUN_TEST(test_signal_bars);
  RUN_TEST(test_main_page_with_a_project);
  RUN_TEST(test_main_page_rectangular_worst_case);
  RUN_TEST(test_main_page_round_worst_case);
  RUN_TEST(test_main_page_with_no_project_and_no_wifi);
  RUN_TEST(test_frame_band);
  RUN_TEST(test_network_list);
  RUN_TEST(test_wifi_page_pages_through_a_long_list);
  RUN_TEST(test_wifi_page_tells_a_failed_search_from_an_empty_one);
  RUN_TEST(test_keyboard_page);
  RUN_TEST(test_a_tap_beside_a_key_types_it);
  RUN_TEST(test_the_cursor_blinks);
  RUN_TEST(test_the_cursor_moves);
  RUN_TEST(test_the_log_names_no_key);
  RUN_TEST(test_wifi_page_message);
  RUN_TEST(test_mqtt_form);
  RUN_TEST(test_display_choices);
  RUN_TEST(test_display_wake_mode);
  RUN_TEST(test_display_pixel_clock);
  RUN_TEST(test_display_night_screen);
  RUN_TEST(test_display_missing_screen);
  RUN_TEST(test_pin_right_and_wrong);
  RUN_TEST(test_pin_locks_for_a_minute_after_three_wrong);
  RUN_TEST(test_pin_lock_does_not_come_back);
  RUN_TEST(test_pin_lock_across_the_wrap);
  RUN_TEST(test_pin_pad_layout);
  RUN_TEST(test_long_press);
  RUN_TEST(test_test_pattern_layout);
  RUN_TEST(test_describe);
  RUN_TEST(test_focus);
  RUN_TEST(test_name_on_the_main_page_opens_its_keyboard);
  RUN_TEST(test_a_name_another_device_carries);
  RUN_TEST(test_name_keyboard_page);
  return UNITY_END();
}
