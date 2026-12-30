#include "DeviceUi.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace deviceui {

const char* const HEADLINE = "Schaltli is running";
const char* const NAME_TAKEN_LINE = "Another device is named the same";
const char* const NAME_TITLE = "Device name";
const char* const NO_PROJECT_LINE = "No project yet - build a screen in the designer and deploy it.";
const char* const TEST_PATTERN_HINT = "Long press to go back";

namespace {

std::string hostPort(const Status& s) { return s.mqttHost + ":" + std::to_string(s.mqttPort); }

// The unit every page is measured in: a thirteenth of the content's height,
// never so small a finger cannot hit a row of 1.6 of it.
int unitOf(const Area& a) { return std::max(12, a.h / 13); }

// A row of 1.6 units: the height of an entry, a button, a key row.
int rowOf(int u) { return u * 8 / 5; }

Item make(ItemKind kind, Action action, int index, int x, int y, int w, int h, const std::string& label) {
  Item item;
  item.kind = kind;
  item.action = action;
  item.index = index;
  item.x = x;
  item.y = y;
  item.w = w;
  item.h = h;
  item.label = label;
  return item;
}

// A page's head: «Back» on the left, the title beside it, and on the right
// an optional button (the WiFi list's «Scan»). Returns where content starts.
int head(std::vector<Item>& out, const Area& a, int u, const std::string& title, const std::string& rightLabel,
         Action rightAction) {
  const int h = rowOf(u);
  const int side = a.w / 4;
  out.push_back(make(ItemKind::Button, Action::Back, 0, a.x, a.y, side, h, "Back"));
  const int titleW = a.w - 2 * side;
  out.push_back(make(ItemKind::Title, Action::None, 0, a.x + side, a.y, titleW, h, title));
  if (!rightLabel.empty()) out.push_back(make(ItemKind::Button, rightAction, 0, a.x + a.w - side, a.y, side, h, rightLabel));
  return a.y + h + u / 2;
}

std::string escapeJson(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

const char* kindName(ItemKind k) {
  switch (k) {
    case ItemKind::Title: return "title";
    case ItemKind::Text: return "text";
    case ItemKind::Entry: return "entry";
    case ItemKind::Button: return "button";
    case ItemKind::Corner: return "corner";
    case ItemKind::Field: return "field";
    case ItemKind::Choice: return "choice";
    case ItemKind::Network: return "network";
    case ItemKind::Key: return "key";
    case ItemKind::Region: return "region";
  }
  return "";
}

const char* toneName(Tone t) {
  switch (t) {
    case Tone::Muted: return "muted";
    case Tone::Good: return "good";
    case Tone::Alarm: return "alarm";
    default: return "normal";
  }
}

const char* actionName(Action a) {
  switch (a) {
    case Action::None: return "none";
    case Action::OpenWifi: return "open-wifi";
    case Action::OpenMqtt: return "open-mqtt";
    case Action::OpenDisplay: return "open-display";
    case Action::OpenTestPattern: return "open-test-pattern";
    case Action::Restart: return "restart";
    case Action::Close: return "close";
    case Action::TestInterfaceOff: return "test-interface-off";
    case Action::Back: return "back";
    case Action::Rescan: return "rescan";
    case Action::PickNetwork: return "pick-network";
    case Action::PreviousPage: return "previous-page";
    case Action::NextPage: return "next-page";
    case Action::EditField: return "edit-field";
    case Action::ToggleMore: return "toggle-more";
    case Action::NextChoice: return "next-choice";
    case Action::Save: return "save";
    case Action::PinDigit: return "pin-digit";
    case Action::PinBackspace: return "pin-backspace";
    case Action::PinOk: return "pin-ok";
    case Action::KeyPress: return "key-press";
    case Action::EditName: return "edit-name";
    case Action::TestWake: return "test-wake";
  }
  return "";
}

}  // namespace

// --- State lines

Line wifiLine(const Status& s) {
  switch (s.wifi) {
    case WifiState::NotSetUp: return {"Not set up", Tone::Alarm};
    case WifiState::Connecting: return {"Connecting to " + s.ssid, Tone::Muted};
    case WifiState::Up: return {s.ssid + " - " + s.ip, Tone::Good};
    case WifiState::Lost: return {s.ssid + " does not answer", Tone::Alarm};
  }
  return {"", Tone::Normal};
}

Line mqttLine(const Status& s) {
  switch (s.mqtt) {
    case MqttState::NotSetUp: return {"Not set up", Tone::Alarm};
    case MqttState::Connecting: return {"Connecting to " + hostPort(s), Tone::Muted};
    case MqttState::Up: return {hostPort(s) + " - connected", Tone::Good};
    case MqttState::Unreachable: return {hostPort(s) + " - not reachable", Tone::Alarm};
  }
  return {"", Tone::Normal};
}

int signalBars(int rssi) {
  if (rssi >= 0) return 0;  // unknown
  if (rssi >= -55) return 4;
  if (rssi >= -67) return 3;
  if (rssi >= -78) return 2;
  if (rssi >= -89) return 1;
  return 0;
}

// --- Geometry

int frameBand(int width, int height, bool round) {
  if (round) return 0;
  return std::max(4, std::min(width, height) / 60);
}

Area contentArea(int width, int height, bool round) {
  if (round) {
    // The square inside the circle, a little in from it.
    const int d = std::min(width, height);
    const int side = d * 7071 / 10000 - 4;
    return {(width - side) / 2, (height - side) / 2, side, side};
  }
  const int band = frameBand(width, height, round);
  const int margin = band + std::max(6, std::min(width, height) / 40);
  return {margin, margin, width - 2 * margin, height - 2 * margin};
}

// --- The main page

namespace {

// Half the width of a round screen of diameter `d` at the row from y0 to y1:
// the circle's chord at whichever edge lies farther from the middle.
int chordHalf(int d, int y0, int y1) {
  const double r = d / 2.0;
  const double dy = std::max(std::fabs(y0 - r), std::fabs(y1 - r));
  return dy >= r ? 0 : (int)std::sqrt(r * r - dy * dy);
}

// The main page on a round screen (the Knob, the LiliGo; K1): the same
// items as on a rectangle, stacked down the glass, each as wide as the
// circle is at its height less a margin - the square inside the circle left
// a long line cut and the top and bottom empty (2026-11-28). The version on
// two lines
// when it is a long one of a build of one's own: the LiliGo's smallest face
// is 13 px, and neither fitted in one line there. «Restart» and «Close» at
// the bottom.
std::vector<Item> layoutMainRound(const Status& s, int width, int height) {
  std::vector<Item> out;
  const int d = std::min(width, height);
  const int ox = (width - d) / 2, oy = (height - d) / 2;
  const int u = std::max(12, d / 17);
  const int margin = std::max(4, d / 40);
  // Two lines for the restarts once they carry a last crash: in one they were
  // cut at the right on the Knob (2026-12-12). The entries give the room.
  const int restartLines = s.restarts.size() > 60 ? 2 : 1;
  const int entryH = u * (restartLines == 2 ? 12 : 13) / 10;
  const int row = rowOf(u);
  // Centred across the circle at its height.
  auto across = [&](ItemKind kind, Action action, int y, int h, const std::string& label) {
    const int half = std::max(u, chordHalf(d, y - oy, y - oy + h) - margin);
    return make(kind, action, 0, ox + d / 2 - half, y, 2 * half, h, label);
  };
  // Higher up for each small line below the version (#86): at 12 % the
  // worst case pushed «Restart» out of the circle.
  const int small = (s.hardware.empty() ? 0 : 1) + (s.restarts.empty() ? 0 : 1) + (s.battery.empty() ? 0 : 1) + (s.nameTaken ? 1 : 0);
  int y = oy + d * (12 - 3 * small) / 100;
  out.push_back(across(ItemKind::Title, Action::None, y, u * 3 / 2, HEADLINE));
  y += u * 3 / 2;
  if (!s.hasProject) {
    // Two lines: it does not fit in one here, not even in the smallest face.
    Item line = across(ItemKind::Text, Action::None, y, 2 * u, NO_PROJECT_LINE);
    line.lines = 2;
    out.push_back(line);
    y += 2 * u;
  }
  if (s.nameTaken) {
    Item taken = across(ItemKind::Text, Action::None, y, u * 3 / 5, NAME_TAKEN_LINE);
    taken.tone = Tone::Alarm;
    out.push_back(taken);
    y += u * 3 / 5;
  }
  const std::string versionLabel = "Version: " + s.firmware;
  const int versionLines = versionLabel.size() > 26 ? 2 : 1;
  Item version = across(ItemKind::Text, Action::None, y, versionLines * u * 4 / 5, versionLabel);
  version.tone = Tone::Muted;
  version.lines = versionLines;
  out.push_back(version);
  y += versionLines * u * 4 / 5;
  // The hardware and the restarts: one small line each, the face shrinking
  // until it fits - they are for a photo of a fault, not to read, and two
  // lines each pushed «Restart» out of the circle in the worst case.
  for (const std::string* line : {&s.hardware, &s.restarts, &s.battery}) {
    if (line->empty()) continue;
    const int lines = line == &s.restarts ? restartLines : 1;
    Item it = across(ItemKind::Text, Action::None, y, lines * u * 3 / 5, *line);
    it.tone = Tone::Muted;
    it.lines = lines;
    out.push_back(it);
    y += lines * u * 3 / 5;
  }
  y += u / 4;

  if (s.testInterfaceOn) {
    Item ti = across(ItemKind::Entry, Action::TestInterfaceOff, y, entryH, "Test interface on");
    ti.tone = Tone::Alarm;
    ti.detail = "tap to switch it off";
    ti.detailTone = Tone::Alarm;
    out.push_back(ti);
    y += entryH;
  }
  const Line wifi = wifiLine(s);
  const Line mqtt = mqttLine(s);
  const struct {
    const char* name;
    Action action;
    Line line;
  } entries[] = {
      {"Change name", Action::EditName, {s.deviceName, s.nameTaken ? Tone::Alarm : Tone::Muted}},
      {"WiFi", Action::OpenWifi, wifi},
      {"MQTT", Action::OpenMqtt, mqtt},
      {"Display", Action::OpenDisplay, {"", Tone::Muted}},
      {"Test pattern", Action::OpenTestPattern, {"", Tone::Muted}},
  };
  for (const auto& e : entries) {
    Item item = across(ItemKind::Entry, e.action, y, entryH, e.name);
    item.detail = e.line.text;
    item.detailTone = e.line.tone;
    out.push_back(item);
    y += entryH;
  }
  y += u / 4;
  // The buttons: the chord at their row, split in two, or one in the middle.
  const Item bar = across(ItemKind::Button, Action::None, y, row, "");
  if (s.hasProject) {
    const int halfW = bar.w / 2;
    out.push_back(make(ItemKind::Button, Action::Restart, 0, bar.x, y, halfW, row, "Restart"));
    out.push_back(make(ItemKind::Button, Action::Close, 0, bar.x + halfW, y, bar.w - halfW, row, "Close"));
  } else {
    const int w = std::min(bar.w, d / 3);
    out.push_back(make(ItemKind::Button, Action::Restart, 0, ox + (d - w) / 2, y, w, row, "Restart"));
  }
  return out;
}

}  // namespace

std::vector<Item> layoutMain(const Status& s, int width, int height, bool round) {
  if (round) return layoutMainRound(s, width, height);
  std::vector<Item> out;
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  int y = a.y;

  Item title = make(ItemKind::Title, Action::None, 0, a.x, y, a.w, 2 * u, HEADLINE);
  out.push_back(title);
  y += 2 * u;
  if (!s.hasProject) {
    Item line = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, u, NO_PROJECT_LINE);
    out.push_back(line);
    y += u;
  }
  // The name is an entry below, the IP in the WiFi one: as a grey line here
  // nobody saw that a tap on it changes the name (2026-12-12).
  if (s.nameTaken) {
    Item taken = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, u, NAME_TAKEN_LINE);
    taken.tone = Tone::Alarm;
    out.push_back(taken);
    y += u;
  }
  // The hardware and the restarts, small: for a photo of a
  // fault, not to read.
  for (const std::string* line : {&s.hardware, &s.restarts, &s.battery}) {
    if (line->empty()) continue;
    Item it = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, u * 2 / 3, *line);
    it.tone = Tone::Muted;
    out.push_back(it);
    y += u * 2 / 3;
  }
  y += u / 2;

  if (s.testInterfaceOn) {
    Item ti = make(ItemKind::Entry, Action::TestInterfaceOff, 0, a.x, y, a.w, u, "Test interface on");
    ti.tone = Tone::Alarm;
    ti.detail = "tap to switch it off";
    ti.detailTone = Tone::Alarm;
    out.push_back(ti);
    y += u + u / 4;
  }

  const Line wifi = wifiLine(s);
  const Line mqtt = mqttLine(s);
  struct E {
    const char* name;
    Action action;
    Line line;
  };
  const E entries[] = {
      {"Change name", Action::EditName, {s.deviceName, s.nameTaken ? Tone::Alarm : Tone::Muted}},
      {"WiFi", Action::OpenWifi, wifi},
      {"MQTT", Action::OpenMqtt, mqtt},
      {"Display", Action::OpenDisplay, {"", Tone::Muted}},
      {"Test pattern", Action::OpenTestPattern, {"", Tone::Muted}},
  };
  const int bottom = a.y + a.h - row;
  // With every line above there is, a little lower than a unit rather than
  // into the bottom row.
  const int entryH = std::min(std::max(u, std::min(row, (bottom - u / 2 - y) / 5)), (bottom - y) / 5);
  for (const E& e : entries) {
    Item item = make(ItemKind::Entry, e.action, 0, a.x, y, a.w, entryH, e.name);
    item.detail = e.line.text;
    item.detailTone = e.line.tone;
    out.push_back(item);
    y += entryH;
  }

  // Bottom row: the firmware small on the left half (a build of one's own
  // is long), «Restart» and «Close» a quarter each on the right.
  const int half = a.w / 2, quarter = a.w / 4;
  Item corner = make(ItemKind::Corner, Action::None, 0, a.x, bottom, half, row, "Version: " + s.firmware);
  corner.tone = Tone::Muted;
  out.push_back(corner);
  if (s.hasProject) {
    out.push_back(make(ItemKind::Button, Action::Restart, 0, a.x + half, bottom, quarter, row, "Restart"));
    out.push_back(make(ItemKind::Button, Action::Close, 0, a.x + half + quarter, bottom, a.w - half - quarter, row, "Close"));
  } else {
    out.push_back(make(ItemKind::Button, Action::Restart, 0, a.x + a.w - quarter, bottom, quarter, row, "Restart"));
  }
  return out;
}

