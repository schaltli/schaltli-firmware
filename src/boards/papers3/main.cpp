// M5Stack PaperS3 - board bring-up.
//
// Third board in this repo, started 2026-09-13. The decisions it is being
// built to are in the designer repo's docs/2026-09-13-papers3-grilling.md,
// cited by number where they bite.
//
// What is here: the panel, the project stack above it, the test interface
// that lets a conformance run compare this device against the designer pixel
// for pixel, and touch - taps on Switch and SoftwareButton, plus the
// ten-second hold that opens the device settings.
//
// Almost none of the code below is this board's. ProjectLoader,
// ColorScreenRenderer, MqttClient, DeployManager and TestInterfaceServer
// already run on two boards; this file is the wiring and the parts that are
// genuinely different, which is the panel (EpdPanel.h) and what that implies
// for when to draw.

#include "../../ChartFeed.h"
#include "../../WiFiStation.h"
#include "project/NavigatorLayout.h"
#include "project/ScreenGraphProject.h"
#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <esp_heap_caps.h>

#include "DeviceInfo.h"
#include "EpdPanel.h"
#include "PanelDisplayAdapter.h"
#include "../../ClippedCanvas16.h"
#include "../../DeployManager.h"
#include "../../DeviceProtocol.h"
#include "../../MqttClient.h"
#include "../../NvsConfigStorage.h"
#include "../../TestInterfaceServer.h"
#include "../../DeviceRequests.h"
#include "../../ClockSync.h"
#include "../../TestInterfaceSwitch.h"
#include "../../WiFiSupervisor.h"
#include "../../DeviceNameService.h"
#include "../../BootReport.h"
#include "../../FirmwareImage.h"
#include "../../FirmwareUpdater.h"
#include "../../project/ColorScreenRenderer.h"
#include "../../project/GuardSet.h"
#include "../../project/SwitchShape.h"
#include "../../project/Keyboard.h"
#include "../../project/TimePicker.h"
#include "../../DeviceSettings.h"
#include "../../settings/IdleState.h"
#include "../../project/ProjectLoader.h"
#include "../../project/ThemeVariant.h"
#include "project/ObjectTypes.h"
#include "../../project/PinchDetector.h"
#include "../../project/DdfFontStore.h"
#include "../../settings/DeviceUi.h"
#include "../../settings/HardwareLine.h"
#include "../../BatteryFeed.h"
#include "../../settings/RestartLog.h"
#include "../../settings/PanelPainter.h"
#include "../../settings/TestPattern.h"

// The panel's own size, read back at boot and checked against what the DDF
// declares. A mismatch means the designer is laying out screens for a panel
// this device does not have, and every pixel comparison afterwards would be
// measuring that instead of whatever it was meant to measure.
static const int16_t DDF_SCREEN_W = 960;
static const int16_t DDF_SCREEN_H = 540;

static EpdPanel panel;
static ClippedCanvas16 *canvas = nullptr;
static PanelDisplayAdapter *displayAdapter = nullptr;

static ProjectLoader projectLoader;
static ColorScreenRenderer *renderer = nullptr;
// Guarded controls' covers (designer docs/2026-11-15-guard.md, E7 for paper:
// drawn where it lies, waiting, or gone - one refresh each, no motion).
static GuardSet guards;
static bool guardContact = false;
// The screen (or popup) the covers belong to; another one locks them all (E2).
static int guardShownScreen = -1;
static int currentScreen = 0;
// The popup open over currentScreen, as an index after the screens
// (screenOrPopupAt, ProjectTypes.h), or -1 (designer docs/device-contract.md
// 2.5). This board's own state, never on MQTT.
static int openPopup = -1;
// The night screen (designer docs/2026-12-06-night-screen.md, decision 12):
// after «Idle after» the «Then» screen; «Display off» leaves the picture,
// so without a night screen the board never idles. A touch on the night
// screen only wakes, to «On wake» or the screen before.
static idlestate::IdleState idleState;
static uint32_t lastHumanInputMs = 0;
static bool idleSwallow = false;  // the rest of a contact that only woke
static String lastPopup = "none since boot";
// The screen or popup a finger acts on now.
static int activeScreen() { return openPopup >= 0 ? openPopup : currentScreen; }
// How an open popup stands out on e-ink, where a grey wash over the screen
// would cost a full refresh and look dirty in 16 levels: a hard black shadow
// down and to the right, and a black edge. The screen underneath stays as it
// is (designer docs/device-contract.md 2.5).
static const int POPUP_SHADOW_PX = 10;
static const int POPUP_EDGE_PX = 4;

static NvsConfigStorage configStorage;

static MqttClient mqttClient;
static DeviceProtocol protocol(mqttClient);
// The device's name and the commands to it (designer
// docs/2026-12-02-device-name-and-commands.md). E-paper keeps its picture
// with no power and has no light: restart only, no display state.
static DeviceNameService naming(mqttClient, protocol, false, false);
// A rename takes the link down for the new hostname - half a second after
// name/result and hello have left.
static String pendingHostname;
static uint32_t pendingHostnameAtMs = 0;
// The name's keyboard page, and why its last OK did not take.
static keyboard::State nameKeys;
static std::string nameRefusal;
static void publishHelloNow();
// ddf/get and recovery/get, answered over the broker (DeviceRequests.h).
static DeviceRequests deviceRequests(mqttClient);
// The board's clock, from schaltli/clock (ClockSync.h).
static ClockSync clockSync(mqttClient);
// hil-on <password> / hil-off over USB (TestInterfaceSwitch.h).
static TestInterfaceSwitch testInterfaceSwitch;
static DeployManager deployManager;
static FirmwareUpdater firmwareUpdater;
// A deploy trigger, held from the MQTT callback until loop() runs it.
// DeployManager::handleDeployMessage() must not run inside the callback:
// its status publishes share PubSubClient's buffer with the packet being
// parsed (DeployManager.h). This board did exactly that until 2026-09-15.
// hil/deploy-check.js passed against it all the same, with ~16 publishes
// per deploy, but the M5 Dial lost status that way at ~100, and the rule
// the class states is not one to keep only while it happens to hold.
static bool pendingDeploy = false;
static String pendingDeployPayload;
static TestInterfaceServer testInterface;
static bool topicsSubscribed = false;
// The charts' history for the shown screen (ChartFeed.h), and the screen and
// popup it was last fitted to.
static ChartFeed chartFeed;
static int chartFeedScreen = -1;
static int chartFeedPopup = -1;

// Set when a topic value lands, cleared when the screen is drawn. The draw
// never happens inside the MQTT callback: on this panel it costs the better
// part of a second, and doing that inside the network loop blocks everything
// else for exactly as long. The value is stored the moment it arrives; only
// the drawing waits, and loop() decides when.
static bool renderPending = false;

// --- touch ------------------------------------------------------------
//
// The panel's GT911 comes with M5Unified, so unlike the 4.3B there is no
// driver to port - M5.update() fills M5.Touch and the code below only has to
// decide what a contact means.
//
// Injection exists so a test can press without a finger: POST /api/touch
// sets a point and a short window during which it wins over the glass. A
// posted lift ends the window at once rather than extending it, so the
// release runs against a panel that is also reading idle.
static const uint32_t TOUCH_INJECT_HOLD_MS = 2000;
static int16_t injectX = 0, injectY = 0;
static bool injectDown = false;
static uint32_t injectUntilMs = 0;
static bool injectLiftOnce = false;
// A second finger, posted with x2/y2 (TestInterfaceServer's
// TwoFingerTouchHandler), for a pinch.
static bool injectTwo = false;
static int16_t injectX2 = 0, injectY2 = 0;
// How many fingers the last sample had, and the second one's place.
static uint8_t touchPointCount = 0;
static int16_t touchX2 = 0, touchY2 = 0;
// Pinch in and pinch out (designer docs/2026-10-16-charts.md decision 15,
// contract 2.13): decided at the lift, as the 4.3B does.
static PinchDetector pinch;

// The setup-mode gesture (decision 7): ten seconds held in the top left
// quadrant. Long on purpose - 0.3s of feedback latency trains people to
// press longer, so the 4.3B's two seconds would fire here by accident.
static const uint32_t SETUP_HOLD_MS = 10000;
// When the countdown box appears. Not at once like the 4.3B's second: this
// panel answers a press late, so people press longer, and a button held for
// two seconds in the top left should not throw a box over the screen. Three
// seconds, the user's choice (2026-09-15).
static const uint32_t SETUP_HOLD_FEEDBACK_MS = 3000;
static bool holdActive = false;
static uint32_t holdStartMs = 0;
static int holdLastSecondShown = -1;
// Set once the countdown box is on the glass. From then on the contact is
// the setup hold and nothing else: its release presses nothing and swipes
// nothing, and puts the project back instead.
static bool holdCountdownShown = false;
// Where the contact began and where it is now. A tap acts on the first, a
// swipe on the difference, and a hold needs to know it has not become either.
// Das Topic, dessen naechste Nachricht eine Anforderung beendet - das
// Sollwert-Topic, wo es eines gibt, sonst das Lese-Topic (Entscheidung 6c).
static String levelAskedTopic;

// The keyboard a tapped text field opened (Keyboard.h, designer
// tasks/ha-text-plan.md): the keys over the lower part, a key acted on at
// its press and only the keyboard's rectangle refreshed, fast. While it is
// open every contact is its own and arriving values wait for it to close.
static bool keyboardOpen = false;
static keyboard::State keyboardState;
static keyboard::Frame keyboardFrame;
static ScreenObject keyboardField;
// From a key's press to its letter pushed to the glass, the last one - what
// a typist waits for on e-ink (the plan promises it measured).
static uint32_t keyboardLastKeyMs = 0;

// The picker a tapped time field opened (TimePicker.h): a button above and
// below hours and minutes - a wheel following a finger would cost a
// refresh per step here - acting on its press, the picker alone refreshed.
static bool pickerOpen = false;
static timepicker::State pickerState;
static timepicker::Frame pickerFrame;
static ScreenObject pickerField;
static int16_t contactStartX = 0, contactStartY = 0;
static int16_t contactLastX = 0, contactLastY = 0;
static bool contactMoved = false;

// Past a jittery finger, and clearly one axis rather than a diagonal. Same
// numbers as the 4.3B's, which were settled against real hands.
static const int SWIPE_MIN_DISTANCE = 60;
static const int SWIPE_AXIS_RATIO = 2;
// A hold stops being a hold once the finger travels. Without this a slow
// drag that began in the top left would still open the settings.
static const int HOLD_MOVE_CANCEL = 20;

// One status line every ten seconds, because on this board the boot log is
// genuinely hard to catch: its USB device re-enumerates on every reset, so a
// serial capture started beforehand ends up holding a handle to a device
// that no longer exists and reads nothing, while one started afterwards has
// already missed setup(). Rather than choreograph that, the device just says
// where it is, forever, and any capture started at any moment finds out.
static void heartbeat()
{
  static uint32_t lastMs = 0;
  if (millis() - lastMs < 10000) return;
  lastMs = millis();
  Serial.printf("[papers3] up %lus | wifi %s %s | mqtt %s | project %s | screen %d | partials %u/%u\n",
                (unsigned long)(millis() / 1000),
                WiFi.status() == WL_CONNECTED ? "ok" : "down",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "-",
                mqttClient.isConnected() ? "ok" : "down",
                projectLoader.isLoaded() ? "loaded" : "none", currentScreen,
                (unsigned)panel.partialsSinceFull(), (unsigned)EpdPanel::PARTIALS_BEFORE_CLEANUP);
}

// Which screens are hidden (designer device contract 2.7): out of paging,
// never the start, still a goto target.
static std::vector<bool> hiddenFlags()
{
  std::vector<bool> hidden;
  if (!projectLoader.isLoaded()) return hidden;
  for (const Screen &screen : projectLoader.getProject().screens) hidden.push_back(screen.hidden);
  return hidden;
}

// The screen's navigator, if the point lies on its strip (2.7).
static bool onNavigatorStrip(int16_t x, int16_t y, navigatorlayout::Layout &layout)
{
  if (!renderer || openPopup >= 0 || !renderer->navigatorLayout(currentScreen, layout)) return false;
  const navigatorlayout::Rect &s = layout.bar;
  return x >= s.x && y >= s.y && x < s.x + s.width && y < s.y + s.height;
}

// The screen the navigator last followed to: it follows a screen change
// only, never a redraw of the same screen - which would undo a scroll the
// finger just made (found on the PaperS3, 2026-10-08).
static int navigatorFollowedScreen = -1;

// Before `target` is drawn: the navigator scrolled as far as shows its
// entry, from where it is now. Untouched (-1) it does that by itself.
static void navigatorFollow(int target)
{
  if (target == navigatorFollowedScreen) return;
  navigatorFollowedScreen = target;
  if (!renderer || renderer->navigatorScroll() < 0) return;
  navigatorlayout::Layout layout;
  int active = -1;
  if (!renderer->navigatorLayout(target, layout, nullptr, &active) || active < 0) return;
  renderer->setNavigatorScroll(navigatorlayout::scrollToShow(layout, active, renderer->navigatorScroll()));
}

// The device settings over the project (designer docs/2026-11-18-device-
// settings.md; P1): while open, they own the glass.
static bool settingsOpen = false;
// Open by a person over a project when a deploy restarts the board: open
// again after it, on «Close» the new project (P3, as the other boards).
static const uint32_t SETTINGS_KEEP_MAGIC = 0x5E77135Eu;
RTC_NOINIT_ATTR uint32_t settingsKeepMagic;
static void settingsOpenByHand();

static void renderAndPresent(const char *reason);
static void settingsClose(const char *why);

static int resolveScreenIndex(const String &id)
{
  if (id.isEmpty() || !projectLoader.isLoaded()) return -1;
  const ProjectConfig &project = projectLoader.getProject();
  for (size_t i = 0; i < project.screens.size(); i++)
    if (project.screens[i].id == id) return (int)i;
  return -1;
}

static idlestate::Config idleConfig()
{
  idlestate::Config c;
  c.nightIndex = resolveScreenIndex(DeviceSettings::nightScreenId());
  c.wakeIndex = resolveScreenIndex(DeviceSettings::idleScreenId());
  c.idleAfterMs = c.nightIndex >= 0 ? DeviceSettings::displayOffAfterSeconds() * 1000UL : 0;
  return c;
}

static bool idleAsleep() { return idleState.state() != idlestate::State::Awake; }

static void applyIdleStep(const idlestate::Step &s)
{
  using idlestate::Kind;
  switch (s.kind)
  {
    case Kind::ShowNight:
      guards.clear();
      if (settingsOpen) settingsClose("night screen");
      openPopup = -1;
      if (s.screen >= 0) currentScreen = s.screen;
      renderAndPresent("night screen");
      naming.idleChanged(true);
      Serial.printf("[display] night screen %d\n", s.screen);
      break;
    case Kind::GoDark:
      // «Display off» on e-paper: the picture stays, nothing to wake from.
      idleState.start(millis());
      break;
    case Kind::Wake:
      if (naming.idle()) naming.idleChanged(false);
      openPopup = -1;
      if (s.screen >= 0) currentScreen = s.screen;
      renderAndPresent("woke");
      Serial.println("[display] woke from the night screen");
      break;
    default:
      break;
  }
}

static void renderAndPresent(const char *reason)
{
  if (!renderer || !canvas || settingsOpen) return;
  {
    const int shown = openPopup >= 0 ? 100000 + openPopup : currentScreen;
    if (shown != guardShownScreen)
    {
      guards.clear();
      guardContact = false;
      guardShownScreen = shown;
    }
  }
  navigatorFollow(currentScreen);
  const uint32_t t0 = micros();
  bool ok = renderer->renderScreen(currentScreen);
  if (openPopup >= 0)
  {
    const PopupFence &f = projectLoader.getProject().popupFence;
    canvas->fillRect(f.x + POPUP_SHADOW_PX, f.y + POPUP_SHADOW_PX, f.width, f.height, 0x0000);
    ok = renderer->renderPopup(openPopup, 0) && ok;
    for (int i = 0; i < POPUP_EDGE_PX; i++) canvas->drawRect(f.x + i, f.y + i, f.width - 2 * i, f.height - 2 * i, 0x0000);
    // The close button again, over the edge just drawn across its corner.
    const Screen *popup = screenOrPopupAt(projectLoader.getProject(), openPopup);
    if (popup != nullptr) renderer->drawPopupCloseBadge(*popup);
  }
  if (keyboardOpen) renderer->renderKeyboard(keyboardState, keyboardField, keyboardFrame);
  if (pickerOpen) renderer->renderTimePicker(pickerState, pickerField, pickerFrame);
  const uint32_t t1 = micros();
  panel.blit(canvas->getBuffer());
  const uint32_t t2 = micros();
  renderPending = false;
  Serial.printf("[papers3] render(screen %d, %s): %s | draw %lums, panel %lums%s\n",
                currentScreen, reason, ok ? "ok" : "FAILED",
                (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000),
                panel.lastWasFull() ? " (full refresh)" : "");
}

// Which state a tap on a Switch asks for. Segment arithmetic identical to
// ColorScreenRenderer::renderSwitch()'s own division, because a finger and
// the picture disagreeing about where a segment ends is a bug nobody can
// see in a screenshot.
static int switchSegmentFor(const ScreenObject *hit, int16_t x, int16_t objX)
{
  // One rule, in switchshape::stateIndexForTap - the designer's own
  // switchStateIndexForTap, mirrored. In the switch form two states toggle
  // wherever they are hit, more take the slot under the finger (or advance,
  // beside the track); a group takes the segment. A second copy here would
  // drift, and a finger would hit something other than what it points at.
  const int states = (int)hit->properties.states.size();
  if (states <= 0) return -1;
  const int active = renderer == nullptr ? -1 : renderer->getActiveSwitchStateIndex(*hit);
  // In the object's own coordinates: a Switch inside a panel carries
  // coordinates relative to its tab-control, while the finger is in screen
  // ones. objX is where the hit test found the object, so this is the offset
  // between the two.
  const int localX = x - objX + hit->x;
  return switchshape::stateIndexForTap(*hit, localX, active);
}

static void closePopup(const char *reason);

// A project topic's new value, from the broker or - for a local topic - from
// a write on this display (writeProjectTopic, applied from loop()): kept, and
// drawn by the loop as an arriving message is.
static void applyTopicValue(const String &topic, const String &payload)
{
  // Was die Anlage meldet, beendet die Anforderung: der Marker geht, die
  // Fuellung zeigt den gemeldeten Wert (Entscheidung 6c).
  if (renderer && !levelAskedTopic.isEmpty() && topic == levelAskedTopic)
  {
    renderer->clearAskedValue();
    levelAskedTopic = "";
  }
  projectLoader.setTopicValue(topic, payload);
  renderPending = true;
}

// Local topics (designer contract 2.9): a write to one waits here for loop(),
// which applies it as an arriving message - after the level that wrote it
// has marked what it asked for, so the value answers that mark.
static std::vector<std::pair<String, String>> localWrites;

// Every write to a project topic: a local one is this display's value, any
// other goes to the broker - not retained, a command, not a state. True when
// it was taken.
static bool writeProjectTopic(const String &topic, const String &payload)
{
  // The device's own value is only read (contract 2.18).
  if (projectLoader.isLoaded() && projectLoader.isDeviceTopic(topic)) return true;
  if (projectLoader.isLoaded() && projectLoader.isLocalTopic(topic))
  {
    localWrites.push_back({topic, payload});
    return true;
  }
  return mqttClient.publish(topic, payload, false);
}

static void dispatchButtonAction(const ButtonAction &action)
{
  if (action.type.isEmpty() || !projectLoader.isLoaded()) return;
  // The screen's time range (contract 2.13): drawn again from loop().
  if (chartFeed.applyAction(action, projectLoader.getProject(), currentScreen)) return;
  const ProjectConfig &project = projectLoader.getProject();
  const int count = (int)project.screens.size();

  if (action.type == "next-screen" || action.type == "previous-screen")
  {
    if (count == 0) return;
    const int delta = (action.type == "next-screen") ? 1 : -1;
    // Over the main row (contract 2.10): from a screen off it, from its page.
    currentScreen = screengraphproject::rowStepIndex(project, currentScreen, delta);
    openPopup = -1;
    panel.forceFullNext();
    renderAndPresent("button: screen change");
  }
  else if (action.type == "goto-neighbour")
  {
    // The screen lying on that side (2.10); none there: nothing. E-paper
    // jumps - no slide.
    screengraph::Edge side;
    if (!screengraph::edgeFrom(action.side.c_str(), side)) return;
    const int target = screengraphproject::neighbourIndex(project, currentScreen, side);
    if (target < 0) return;
    currentScreen = target;
    openPopup = -1;
    panel.forceFullNext();
    renderAndPresent("button: neighbour");
  }
  else if (action.type == "goto-screen")
  {
    for (int i = 0; i < count; i++)
    {
      if (project.screens[i].id == action.targetScreenId)
      {
        currentScreen = i;
        openPopup = -1;
        panel.forceFullNext();
        renderAndPresent("button: goto screen");
        break;
      }
    }
  }
  else if (action.type == "send-mqtt")
  {
    // Not retained: a command, not a state. What comes back on the read
    // topic is what the panel then shows.
    // «Only when» not yes: nothing goes out. «Then clear»: a local topic only.
    const auto message = projectLoader.pressedMessage(action);
    if (message)
    {
      writeProjectTopic(action.mqttTopic, *message);
      if (!action.clears.isEmpty() && projectLoader.isLocalTopic(action.clears)) writeProjectTopic(action.clears, "");
    }
  }
  else if (action.type == "open-popup")
  {
    // At once, no animation: every frame on this panel is a refresh of its
    // own. A fast partial paint, as any other answer to a tap.
    const int index = popupIndexById(project, action.targetScreenId);
    if (index < 0 || !project.popupFence.present)
    {
      Serial.printf("[papers3] no popup \"%s\" - skipping\n", action.targetScreenId.c_str());
      return;
    }
    openPopup = index;
    renderAndPresent("popup opened");
    lastPopup = "opened \"" + screenOrPopupAt(project, index)->name + "\"";
  }
  else if (action.type == "close-popup")
  {
    closePopup("button");
  }
  else if (action.type == "open-device-settings" || action.type == "goto-setup-mode")
  {
    // The project's way into the device settings (decision 6); the old id
    // opened the access point and opens them now too (P3).
    settingsOpenByHand();
  }
}

// Back to the screen underneath, painted clean: a popup is a box over the
// screen, and its partial paint and the one taking it away leave a trace a
// full refresh wipes (as a screen change is painted, EpdPanel.h).
static void closePopup(const char *reason)
{
  if (openPopup < 0) return;
  openPopup = -1;
  panel.forceFullNext();
  renderAndPresent("popup closed");
  lastPopup = String("closed by ") + reason;
}

// A press at x,y. Returns true when it hit something that acted.
//
// The search runs through ColorScreenRenderer::hitTestTappable() rather than
// a loop over the screen's objects here, because the answer depends on two
// things that already live in the renderer: which panel of a tab-control is
// showing, and how far its children are drawn shifted. A second copy would
// mean the finger and the picture disagreeing about geometry, which is how
// the knob ended up with a working top-level switch and four dead ones
// inside panels.
static void presentKeyboard()
{
  renderer->renderKeyboard(keyboardState, keyboardField, keyboardFrame);
  panel.blitRegion(canvas->getBuffer(), keyboardFrame.x, keyboardFrame.y, keyboardFrame.w, keyboardFrame.h);
}

static void openKeyboard(const ScreenObject &field)
{
  keyboard::Layout layout = keyboard::Layout::EnUS;
  keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), layout);
  keyboardField = field;
  keyboardState = keyboard::State();
  keyboardState.layout = layout;
  if (field.properties.keyboard == "digits") keyboardState.layer = keyboard::Layer::Symbols;
  keyboardState.bounds = textfield::bounds(field.properties.minLength, field.properties.maxLength);
  String shown = renderer->askedValueFor(field.properties.topic);
  if (shown.isEmpty() && projectLoader.hasTopicValue(field.properties.topic)) shown = projectLoader.getTopicValue(field.properties.topic);
  keyboardState.text = textfield::clampText(shown.c_str(), keyboardState.bounds.maxLength);
  keyboardFrame = keyboard::frameFor(panel.width(), panel.height(), false);
  keyboardOpen = true;
  presentKeyboard();
}

// OK sends the text as it is, not retained, and the field shows it until
// its topic answers (the asked value, levelAskedTopic) - as on the 4.3B.
static void closeKeyboard(bool send)
{
  keyboardOpen = false;
  if (send)
  {
    const String text(keyboardState.text.c_str());
    writeProjectTopic(keyboardField.properties.writeTopic, text);
    levelAskedTopic = keyboardField.properties.topic;
    renderer->setAskedValue(levelAskedTopic, text);
    Serial.printf("[papers3] text field \"%s\" -> %s = %s\n", keyboardField.id.c_str(),
                  keyboardField.properties.writeTopic.c_str(), text.c_str());
  }
  // The keyboard leaves more of a trace than one partial's worth.
  renderAndPresent(send ? "keyboard sent" : "keyboard cancelled");
  panel.noteHeavyGhosting();
}