// --- The WiFi page

std::vector<Network> listNetworks(const std::vector<Network>& scan, const std::string& current) {
  std::vector<Network> out;
  for (const Network& n : scan) {
    if (n.ssid.empty()) continue;
    auto same = std::find_if(out.begin(), out.end(), [&](const Network& o) { return o.ssid == n.ssid; });
    if (same == out.end()) out.push_back(n);
    else if (n.rssi > same->rssi) *same = n;
  }
  std::stable_sort(out.begin(), out.end(), [&](const Network& l, const Network& r) {
    const bool lc = l.ssid == current, rc = r.ssid == current;
    if (lc != rc) return lc;
    if (l.rssi != r.rssi) return l.rssi > r.rssi;
    return l.ssid < r.ssid;
  });
  return out;
}

int networkRows(int width, int height, bool round) {
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  const int listH = a.h - row - u / 2 - u - row;  // head, gap, message, paging row
  return std::max(1, listH / row);
}

std::vector<Item> layoutWifi(const WifiPage& p, int width, int height, bool round) {
  std::vector<Item> out;
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  int y = head(out, a, u, "WiFi", p.scanning ? "" : "Scan", Action::Rescan);
  if (!p.message.text.empty()) {
    Item m = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, u, p.message.text);
    m.tone = p.message.tone;
    out.push_back(m);
    y += u;
  }
  if (p.scanning) {
    Item t = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, row, "Looking for networks...");
    t.tone = Tone::Muted;
    out.push_back(t);
    return out;
  }
  if (p.networks.empty()) {
    Item t = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, row, p.failed ? "Search failed - tap Scan" : "No network found");
    t.tone = p.failed ? Tone::Alarm : Tone::Muted;
    out.push_back(t);
    return out;
  }
  const int rows = networkRows(width, height, round);
  const int first = std::max(0, std::min(p.first, (int)p.networks.size() - 1));
  for (int i = first; i < (int)p.networks.size() && i < first + rows; i++) {
    const Network& n = p.networks[i];
    Item item = make(ItemKind::Network, Action::PickNetwork, i, a.x, y, a.w, row, n.ssid);
    item.detail = std::to_string(signalBars(n.rssi));
    item.marked = n.ssid == p.current;
    out.push_back(item);
    y += row;
  }
  const int bottom = a.y + a.h - row;
  const int half = a.w / 2;
  if (first > 0) out.push_back(make(ItemKind::Button, Action::PreviousPage, 0, a.x, bottom, half, row, "Previous"));
  if (first + rows < (int)p.networks.size())
    out.push_back(make(ItemKind::Button, Action::NextPage, 0, a.x + half, bottom, a.w - half, row, "Next"));
  return out;
}

// --- The keyboard as a page

static std::string keyName(const keyboard::Key& key) {
  switch (key.kind) {
    case keyboard::KeyKind::Shift: return "Shift";
    case keyboard::KeyKind::Backspace: return "Del";
    case keyboard::KeyKind::Space: return "Space";
    default: return keyboard::label(key);
  }
}

// The keys of the settings' keyboard. On a round screen each row is as wide
// as the circle at its height less a margin, not the square inside it: the
// LiliGo's smallest face (13 px) cut «Shift», «123» and «Cancel» on keys laid
// into the square, «Shift» reading «Shi…» (K2, 2026-11-28). The rows keep
// their height and their place; the project's keyboard keeps frameFor's.
static std::vector<keyboard::KeyRect> keyRects(const keyboard::State& state, int width, int height, bool round) {
  const keyboard::Frame f = keyboard::frameFor(width, height, round);
  if (!round) return keyboard::layoutKeys(state, f.keysX, f.keysY, f.keysW, f.keysH, f.gap);
  std::vector<keyboard::KeyRect> rects = keyboard::layoutKeys(state, 0, f.keysY, width, f.keysH, f.gap);
  const int margin = std::max(4, width / 36);
  size_t i = 0;
  while (i < rects.size()) {
    size_t j = i;
    int left = rects[i].x, right = rects[i].x + rects[i].w;
    while (j < rects.size() && rects[j].y == rects[i].y) {
      left = std::min(left, rects[j].x);
      right = std::max(right, rects[j].x + rects[j].w);
      j++;
    }
    const int avail = 2 * (chordHalf(width, rects[i].y, rects[i].y + rects[i].h) - margin);
    const double scale = std::min(1.0, avail / (double)std::max(1, right - left));
    const double mid = (left + right) / 2.0;
    for (size_t k = i; k < j; k++) {
      const double x0 = width / 2.0 + (rects[k].x - mid) * scale;
      const double x1 = width / 2.0 + (rects[k].x + rects[k].w - mid) * scale;
      rects[k].x = (int)std::lround(x0);
      rects[k].w = (int)std::lround(x1) - rects[k].x;
    }
    // Lower rows sit where the circle is narrow: a key whose name needs more
    // (about 2.4 % of the width a letter, the LiliGo's 13 px face at 390)
    // takes it, a pixel at a time, from the key of its row with the most to
    // spare - «Space», or the letters beside «Shift» - and the row is packed
    // again round the middle, its gaps kept.
    std::vector<int> gaps, need;
    for (size_t k = i; k + 1 < j; k++) gaps.push_back(rects[k + 1].x - rects[k].x - rects[k].w);
    for (size_t k = i; k < j; k++) {
      double chars = 0;  // a capital counts 1.4: «ABC» was cut at 1
      for (unsigned char ch : keyName(*rects[k].key))
        chars += (ch & 0xC0) == 0x80 ? 0 : (ch >= 'A' && ch <= 'Z') ? 1.4 : 1;
      need.push_back((int)std::lround(width * 0.024 * chars) + 2 * std::max(2, rects[k].h / 12) + 2);
    }
    bool moved = false;
    for (size_t k = i; k < j; k++) {
      while (rects[k].w < need[k - i]) {
        size_t giver = k;
        for (size_t g = i; g < j; g++)
          if (rects[g].w - need[g - i] > rects[giver].w - need[giver - i]) giver = g;
        if (giver == k || rects[giver].w - need[giver - i] <= 0) break;
        rects[k].w++;
        rects[giver].w--;
        moved = true;
      }
    }
    if (moved) {
      int total = 0;
      for (size_t k = i; k < j; k++) total += rects[k].w + (k + 1 < j ? gaps[k - i] : 0);
      int x = (width - total) / 2;
      for (size_t k = i; k < j; k++) {
        rects[k].x = x;
        x += rects[k].w + (k + 1 < j ? gaps[k - i] : 0);
      }
    }
    i = j;
  }
  return rects;
}