static void keyboardTouch(int16_t x, int16_t y)
{
  const uint32_t t0 = millis();
  const std::vector<keyboard::KeyRect> keys = keyboard::layoutKeys(
      keyboardState, keyboardFrame.keysX, keyboardFrame.keysY, keyboardFrame.keysW, keyboardFrame.keysH, keyboardFrame.gap);
  const keyboard::Key *key = keyboard::keyAt(keys, x, y);
  if (key == nullptr) return;
  const keyboard::Outcome outcome = keyboard::press(keyboardState, *key);
  if (outcome == keyboard::Outcome::Send) closeKeyboard(true);
  else if (outcome == keyboard::Outcome::Cancel) closeKeyboard(false);
  else
  {
    presentKeyboard();
    keyboardLastKeyMs = millis() - t0;
  }
}

static void presentPicker()
{
  renderer->renderTimePicker(pickerState, pickerField, pickerFrame);
  const timepicker::Rect &p = pickerFrame.panel;
  panel.blitRegion(canvas->getBuffer(), p.x, p.y, p.w, p.h);
}

static void openPicker(const ScreenObject &field)
{
  pickerField = field;
  String shown = renderer->askedValueFor(field.properties.topic);
  if (shown.isEmpty() && projectLoader.hasTopicValue(field.properties.topic)) shown = projectLoader.getTopicValue(field.properties.topic);
  timefield::TimeOfDay t;
  const bool known = timefield::parse(shown.c_str(), t);
  pickerState = timepicker::open(known ? &t : nullptr, field.properties.minuteStep);
  pickerFrame = timepicker::frameFor(panel.width(), panel.height(), false, timepicker::Style::Buttons);
  pickerOpen = true;
  presentPicker();
}

static void closePicker(bool send)
{
  pickerOpen = false;
  if (send)
  {
    const String payload(timefield::payload(timepicker::value(pickerState)).c_str());
    writeProjectTopic(pickerField.properties.writeTopic, payload);
    levelAskedTopic = pickerField.properties.topic;
    renderer->setAskedValue(levelAskedTopic, payload);
    Serial.printf("[papers3] time field \"%s\" -> %s = %s\n", pickerField.id.c_str(),
                  pickerField.properties.writeTopic.c_str(), payload.c_str());
  }
  renderAndPresent(send ? "picker sent" : "picker cancelled");
  panel.noteHeavyGhosting();
}

static void pickerTouch(int16_t x, int16_t y)
{
  switch (timepicker::partAt(pickerFrame, x, y))
  {
  case timepicker::Part::Ok: return closePicker(true);
  case timepicker::Part::Cancel: return closePicker(false);
  case timepicker::Part::HourUp: pickerState.hour.index = (pickerState.hour.index + 1) % 24; break;
  case timepicker::Part::HourDown: pickerState.hour.index = (pickerState.hour.index + 23) % 24; break;
  case timepicker::Part::MinuteUp: pickerState.minute.index = (pickerState.minute.index + 1) % pickerState.minute.count; break;
  case timepicker::Part::MinuteDown:
    pickerState.minute.index = (pickerState.minute.index + pickerState.minute.count - 1) % pickerState.minute.count;
    break;
  default: return;
  }
  presentPicker();
}

static bool handleTap(int16_t x, int16_t y)
{
  if (!renderer || !projectLoader.isLoaded()) return false;

  // A tap on the navigator opens its entry's screen, as goto-screen does
  // (contract 2.7); its empty end takes the tap too.
  {
    navigatorlayout::Layout layout;
    const Navigator *nav = nullptr;
    if (openPopup < 0 && renderer->navigatorLayout(currentScreen, layout, &nav))
    {
      // Its light/dark switch asks for the other variant (2.7, generation
      // 1.6). E-paper draws light only; the other devices follow.
      const navigatorlayout::Rect &sw = layout.themeSwitch;
      if (layout.hasThemeSwitch && x >= sw.x && y >= sw.y && x < sw.x + sw.width && y < sw.y + sw.height)
      {
        const bool dark = themevariant::isDarkPayload(projectLoader.getTopicValue("schaltli/state/theme"));
        mqttClient.publish("schaltli/cmnd/theme", dark ? "light" : "dark", false);
        Serial.printf("[papers3] tap: theme switch -> %s\n", dark ? "light" : "dark");
        return true;
      }
      const int entry = navigatorlayout::entryAt(layout, x, y, renderer->effectiveNavigatorScroll(currentScreen));
      const navigatorlayout::Rect &s = layout.bar;
      if (entry >= 0)
      {
        // The entry's screen, or off the main row the way back (2.10).
        const String target = renderer->navigatorEntryScreenId(currentScreen, entry);
        if (!target.isEmpty() && target != projectLoader.getProject().screens[currentScreen].id)
        {
          ButtonAction go;
          go.type = "goto-screen";
          go.targetScreenId = target;
          dispatchButtonAction(go);
        }
        return true;
      }
      if (x >= s.x && y >= s.y && x < s.x + s.width && y < s.y + s.height) return true;
    }
  }

  int16_t objX = 0, objY = 0;
  const ScreenObject *hit = renderer->hitTestTappable(activeScreen(), x, y, objX, objY);
  if (hit == nullptr) return false;
  // A guarded control switches only while its cover waits; each change tops
  // the wait up (designer docs/2026-11-15-guard.md, decision 13).
  if (hit->guard.on)
  {
    if (!guards.unlocked(hit->id)) return false;
    guards.changed(hit->id, millis());
  }

  // A node of an energy diagram with an action (contract 2.8): the hit test
  // only lets a diagram catch a tap on one. As on the 4.3B.
  if (hit->type == "energy-diagram")
  {
    // Its own switch first, as on the 4.3B.
    const int asked = renderer->energySwitchAt(*hit, x - objX, y - objY);
    if (asked != 0)
    {
      Serial.printf("[papers3] tap: energy diagram \"%s\" shows %s\n", hit->id.c_str(), asked == 2 ? "sankey" : "flow");
      if (renderer->energyShowMode(*hit, asked == 2)) renderAndPresent("energy mode");
      return true;
    }
    const ButtonAction *action = renderer->energyActionAt(*hit, x - objX, y - objY);
    if (action == nullptr) return false;
    Serial.printf("[papers3] tap: energy diagram \"%s\" action %s\n", hit->id.c_str(), action->type.c_str());
    const ButtonAction copy = *action;
    dispatchButtonAction(copy);
    return true;
  }

  if (hit->type == "time-field")
  {
    Serial.printf("[papers3] tap: time field \"%s\" - picker\n", hit->id.c_str());
    openPicker(*hit);
    return true;
  }

  if (hit->type == "text-field")
  {
    Serial.printf("[papers3] tap: text field \"%s\" - keyboard\n", hit->id.c_str());
    openKeyboard(*hit);
    return true;
  }

  if (hit->type == "button")
  {
    Serial.printf("[papers3] tap: button \"%s\"\n", hit->id.c_str());
    dispatchButtonAction(hit->properties.action);
    return true;
  }

  // A settable level: the tap sets the value at the point it landed, sends it,
  // and shows it as the object's marker (designer
  // docs/2026-09-17-settable-level.md, decision 6c) - the fill keeps showing
  // what the installation reports, so the two coincide once the command has
  // landed. A tap, not a drag: on e-ink every intermediate frame is a full
  // refresh of about a second, which is why this board follows no finger
  // anywhere.
  if (ColorScreenRenderer::isSettableLevel(*hit))
  {
    const float value = renderer->settableLevelValueAt(*hit, x, y, objX, objY);
    String payload;
    if (fabsf(value - roundf(value)) < 0.001f)
    {
      payload = String((long)roundf(value));
    }
    else
    {
      payload = String(value, 2);
      while (payload.endsWith("0")) payload.remove(payload.length() - 1);
      if (payload.endsWith(".")) payload.remove(payload.length() - 1);
    }
    Serial.printf("[papers3] tap: level \"%s\" -> %s = %s\n", hit->id.c_str(),
                  hit->properties.writeTopic.c_str(), payload.c_str());
    // Not retained: a command, not a state.
    String sent;
    if (levelWritePayload(hit->properties.writeFormat, payload, sent)) writeProjectTopic(hit->properties.writeTopic, sent);
    // One refresh for the marker, and the request ends when the installation
    // speaks about that same setpoint (onMqttMessage).
    levelAskedTopic = hit->properties.setpointTopic.isEmpty() ? hit->properties.topic
                                                              : hit->properties.setpointTopic;
    renderer->setAskedValue(levelAskedTopic, payload);
    renderAndPresent("level asked");
    return true;
  }

  const int states = (int)hit->properties.states.size();
  if (states <= 0 || hit->properties.writeTopic.isEmpty()) return false;

  const int index = switchSegmentFor(hit, x, objX);
  if (index < 0) return false;
  const String &value = hit->properties.states[index].writeValue;
  if (value.isEmpty()) return false;

  // Not retained: a command, not a state. The state comes back on the read
  // topic and colours the segment, so the switch shows what actually
  // happened rather than what it believed it was doing.
  const bool sent = writeProjectTopic(hit->properties.writeTopic, value);
  Serial.printf("[papers3] tap: Switch \"%s\" segment %d -> %s = %s%s\n", hit->id.c_str(), index,
                hit->properties.writeTopic.c_str(), value.c_str(),
                sent ? "" : "  (NOT published - broker away)");
  return true;
}

// A drag, resolved at release: the dominant axis names a button and the
// project says what that button does.
//
// No animated page turn, unlike the 4.3B's follow-swipe. On this panel every
// intermediate frame is its own refresh of a second or so, so a gesture that
// drags the outgoing screen along would take the better part of a minute and
// leave a trail of ghosts. The screen changes once, at release, with a clean
// paint.
static void dispatchSwipeAtRelease(int dx, int dy)
{
  if (!projectLoader.isLoaded()) return;

  const char *buttonId = nullptr;
  if (abs(dx) > abs(dy))
  {
    if (abs(dx) >= SWIPE_MIN_DISTANCE && abs(dx) >= abs(dy) * SWIPE_AXIS_RATIO)
      buttonId = dx > 0 ? "swipe-right" : "swipe-left";
  }
  else
  {
    if (abs(dy) >= SWIPE_MIN_DISTANCE && abs(dy) >= abs(dx) * SWIPE_AXIS_RATIO)
      buttonId = dy > 0 ? "swipe-down" : "swipe-up";
  }
  if (buttonId == nullptr) return;

  // Any swipe closes an open popup and does nothing else (designer
  // docs/device-contract.md 2.5); one that began on a level never gets here.
  if (openPopup >= 0)
  {
    closePopup("swipe");
    return;
  }

  const ButtonAction action = projectLoader.getButtonAction(currentScreen, buttonId);
  if (action.type.isEmpty())
  {
    Serial.printf("[papers3] swipe: %s, nothing bound on this screen\n", buttonId);
    return;
  }
  Serial.printf("[papers3] swipe: %s -> %s\n", buttonId, action.type.c_str());
  dispatchButtonAction(action);
}

// One touch sample, from the glass or from a test, and the caller cannot
// tell which.
static bool readTouch(int16_t &x, int16_t &y)
{
  touchPointCount = 0;
  if (injectLiftOnce)
  {
    injectLiftOnce = false;
    return false;
  }
  // Over: left standing it would be ahead again after 24.8 days.
  if (injectUntilMs != 0 && (int32_t)(millis() - injectUntilMs) >= 0) injectUntilMs = 0;
  if (injectUntilMs != 0)
  {
    x = injectX;
    y = injectY;
    touchX2 = injectX2;
    touchY2 = injectY2;
    touchPointCount = !injectDown ? 0 : injectTwo ? 2 : 1;
    return injectDown;
  }

  const auto &d = M5.Touch.getDetail();
  if (!d.isPressed()) return false;
  x = d.x;
  y = d.y;
  touchPointCount = 1;
  if (M5.Touch.getCount() >= 2)
  {
    const auto &d2 = M5.Touch.getDetail(1);
    if (d2.isPressed())
    {
      touchX2 = d2.x;
      touchY2 = d2.y;
      touchPointCount = 2;
    }
  }
  return true;
}