std::vector<Item> layoutKeyboard(const keyboard::State& state, const std::string& title, bool hidden, int width,
                                 int height, bool round) {
  std::vector<Item> out;
  const keyboard::Frame f = keyboard::frameFor(width, height, round);
  const int titleH = std::min(f.lineH, std::max(12, f.lineY - (round ? f.lineY / 2 : 0)));
  out.push_back(make(ItemKind::Title, Action::None, 0, f.lineX, std::max(0, f.lineY - titleH), f.lineW, titleH, title));
  Item line = make(ItemKind::Text, Action::None, 0, f.lineX, f.lineY, f.lineW, f.lineH,
                   hidden ? std::string(textfield::textLength(state.text), '*') : state.text);
  line.back = std::min(state.back, textfield::textLength(state.text));
  line.marked = true;  // the line being typed into: drawn as a field, empty or not
  out.push_back(line);
  const auto rects = keyRects(state, width, height, round);
  for (size_t i = 0; i < rects.size(); i++) {
    const keyboard::KeyRect& r = rects[i];
    Item key = make(ItemKind::Key, Action::KeyPress, (int)i, r.x, r.y, r.w, r.h, keyName(*r.key));
    key.marked = (r.key->kind == keyboard::KeyKind::Ok && keyboard::canSend(state)) ||
                 (r.key->kind == keyboard::KeyKind::Shift && state.layer == keyboard::Layer::Upper);
    out.push_back(key);
  }
  return out;
}

const keyboard::Key* keyOf(const keyboard::State& state, int index, int width, int height, bool round) {
  const auto rects = keyRects(state, width, height, round);
  return index >= 0 && index < (int)rects.size() ? rects[index].key : nullptr;
}

// --- The MQTT page

const char* fieldName(MqttField field) {
  switch (field) {
    case MqttField::Host: return "Host";
    case MqttField::Port: return "Port";
    case MqttField::User: return "User";
    default: return "Password";
  }
}

textfield::Bounds fieldBounds(MqttField field) {
  switch (field) {
    case MqttField::Host: return textfield::bounds(1, 128);
    case MqttField::Port: return textfield::bounds(1, 5);
    case MqttField::User: return textfield::bounds(0, 64);
    case MqttField::Password: return textfield::bounds(0, 64);
    default: return textfield::bounds(0, 64);
  }
}

static std::string& fieldOf(MqttForm& form, MqttField field) {
  switch (field) {
    case MqttField::Host: return form.host;
    case MqttField::Port: return form.port;
    case MqttField::User: return form.user;
    default: return form.password;
  }
}

keyboard::State editName(const std::string& name, keyboard::Layout layout) {
  keyboard::State st;
  st.layout = layout;
  st.layer = keyboard::Layer::Lower;
  st.text = name;
  st.bounds = textfield::bounds(0, 31);  // devicename::MAX_LENGTH, a hostname's at most
  return st;
}

std::vector<Item> layoutName(const keyboard::State& state, const std::string& refusal, int width, int height,
                             bool round) {
  std::vector<Item> items = layoutKeyboard(state, refusal.empty() ? NAME_TITLE : refusal, false, width, height, round);
  if (!refusal.empty())
    for (Item& it : items)
      if (it.kind == ItemKind::Title) it.tone = Tone::Alarm;
  return items;
}

keyboard::State editField(const MqttForm& form, MqttField field, keyboard::Layout layout) {
  keyboard::State st;
  st.layout = layout;
  st.layer = field == MqttField::Port ? keyboard::Layer::Symbols : keyboard::Layer::Lower;
  st.text = fieldOf(const_cast<MqttForm&>(form), field);
  st.bounds = fieldBounds(field);
  return st;
}

void takeField(MqttForm& form, MqttField field, const std::string& text) {
  fieldOf(form, field) = textfield::clampText(text, fieldBounds(field).maxLength);
  form.message.clear();
}

bool canSave(const MqttForm& form) {
  if (form.host.empty() || form.port.empty() || form.port.size() > 5) return false;
  long port = 0;
  for (char c : form.port) {
    if (c < '0' || c > '9') return false;
    port = port * 10 + (c - '0');
  }
  return port >= 1 && port <= 65535;
}