// Press, hold and release, plus the setup gesture.
//
// Acting on release rather than on contact: a hold that opens the settings
// must not also have fired whatever it was resting on.
// Did this contact start on a level a finger can set? Asked at release, from
// the point the finger went down, so a drag across such an object is not read
// as a swipe (decision 8).
static bool startedOnSettableLevel()
{
  if (!renderer || !projectLoader.isLoaded()) return false;
  int16_t objX = 0, objY = 0;
  const ScreenObject *hit = renderer->hitTestTappable(activeScreen(), contactStartX, contactStartY, objX, objY);
  return hit != nullptr && ColorScreenRenderer::isSettableLevel(*hit);
}

static void serviceTouch()
{
  int16_t x = 0, y = 0;
  const bool down = readTouch(x, y);
  if (down) panel.noteTouch();
  if (down) lastHumanInputMs = millis();
  // On the night screen the first contact only wakes (decision 7), all of it.
  if (idleSwallow)
  {
    if (!down) idleSwallow = false;
    return;
  }
  if (down && idleAsleep())
  {
    idleSwallow = true;
    applyIdleStep(idleState.touch(millis(), currentScreen));
    return;
  }

  // The picker, as the keyboard: every contact its own, a button on its press.
  if (pickerOpen)
  {
    if (down && !holdActive)
    {
      holdActive = true;
      pickerTouch(x, y);
    }
    else if (!down)
    {
      holdActive = false;
    }
    return;
  }

  // The keyboard takes every contact while it is open, a key on its press:
  // no swipe, no setup hold.
  if (keyboardOpen)
  {
    if (down && !holdActive)
    {
      holdActive = true;
      keyboardTouch(x, y);
    }
    else if (!down)
    {
      holdActive = false;
    }
    return;
  }

  if (down && !holdActive)
  {
    holdActive = true;
    holdStartMs = millis();
    holdLastSecondShown = -1;
    contactStartX = contactLastX = x;
    contactStartY = contactLastY = y;
    contactMoved = false;
    pinch.begin(millis());
    pinch.sample(touchPointCount, x, y, touchX2, touchY2, millis());
    // A guarded control not unlocked: its cover takes the contact (E6, E7).
    guardContact = false;
    if (renderer && projectLoader.isLoaded())
    {
      int16_t gx = 0, gy = 0;
      const ScreenObject *under = renderer->hitTestTappable(activeScreen(), x, y, gx, gy);
      if (under != nullptr) guardContact = guards.down(*under, activeScreen(), gx, gy, x, y, millis());
    }
    return;
  }

  // A cover's contact: pushed far enough it is drawn waiting (one refresh);
  // lifted early it goes. Never a tap, a swipe, a pinch or the setup hold.
  if (guardContact)
  {
    if (down)
    {
      guards.move(x, y, millis());
      return;
    }
    guardContact = false;
    holdActive = false;
    guards.up(millis());
    return;
  }

  if (down && holdActive)
  {
    pinch.sample(touchPointCount, x, y, touchX2, touchY2, millis());
    // Two fingers are never the setup hold, a tap or a swipe.
    if (pinch.multi())
    {
      contactMoved = true;
      return;
    }
    contactLastX = x;
    contactLastY = y;
    if (abs(x - contactStartX) > HOLD_MOVE_CANCEL || abs(y - contactStartY) > HOLD_MOVE_CANCEL)
      contactMoved = true;

    // Setup mode: ten seconds, still, in the top left quadrant (decisions 7
    // and 20). A gesture that has travelled is on its way to being a swipe
    // and must not also open setup.
    if (contactMoved) return;
    const bool inCorner = contactStartX < panel.width() / 2 && contactStartY < panel.height() / 2;
    if (!inCorner) return;
    // Only in a project with no button for them (decision 7): one that has
    // one is the way in, and the hold stays a hold on whatever lies there.
    if (projectLoader.isLoaded() && projectLoader.getProject().opensDeviceSettings) return;

    const uint32_t held = millis() - holdStartMs;
    if (held >= SETUP_HOLD_MS)
    {
      holdActive = false;
      holdCountdownShown = false;
      settingsOpenByHand();
      return;
    }

    const int second = (int)(held / 1000);
    if (second != holdLastSecondShown && second > 0)
    {
      holdLastSecondShown = second;
      Serial.printf("[papers3] setup hold %d/%d s\n", second, (int)(SETUP_HOLD_MS / 1000));
      // Until 2026-09-15 this was all there was, and ten seconds with nothing
      // on the glass read as a gesture that did not work. The box cannot
      // trigger a clean-up flash mid-hold: the finger resting on the glass
      // keeps the panel from ever counting as idle (EpdPanel.h).
      if (held >= SETUP_HOLD_FEEDBACK_MS && displayAdapter)
      {
        holdCountdownShown = true;
        displayAdapter->showHoldCountdown((int)((SETUP_HOLD_MS - held + 999) / 1000));
      }
    }
    return;
  }

  if (!down && holdActive)
  {
    holdActive = false;
    const int dx = contactLastX - contactStartX;
    const int dy = contactLastY - contactStartY;

    // Two fingers were a pinch or nothing: the screen's action for pinch in
    // or pinch out, where it has one (contract 2.13).
    if (pinch.multi())
    {
      const PinchDetector::Result r = pinch.finish();
      Serial.printf("[papers3] pinch: %s (%d -> %d px)\n", PinchDetector::name(r), pinch.startDistance(), pinch.endDistance());
      if ((r == PinchDetector::PinchIn || r == PinchDetector::PinchOut) && projectLoader.isLoaded() && openPopup < 0)
      {
        const ButtonAction action = projectLoader.getButtonAction(currentScreen, r == PinchDetector::PinchIn ? "pinch-in" : "pinch-out");
        if (!action.type.isEmpty()) dispatchButtonAction(action);
      }
      return;
    }

    // A hold that got as far as its countdown was the setup hold, let go of.
    // It presses nothing and swipes nothing - the 4.3B's rule - and the
    // project goes back over the box, partially like every other redraw.
    // The box leaves more of a trace than one partial's worth, so the panel
    // is told to clean itself once nobody has touched it for ten seconds.
    if (holdCountdownShown)
    {
      holdCountdownShown = false;
      renderAndPresent("hold released");
      panel.noteHeavyGhosting();
      return;
    }

    // A still tap on an open popup's close button closes it, before anything
    // under the button - a level included - is asked.
    if (!contactMoved && (millis() - holdStartMs) < SETUP_HOLD_MS && openPopup >= 0 && renderer &&
        renderer->popupCloseBadge().contains(contactStartX, contactStartY))
    {
      closePopup("close button");
      return;
    }

    // A gesture that began on the navigator is its own (contract 2.7): a
    // swipe along it scrolls a page of whole entries - this board acts on
    // release and follows no finger - and never pages; a still one is a tap,
    // which handleTap below gives it.
    {
      navigatorlayout::Layout layout;
      if (contactMoved && onNavigatorStrip(contactStartX, contactStartY, layout))
      {
        const int along = layout.horizontal ? dx : dy;
        const int scroll = renderer->effectiveNavigatorScroll(currentScreen);
        const int next = navigatorlayout::pageScroll(layout, scroll, along < 0 ? 1 : -1);
        if (next != scroll)
        {
          renderer->setNavigatorScroll(next);
          renderAndPresent("navigator scroll");
        }
        return;
      }
    }

    // A sideways gesture that began on a scrolling chart moves it through
    // time (contract 2.13): this board follows no finger, so it draws once,
    // where the finger let go, already settled on whole days.
    if (contactMoved && openPopup < 0 && abs(dx) > 2 * abs(dy))
    {
      const ScreenObject *chart = ChartFeed::scrollingChartAt(projectLoader.getProject(), currentScreen, contactStartX, contactStartY);
      if (chart != nullptr)
      {
        chartFeed.beginDrag(projectLoader.getProject(), currentScreen, *chart, contactStartX);
        chartFeed.dragTo(projectLoader.getProject(), contactLastX);
        chartFeed.endDrag(projectLoader.getProject());
        return;
      }
    }

    // A gesture that began on a settable level belongs to it, however far it
    // travelled (designer docs/2026-09-17-settable-level.md, decisions 8 and
    // 9): this board follows no finger, so it takes the position the finger
    // lifted at - which is what someone dragging across a bar means by it -
    // and publishes once.
    if (startedOnSettableLevel())
    {
      handleTap(contactLastX, contactLastY);
      return;
    }

    // A travelled gesture is a swipe and never also a tap on whatever it
    // started over. A still one is a tap, provided it was not the setup
    // hold, which has already acted by now.
    if (contactMoved)
    {
      dispatchSwipeAtRelease(dx, dy);
      return;
    }
    if ((millis() - holdStartMs) >= SETUP_HOLD_MS) return;
    // A tap beside an open popup closes it and does nothing else.
    if (openPopup >= 0 && !projectLoader.getProject().popupFence.contains(contactStartX, contactStartY))
    {
      closePopup("tap outside");
      return;
    }
    handleTap(contactStartX, contactStartY);
  }
}

static void subscribeToProjectTopics()
{
  if (topicsSubscribed || !projectLoader.isLoaded() || !mqttClient.isConnected()) return;
  std::vector<String> topics;
  // A local topic is the display's own and never subscribed (contract 2.9).
  for (const auto &t : projectLoader.getProject().topics)
    if (!t.local) topics.push_back(t.topic);
  if (!topics.empty()) mqttClient.subscribeToKeys(topics);
  topicsSubscribed = true;
  Serial.printf("[papers3] subscribed to %d project topic(s)\n", (int)topics.size());
}

static bool setupPanelAndProject()
{
  if (!panel.begin())
  {
    Serial.println("[papers3] panel did not come up - nothing else can work");
    return false;
  }
  Serial.printf("[papers3] panel %dx%d\n", panel.width(), panel.height());

  if (panel.width() != DDF_SCREEN_W || panel.height() != DDF_SCREEN_H)
  {
    // Loud rather than adaptive. Taking the panel's word for it would let
    // this device render happily at a size the designer never laid out for,
    // and the comparison would then fail on dimensions with no hint that the
    // DDF is the thing that is wrong.
    Serial.printf("[papers3] DDF declares %dx%d - fix ddf-source-papers3/device.json\n",
                  DDF_SCREEN_W, DDF_SCREEN_H);
  }

  // ~1MB at 960x540x2. Internal SRAM has nothing like that free, so a
  // non-null buffer is itself the proof it landed in PSRAM - but report
  // where, because "it worked" and "it worked for the reason I assumed" are
  // different claims.
  canvas = new ClippedCanvas16(panel.width(), panel.height());
  if (!canvas || !canvas->getBuffer())
  {
    Serial.printf("[papers3] FATAL: %u-byte canvas allocation failed - is PSRAM on?\n",
                  (unsigned)((int32_t)panel.width() * panel.height() * 2));
    return false;
  }
  Serial.printf("[papers3] canvas at %p (%s), psram free %u\n", canvas->getBuffer(),
                esp_ptr_external_ram(canvas->getBuffer()) ? "PSRAM" : "internal SRAM",
                (unsigned)ESP.getFreePsram());

  displayAdapter = new PanelDisplayAdapter(*canvas, panel, panel.width(), panel.height());
  renderer = new ColorScreenRenderer(projectLoader, canvas);
  renderer->setChartFeed(&chartFeed);
  renderer->setClockSource([](int64_t &local) { return clockSync.now(local); });
  // E-paper: a flip card switches at once, never in frames (device contract §2.17).
  renderer->setFlipFrames(false);
  clockSync.setFlipFrames(false);
  // And minutes only: no seconds hand or text, a refresh a minute (§2.17).
  renderer->setClockSeconds(false);
  clockSync.setSeconds(false);
  // Paper animates nothing: the energy diagram stands, dots at phase 0.
  renderer->setAnimates(false);
  // {device:id} in a text (designer docs/2026-10-05-placeholder-devices.md).
  // The id is fixed at construction, so it is there before the first draw.
  renderer->setDeviceId(mqttClient.getClientId());
  // An open popup shows a close button on its window's top right corner
  // (designer docs/device-contract.md 2.5). 52 px across, about 5.6 mm here;
  // the DDF says the same (screen.popupCloseRadius).
  renderer->setPopupCloseBadgeRadius(26);
  // A cover shown, locked in or gone: that region drawn and refreshed.
  guards.begin(
      renderer,
      [](int16_t x, int16_t y, int16_t w, int16_t h, const char *) {
        if (renderer->renderScreenRegion(activeScreen(), x, y, w, h)) panel.blitRegion(canvas->getBuffer(), x, y, w, h);
      },
      false);

  if (!LittleFS.begin(true))
  {
    Serial.println("[papers3] LittleFS mount failed");
    displayAdapter->showLines({"File system damaged"});
    return false;
  }

  if (!projectLoader.loadProject())
  {
    // Not a failure of this function: a device with no project yet is the
    // normal state of a board that has just been flashed, and it still has
    // to reach WiFi so one can be deployed to it.
    // The device settings' main page says so (P1), opened in setup() once
    // the network has been begun - its WiFi line needs it.
    Serial.println("[papers3] no project installed yet - the device settings show it");
    return true;
  }

  // The first screen of the main row (contract 2.10; before it, the first
  // screen that is not hidden, which is what an older export's row is).
  currentScreen = screengraphproject::startIndex(projectLoader.getProject());
  // «On wake» if chosen (designer docs/2026-12-06-night-screen.md, decision 3).
  {
    const int wakeScreen = resolveScreenIndex(DeviceSettings::idleScreenId());
    if (wakeScreen >= 0) currentScreen = wakeScreen;
    idleState.configure(idleConfig());
    lastHumanInputMs = millis();
    idleState.start(lastHumanInputMs);
  }
  Serial.printf("[papers3] project \"%s\" %dx%d, %u screen(s)\n",
                projectLoader.getProject().name.c_str(), projectLoader.getProject().screenWidth,
                projectLoader.getProject().screenHeight,
                (unsigned)projectLoader.getProject().screens.size());
  // Every font the project uses, before the first render - as the knob has
  // done since it had fonts to parse (src/main.cpp). Parsed on first use
  // instead, a 4-bit font (150-250 KB of hex) cost the first draw of each
  // new screen half a second: popups opened in 1.1 s, taps and swipes
  // during it went by (2026-11-01, designer docs/2026-11-01-4bit-fonts.md).
  renderer->preloadFonts();
  renderAndPresent("boot");
  return true;
}