std::vector<Item> layoutMqtt(const MqttForm& form, int width, int height, bool round) {
  std::vector<Item> out;
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  int y = head(out, a, u, "MQTT", "", Action::None);
  auto field = [&](MqttField f, const char* name, const std::string& value, bool hidden) {
    Item item = make(ItemKind::Field, Action::EditField, (int)f, a.x, y, a.w, row, name);
    if (value.empty()) {
      item.detail = "not set";
      item.detailTone = Tone::Muted;
    } else {
      item.detail = hidden ? std::string(value.size(), '*') : value;
      item.detailTone = Tone::Normal;
    }
    out.push_back(item);
    y += row;
  };
  field(MqttField::Host, "Host", form.host, false);
  field(MqttField::Port, "Port", form.port, false);
  if (form.more) {
    field(MqttField::User, "User", form.user, false);
    field(MqttField::Password, "Password", form.password, true);
  }
  if (!form.message.empty()) {
    Item m = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, u, form.message);
    m.tone = Tone::Alarm;
    out.push_back(m);
  }
  const int bottom = a.y + a.h - row;
  const int half = a.w / 2;
  out.push_back(make(ItemKind::Button, Action::ToggleMore, 0, a.x, bottom, half, row, form.more ? "Less" : "More"));
  Item save = make(ItemKind::Button, Action::Save, 0, a.x + half, bottom, a.w - half, row, "Save");
  save.marked = canSave(form);
  out.push_back(save);
  return out;
}

// --- The Display page

const std::vector<uint32_t>& displayOffChoices() {
  static const std::vector<uint32_t> choices = {15, 30, 60, 300, 900, 3600, 0};
  return choices;
}

std::string displayOffLabel(uint32_t seconds) {
  if (seconds == 0) return "Never";
  if (seconds < 60) return std::to_string(seconds) + " s";
  if (seconds < 3600) return std::to_string(seconds / 60) + " min";
  return std::to_string(seconds / 3600) + " h";
}

// None, then each screen in turn, then none again; a screen the project
// lacks steps to the first.
static void stepScreen(const std::vector<std::string>& ids, std::string& id) {
  auto it = std::find(ids.begin(), ids.end(), id);
  if (id.empty() || it == ids.end()) id = ids.empty() ? "" : ids.front();
  else id = (it + 1 == ids.end()) ? "" : *(it + 1);
}

static const std::string* screenName(const DisplayForm& form, const std::string& id) {
  if (id.empty()) return nullptr;
  for (size_t i = 0; i < form.screenIds.size(); i++)
    if (form.screenIds[i] == id) return i < form.screenNames.size() ? &form.screenNames[i] : &form.screenIds[i];
  return nullptr;
}

bool nightScreenShown(const DisplayForm& form) { return screenName(form, form.nightScreenId) != nullptr; }

void nextChoice(DisplayForm& form, int index) {
  if (index == 0) {
    const auto& c = displayOffChoices();
    auto it = std::find(c.begin(), c.end(), form.displayOffSeconds);
    form.displayOffSeconds = (it == c.end() || it + 1 == c.end()) ? c.front() : *(it + 1);
  } else if (index == 1) {
    stepScreen(form.screenIds, form.idleScreenId);
  } else if (index == 4) {
    stepScreen(form.screenIds, form.nightScreenId);
  } else if (index == 5) {
    static const uint8_t steps[] = {10, 25, 50, 100};
    size_t i = 0;
    while (i < 4 && steps[i] != form.idleBrightness) i++;
    form.idleBrightness = steps[i >= 3 ? 0 : i + 1];
  } else if (index == 2) {
    using keyboard::Layout;
    form.layout = form.layout == Layout::DeCH ? Layout::DeDE : form.layout == Layout::DeDE ? Layout::EnUS : Layout::DeCH;
  } else if (index == 3) {
    form.wakeMode = (WakeMode)(((uint8_t)form.wakeMode + 1) % WAKE_MODE_COUNT);
  } else if (index == 6) {
    const auto& c = pixelClockChoices();
    auto it = std::find(c.begin(), c.end(), form.pixelClockMHz);
    form.pixelClockMHz = (it == c.end() || it + 1 == c.end()) ? c.front() : *(it + 1);
  }
}

const std::vector<uint8_t>& pixelClockChoices() {
  static const std::vector<uint8_t> choices = {12, 14, 16};
  return choices;
}

std::string pixelClockLabel(uint8_t mhz, uint8_t recommendedMHz) {
  return std::to_string(mhz) + " MHz" + (mhz == recommendedMHz ? " (recommended)" : "");
}

const char* wakeModeLabel(WakeMode mode) {
  switch (mode) {
    case WakeMode::PanelRestart: return "Panel restart";
    case WakeMode::KeepBacklight: return "Keep backlight";
    case WakeMode::SystemRestart: return "System restart";
    default: return "Normal";
  }
}

std::vector<Item> layoutDisplay(const DisplayForm& form, int width, int height, bool round) {
  std::vector<Item> out;
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  int y = head(out, a, u, "Display", "", Action::None);
  auto choice = [&](int index, const char* name, const std::string& value) {
    Item item = make(ItemKind::Choice, Action::NextChoice, index, a.x, y, a.w, row, name);
    item.detail = value;
    item.detailTone = Tone::Normal;
    out.push_back(item);
    y += row;
  };
  choice(0, "Idle after", displayOffLabel(form.displayOffSeconds));
  if (form.displayOffSeconds != 0) {
    const std::string* night = screenName(form, form.nightScreenId);
    choice(4, "Then", night ? *night : std::string("Display off"));
    if (night && form.dims) choice(5, "Idle brightness", std::to_string(form.idleBrightness) + " %");
  }
  const std::string* wake = screenName(form, form.idleScreenId);
  choice(1, "On wake", wake ? *wake : std::string("Last screen"));
  choice(2, "Keyboard", keyboard::layoutName(form.layout));
  if (form.offersWakeMode) {
    choice(3, "Wake mode", wakeModeLabel(form.wakeMode));
    if (form.offersPixelClock) choice(6, "Pixel clock", pixelClockLabel(form.pixelClockMHz, form.recommendedPixelClockMHz));
    // At the foot, as «Save» is on the MQTT page: the display goes dark for
    // a moment in the mode chosen, and comes back on this page.
    const int bottom = a.y + a.h - row;
    out.push_back(make(ItemKind::Button, Action::TestWake, 0, a.x, std::max(y, bottom), a.w, row, "Test wake-up"));
  }
  return out;
}

// --- The PIN pad

PinOutcome pressPin(PinPad& pad, Action key, int digit, const std::string& pin, uint32_t now) {
  if (pad.locked(now)) return PinOutcome::Locked;
  if (pad.lockedUntil != 0) pad.lockedUntil = 0;  // the minute is over
  switch (key) {
    case Action::PinDigit:
      if (digit >= 0 && digit <= 9 && pad.entered.size() < 6) pad.entered += (char)('0' + digit);
      return PinOutcome::None;
    case Action::PinBackspace:
      if (!pad.entered.empty()) pad.entered.pop_back();
      return PinOutcome::None;
    case Action::PinOk:
      if (pad.entered.empty()) return PinOutcome::None;
      if (pad.entered == pin) {
        pad.entered.clear();
        pad.wrong = 0;
        return PinOutcome::Accepted;
      }
      pad.entered.clear();
      if (++pad.wrong >= PIN_TRIES) {
        pad.wrong = 0;
        pad.lockedUntil = now + PIN_LOCK_MS;
        if (pad.lockedUntil == 0) pad.lockedUntil = 1;
        return PinOutcome::Locked;
      }
      return PinOutcome::Wrong;
    default:
      return PinOutcome::None;
  }
}

std::vector<Item> layoutPin(const PinPad& pad, uint32_t now, int width, int height, bool round) {
  std::vector<Item> out;
  const Area a = contentArea(width, height, round);
  const int u = unitOf(a);
  const int row = rowOf(u);
  int y = head(out, a, u, "PIN", "", Action::None);
  Item line = make(ItemKind::Text, Action::None, 0, a.x, y, a.w, row, "");
  if (pad.locked(now)) {
    const uint32_t left = (pad.lockedUntil - now + 999) / 1000;
    line.label = "Locked - try again in " + std::to_string(left) + " s";
    line.tone = Tone::Alarm;
  } else if (pad.entered.empty()) {
    line.label = pad.wrong > 0 ? "Wrong PIN" : "Enter the PIN";
    line.tone = pad.wrong > 0 ? Tone::Alarm : Tone::Muted;
  } else {
    line.label = std::string(pad.entered.size(), '*');
  }
  out.push_back(line);
  y += row;
  // Twelve keys in four rows of three, square where the space allows.
  const int availH = a.y + a.h - y;
  const int keyH = std::max(u, availH / 4);
  const int keyW = std::min(a.w / 3, keyH * 2);
  const int x0 = a.x + (a.w - 3 * keyW) / 2;
  static const char* const labels[12] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "Del", "0", "OK"};
  for (int i = 0; i < 12; i++) {
    const int col = i % 3, r = i / 3;
    Action action = Action::PinDigit;
    int digit = i + 1;
    if (i == 9) action = Action::PinBackspace, digit = 0;
    else if (i == 10) digit = 0;
    else if (i == 11) action = Action::PinOk, digit = 0;
    Item key = make(ItemKind::Key, action, digit, x0 + col * keyW, y + r * keyH, keyW, keyH, labels[i]);
    key.marked = i == 11 && !pad.entered.empty();
    out.push_back(key);
  }
  return out;
}

// --- The test pattern

int gridStep(int width, int height) { return std::max(8, std::min(width, height) / 10); }
int fingerRadius(int width, int height) { return std::max(10, std::min(width, height) / 14); }

std::vector<Item> layoutTestPattern(int width, int height, bool round) {
  std::vector<Item> out;
  // A rectangular screen uses all of it; a round one the square inside.
  const Area a = round ? contentArea(width, height, true) : Area{0, 0, width, height};
  const int W = a.w, H = a.h;
  auto region = [&](const char* name, int x, int y, int w, int h) {
    out.push_back(make(ItemKind::Region, Action::None, 0, a.x + x, a.y + y, w, h, name));
  };
  const int x = W / 10, w = W * 8 / 10;
  region("colour bars", x, H * 40 / 100, w, H * 14 / 100);
  const int rampH = std::max(4, H * 4 / 100), rampStep = std::max(5, H * 45 / 1000);
  region("ramp red", x, H * 55 / 100, w, rampH);
  region("ramp green", x, H * 55 / 100 + rampStep, w, rampH);
  region("ramp blue", x, H * 55 / 100 + 2 * rampStep, w, rampH);
  region("grey steps", x, H * 69 / 100, w, std::max(4, H * 5 / 100));
  region("stripes", x, H * 75 / 100, w, std::max(4, H * 5 / 100));
  const int r = std::min(W, H) * 46 / 100;
  region("circle", W / 2 - r, H / 2 - r, 2 * r, 2 * r);
  Item hint = make(ItemKind::Text, Action::None, 0, a.x + x, a.y + H * 84 / 100, w, std::max(12, H * 8 / 100), TEST_PATTERN_HINT);
  out.push_back(hint);
  return out;
}