// A late WiFi on demand, for hil/late-wifi.js - the same hook, for the same
// reason, as the 4.3B's (see there). RTC_NOINIT survives ESP.restart() and
// nothing else, so a power cycle can never inherit it.
static const uint32_t LATE_WIFI_MAGIC = 0x1A7E3F1F;
RTC_NOINIT_ATTR uint32_t lateWifiMagic;
RTC_NOINIT_ATTR uint32_t lateWifiSeconds;
static uint32_t lateWifiBootSeconds = 0;
static uint32_t restartAtMs = 0;
static WiFiSupervisor wifi;

// --- The device settings (designer docs/2026-11-18-device-settings.md; P1)
//
// The same core as every board's (settings/DeviceUi.h, PanelPainter.h,
// TestPattern.h), drawn black on white (panelpainter::paper) and with no
// colour frame - its bars would be greys. A new page is painted clean, a
// change on the same page partially, as the project's screens are
// (EpdPanel.h). They open by themselves with no project or no WiFi at boot
// and close by themselves once both are there; no access point any more.
static bool settingsAuto = false;
static deviceui::Page settingsPage = deviceui::Page::Main;
static deviceui::Page settingsDrawnPage = deviceui::Page::Main;
static bool settingsEverDrawn = false;
static std::vector<deviceui::Item> settingsItems;
static std::string settingsDrawn;
static uint32_t settingsCheckMs = 0;
static bool settingsContact = false;
static bool settingsSwallow = false;
static deviceui::CaretDrag settingsCaretDrag;
static int16_t settingsDownX = 0, settingsDownY = 0, settingsLastX = 0, settingsLastY = 0;
static DdfFontStore settingsFonts;
static uint16_t *patternBase = nullptr;
static uint8_t patternFingers = 0;
static int16_t patternXs[2] = {0, 0}, patternYs[2] = {0, 0};
static uint32_t patternDrawnMs = 0;
// A finger's circle at most this often: each one is a partial paint here.
static const uint32_t PATTERN_PAINT_MS = 300;
static deviceui::LongPress patternBack;
static deviceui::DisplayForm displayForm;
static deviceui::PinPad pinPad;
static bool pinPassed = false;
static uint32_t wifiBegunMs = 0;  // 0: no credentials, WiFi never begun
static uint32_t mqttDownSinceMs = 0;
static String brokerHost;
static uint16_t brokerPort = 1883;
static deviceui::WifiPage wifiPage;
static deviceui::Network wifiPick;
static keyboard::State wifiKeys;
static bool wifiTrying = false;
static uint32_t wifiTryMs = 0;
static String wifiTrySsid, wifiTryPass;
static const uint32_t WIFI_TRY_MS = 20000;
static deviceui::MqttForm mqttForm;
static deviceui::MqttField mqttField = deviceui::MqttField::Host;
static keyboard::State mqttKeys;
static bool mqttTrying = false;
static uint32_t mqttTryMs = 0;
static const uint32_t MQTT_TRY_MS = 10000;

// Its battery is built in. M5's voltage, not its percent, which is a straight
// line from 3.3 V (BatteryGauge.h has the curve).
static BatteryFeed batteryFeed(false, [](float &volts, bool &charging) {
  const int mv = M5.Power.getBatteryVoltage();
  if (mv <= 0) return false;
  volts = mv / 1000.0f;
  charging = M5.Power.isCharging() == m5::Power_Class::is_charging;
  return true;
});

static int screenW() { return panel.width(); }
static int screenH() { return panel.height(); }

static deviceui::Status settingsStatus()
{
  deviceui::Status st;
  st.deviceName = naming.name().c_str();
  st.nameTaken = naming.duplicate();
  st.firmware = FIRMWARE_BUILD;
  static const std::string hardware = hardwareLine();  // settings/HardwareLine.h, #86
  st.hardware = hardware;
  st.restarts = RestartLog::line();
  st.battery = batteryFeed.line();
  st.hasProject = projectLoader.isLoaded();
  st.testInterfaceOn = testInterface.isRunning();
  if (wifiBegunMs == 0)
  {
    st.wifi = deviceui::WifiState::NotSetUp;
  }
  else if (wifi.up())
  {
    st.wifi = deviceui::WifiState::Up;
    st.ssid = WiFi.SSID().c_str();
    st.ip = WiFi.localIP().toString().c_str();
    st.rssi = WiFi.RSSI();
  }
  else
  {
    st.ssid = wifi.ssid().c_str();
    st.wifi = (wifi.ups() == 0 && millis() - wifiBegunMs < 15000) ? deviceui::WifiState::Connecting
                                                                    : deviceui::WifiState::Lost;
  }
  if (brokerHost.isEmpty())
  {
    st.mqtt = deviceui::MqttState::NotSetUp;
  }
  else
  {
    st.mqttHost = brokerHost.c_str();
    st.mqttPort = brokerPort;
    if (mqttClient.isConnected())
    {
      st.mqtt = deviceui::MqttState::Up;
      mqttDownSinceMs = 0;
    }
    else
    {
      if (mqttDownSinceMs == 0) mqttDownSinceMs = millis() | 1;
      st.mqtt = (wifi.up() && millis() - mqttDownSinceMs < 8000) ? deviceui::MqttState::Connecting
                                                                 : deviceui::MqttState::Unreachable;
    }
  }
  return st;
}

static std::vector<deviceui::Item> settingsLayout()
{
  const int W = screenW(), H = screenH();
  switch (settingsPage)
  {
  case deviceui::Page::TestPattern: return deviceui::layoutTestPattern(W, H, false);
  case deviceui::Page::Wifi: return deviceui::layoutWifi(wifiPage, W, H, false);
  case deviceui::Page::WifiPassword:
    return deviceui::layoutKeyboard(wifiKeys, "Password for " + wifiPick.ssid, false, W, H, false);
  case deviceui::Page::Mqtt: return deviceui::layoutMqtt(mqttForm, W, H, false);
  case deviceui::Page::Display: return deviceui::layoutDisplay(displayForm, W, H, false);
  case deviceui::Page::Pin: return deviceui::layoutPin(pinPad, millis(), W, H, false);
  case deviceui::Page::Name: return deviceui::layoutName(nameKeys, nameRefusal, W, H, false);
  case deviceui::Page::MqttField:
    return deviceui::layoutKeyboard(mqttKeys, deviceui::fieldName(mqttField), mqttField == deviceui::MqttField::Password,
                                    W, H, false);
  default:
    settingsPage = deviceui::Page::Main;
    return deviceui::layoutMain(settingsStatus(), W, H, false);
  }
}

// The page into the canvas, and the canvas to the glass: clean for a new
// page (or when the panel is due its clean-up), partially for a change on
// the one already there.
static void drawSettings(bool clean = false)
{
  if (!canvas) return;
  const int W = screenW(), H = screenH();
  settingsItems = settingsLayout();
  const uint32_t t0 = millis();
  if (settingsPage == deviceui::Page::TestPattern)
  {
    testpattern::drawBase(*canvas, settingsFonts, settingsItems, W, H);
    const size_t bytes = (size_t)W * H * sizeof(uint16_t);
    if (patternBase == nullptr) patternBase = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (patternBase != nullptr) memcpy(patternBase, canvas->getBuffer(), bytes);
    testpattern::drawFingers(*canvas, settingsFonts, patternXs, patternYs, patternFingers, W, H);
  }
  else
  {
    panelpainter::drawPage(*canvas, settingsFonts, panelpainter::paper(), settingsItems, W, H, 0);
  }
  if (clean || !settingsEverDrawn || settingsPage != settingsDrawnPage) panel.forceFullNext();
  panel.blit(canvas->getBuffer());
  settingsEverDrawn = true;
  settingsDrawnPage = settingsPage;
  settingsDrawn = deviceui::describe(settingsPage, settingsItems);
  Serial.printf("[settings] drew %s in %lu ms%s\n", deviceui::pageName(settingsPage), (unsigned long)(millis() - t0),
                panel.lastWasFull() ? " (full refresh)" : "");
}

static deviceui::Page settingsFirstPage()
{
  const bool pin = projectLoader.isLoaded() && !projectLoader.getProject().settingsPin.isEmpty() && !pinPassed;
  if (pin) pinPad.entered.clear();
  return pin ? deviceui::Page::Pin : deviceui::Page::Main;
}

// Shown: their first page, painted clean. The finger that opened them (the
// hold), if still down, does not tap it on its lift.
static void settingsShow(bool byThemselves, const char *why)
{
  settingsOpen = true;
  settingsAuto = byThemselves;
  settingsPage = settingsFirstPage();
  settingsEverDrawn = false;
  if (keyboardOpen) closeKeyboard(false);
  if (pickerOpen) closePicker(false);
  openPopup = -1;
  guards.clear();
  holdActive = false;
  holdCountdownShown = false;
  int16_t x = 0, y = 0;
  settingsContact = readTouch(x, y);
  settingsSwallow = settingsContact;
  Serial.printf("[settings] opened (%s)\n", why);
  drawSettings(true);
}

// By themselves: no project, or no WiFi at boot.
static void settingsOpenAuto(const char *why)
{
  if (!settingsOpen) settingsShow(true, why);
}

// By a person: the hold, or the project's button (P3).
static void settingsOpenByHand()
{
  if (settingsOpen) return;
  if (projectLoader.isLoaded()) settingsKeepMagic = SETTINGS_KEEP_MAGIC;
  settingsShow(false, "by hand");
}

// Back to the project, painted clean; with none, back to the main page only.
static void settingsClose(const char *why)
{
  if (patternBase != nullptr) heap_caps_free(patternBase);
  patternBase = nullptr;
  settingsPage = deviceui::Page::Main;
  wifiTrying = false;
  mqttTrying = false;
  pinPassed = false;
  if (!projectLoader.isLoaded())
  {
    Serial.printf("[settings] %s: no project to go back to, the main page\n", why);
    drawSettings();
    return;
  }
  settingsOpen = false;
  settingsAuto = false;
  settingsKeepMagic = 0;
  Serial.printf("[settings] closed (%s)\n", why);
  panel.forceFullNext();
  renderAndPresent("settings closed");
}

// --- The WiFi page

static void wifiStartScan()
{
  wifi.startScan();  // WiFiSupervisor.h: also while its own network is missing (#96)
  wifiPage.scanning = true;
  wifiPage.first = 0;
}

static void wifiPollScan()
{
  if (!wifiPage.scanning) return;
  if (wifi.scan() == WiFiSupervisor::Scan::Running) return;
  wifiPage.failed = wifi.scan() != WiFiSupervisor::Scan::Done;
  const int n = wifiPage.failed ? 0 : WiFi.scanComplete();
  std::vector<deviceui::Network> found;
  for (int i = 0; i < n; i++) found.push_back({WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
  WiFi.scanDelete();
  wifiPage.current = (wifi.up() ? WiFi.SSID() : wifi.ssid()).c_str();
  wifiPage.networks = deviceui::listNetworks(found, wifiPage.current);
  wifiPage.scanning = false;
  Serial.printf("[settings] wifi scan: %d network(s)%s\n", n < 0 ? 0 : n, wifiPage.failed ? ", the search failed" : "");
  if (settingsOpen && settingsPage == deviceui::Page::Wifi) drawSettings();
}

static void wifiTry(const String &ssid, const String &pass)
{
  wifiTrySsid = ssid;
  wifiTryPass = pass;
  wifiTrying = true;
  wifiTryMs = millis();
  wifiPage.message = {std::string("Connecting to ") + ssid.c_str() + "...", deviceui::Tone::Muted};
  Serial.printf("[settings] wifi: trying \"%s\"\n", ssid.c_str());
  WiFi.disconnect(false);
  wifi.begin(ssid, pass);
  wifiBegunMs = millis() | 1;
  settingsPage = deviceui::Page::Wifi;
  drawSettings();
}

static void wifiPollTry()
{
  if (!wifiTrying) return;
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == wifiTrySsid)
  {
    wifiTrying = false;
    WiFiCredentials creds;
    configStorage.loadWiFiCredentials(creds);
    creds.ssid = wifiTrySsid;
    creds.password = wifiTryPass;
    configStorage.saveWiFiCredentials(creds);
    wifiPage.message = {};
    Serial.printf("[settings] wifi: \"%s\" connected, saved\n", wifiTrySsid.c_str());
    settingsPage = deviceui::Page::Main;
    drawSettings();
    return;
  }
  if (millis() - wifiTryMs < WIFI_TRY_MS) return;
  wifiTrying = false;
  WiFiCredentials old;
  if (configStorage.loadWiFiCredentials(old) && !old.ssid.isEmpty())
  {
    WiFi.disconnect(false);
    wifi.begin(old.ssid, old.password);
    wifiBegunMs = millis() | 1;
  }
  else
  {
    wifi.stop();
    wifiBegunMs = 0;
  }
  wifiPage.message = {std::string("Could not connect to ") + wifiTrySsid.c_str(), deviceui::Tone::Alarm};
  Serial.printf("[settings] wifi: \"%s\" did not connect - the old network kept\n", wifiTrySsid.c_str());
  drawSettings();
}

// --- The MQTT page

static void mqttOpen()
{
  WiFiCredentials creds;
  configStorage.loadWiFiCredentials(creds);
  mqttForm = deviceui::MqttForm();
  mqttForm.host = creds.mqttHost.c_str();
  mqttForm.port = std::to_string(creds.mqttPort > 0 ? creds.mqttPort : 1883);
  mqttForm.user = creds.mqttUsername.c_str();
  mqttForm.password = creds.mqttPassword.c_str();
  settingsPage = deviceui::Page::Mqtt;
}

static void mqttTry()
{
  mqttTrying = true;
  mqttTryMs = millis();
  const String host = mqttForm.host.c_str();
  const uint16_t port = (uint16_t)atoi(mqttForm.port.c_str());
  mqttForm.message = "Connecting to " + mqttForm.host + ":" + mqttForm.port + "...";
  drawSettings();
  Serial.printf("[settings] mqtt: trying %s:%u\n", host.c_str(), (unsigned)port);
  mqttClient.reconfigure(host, port, mqttForm.user.c_str(), mqttForm.password.c_str());
}

static void mqttPollTry()
{
  if (!mqttTrying) return;
  if (mqttClient.isConnected())
  {
    mqttTrying = false;
    WiFiCredentials creds;
    configStorage.loadWiFiCredentials(creds);
    creds.mqttProtocol = "mqtt://";
    creds.mqttHost = mqttForm.host.c_str();
    creds.mqttPort = atoi(mqttForm.port.c_str());
    creds.mqttUsername = mqttForm.user.c_str();
    creds.mqttPassword = mqttForm.password.c_str();
    configStorage.saveWiFiCredentials(creds);
    brokerHost = creds.mqttHost;
    brokerPort = (uint16_t)creds.mqttPort;
    mqttDownSinceMs = 0;
    topicsSubscribed = false;
    mqttForm.message.clear();
    Serial.printf("[settings] mqtt: %s:%u connected, saved\n", brokerHost.c_str(), (unsigned)brokerPort);
    settingsPage = deviceui::Page::Main;
    drawSettings();
    return;
  }
  if (millis() - mqttTryMs < MQTT_TRY_MS) return;
  mqttTrying = false;
  WiFiCredentials old;
  configStorage.loadWiFiCredentials(old);
  mqttClient.reconfigure(old.mqttHost, (uint16_t)old.mqttPort, old.mqttUsername, old.mqttPassword);
  mqttForm.message = "Could not connect to " + mqttForm.host + ":" + mqttForm.port;
  Serial.printf("[settings] mqtt: %s did not connect - the old broker kept\n", mqttForm.host.c_str());
  drawSettings();
}

// --- The Display page: saved at the tap. «Idle after», «Then» and «On wake»
// (designer docs/2026-12-06-night-screen.md, decision 12): no light, so no
// «Idle brightness»; «Display off» leaves the picture as it is.

static void displayOpen()
{
  displayForm = deviceui::DisplayForm();
  displayForm.displayOffSeconds = DeviceSettings::displayOffAfterSeconds();
  displayForm.idleScreenId = DeviceSettings::idleScreenId().c_str();
  displayForm.nightScreenId = DeviceSettings::nightScreenId().c_str();
  keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), displayForm.layout);
  if (projectLoader.isLoaded())
    for (const auto &screen : projectLoader.getProject().screens)
    {
      displayForm.screenIds.push_back(screen.id.c_str());
      displayForm.screenNames.push_back(screen.name.c_str());
    }
  settingsPage = deviceui::Page::Display;
}

static void displayChoose(int index)
{
  deviceui::nextChoice(displayForm, index);
  if (index == 0) DeviceSettings::setDisplayOffAfterSeconds(displayForm.displayOffSeconds);
  if (index == 1) DeviceSettings::setIdleScreenId(displayForm.idleScreenId.c_str());
  if (index == 2) DeviceSettings::setKeyboardLayout(keyboard::layoutName(displayForm.layout));
  if (index == 4) DeviceSettings::setNightScreenId(displayForm.nightScreenId.c_str());
  idleState.configure(idleConfig());
}

static void settingsAct(const deviceui::Item &item)
{
  const int W = screenW(), H = screenH();
  Serial.printf("[settings] %s: %s\n", deviceui::pageName(settingsPage), deviceui::logLabel(item).c_str());
  switch (item.action)
  {
  case deviceui::Action::Restart:
    // A restart is a fresh start: on the project, if there is one.
    settingsKeepMagic = 0;
    delay(100);
    ESP.restart();
    break;
  case deviceui::Action::Close:
    if (projectLoader.isLoaded()) settingsClose("Close");
    break;
  case deviceui::Action::OpenDisplay:
    displayOpen();
    drawSettings();
    break;
  case deviceui::Action::PinDigit:
  case deviceui::Action::PinBackspace:
  case deviceui::Action::PinOk:
  {
    const std::string pin = projectLoader.getProject().settingsPin.c_str();
    const deviceui::PinOutcome outcome = deviceui::pressPin(pinPad, item.action, item.index, pin, millis());
    if (outcome == deviceui::PinOutcome::Accepted)
    {
      pinPassed = true;
      settingsPage = deviceui::Page::Main;
      Serial.println("[settings] PIN accepted");
    }
    else if (outcome == deviceui::PinOutcome::Wrong || outcome == deviceui::PinOutcome::Locked)
    {
      Serial.printf("[settings] wrong PIN (%d)%s\n", pinPad.wrong, pinPad.locked(millis()) ? " - locked for a minute" : "");
    }
    drawSettings();
    break;
  }
  case deviceui::Action::NextChoice:
    displayChoose(item.index);
    drawSettings();
    break;
  case deviceui::Action::OpenWifi:
  case deviceui::Action::Rescan:
    settingsPage = deviceui::Page::Wifi;
    // Not while a picked network is tried: the search would stop it.
    if (!wifiTrying)
    {
      wifiPage.message = {};
      wifiStartScan();
    }
    drawSettings();
    break;
  case deviceui::Action::PreviousPage:
  case deviceui::Action::NextPage:
  {
    const int rows = deviceui::networkRows(W, H, false);
    wifiPage.first = max(0, wifiPage.first + (item.action == deviceui::Action::NextPage ? rows : -rows));
    drawSettings();
    break;
  }
  case deviceui::Action::PickNetwork:
    if (item.index < 0 || item.index >= (int)wifiPage.networks.size() || wifiTrying) break;
    wifiPick = wifiPage.networks[item.index];
    if (!wifiPick.secure)
    {
      wifiTry(wifiPick.ssid.c_str(), "");
      break;
    }
    wifiKeys = keyboard::State();
    keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), wifiKeys.layout);
    wifiKeys.bounds = textfield::bounds(8, 63);
    settingsPage = deviceui::Page::WifiPassword;
    drawSettings();
    break;
  case deviceui::Action::OpenMqtt:
    mqttOpen();
    drawSettings();
    break;
  case deviceui::Action::EditField:
    if (mqttTrying) break;
    mqttField = (deviceui::MqttField)item.index;
    mqttKeys = deviceui::editField(mqttForm, mqttField, keyboard::Layout::EnUS);
    keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), mqttKeys.layout);
    settingsPage = deviceui::Page::MqttField;
    drawSettings();
    break;
  case deviceui::Action::ToggleMore:
    mqttForm.more = !mqttForm.more;
    drawSettings();
    break;
  case deviceui::Action::Save:
    if (!mqttTrying && deviceui::canSave(mqttForm)) mqttTry();
    break;
  case deviceui::Action::EditName:
    nameKeys = deviceui::editName(naming.name().c_str(), keyboard::Layout::EnUS);
    keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), nameKeys.layout);
    nameRefusal.clear();
    settingsPage = deviceui::Page::Name;
    drawSettings();
    break;
  case deviceui::Action::KeyPress:
  {
    if (settingsPage == deviceui::Page::Name)
    {
      const keyboard::Key *key = deviceui::keyOf(nameKeys, item.index, W, H, false);
      if (key == nullptr) break;
      const keyboard::Outcome outcome = keyboard::press(nameKeys, *key);
      if (outcome == keyboard::Outcome::Cancel) settingsPage = deviceui::Page::Main;
      if (outcome == keyboard::Outcome::Send)
      {
        const devicename::Problem p = naming.rename(nameKeys.text.c_str());
        nameRefusal = devicename::reason(p);
        if (p == devicename::Problem::None) settingsPage = deviceui::Page::Main;
        Serial.printf("[settings] name: %s\n", p == devicename::Problem::None ? naming.name().c_str() : nameRefusal.c_str());
      }
      drawSettings();
      break;
    }
    if (settingsPage == deviceui::Page::MqttField)
    {
      const keyboard::Key *key = deviceui::keyOf(mqttKeys, item.index, W, H, false);
      if (key == nullptr) break;
      const keyboard::Outcome outcome = keyboard::press(mqttKeys, *key);
      if (outcome == keyboard::Outcome::Send) deviceui::takeField(mqttForm, mqttField, mqttKeys.text);
      if (outcome != keyboard::Outcome::None) settingsPage = deviceui::Page::Mqtt;
      drawSettings();
      break;
    }
    const keyboard::Key *key = deviceui::keyOf(wifiKeys, item.index, W, H, false);
    if (key == nullptr) break;
    const keyboard::Outcome outcome = keyboard::press(wifiKeys, *key);
    if (outcome == keyboard::Outcome::Cancel) settingsPage = deviceui::Page::Wifi;
    if (outcome == keyboard::Outcome::Send)
    {
      wifiTry(wifiPick.ssid.c_str(), wifiKeys.text.c_str());
      break;
    }
    drawSettings();
    break;
  }
  case deviceui::Action::Back:
    if (settingsPage == deviceui::Page::Pin)
    {
      settingsClose("PIN not given");
      break;
    }
    settingsPage = settingsPage == deviceui::Page::WifiPassword ? deviceui::Page::Wifi
                   : settingsPage == deviceui::Page::MqttField  ? deviceui::Page::Mqtt
                                                                : deviceui::Page::Main;
    drawSettings();
    break;
  case deviceui::Action::OpenTestPattern:
    settingsPage = deviceui::Page::TestPattern;
    patternFingers = 0;
    drawSettings();
    break;
  case deviceui::Action::TestInterfaceOff:
    DeviceSettings::setTestInterface(false, "");
    settingsKeepMagic = 0;
    delay(100);
    ESP.restart();
    break;
  default:
    Serial.printf("[settings] \"%s\" is not built yet\n", item.label.c_str());
    break;
  }
}