// --- The long press

bool LongPress::sample(int fingers, int px, int py, uint32_t now) {
  if (fingers <= 0) {
    down = false;
    fired = false;
    return false;
  }
  if (!down) {
    down = true;
    fired = false;
    x = px;
    y = py;
    since = now;
    return false;
  }
  if (fired) return false;
  if (fingers > 1) {
    fired = true;  // several fingers: this press goes back no more
    return false;
  }
  const int dx = px - x, dy = py - y;
  if (dx * dx + dy * dy > LONG_PRESS_DRIFT * LONG_PRESS_DRIFT) {
    fired = true;  // moved: this press goes back no more
    return false;
  }
  if (now - since >= LONG_PRESS_MS) {
    fired = true;
    return true;
  }
  return false;
}

// --- Hit testing, description

const Item* itemAt(const std::vector<Item>& items, int px, int py) {
  for (const Item& item : items) {
    if (item.action == Action::None) continue;
    if (px >= item.x && px < item.x + item.w && py >= item.y && py < item.y + item.h) return &item;
  }
  const Item* best = nullptr;
  long bestDistance = 0;
  for (const Item& item : items) {
    if (item.action != Action::KeyPress) continue;
    const int dx = px < item.x ? item.x - px : std::max(0, px - (item.x + item.w - 1));
    const int dy = py < item.y ? item.y - py : std::max(0, py - (item.y + item.h - 1));
    const long d = (long)dx * dx + (long)dy * dy;
    if (best == nullptr || d < bestDistance) {
      best = &item;
      bestDistance = d;
    }
  }
  if (best == nullptr) return nullptr;
  const long reach = best->h / 2 + 1;
  return bestDistance <= reach * reach ? best : nullptr;
}

const Item* typedLine(const std::vector<Item>& items) {
  for (const Item& item : items)
    if (item.kind == ItemKind::Text && item.marked) return &item;
  return nullptr;
}

bool takesCaret(const Item& line, int px, int py) {
  return px >= line.x && px < line.x + line.w && py >= line.y - line.h / 4 && py < line.y + line.h;
}

bool actsOnPress(const Item& item) { return item.action == Action::KeyPress; }

std::string logLabel(const Item& item) {
  return item.action == Action::KeyPress || item.action == Action::PinDigit ? "(a key)" : item.label;
}

bool typing(Page page) {
  return page == Page::WifiPassword || page == Page::MqttField || page == Page::Name || page == Page::Pin;
}

int moveFocus(const std::vector<Item>& items, int focus, int detents) {
  std::vector<int> can;
  for (size_t i = 0; i < items.size(); i++)
    if (items[i].action != Action::None) can.push_back((int)i);
  if (can.empty()) return -1;
  const int n = (int)can.size();
  int at = -1;  // the focus's place among `can`
  for (int k = 0; k < n; k++)
    if (can[k] == focus) at = k;
  if (at < 0 && focus >= 0) {
    // Off an actionable item: between two that are, a step landing on either.
    int next = n;  // the first actionable item after it
    for (int k = n - 1; k >= 0; k--)
      if (can[k] > focus) next = k;
    if (detents == 0) detents = 1;
    at = detents > 0 ? next - 1 : next;
  }
  if (at < 0) {
    if (detents == 0) return -1;
    at = detents > 0 ? -1 : 0;
  }
  at = ((at + detents) % n + n) % n;
  return can[at];
}

void applyFocus(std::vector<Item>& items, int focus) {
  for (size_t i = 0; i < items.size(); i++) items[i].focused = (int)i == focus;
}

const char* pageName(Page page) {
  switch (page) {
    case Page::Main: return "main";
    case Page::Wifi: return "wifi";
    case Page::WifiPassword: return "wifi-password";
    case Page::Mqtt: return "mqtt";
    case Page::MqttField: return "mqtt-field";
    case Page::Display: return "display";
    case Page::TestPattern: return "test-pattern";
    case Page::Pin: return "pin";
    case Page::Name: return "name";
  }
  return "";
}

std::string describe(Page page, const std::vector<Item>& items) {
  std::string out = "{\"page\":\"";
  out += pageName(page);
  out += "\",\"items\":[";
  for (size_t i = 0; i < items.size(); i++) {
    const Item& it = items[i];
    if (i) out += ",";
    out += "{\"kind\":\"" + std::string(kindName(it.kind)) + "\",\"action\":\"" + actionName(it.action) +
           "\",\"index\":" + std::to_string(it.index) + ",\"label\":\"" + escapeJson(it.label) + "\",\"detail\":\"" +
           escapeJson(it.detail) + "\",\"tone\":\"" + toneName(it.tone) + "\",\"detailTone\":\"" +
           toneName(it.detailTone) + "\",\"marked\":" + (it.marked ? "true" : "false") + ",\"x\":" + std::to_string(it.x) + ",\"y\":" + std::to_string(it.y) +
           ",\"w\":" + std::to_string(it.w) + ",\"h\":" + std::to_string(it.h) +
           (it.back ? ",\"back\":" + std::to_string(it.back) : std::string()) + (it.focused ? ",\"focused\":true}" : "}");
  }
  out += "]}";
  return out;
}

}  // namespace deviceui