// The test pattern: up to two fingers drawn where they lie (the GT911
// through M5Unified reports two here), a partial paint at most every
// PATTERN_PAINT_MS; a long press of one finger goes back (decision 11).
static void testPatternLoop(uint32_t now, bool down, int16_t x, int16_t y)
{
  const uint8_t n = down ? (touchPointCount >= 2 ? 2 : 1) : 0;
  if (patternBack.sample(n, x, y, now))
  {
    settingsPage = deviceui::Page::Main;
    if (patternBase != nullptr) heap_caps_free(patternBase);
    patternBase = nullptr;
    settingsContact = true;
    settingsSwallow = true;
    Serial.println("[settings] test pattern: long press, back to the main page");
    drawSettings();
    return;
  }
  const int16_t xs[2] = {x, touchX2}, ys[2] = {y, touchY2};
  bool changed = n != patternFingers;
  for (uint8_t i = 0; i < n && !changed; i++) changed = patternXs[i] != xs[i] || patternYs[i] != ys[i];
  if (!changed || now - patternDrawnMs < PATTERN_PAINT_MS || patternBase == nullptr) return;
  patternFingers = n;
  for (uint8_t i = 0; i < n; i++) patternXs[i] = xs[i], patternYs[i] = ys[i];
  memcpy(canvas->getBuffer(), patternBase, (size_t)screenW() * screenH() * sizeof(uint16_t));
  testpattern::drawFingers(*canvas, settingsFonts, patternXs, patternYs, patternFingers, screenW(), screenH());
  panel.blit(canvas->getBuffer());
  patternDrawnMs = now;
}

// The keyboard whose line the open page shows, or nullptr.
static keyboard::State *settingsKeys()
{
  if (settingsPage == deviceui::Page::WifiPassword) return &wifiKeys;
  if (settingsPage == deviceui::Page::MqttField) return &mqttKeys;
  if (settingsPage == deviceui::Page::Name) return &nameKeys;
  return nullptr;
}

// Every pass while open, in place of serviceTouch(): the state looked at
// twice a second and drawn again when what it says changed; a tap acts
// where it went down and came up on the same item.
static void settingsLoop()
{
  const uint32_t now = millis();
  wifiPollScan();
  wifiPollTry();
  mqttPollTry();
  int16_t x = 0, y = 0;
  const bool down = readTouch(x, y);
  if (down)
  {
    panel.noteTouch();
    settingsLastX = x;
    settingsLastY = y;
  }
  if (settingsPage == deviceui::Page::TestPattern)
  {
    testPatternLoop(now, down, x, y);
    return;
  }
  if (panel.cleanupDue())
  {
    drawSettings(true);
  }
  else if (now - settingsCheckMs >= 500)
  {
    settingsCheckMs = now;
    if (deviceui::describe(settingsPage, settingsLayout()) != settingsDrawn) drawSettings();
  }
  if (down && !settingsContact)
  {
    settingsContact = true;
    settingsDownX = x;
    settingsDownY = y;
    // A keyboard's key types as the finger lands; its lift is then nothing.
    if (!settingsSwallow)
    {
      const deviceui::Item *line = deviceui::typedLine(settingsItems);
      const deviceui::Item *at = deviceui::itemAt(settingsItems, settingsDownX, settingsDownY);
      // The cursor goes with the finger, drawn once it lifts: a redraw takes
      // this panel a fifth of a second.
      if (line != nullptr && settingsKeys() != nullptr && deviceui::takesCaret(*line, settingsDownX, settingsDownY))
      {
        settingsSwallow = true;
        settingsCaretDrag.begin(settingsDownX, panelpainter::caretAt(settingsFonts, *line, settingsDownX));
      }
      else if (at != nullptr && deviceui::actsOnPress(*at))
      {
        settingsSwallow = true;
        const deviceui::Item key = *at;  // the page is laid out anew while it acts
        settingsAct(key);
      }
    }
  }
  else if (!down && settingsContact)
  {
    settingsContact = false;
    keyboard::State *keys = settingsKeys();
    if (settingsCaretDrag.active && keys != nullptr)
    {
      keys->back = settingsCaretDrag.at(settingsLastX, textfield::textLength(keys->text));
      drawSettings();
    }
    settingsCaretDrag.active = false;
    if (!settingsSwallow)
    {
      const deviceui::Item *a = deviceui::itemAt(settingsItems, settingsDownX, settingsDownY);
      const deviceui::Item *b = deviceui::itemAt(settingsItems, settingsLastX, settingsLastY);
      if (a != nullptr && a == b) settingsAct(*a);
    }
    settingsSwallow = false;
  }
}

// The touch and page lines over USB (TestInterfaceSwitch.h), registered at
// boot: a first setup has no network. Two fingers, as the chip reports.
static void setupUsbTouch()
{
  testInterfaceSwitch.setUi([]() -> String {
    return settingsOpen ? String(deviceui::describe(settingsPage, settingsItems).c_str()) : String();
  });
  testInterfaceSwitch.setDiag([]() { return wifi.report(); });
  testInterfaceSwitch.setFrame([]() -> const ClippedCanvas16 * { return canvas; });
  testInterfaceSwitch.setTouch([](const int16_t *xs, const int16_t *ys, uint8_t n, bool down) {
    injectX = xs[0];
    injectY = ys[0];
    injectTwo = down && n >= 2;
    if (injectTwo)
    {
      injectX2 = xs[1];
      injectY2 = ys[1];
    }
    injectDown = down && n > 0;
    injectUntilMs = injectDown ? millis() + TOUCH_INJECT_HOLD_MS : 0;
    injectLiftOnce = !injectDown;
  });
}

static void setupNetworking()
{
  if (!canvas || !displayAdapter) return;

  configStorage.begin();

  WiFiCredentials creds;
  const bool haveCreds = configStorage.loadWiFiCredentials(creds) && !creds.ssid.isEmpty();
  brokerHost = creds.mqttHost;
  brokerPort = creds.mqttPort > 0 ? (uint16_t)creds.mqttPort : 1883;
  if (!haveCreds)
  {
    // No access point any more (decision 1): the device settings show «Not
    // set up» and set it up. The radio on, for their scan.
    Serial.println("[wifi] no credentials - the device settings show it");
    wifiStation();
  }
  else
  {
  Serial.printf("[papers3] connecting to \"%s\"\n", creds.ssid.c_str());
  // WiFiSupervisor turns the radio's power save off, for the reason and
  // measurement recorded in the 4.3B's main.cpp. Mains-powered (decision 5),
  // so the 20-40mA it costs buys a panel that answers without waiting.
  uint32_t holdBackMs = 0;
  if (lateWifiMagic == LATE_WIFI_MAGIC)
  {
    lateWifiMagic = 0;
    lateWifiBootSeconds = lateWifiSeconds;
    holdBackMs = lateWifiSeconds * 1000UL;
    Serial.printf("[papers3] WiFi held back %us by ?set=latewifi\n", (unsigned)lateWifiSeconds);
  }
  // The name goes out with the first DHCP request (designer
  // docs/2026-12-02-device-name-and-commands.md).
  wifi.setHostname(DeviceSettings::effectiveDeviceName(mqttClient.getClientId()));
  wifi.begin(creds.ssid, creds.password, holdBackMs);
  wifiBegunMs = millis() | 1;
  for (int i = 0; i < 40 && !wifi.up(); i++)
  {
    wifi.tick();
    delay(250);
  }

  // A wait, not a verdict - everything below is set up either way. Returning
  // here left the 4.3B on the network with nothing listening until its next
  // restart (2026-09-14), and this board carried the same return. The
  // device settings show the WiFi trying (setup()); they close by themselves
  // when it comes.
  if (!wifi.up()) Serial.println("[papers3] no WiFi yet - carrying on, the supervisor keeps trying");
  }

  // The snapshot endpoint reads this canvas directly, which is what gives
  // this board a pixel comparison at all - and the reason ghosting is
  // invisible to it, since the glass is never what gets compared.
  if (testInterface.begin(*canvas)) Serial.println("[papers3] test interface on :80");

  testInterface.setScreenSwitchHandler([](int index) -> bool {
    if (!projectLoader.isLoaded()) return false;
    if (index < 0 || index >= (int)projectLoader.getProject().screens.size()) return false;
    currentScreen = index;
    openPopup = -1;
    // A screen change is a new picture, not a change to the old one, so it
    // gets a clean paint rather than spending the partial budget on a
    // rectangle that covers everything anyway.
    panel.forceFullNext();
    renderAndPresent("test interface: screen switch");
    return true;
  });

  // Lets a test ask "has the device applied this value yet" instead of
  // sleeping and hoping - the fix for a whole class of flaky runs.
  testInterface.setBatteryHandler(
      [](bool measured, const String &volts, bool charging) { batteryFeed.pretend(measured, volts, charging); });
  testInterface.setTopicValueHandler(
      [](const String &topic) { return projectLoader.getTopicValue(topic); });

  testInterface.setScreenListHandler([]() -> String {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    if (projectLoader.isLoaded())
    {
      for (const auto &screen : projectLoader.getProject().screens)
      {
        JsonObject o = arr.add<JsonObject>();
        o["id"] = screen.id;
        o["name"] = screen.name;
      }
    }
    String out;
    serializeJson(doc, out);
    return out;
  });

  // Lets a run press a Switch or a SoftwareButton without a finger, which
  // is what makes those two types testable at all (decision 11).
  testInterface.setTouchHandler([](int16_t x, int16_t y, bool down) {
    injectX = x;
    injectY = y;
    injectTwo = false;
    injectDown = down;
    injectUntilMs = down ? millis() + TOUCH_INJECT_HOLD_MS : 0;
    injectLiftOnce = !down;
  });
  testInterface.setTwoFingerTouchHandler([](int16_t x, int16_t y, int16_t x2, int16_t y2, bool down) {
    injectX = x;
    injectY = y;
    injectX2 = x2;
    injectY2 = y2;
    injectTwo = down;
    injectDown = down;
    injectUntilMs = down ? millis() + TOUCH_INJECT_HOLD_MS : 0;
    injectLiftOnce = !down;
  });

  testInterface.setPickerHandler([]() -> String {
    if (!pickerOpen) return String("{\"open\":false}");
    return String(timepicker::describe(pickerState, pickerFrame).c_str());
  });
  testInterface.setKeyboardHandler([]() -> String {
    if (!keyboardOpen) return String("{\"open\":false}");
    // With the last key's time from press to glass beside what every board says.
    String json(keyboard::describe(keyboardState, keyboardFrame).c_str());
    json.replace("{\"open\":true,", "{\"open\":true,\"lastKeyMs\":" + String(keyboardLastKeyMs) + ",");
    return json;
  });
  // A save over /api/device-settings in effect at once, as on the others.
  testInterface.setSettingsChangedHandler([]() {
    idleState.configure(idleConfig());
    lastHumanInputMs = millis();
    applyIdleStep(idleState.displayOn(millis(), currentScreen));
  });
  testInterface.setDebugHandler([](const String &setting) -> String {
    // ?set=clock...: the board's clock (ClockSync::debug).
    {
      const String c = clockSync.debug(setting);
      if (c.length()) return c;
    }
    // ?set=charts: the charts' history it holds (ChartFeed::describe).
    if (setting == "charts") return chartFeed.describe();
    String out = "ip " + WiFi.localIP().toString() + "  rssi " + String(WiFi.RSSI()) + " dBm\n";
    out += "heap " + String(ESP.getFreeHeap() / 1024) + " KB, psram free " +
           String(ESP.getFreePsram() / 1024) + " KB\n";
    out += "uptime " + String(millis() / 1000) + " s\n";
    out += String("wifi power save ") + (WiFi.getSleep() ? "on" : "none") + "\n";
    out += wifi.report();
    out += "hostname " + WiFiSupervisor::currentHostname() + ", name " + naming.name() +
           (naming.duplicate() ? " (another device is named the same)" : "") + "\n";
    if (setting == "wifiscan=1") out += wifi.scanReport();
    if (lateWifiBootSeconds > 0)
      out += "wifi held back " + String(lateWifiBootSeconds) + " s at boot (?set=latewifi=<s>)\n";
    if (setting.startsWith("latewifi="))
    {
      lateWifiSeconds = (uint32_t)setting.substring(9).toInt();
      lateWifiMagic = LATE_WIFI_MAGIC;
      restartAtMs = millis() + 500;
      out += "restarting with WiFi held back " + String(lateWifiSeconds) + " s\n";
    }
    out += "firmware " + ESP.getSketchMD5() + ", built " + String(__DATE__) + " " +
           String(__TIME__) + "\n";
    out += BootReport::line();
    out += String(RestartLog::line().c_str()) + "\n";  // settings/RestartLog.h, #86
    out += FirmwareImage::debugLine();
    out += batteryFeed.debugLine();
    // The refresh state, because decision 11 asks for this to be checked by
    // hand and no automated test can see it: the snapshot comes from the
    // canvas, not the glass.
    // ?set=repaint=1 redraws the current screen once, partially, exactly as a
    // topic value would. It is how hil/papers3/refresh-rule.js piles up
    // partials without a project, a broker or a finger.
    if (setting == "repaint=1") renderAndPresent("test interface: repaint");
    // ?set=holdcountdown=<seconds left> draws the setup hold's countdown box
    // over the current screen, so hil/papers3/hold-countdown.js can check
    // where it lands. Needed because a snapshot takes longer than an
    // injected touch lasts, so none can be taken during a real hold.
    // ?set=repaint=1 puts the screen back.
    if (setting.startsWith("holdcountdown=") && displayAdapter)
      displayAdapter->showHoldCountdown(setting.substring(14).toInt());
    // The night screen (hil/night-screen.js reads this line).
    out += String("idle state ") +
           (idleState.state() == idlestate::State::Night ? "night" : idleState.state() == idlestate::State::Dark ? "dark" : "awake") +
           ", then \"" + DeviceSettings::nightScreenId() + "\" at 0 %, screen " + String(currentScreen) + "\n";
    out += "  popup: " + (openPopup >= 0 ? String("open, index ") + String(openPopup) : String("none open")) +
           " - last: " + lastPopup + "\n";
    out += "partials since last full refresh: " + String(panel.partialsSinceFull()) + " of " +
           String(EpdPanel::PARTIALS_BEFORE_CLEANUP) + ", last paint was " +
           String(panel.lastWasFull() ? "full" : "partial") + "\n";
    out += "last touch: " +
           (panel.touchedSinceBoot() ? String(panel.msSinceTouch()) + " ms ago" : String("never")) +
           ", clean-up after " + String(EpdPanel::IDLE_AFTER_TOUCH_MS) + " ms without one\n";
    // For hil/papers3/hold-countdown.js, which holds through POST /api/touch
    // and has to know when the box is up without reading it off a snapshot.
    out += "setup hold: " +
           (holdActive ? String(millis() - holdStartMs) + " ms held" : String("no contact")) +
           ", countdown " + (holdCountdownShown ? "showing" : "not showing") + "\n";
    return out;
  });

  // Wired with no broker too: the MQTT page sets one later, with no restart.
  if (!creds.mqttHost.isEmpty())
    mqttClient.configure(creds.mqttHost, (uint16_t)creds.mqttPort, creds.mqttUsername, creds.mqttPassword);
  deployManager.setPublishStatusHandler(
      [](const String &id, const String &state, const String &error, int percent) {
        protocol.publishDeployStatus(id, state, error, percent);
      });
  deployManager.setClearTriggerHandler([]() { protocol.clearDeployTrigger(); });
  // One clean paint each, as for a firmware update below.
  deployManager.setStartHandler([]() {
    if (displayAdapter) displayAdapter->showLines({"Installing project", "do not switch off"});
  });
  deployManager.setFailedHandler([]() {
    if (settingsOpen)
    {
      drawSettings(true);
      return;
    }
    panel.forceFullNext();
    renderAndPresent("deploy failed");
  });

  // Subscribed up front rather than from the connected callback: connect()
  // replays its subscription list on every reconnect, so queueing it once
  // covers every later connection too.
  mqttClient.subscribe(protocol.deviceTopic("deploy"));
  naming.begin({
      []() { publishHelloNow(); },
      [](const String &name) {
        pendingHostname = name;
        pendingHostnameAtMs = millis() + 500;
        if (pendingHostnameAtMs == 0) pendingHostnameAtMs = 1;
        if (settingsOpen && settingsPage == deviceui::Page::Main) drawSettings();
      },
      []() { restartAtMs = millis() + 500; },
      []() { applyIdleStep(idleState.displayOn(millis(), currentScreen)); },
      nullptr,
      nullptr,
      []() {
        if (!keyboardOpen && !pickerOpen) applyIdleStep(idleState.idleNow(millis(), currentScreen));
      },
  });
  deviceRequests.subscribe();
  clockSync.subscribe();

  // Firmware over the air (FirmwareUpdater.h). The notice is one clean
  // paint, nothing more during the download - each progress step would be a
  // refresh of its own on this panel. A failed update puts the project back,
  // clean too, since the notice replaced the whole picture.
  firmwareUpdater.setPublishStatusHandler(
      [](const String &id, const String &state, const String &error, int percent) {
        protocol.publishDeployStatus(id, state, error, percent);
      });
  firmwareUpdater.setClearTriggerHandler([]() { protocol.clearFirmwareTrigger(); });
  firmwareUpdater.setStartHandler([]() {
    if (displayAdapter) displayAdapter->showLines({"Firmware update", "do not switch off"});
  });
  firmwareUpdater.setFailedHandler([]() {
    if (settingsOpen)
    {
      drawSettings(true);
      return;
    }
    panel.forceFullNext();
    renderAndPresent("firmware update failed");
  });
  mqttClient.subscribe(protocol.deviceTopic("firmware"));
  mqttClient.setConnectedCallback([]() {
    publishHelloNow();
    protocol.publishTestInterface(testInterface.isRunning() ? "http://" + WiFi.localIP().toString() : "");
    Serial.println("[papers3] published hello");
  });
  mqttClient.setCallback([](const String &topic, const String &payload) {
    if (naming.onMessage(topic, payload)) return;
    if (deviceRequests.onMessage(topic)) return;
    if (clockSync.onMessage(topic, payload)) return;
    // The charts' history (contract 2.13): held for the shown screen, drawn from loop().
    if (chartFeed.onMessage(topic, payload)) return;
    if (topic == protocol.deviceTopic("firmware"))
    {
      firmwareUpdater.onMessage(payload);
      return;
    }
    if (topic == protocol.deviceTopic("deploy"))
    {
      pendingDeployPayload = payload;
      pendingDeploy = true;
      return;
    }
    // A real topic under a local topic's name does not reach the display
    // (designer contract 2.9) - a subscription from an earlier project, say.
    if (projectLoader.isLoaded() && projectLoader.isLocalTopic(topic)) return;
    applyTopicValue(topic, payload);
  });
  if (creds.mqttHost.isEmpty())
  {
    Serial.println("[mqtt] no broker configured - the device settings show it");
    return;
  }
  mqttClient.connect();
  Serial.printf("[papers3] mqtt %s:%d as %s\n", creds.mqttHost.c_str(), creds.mqttPort,
                mqttClient.getClientId().c_str());
}

// hello with the name and the installed project (designer
// docs/2026-12-02-device-name-and-commands.md).
static void publishHelloNow()
{
  const bool loaded = projectLoader.isLoaded();
  protocol.publishHello(naming.name(), loaded, loaded ? projectLoader.getProject().name : String(),
                        loaded ? projectLoader.getProject().exportedAt : String());
}

void setup()
{
  Serial.begin(115200);
  RestartLog::record();  // settings/RestartLog.h, #86
  // Writes wait for a reader for 1 ms at most. The USB serial counts as
  // connected once a host has read from it or written to it - hil-on, hil?,
  // a monitor - and from then on every print with nobody reading waited up
  // to 100 ms for room. The knob logs a lot: a few minutes of HIL and its
  // loop spent so long in prints that WiFi and MQTT starved, until a hard
  // reset (2026-10-14). Not 0: HWCDC::write counts its tries down from the
  // timeout, and from 0 that wraps round - a print then waited until
  // someone read, and the PaperS3's HTTP went silent for minutes. After one
  // 1 ms try without progress it marks the host gone, and later prints pass
  // straight through until a host reads again.
  Serial.setTxTimeoutMs(1);
  delay(200);
  Serial.printf("\n[papers3] %s %s, DDF %s\n", DEVICE_ID, FIRMWARE_VERSION, DDF_HASH);

  // Kept open over a deploy: decided before the project would be drawn, so
  // it is not painted first and then covered (two clean paints on e-paper).
  const bool kept = settingsKeepMagic == SETTINGS_KEEP_MAGIC;
  settingsOpen = kept;
  if (!setupPanelAndProject()) return;
  setupUsbTouch();
  setupNetworking();
  if (kept && projectLoader.isLoaded()) settingsShow(false, "kept over a restart");
  else if (!projectLoader.isLoaded()) settingsShow(true, "no project");
  else if (!wifi.up()) settingsShow(true, "no WiFi");
  else
  {
    settingsOpen = false;
    settingsKeepMagic = 0;
    if (kept) renderAndPresent("boot");
  }
}

void loop()
{
  if (pendingHostnameAtMs && (int32_t)(millis() - pendingHostnameAtMs) >= 0)
  {
    pendingHostnameAtMs = 0;
    wifi.setHostname(pendingHostname);
  }
  M5.update();

  if (restartAtMs && (int32_t)(millis() - restartAtMs) >= 0) ESP.restart();
  pinPad.tick(millis());
  // The WiFi back: settings that opened by themselves for it close, once
  // there is a project to show.
  if (wifi.tick() && settingsOpen && settingsAuto && projectLoader.isLoaded() && !wifiTrying)
    settingsClose("wifi up");

  if (settingsOpen) settingsLoop();
  else serviceTouch();
  idleState.touchedAt(lastHumanInputMs);
  applyIdleStep(idleState.tick(millis(), currentScreen));
  guards.tick(millis());
  testInterface.handleClient();
  mqttClient.loop();
  // What this display wrote to its local topics, taken in as arrivals.
  if (!localWrites.empty())
  {
    std::vector<std::pair<String, String>> writes;
    writes.swap(localWrites);
    for (const auto &w : writes) applyTopicValue(w.first, w.second);
  }
  // The display's own battery (contract 2.18), on a board that measures it.
  batteryFeed.tick(projectLoader, [](const String &topic, const std::optional<String> &value) {
    applyTopicValue(topic, value.value_or(""));
    if (!value) projectLoader.clearTopicValue(topic);
  });
  subscribeToProjectTopics();

  // The charts' history: what the shown screen reads, subscribed when the
  // screen, its range or the day changed; drawn again when it arrived.
  if (projectLoader.isLoaded())
  {
    const ProjectConfig &project = projectLoader.getProject();
    const int popup = openPopup >= 0 ? openPopup - (int)project.screens.size() : -1;
    if (chartFeed.due() || currentScreen != chartFeedScreen || popup != chartFeedPopup)
    {
      chartFeedScreen = currentScreen;
      chartFeedPopup = popup;
      chartFeed.update(project, currentScreen, popup, mqttClient);
    }
    if (chartFeed.takeRedraw() && currentScreen < (int)project.screens.size() &&
        (ChartFeed::hasChart(project.screens[currentScreen].objects) || popup >= 0))
      renderPending = true;
  }
  firmwareUpdater.service();
  deviceRequests.service();
  clockSync.service();
  // A Clock on the screen shown (designer docs/2026-12-06-clock.md): e-paper
  // shows minutes only, so it is drawn again when the minute turns, and at
  // once when the time arrives.
  if (renderer && projectLoader.isLoaded()) {
    const Screen *shown = screenOrPopupAt(projectLoader.getProject(), activeScreen());
    if (shown && clockSync.due(shown->objects, [](int16_t, int16_t, int16_t, int16_t) {})) renderPending = true;
  }
  testInterfaceSwitch.service();
  if (pendingDeploy)
  {
    pendingDeploy = false;
    const String payload = pendingDeployPayload;
    pendingDeployPayload = "";
    deployManager.handleDeployMessage(payload);
  }

  // Not while the hold's countdown is up: a value would paint the project
  // over the box, and the next second's tick would paint the box back - two
  // partials a second on e-ink, for a box nobody should lose sight of. The
  // value is stored already and is drawn when the finger lets go.
  if (renderPending && !holdCountdownShown && !keyboardOpen && !pickerOpen && !settingsOpen) renderAndPresent("topic value");

  // The quiet-moment clean-up (decision 6). The canvas still holds the screen
  // the last paint showed, so this is the same picture, painted clean.
  // (The settings clean up in settingsLoop.)
  if (!settingsOpen && panel.cleanupDue())
  {
    panel.forceFullNext();
    renderAndPresent("idle clean-up");
  }

  heartbeat();
  delay(5);
}
