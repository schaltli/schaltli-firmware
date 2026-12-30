// Schaltli firmware for the round boards: the Waveshare
// ESP32-S3-Knob-Touch-LCD-1.8 and the LilyGO T-Encoder Pro. Everything
// that differs between them - panel, touch chip, encoder, pins - is the
// board's BoardHardware.h (src/boards/<board>/), which the env's -I picks.
//
// Boot flow: bring up the panel and LVGL, then try saved WiFi. On success
// the device connects to MQTT, loads whatever project is installed, renders
// it, and serves the test interface. With no usable credentials, or no
// project, it opens its device settings on its own screen (settings/
// DeviceUi.h) and keeps trying in the background.
//
// Setup was a browser captive portal on the device's own AP from 2026-08-19
// - this board's first touch keyboard (2026-08-18) removed for it, so that
// one browser form served every Schaltli device - until 2026-11-28. Then the
// access point went altogether (designer docs/2026-11-18-device-settings.md
// decision 1): every board sets itself up on its own screen, with the same
// fixed pages and the keyboard the projects' text fields already use, so it
// works with no phone and no second network.
//
// LVGL stays, but only as a compositor: ColorScreenRenderer draws
// pixel-perfect into its own RGB565 canvas exactly as on the M5 Dial, and
// LVGL just shows that buffer (see CanvasPresenter). That keeps animated
// backgrounds and screen transitions composable later without touching the
// renderer.
//
// Board quirks live in each board's BoardHardware.h. One that is not a
// board's: LV_TICK_CUSTOM never worked here, so the tick is driven manually
// from loop().

#include "project/InstrumentMotion.h"
#include "WiFiStation.h"
#include "ChartFeed.h"
#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <LittleFS.h>
#include <Arduino_GFX_Library.h>
#include <lvgl.h>
#include "driver/rtc_io.h"

#include "CanvasPresenter.h"
#include "CanvasDisplayAdapter.h"
#include "NvsConfigStorage.h"
#include "TestInterfaceServer.h"
#include "DeviceRequests.h"
#include "ClockSync.h"
#include "TestInterfaceSwitch.h"
#include "FirmwareUpdater.h"
#include "BootReport.h"
#include "MqttClient.h"
#include "DeviceProtocol.h"
#include "DeviceNameService.h"
#include "DeviceSettings.h"
#include "settings/IdleState.h"
#include <ArduinoJson.h>
#include "DeployManager.h"
#include "DeviceInfo.h"
#include "project/ProjectLoader.h"
#include "project/ThemeVariant.h"
#include "project/ColorScreenRenderer.h"
#include "project/GuardSet.h"
#include "project/CameraFeed.h"
#include "project/ChartShapes.h"
#include "project/Placeholders.h"
#include "project/ObjectTypes.h"
#include "project/SwitchShape.h"
#include "project/Keyboard.h"
#include "project/TimePicker.h"
#include "project/ColorAssetLoader.h"
#include "project/ScreenGraphProject.h"
#include "GraphOverlays.h"
#include "BoardHardware.h"
#include "WiFiSupervisor.h"
#include "settings/DeviceUi.h"
#include "settings/HardwareLine.h"
#include "settings/RestartLog.h"
#include "settings/PanelPainter.h"
#include "settings/TestPattern.h"

// Instrumentation for the physical input path, served at GET /api/debug.
// Deliberately permanent, not bring-up scaffolding: a serial monitor is
// not a neutral observer on this board (DTR/RTS changes reset the S3 via
// its native USB), so this endpoint is the only way to diagnose input
// hardware here - and it has already caught two protocol-level bugs the
// old way could not (the knob's pulse encoding, the CST816's byte-2
// criterion). Costs ~10KB of statics and a few reads per loop.
// Lives up here, above everything that tests it: a #if on an undefined
// macro is silently 0, which is how the touch instrumentation spent a
// while compiled out.
#define INPUT_DEBUG 1

// The panel's side in pixels (BoardProfile.h). Pins, panel, touch chip and
// encoder are BoardHardware.h.
static const uint16_t SCREEN_SIZE = BOARD_SCREEN_SIZE;

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *lvBuf1;
// Where lvBuf1 actually landed - reported over /api/debug, because every
// flush timing below means something different depending on the answer.
static bool drawBufInternal = false;

static CanvasPresenter canvasPresenter(SCREEN_SIZE, SCREEN_SIZE);
static CanvasDisplayAdapter displayAdapter(canvasPresenter);
static NvsConfigStorage configStorage;
static TestInterfaceServer testInterface;
static ProjectLoader projectLoader;
static ColorScreenRenderer *screenRenderer = nullptr;
// Guarded controls' covers on the screen showing (designer docs/2026-11-15-guard.md).
static GuardSet guards;
static MqttClient mqttClient;
static DeviceProtocol protocol(mqttClient);
// The device's name and the commands to it (designer
// docs/2026-12-02-device-name-and-commands.md): both round boards dim.
static DeviceNameService naming(mqttClient, protocol, true, BOARD_CAN_DIM);
// A rename takes the link down for the new hostname - half a second after
// name/result and hello have left.
static String pendingHostname;
static unsigned long pendingHostnameAtMs = 0;
// The name's keyboard page, and why its last OK did not take.
static keyboard::State nameKeys;
static std::string nameRefusal;
// ddf/get and recovery/get, answered over the broker (DeviceRequests.h).
static DeviceRequests deviceRequests(mqttClient);
// The board's clock, from schaltli/clock (ClockSync.h).
static ClockSync clockSync(mqttClient);
// hil-on <password> / hil-off over USB (TestInterfaceSwitch.h).
static TestInterfaceSwitch testInterfaceSwitch;
static DeployManager deployManager;
static FirmwareUpdater firmwareUpdater;

static int currentScreenIndex = 0;
// The popup open over currentScreenIndex, as an index after the screens
// (screenOrPopupAt, ProjectTypes.h), or -1 (designer docs/device-contract.md
// 2.5). The knob's own state, never on MQTT. While one is open, taps, drags,
// the ring and every full render are the popup's.
static int openPopup = -1;
static bool popupOriginKnown = false;
static int16_t popupOriginX = 0, popupOriginY = 0, popupOriginW = 0, popupOriginH = 0;
static String lastPopup = "none since boot";
// The screen or popup a finger or the ring acts on now.
static int activeScreen() { return openPopup >= 0 ? openPopup : currentScreenIndex; }
// Styled needles swinging to a new value (device contract §2.15 «Motion»,
// designer docs/2026-11-23-instrument-styles.md): the renderer asks it where
// each stands; instrumentStep() moves it and redraws the faces that moved.
static InstrumentMotion instrumentMotion;
static uint32_t instrumentFrames = 0;
static uint32_t instrumentWorstFrameUs = 0;

// A Camera (designer docs/2026-11-09-camera.md), and the longest time between
// two passes of loop() since its statistics were reset (criterion 4).
static CameraFeed cameraFeed;
static uint32_t cameraLoopLastUs = 0, cameraLoopMaxGapUs = 0;
static String cameraReport() {
  return cameraFeed.report() + ", min period ms " + String(cameraFeed.minPeriodMs()) + ", loop gap max ms " +
         String(cameraLoopMaxGapUs / 1000.0f, 1);
}
static void cameraResetStats() {
  cameraFeed.resetStats();
  cameraLoopMaxGapUs = 0;
  cameraLoopLastUs = 0;
}
static bool topicsSubscribed = false;
// The charts' history for the shown screen (ChartFeed.h), and the screen and
// popup it was last fitted to.
static ChartFeed chartFeed;
static int chartFeedScreen = -1;
static int chartFeedPopup = -1;
// Deploy work is deferred out of the MQTT callback - see onMqttMessage().
static bool pendingDeploy = false;
static String pendingDeployPayload;

// The device settings (designer docs/2026-11-18-device-settings.md,
// settings/DeviceUi.h), as on the rgbpanel boards and laid out for the round
// screen (tasks/device-settings-todo.md K1): a state of their own beside
// project and popup. While open they own the screen and the touch; MQTT,
// WiFi and the test interface keep running. `settingsAuto`: opened by the
// device itself (no project, no WiFi), so it closes itself once both are
// there.
static bool settingsOpen = false;
static bool settingsAuto = false;
// Opened by a person while a project runs: kept open over the restart a
// deploy ends with, so the new project is what «Close» shows. RTC_NOINIT
// survives ESP.restart() and nothing else.
static const uint32_t SETTINGS_KEEP_MAGIC = 0x5E77135Eu;
RTC_NOINIT_ATTR uint32_t settingsKeepMagic;
// ?set=latewifi=<s>: the next boot holds WiFi.begin() back that long.
static const uint32_t LATE_WIFI_MAGIC = 0x1A7E3F1F;
RTC_NOINIT_ATTR uint32_t lateWifiMagic;
RTC_NOINIT_ATTR uint32_t lateWifiSeconds;
static uint32_t lateWifiBootSeconds = 0;  // what this boot was asked for
static deviceui::DisplayForm displayForm;
// The PIN: the pad, its wrong count and lock kept across openings, and
// whether it was given since the settings opened.
static deviceui::PinPad pinPad;
static bool pinPassed = false;
static deviceui::Page settingsPage = deviceui::Page::Main;
static std::vector<deviceui::Item> settingsItems;
// The ring's focus (K2): an index into settingsItems, -1 while the ring has
// not been turned on this page; a new page starts without one.
static int settingsFocus = -1;
static deviceui::Page settingsFocusPage = deviceui::Page::Main;
static std::string settingsDrawn;  // describe() of what is on the glass
static bool settingsDrawnDark = false;
static unsigned long settingsCheckMs = 0;
// A contact on the settings: where it went down, where it is, and when the
// chip last reported it - a gap shorter than RELEASE_DEBOUNCE_MS is a scan
// gap, not a lift, as in the gesture code.
static bool settingsContact = false;
static int16_t settingsDownX = 0, settingsDownY = 0;
static int16_t settingsLastX = 0, settingsLastY = 0;
static unsigned long settingsLastDownMs = 0;
// A lift that must not act: after a touch that only woke the display, the
// hold that opened them, and the long press that left the test pattern.
static bool settingsSwallow = false;
static deviceui::CaretBlink settingsCaret;
static deviceui::CaretDrag settingsCaretDrag;
static unsigned long wifiBegunMs = 0;  // 0: no credentials, WiFi never begun
static unsigned long mqttDownSinceMs = 0;
static String brokerHost;
static uint16_t brokerPort = 1883;
// Its own font store: the renderer's belongs to the project, and there may be none.
static DdfFontStore settingsFonts;
// The test pattern without the finger, so a finger that moves costs a copy.
static uint16_t *patternBase = nullptr;
static uint8_t patternFingers = 0;
static int16_t patternX = 0, patternY = 0;
static unsigned long patternDrawnMs = 0;
static deviceui::LongPress patternBack;
// The WiFi page: saved only once the new network connected (decision 3).
static deviceui::WifiPage wifiPage;
static deviceui::Network wifiPick;
static keyboard::State wifiKeys;
static bool wifiTrying = false;
static unsigned long wifiTryMs = 0;
static String wifiTrySsid, wifiTryPass;
static const unsigned long WIFI_TRY_MS = 20000;
// The MQTT page.
static deviceui::MqttForm mqttForm;
static deviceui::MqttField mqttField = deviceui::MqttField::Host;
static keyboard::State mqttKeys;
static bool mqttTrying = false;
static unsigned long mqttTryMs = 0;
static const unsigned long MQTT_TRY_MS = 10000;
// The station link after boot (WiFiSupervisor.h): the boot's wait is a wait,
// never a verdict, and no access point when it fails (decision 1).
static WiFiSupervisor wifi;
static void drawSettings();
static void settingsLoop();
static void settingsTurn(int32_t detents);
static void settingsPress();
static void settingsOpenByHand();
static void settingsClose(const char *why);

static bool renderScreenIndex(int index);
// Definiert bei der Latenz-Spur weiter unten; dispatchButtonAction steht davor.
static void latMark(const char *tag, const char *info);
static void adjustLevel(const ButtonAction &action, int32_t steps);
static void dispatchDetents(const char *buttonId, int32_t count);
static void dispatchInput(const char *buttonId);
// The energy diagram's motion, defined before loop() (see there).
static void energyLiftDots();
static void energyStep();
static String energyReport();

// ---------------------------------------------------------------- display

// The touch chip is read exactly ONCE per sample period, into these, and both
// consumers - LVGL's input device and the gesture detector - work from the
// result. They must not each read the chip: reading clears its touch
// state, so whichever ran first consumed the event and the other saw an
// idle panel.
#if INPUT_DEBUG
// Filled by sampleTouch for the contact in progress, read out into the
// gesture log on release - see GestureRecord's own comment for why this
// records a range rather than one sample.
static uint8_t gestureMaxFingers = 0;
static uint8_t gestureFingerMask = 0;
#endif

static bool touchIsDown = false;
static int16_t touchX = 0, touchY = 0;

// Runtime-settable via GET /api/debug?set=touchPeriodMs=N, no reflash
// needed. Built to test whether polling faster than the chip's own scan
// cycle returns cleared data - it does not (probe showed solid tracking
// at 7ms); kept as a diagnosis knob since it costs nothing.
static uint32_t touchPeriodMs = 5;

#if INPUT_DEBUG
static uint32_t touchReadCount = 0;
static uint32_t touchI2cErrorCount = 0;

// Raw-byte probe: every read where any of gesture id, finger count or
// coordinates is nonzero is recorded verbatim. One physical swipe then
// shows exactly what the chip reports over time - instead of a fourth
// round of guessing which register means "touched" on this unit.
struct TouchProbe {
  uint32_t ms;
  uint8_t b1, b2;
  uint16_t x, y;
};
static const int TOUCH_PROBE_SIZE = 256;
static TouchProbe touchProbeBuf[TOUCH_PROBE_SIZE];
static uint32_t touchProbeWriteIndex = 0;  // total ever, ring = % TOUCH_PROBE_SIZE
#endif

#if INPUT_DEBUG
// While this is in the future the panel is not read at all and whatever the
// last injected sample left in touchX/touchY/touchIsDown stands. Without the
// suppression the very next real read - of a panel nobody is touching -
// would overwrite an injected drag with "finger lifted" within 5ms, and the
// injection would look like it had never arrived.
static uint32_t touchInjectUntilMs = 0;
static const uint32_t TOUCH_INJECT_HOLD_MS = 400;
#endif

static void sampleTouch() {
  static unsigned long lastSampleMs = 0;
  unsigned long now = millis();
#if INPUT_DEBUG
  if (touchInjectUntilMs != 0) {
    if ((int32_t)(now - touchInjectUntilMs) < 0) return;
    touchInjectUntilMs = 0;  // over; left standing it would be ahead again after 24.8 days
  }
#endif
  // Keeps the previous state between samples rather than resetting it, so
  // a longer period does not fabricate releases.
  if (now - lastSampleMs < touchPeriodMs) return;
  lastSampleMs = now;

  BoardTouch t;
  if (!boardTouchRead(t)) {
#if INPUT_DEBUG
    touchI2cErrorCount++;
#endif
    touchIsDown = false;
    return;
  }
#if INPUT_DEBUG
  touchReadCount++;
#endif

  const int16_t x = t.x, y = t.y;

#if INPUT_DEBUG
  if (t.gesture != 0 || t.fingers != 0 || x != 0 || y != 0) {
    TouchProbe &p = touchProbeBuf[touchProbeWriteIndex % TOUCH_PROBE_SIZE];
    p.ms = now;
    p.b1 = t.gesture;
    p.b2 = t.fingers;
    p.x = (uint16_t)x;
    p.y = (uint16_t)y;
    touchProbeWriteIndex++;
  }
#endif

  // Touched while the chip reports a finger - which byte that is, and why
  // only that one, is each board's boardTouchRead().
  if (t.fingers != 0) {
    touchIsDown = true;
    touchX = x;
    touchY = y;
#if INPUT_DEBUG
    if (t.fingers > gestureMaxFingers) gestureMaxFingers = t.fingers;
    if (t.fingers < 8) gestureFingerMask |= (uint8_t)(1u << t.fingers);
#endif
  } else {
    touchIsDown = false;
  }
}

static void touchReadCb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
  if (touchIsDown) {
    data->state = LV_INDEV_STATE_PRESSED;
    data->point.x = touchX;
    data->point.y = touchY;
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

// -------------------------------------------------- frame timing probe
//
// Splits one screen change into the three costs that are otherwise
// indistinguishable from the outside, where the whole thing just measures
// ~100ms (2026-08-21, timed over POST /api/screen):
//
//   render - ColorScreenRenderer filling the 360x360 RGB565 canvas
//   lvgl   - LVGL walking that canvas into its own draw buffer
//   qspi   - draw16bitRGBBitmap actually pushing bytes to the ST77916
//
// Which one dominates decides what is worth fixing. Pure QSPI transfer of
// a full frame is ~13ms at 40MHz x4, so if `qspi` comes back near that,
// the remaining ~85ms is on this side of the bus and no bus-level change
// (faster clock, bigger chunks) will help much. Both buffers living in
// PSRAM is the obvious suspect, and it is a one-line change to test -
// but only worth making if the numbers say so.
//
// Always compiled, not gated behind INPUT_DEBUG: the point is to describe
// the build that actually ships, and the cost is four
// esp_timer_get_time() calls per screen change. Only the JSON rendering
// sits inside the debug block, with the rest of that endpoint.
//
// `chunks` is the honest surprise to watch for: LVGL only refreshes on its
// own period, so a render whose lv_timer_handler() call finds the refresh
// timer not yet due flushes *nothing* (chunks 0) and its frame never
// reaches the panel at all - dropped, not torn. During a fast bezel spin
// that is the difference between "the panel is behind" and "we are
// rendering frames nobody will ever see".
struct FrameTiming {
  uint32_t renderUs;
  uint32_t lvglUs;
  uint32_t qspiUs;
  uint32_t gapMs;  // since the previous screen change - shows how fast input arrives
  uint16_t chunks;
};
static const int FRAME_LOG_SIZE = 16;
static FrameTiming frameLog[FRAME_LOG_SIZE];
static uint32_t frameLogWriteIndex = 0;  // total frames ever, ring = % FRAME_LOG_SIZE
static uint32_t lastFrameEndMs = 0;

// Monotonic since boot, never reset. The first version of this probe
// accumulated per render instead, and measured a lie: it only saw what was
// flushed inside renderScreenIndex's own lv_timer_handler() call. LVGL
// refreshes on its own period, so when screen changes arrive faster than
// that - which is exactly the case under investigation, a bezel spin - that
// call finds the timer not due, returns in 0.1ms, and the flush happens in
// the *next* pump from loop(). The probe reported chunks 0 for all 16
// frames of a real spin, which reads as "nothing ever reached the panel"
// and is simply false: it was measuring the wrong call site.
//
// So: count globally, attribute by difference between one present() and the
// next. Everything pushed in that window belongs to the frame presented at
// its start, wherever the pump that pushed it happened to run.
#if INPUT_DEBUG
// Mirrors every pixel handed to the panel, so GET /panel.bmp can show what
// is on the glass rather than what the renderer drew. Kept out of the qspi
// and lvgl attributions below - it is measurement scaffolding and must not
// be charged to either.
static uint16_t *panelShadow = nullptr;
// Every rectangle LVGL hands to the panel, newest last. The chunk *count*
// says how much was pushed but not where, and "6 chunks pushed, most of the
// screen still wrong" is a sentence that can only be resolved by knowing
// which six.
struct FlushArea { int16_t x1, y1, x2, y2; uint16_t atMs; };
static const int FLUSH_LOG_SIZE = 12;
static FlushArea flushLog[FLUSH_LOG_SIZE];
static uint32_t flushLogIndex = 0;
static volatile uint32_t totalShadowUs = 0;
static uint32_t markShadowUs = 0;
#endif

static volatile uint32_t totalChunks = 0;
static volatile uint32_t totalQspiUs = 0;
static uint32_t totalLvglUs = 0;
static uint32_t markChunks = 0, markQspiUs = 0, markLvglUs = 0;

static void dispFlushCb(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = area->x2 - area->x1 + 1;
  uint32_t h = area->y2 - area->y1 + 1;
  const int64_t pushStart = esp_timer_get_time();
  gfx->draw16bitRGBBitmap(area->x1, area->y1, (uint16_t *)color_p, w, h);
  totalQspiUs += (uint32_t)(esp_timer_get_time() - pushStart);
  totalChunks++;
#if INPUT_DEBUG
  {
    FlushArea &fa = flushLog[flushLogIndex % FLUSH_LOG_SIZE];
    fa.x1 = area->x1; fa.y1 = area->y1; fa.x2 = area->x2; fa.y2 = area->y2;
    fa.atMs = (uint16_t)millis();
    flushLogIndex++;
  }
  if (panelShadow != nullptr) {
    const int64_t shadowStart = esp_timer_get_time();
    const uint16_t *src = (const uint16_t *)color_p;
    for (uint32_t row = 0; row < h; row++) {
      memcpy(&panelShadow[(area->y1 + row) * SCREEN_SIZE + area->x1], src + row * w, w * sizeof(uint16_t));
    }
    totalShadowUs += (uint32_t)(esp_timer_get_time() - shadowStart);
  }
#endif
  lv_disp_flush_ready(disp);
}

// Every pump of LVGL goes through here so its cost is counted wherever it
// runs. (CanvasDisplayAdapter has a third call site for setup-mode text;
// deliberately left alone - it runs before any project exists, so there is
// no frame for it to belong to.)
static inline void pumpLvgl() {
  const int64_t pumpStart = esp_timer_get_time();
  lv_timer_handler();
  totalLvglUs += (uint32_t)(esp_timer_get_time() - pumpStart);
}

// Fills in what actually reached the panel for the most recent frame.
// Computed from the marks rather than accumulated, so calling it repeatedly
// is harmless - buildDebugJson() does exactly that, to report the newest
// frame as it stands instead of a placeholder zero.
static void closeOpenFrame() {
  if (frameLogWriteIndex == 0) return;
  FrameTiming &f = frameLog[(frameLogWriteIndex - 1) % FRAME_LOG_SIZE];
  const uint32_t qspi = totalQspiUs - markQspiUs;
  uint32_t lvgl = totalLvglUs - markLvglUs;
#if INPUT_DEBUG
  // The shadow copy runs inside the flush and so inside the LVGL pump that
  // called it; charged to LVGL it would make every timing here a lie about
  // the shipping build.
  const uint32_t shadow = totalShadowUs - markShadowUs;
  lvgl = lvgl > shadow ? lvgl - shadow : 0;
#endif
  f.chunks = (uint16_t)(totalChunks - markChunks);
  f.qspiUs = qspi;
  // LVGL's own share is whatever its pumps cost beyond the bytes they
  // pushed - the walk from the canvas into the draw buffer, plus its
  // bookkeeping.
  f.lvglUs = lvgl > qspi ? lvgl - qspi : 0;
}

// ---------------------------------------------------------------- project

// Always a complete render, never anything depending on what was on screen
// before, so repeated snapshots of one index are byte-stable - the property
// pixel-diffing against the designer rests on.
// The keyboard a tapped text field opened (Keyboard.h, designer
// tasks/ha-text-plan.md): the whole round screen, the keys 260 x 150 below
// the centre as on 2026-08-18. While it is open every touch is its own, the
// ring does nothing and the values that arrive are drawn when it closes.
static bool keyboardOpen = false;
static keyboard::State keyboardState;
static keyboard::Frame keyboardFrame;
static ScreenObject keyboardField;

// The picker a tapped time field opened (TimePicker.h): the whole round
// screen, the 4.3B's wheels; the ring takes no part (the user, 2026-10-27).
static bool pickerOpen = false;
static timepicker::State pickerState;
static timepicker::Frame pickerFrame;
static ScreenObject pickerField;
static timepicker::Wheel *pickerWheel = nullptr;
static int16_t pickerStartY = 0, pickerLastY = 0;
static bool pickerMoved = false;
static int16_t pickerSampleY[6];
static uint32_t pickerSampleMs[6];
static int pickerSamples = 0;

static bool renderScreenIndex(int index) {
  if (!projectLoader.isLoaded() || screenRenderer == nullptr) return false;
  const ProjectConfig &project = projectLoader.getProject();
  if (index < 0 || index >= (int)project.screens.size()) return false;
  // Behind the device settings: the screen «Close» shows, nothing drawn.
  if (settingsOpen) {
    currentScreenIndex = index;
    return true;
  }

  // Another screen closes an open popup, wherever the change came from.
  if (openPopup >= 0 && index != currentScreenIndex) openPopup = -1;

  energyLiftDots();
  const int64_t renderStart = esp_timer_get_time();
  if (!screenRenderer->renderScreen(index)) return false;
  // An open popup over its screen: the screen halved outside the fence, the
  // popup on top (designer docs/device-contract.md 2.5).
  if (openPopup >= 0) {
    screenRenderer->dimOutsidePopupFence();
    screenRenderer->renderPopup(openPopup, 2);
  }
  if (keyboardOpen) screenRenderer->renderKeyboard(keyboardState, keyboardField, keyboardFrame);
  if (pickerOpen) screenRenderer->renderTimePicker(pickerState, pickerField, pickerFrame);
  const int64_t renderEnd = esp_timer_get_time();
  latMark("rnd", String((int)((renderEnd - renderStart) / 1000)).c_str());
  currentScreenIndex = index;

  // The previous frame's window ends here: it had from its own present()
  // until now to reach the panel.
  closeOpenFrame();

  const uint32_t nowMs = millis();
  FrameTiming &slot = frameLog[frameLogWriteIndex % FRAME_LOG_SIZE];
  slot.renderUs = (uint32_t)(renderEnd - renderStart);
  slot.gapMs = lastFrameEndMs == 0 ? 0 : nowMs - lastFrameEndMs;
  slot.chunks = 0;
  slot.qspiUs = 0;
  slot.lvglUs = 0;
  lastFrameEndMs = nowMs;
  frameLogWriteIndex++;
  markChunks = totalChunks;
  markQspiUs = totalQspiUs;
  markLvglUs = totalLvglUs;
#if INPUT_DEBUG
  markShadowUs = totalShadowUs;
#endif

  canvasPresenter.present();
  // present() only marks the area dirty; pump LVGL so an HTTP caller that
  // snapshots straight after POST /api/screen sees the new frame rather than
  // the previous one - a race that would look exactly like a rendering bug.
  pumpLvgl();
  return true;
}

// ------------------------------------------------------------- navigation
//
// Paging is separated from drawing (2026-08-21). Every detent used to
// render a whole screen synchronously, and at ~32ms per frame a fast bezel
// spin put 269 of 359 intermediate screens on the panel - measured. That is
// what reads as flashing, and it got *worse* as the pipeline got faster:
// the frames that used to be quietly dropped because LVGL's refresh timer
// was not due now had time to complete. Optimizing the frame cost was
// pushing on the wrong axis; the intermediate screens should not be drawn
// at all.
//
// The obvious fix - draw only where the turn ends - was built and tried on
// hardware, and it was rejected there. With no frames at all during the
// turn the knob feels stuck, and that is subjectively worse than the
// flashing it removes: 89 detents produced 26 frames, every one of them
// displayed, and the verdict was still "klemmt". The intermediate frames
// are not only noise, they are the feedback that the input is being heard.
// Removing them removed the wrong half.
//
// So neither extreme, but a *rate limit*. While a turn is running the
// screen is repainted at most every navFrameMs, showing wherever the
// position has got to by then, and the position the turn ends on is always
// painted. The knob keeps answering at a legible ~8 frames a second
// instead of a 30Hz strobe, and no frame is computed that nobody sees.
//
// A detent still moves the *logical* position immediately, rather than
// accumulating a delta to apply later: the next detent looks up its action
// on the screen it is now on, and screens may bind their buttons
// differently - a burst has to walk them exactly as a slow turn would.
//
// Deliberately only for next/previous-screen. A goto-screen binding, the
// screen menu's own pick and POST /api/screen are all deliberate,
// non-repeating acts that should render immediately - and the HTTP path
// must, since its caller snapshots as soon as it returns.
// Declared up here because navigateToScreen has to know about them; the
// machinery itself lives further down, next to the gesture detector that
// drives it.
static bool dragActive = false;
static bool dragAnimating = false;

static bool pendingScreenRender = false;
static uint32_t lastNavRenderMs = 0;
// Live-adjustable over GET /api/debug?set=navFrameMs=..., so the feel can be
// tuned against a real turn instead of one reflash per candidate value.
// 0 restores a repaint per detent. Values below the cost of a frame itself
// (~32ms) change nothing - that cost is the real floor.
static uint32_t navFrameMs = 120;

static void renderPendingScreen() {
  if (!pendingScreenRender) return;
  pendingScreenRender = false;
  // Timed from the start of the repaint rather than its end, so the cadence
  // is navFrameMs and not navFrameMs plus however long a repaint takes.
  lastNavRenderMs = millis();
  renderScreenIndex(currentScreenIndex);
}

static void navigateToScreen(int index) {
  // A swipe transition owns both canvases while it runs. A detent arriving
  // inside that window would render into the buffer parked off-screen and
  // be lost, so it is dropped rather than queued: turning the knob during a
  // swipe is not a real gesture, and queueing would page twice from it.
  if (dragActive || dragAnimating) return;
  currentScreenIndex = index;
  // Every guarded control locks with the screen it was on (E2).
  guards.clear();
  pendingScreenRender = true;
  // Leading edge: a detent arriving after a quiet spell is drawn at once,
  // so a single click stays instant and a spin starts answering immediately.
  if ((millis() - lastNavRenderMs) >= navFrameMs) renderPendingScreen();
}

// ------------------------------------------------------------------ popups
//
// A popup over the current screen (designer docs/device-contract.md 2.5). On
// the knob: the whole screen halved, then the window growing from the button
// that opened it in four steps - a circle on this round glass, rectangles on
// a square fence - with the scrim up to it at every size, and the popup's
// content at the end, over the screen halved outside the fence only. The same
// four steps the user chose on the 4.3B (2026-10-06).
static const int POPUP_GROW_FRAMES = 4;

// Each step of the opening drawn on the glass now. present() only marks the
// canvas dirty, and LVGL draws at its own refresh period: four steps handed
// over faster than that were all dropped but the last, and the popup simply
// appeared (the user, on the knob, 2026-10-06: "Animation fehlt"). Drawn
// synchronously as endTransition() does, about 25 ms a step.
static void presentCanvas() {
  canvasPresenter.present();
  const int64_t start = esp_timer_get_time();
  lv_refr_now(NULL);
  totalLvglUs += (uint32_t)(esp_timer_get_time() - start);
}

static void openPopupAt(int index) {
  if (screenRenderer == nullptr) return;
  guards.clear();
  energyLiftDots();
  const ProjectConfig &project = projectLoader.getProject();
  const Screen *popup = screenOrPopupAt(project, index);
  if (popup == nullptr) return;
  const bool replacing = openPopup >= 0;
  const uint32_t t0 = millis();
  canvasPresenter.invalidateSlots();

  if (!replacing && popupOriginKnown) {
    ClippedCanvas16 *canvas = &canvasPresenter.canvas();
    screenRenderer->renderScreen(currentScreenIndex);
    screenRenderer->dimCanvas();
    presentCanvas();
    const PopupFence &f = project.popupFence;
    bool transparent = false;
    const uint16_t ground =
        screenRenderer->rgb565Of(popup->backgroundColor.isEmpty() ? "#ffffff" : popup->backgroundColor, &transparent);
    const uint16_t edge =
        popup->borderColor.isEmpty() ? ground : screenRenderer->rgb565Of(popup->borderColor, &transparent);
    for (int k = 1; k <= POPUP_GROW_FRAMES; k++) {
      const int16_t x = popupOriginX + (f.x - popupOriginX) * k / (POPUP_GROW_FRAMES + 1);
      const int16_t y = popupOriginY + (f.y - popupOriginY) * k / (POPUP_GROW_FRAMES + 1);
      const int16_t r = popupOriginX + popupOriginW +
                        (f.x + f.width - popupOriginX - popupOriginW) * k / (POPUP_GROW_FRAMES + 1);
      const int16_t b = popupOriginY + popupOriginH +
                        (f.y + f.height - popupOriginY - popupOriginH) * k / (POPUP_GROW_FRAMES + 1);
      if (f.circle) {
        const int16_t radius = min(r - x, b - y) / 2;
        canvas->fillCircle((x + r) / 2, (y + b) / 2, radius, ground);
        for (int i = 0; i < 2; i++) canvas->drawCircle((x + r) / 2, (y + b) / 2, radius - i, edge);
      } else {
        canvas->fillRect(x, y, r - x, b - y, ground);
        for (int i = 0; i < 2; i++) canvas->drawRect(x + i, y + i, r - x - 2 * i, b - y - 2 * i, edge);
      }
      presentCanvas();
    }
  }
  openPopup = index;
  // A full render: the screen again, halved outside the fence only, and the
  // popup over it - which also takes away whatever of the growing window lay
  // outside the fence.
  renderScreenIndex(currentScreenIndex);
  lastPopup = "opened \"" + popup->name + "\" in " + String(millis() - t0) + " ms";
  Serial.printf("[popup] %s\n", lastPopup.c_str());
}

static void closePopup(const char *reason) {
  if (openPopup < 0) return;
  openPopup = -1;
  guards.clear();
  canvasPresenter.invalidateSlots();
  renderScreenIndex(currentScreenIndex);
  lastPopup = String("closed by ") + reason;
  Serial.printf("[popup] %s\n", lastPopup.c_str());
}

// ----------------------------------------------------------- input actions

// One dispatcher for every named input - the knob's two directions, the four
// swipes, and (later) SoftwareButton taps. They are all just button ids
// carrying an action, which is the whole point of modelling them that way
// rather than inventing a second binding system: physical or gesture, the
// resolution, master-screen inheritance and export baking are already shared.
//
// An empty type means nothing is configured, which is a normal state, not an
// error - most screens bind only some of their inputs.
// Defined with the MQTT handling below: a local topic stays on this display.
static void writeProjectTopic(const String &topic, const String &payload);

static void dispatchButtonAction(const ButtonAction &action) {
  // The screen's time range (contract 2.13): drawn again from loop().
  if (projectLoader.isLoaded() && chartFeed.applyAction(action, projectLoader.getProject(), currentScreenIndex)) return;
  if (action.type.isEmpty() || !projectLoader.isLoaded()) return;
  const ProjectConfig &project = projectLoader.getProject();
  int count = (int)project.screens.size();

  if (action.type == "next-screen" || action.type == "previous-screen") {
    if (count == 0) return;
    int delta = (action.type == "next-screen") ? 1 : -1;
    // Over the main row (designer device contract 2.10), past hidden and
    // docked screens; from a screen off it, from its page.
    navigateToScreen(screengraphproject::rowStepIndex(project, currentScreenIndex, delta));
  } else if (action.type == "goto-neighbour") {
    // The screen lying on that side (2.10); none there: nothing.
    screengraph::Edge side;
    if (!screengraph::edgeFrom(action.side.c_str(), side)) return;
    const int target = screengraphproject::neighbourIndex(project, currentScreenIndex, side);
    if (target >= 0) renderScreenIndex(target);
  } else if (action.type == "goto-screen") {
    for (int i = 0; i < count; i++) {
      if (project.screens[i].id == action.targetScreenId) {
        renderScreenIndex(i);
        break;
      }
    }
  } else if (action.type == "send-mqtt") {
    // What the knob is actually for on this board: turning adjusts a value
    // (temperature, fan, brightness), bound per screen, rather than paging
    // through screens the way the M5 Dial's encoder does.
    // «Only when» not yes: nothing goes out. «Then clear»: a local topic only.
    const auto message = projectLoader.pressedMessage(action);
    if (message) {
      latMark("pub", message->c_str());
      writeProjectTopic(action.mqttTopic, *message);
      if (!action.clears.isEmpty() && projectLoader.isLocalTopic(action.clears)) writeProjectTopic(action.clears, "");
    }
  } else if (action.type == "device-action") {
    // Actions the *device* offers and the designer only names - declared in
    // this board's DDF as deviceActions. Unknown ids are skipped and logged,
    // never an error: a project may legitimately have been built against a
    // newer device that offers more of them.
    // The screen menu ("showScreenMenu") went with the screen graph
    // (designer device contract 2.10): swiping to the neighbours took its
    // place, and an older project's binding is skipped here like any other.
    Serial.printf("[action] unknown device action \"%s\" - skipping\n", action.deviceActionId.c_str());
  } else if (action.type == "open-device-settings" || action.type == "goto-setup-mode") {
    // The device settings, not the access point - the old id too, so a
    // project already on a device keeps its button (decision 6).
    settingsOpenByHand();
  } else if (action.type == "adjust-level") {
    // A detent moves a slider or dial one step and writes the absolute value,
    // so the receiver never has to understand "increment" (designer
    // docs/device-contract.md §5, 2026-10-04).
    adjustLevel(action, 1);
  } else if (action.type == "open-popup") {
    const int index = popupIndexById(project, action.targetScreenId);
    if (index < 0 || !project.popupFence.present) {
      Serial.printf("[action] no popup \"%s\" - skipping\n", action.targetScreenId.c_str());
      return;
    }
    openPopupAt(index);
  } else if (action.type == "close-popup") {
    closePopup("button");
  }
}

// --- gesture and knob input -------------------------------------------

#if INPUT_DEBUG
// Touch-path diagnosis, exposed via GET /api/debug like the edge recorder
// and for the same reason (a serial monitor resets this board). Answers,
// after one physical swipe, WHERE the path breaks: no samples = driver
// never sees the finger; samples but no release = tracking; a release
// with wrong dx/dy = coordinates; a release classified "none" =
// thresholds; a correct verdict = the path works and the problem is
// downstream of dispatch.
static uint32_t touchSampleCount = 0;
static int16_t lastTouchSampleX = -1, lastTouchSampleY = -1;
static uint32_t touchReleaseCount = 0;
static int lastReleaseDx = 0, lastReleaseDy = 0;
static unsigned long lastReleaseDurationMs = 0;
static const char *lastReleaseVerdict = "none yet";
#endif

// Swipes are read straight from the touch driver rather than through LVGL's
// gesture support: LVGL only reports gestures on the object under the
// finger, and the rendered screen is one flat image with no LVGL objects in
// it, so there is nothing for it to attribute a swipe to.
static const int SWIPE_MIN_DISTANCE = 60;   // px, well past a jittery tap
// How straight a swipe has to be, as a ratio rather than a fixed number of
// pixels. This was an absolute 70px cap, and that produced a plain
// contradiction on real gestures (recorded 2026-08-22): a 309px swipe up
// with 90px of drift was rejected as diagonal, while a 127px swipe with
// 51px of drift - a visibly wonkier gesture - was accepted, purely because
// the shorter one had less absolute drift. A finger pivoting from the wrist
// drifts in proportion to how far it travels, so the rule has to be
// proportional too. 2:1 accepts everything a human means as a swipe (the
// straightest observed was 14:1, the wonkiest accepted 2.5:1) and still
// rejects a genuine 1:1 diagonal.
static const int SWIPE_AXIS_RATIO = 2;
static const unsigned long SWIPE_MAX_MS = 900;

static bool touchDown = false;
static int16_t touchStartX = 0, touchStartY = 0;
static unsigned long touchStartMs = 0;
static int16_t touchLastX = 0, touchLastY = 0;
static unsigned long touchLastDownMs = 0;

// The probe (see sampleTouch) also showed occasional all-zero reads in the
// middle of an active drag - the chip's own scan gaps at our 5ms polling.
// Each one used to end the gesture on the spot, fragmenting one swipe into
// ~9 tiny releases whose fragments mostly classified as nothing. A release
// only counts once the panel has read idle for this long; gesture duration
// is measured to the last down-read, so the debounce tail never inflates
// it.
static const unsigned long RELEASE_DEBOUNCE_MS = 80;

// ------------------------------------------------- reserved setup gesture
//
// One finger held for five seconds opens the device settings (the setup AP
// until 2026-11-28), and no project can take that away - unless it has a
// button «Open device settings» of its own (designer
// docs/2026-11-18-device-settings.md decision 7). See docs/device-contract.md (designer repo), "Getting
// back into setup mode": a device that connects happily to a network you
// cannot reach otherwise has no way back, because `goto-setup-mode` is
// only there if whoever designed the project chose to bind it - and the
// project this was found on bound it nowhere.
//
// One finger rather than several is measured, not preferred: on this
// panel a multi-finger contact is reported for about 100ms and then stops
// however long it is held, and the reported count saturates at 2. A
// multi-finger hold cannot be detected here at all.
//
// The countdown appears after a second so the gesture explains itself
// rather than surprising anyone, and releasing cancels it. From the moment
// it shows, the gesture belongs to the settings: the release dispatches
// nothing, because someone who lets go wanted neither setup nor whatever
// button their finger happened to be resting on.
static const unsigned long SETUP_HOLD_MS = 5000;
// The countdown after three seconds of a finger at rest, not one: a finger
// resting a moment on a dimmer it has just set is not asking for setup, and
// the countdown took the finger away from the dimmer (2026-09-27, in the van).
static const unsigned long SETUP_HOLD_FEEDBACK_MS = 3000;
// A hold has to stay put. Without this a slow swipe would arm it, and on a
// screen where swiping pages back and forth this would fire eventually.
static const int SETUP_HOLD_MAX_DRIFT = 40;
// Where and since when the finger has been at rest. Moving further than the
// drift starts the rest again from where it went - as on the 4.3B. It used
// to be the touch's starting point, so a dimmer dragged away and back near
// where it began counted as a hold the whole time it was moving.
static int setupHoldAnchorX = 0;
static int setupHoldAnchorY = 0;
static unsigned long setupHoldAnchorMs = 0;

static bool setupHoldCountdownShown = false;
static int setupHoldLastSecond = -1;
static bool setupHoldConsumed = false;  // this contact belongs to the gesture now
// This contact started on a dark screen, so it wakes and does nothing else.
// A separate flag from setupHoldConsumed because the two coexist: a wake
// touch may still be held into the setup gesture, which is deliberate -
// holding is unambiguous, and making someone touch twice to reach setup
// would be a worse first touch.
static bool wokeOnThisContact = false;

// Draws the countdown over whatever is on screen. Deliberately the plain
// text display rather than anything composited: this runs while a finger
// is held down and has to be legible instantly, and it is the same surface
// the setup screen itself uses, so there is no second look to maintain.
static void showSetupHoldCountdown(int secondsLeft) {
  // English, as all the device settings (decision 12); the same words as the
  // rgbpanel boards.
  displayAdapter.showLines({"Settings in " + String(secondsLeft) + " s", "Let go to cancel"});
}

// ------------------------------------------------- follow-the-finger swipe
//
// A paging swipe drags the boundary between the two screens under the
// finger instead of cutting to the next screen when the finger lifts.
//
// Why this is the answer to the flashing rather than another frame-cost
// optimization (see the navigation rate limit above for that whole arc):
// the artifact is only visible where consecutive frames *differ*, and here
// they differ by a few pixels of translation rather than by a whole screen
// of new colour. Nothing is repainted from scratch mid-turn, so there is no
// full-screen change racing the panel's scan to be seen tearing.
//
// It is a presentation of the existing paging action, not a new input
// concept: the drag only starts if the direction the finger is going is
// bound to next-screen or previous-screen on this screen. Anything else -
// unbound, send-mqtt, the screen menu on swipe-up - keeps the old behaviour
// of classifying once at release. That is what makes it work on both axes
// without a second binding system: a project that pages vertically binds
// swipe-up/down, and the same code follows the finger down the other axis.
static const int DRAG_START_PX = 12;    // past a jittery touch, still instant
static const int DRAG_COMMIT_PX = 120;  // a third of the way across
// A short flick should page even though it never travelled a third: below
// this duration the intent is a throw, not a drag. Deliberately the same
// distance the non-interactive classifier uses, so a quick swipe behaves
// identically whether or not its direction happens to be bound to paging.
static const unsigned long DRAG_FLICK_MS = 250;
static const int DRAG_FLICK_PX = SWIPE_MIN_DISTANCE;
// A flick is better recognised by speed than by distance, because distance
// is exactly what gets lost. Rendering the incoming screen blocks the loop
// for as long as that project's screen takes - 181ms on a real one - and
// the panel cannot be sampled while it does, so a fast swipe is over before
// the follow ever starts and reports whatever tiny travel was seen in the
// millisecond before the render began. Judged on distance it reads as a
// nudge and springs back; judged on speed, 25px in 12ms is unmistakably a
// throw. 500px/s, as travelled*2 >= duration to keep it in integers.
static const int FLICK_PX_PER_SECOND = 500;
static const uint32_t DRAG_SETTLE_MS = 160;

static bool dragDecided = false;  // this gesture has already been offered a drag
static int dragTargetIndex = -1;
static bool dragHorizontal = true;
static int dragTravel = 0;  // signed offset at which the incoming screen is centred
static int dragOffset = 0;
static bool dragAnimCommits = false;
static int dragAnimFrom = 0, dragAnimTo = 0;
static uint32_t dragAnimStartMs = 0;

#if INPUT_DEBUG
// The two points where the loop blocks and the display therefore freezes
// mid-gesture: rendering the incoming screen at the start, and finishing
// the transition at the end. The off-centre watchdog further down cannot
// see either of them - the loop is not running, so there is nothing to
// tick - which is exactly how a fifth of a second of visibly off-centre
// screen passed a green test suite.
static uint32_t lastCommitStallMs = 0;
static uint32_t worstCommitStallMs = 0;
static uint32_t lastStartStallMs = 0;
static uint32_t worstStartStallMs = 0;
// Speed of the last released gesture, so a swipe that did not page can be
// told apart from one that was never seen as fast.
static int lastFlickPxPerSecond = 0;
// How often a drag was abandoned because the gesture turned out to be on
// the other axis. Not an error - it is the correction working - but a
// number that should stay small: every one of them wasted a render of a
// screen that was never shown.
static uint32_t dragAxisAbandoned = 0;

// Every released gesture, not just the last one. Diagnosing "sometimes it
// does not open" needs the failures side by side with the successes from
// the same run - and it cannot be done by polling from outside, because
// each debug request blocks the loop for a few milliseconds and so costs
// exactly the touch samples under suspicion.
struct GestureRecord {
  int16_t dx, dy;
  uint16_t durationMs;
  uint16_t samples;   // touch reads this gesture actually got
  bool dragStarted;
  bool dragAbandoned;
  bool menuWasOpen;   // before this gesture was dispatched
  char verdict[16];
  uint32_t atMs;
  // What the CST816 reported in byte 2 during this contact - the field the
  // firmware treats as "touched", and which a single 2026-08-23 trial
  // suggested also counts additional fingers (one finger short: two
  // fingers read 1, three read 2). One trial is not a characterisation,
  // and this chip has already had a wrong claim about byte 2 sit in the
  // project notes for months, so this records every contact rather than
  // one sample: highest value seen, and a bitmask of every distinct value,
  // so a count that flickers between two numbers is visible as such
  // instead of averaging into a plausible-looking lie.
  uint8_t maxFingers;
  uint8_t fingerMask;  // bit n set = byte 2 read n at least once
};
static const int GESTURE_LOG_SIZE = 24;
static GestureRecord gestureLog[GESTURE_LOG_SIZE];
static uint32_t gestureLogIndex = 0;
static uint16_t gestureSamples = 0;
static bool gestureDragStarted = false;
#endif

static void applyDragOffset(int v) {
  dragOffset = v;
  if (dragHorizontal) canvasPresenter.setTransitionOffset((int16_t)v, 0);
  else canvasPresenter.setTransitionOffset(0, (int16_t)v);
}

// Keeps the pair between "no movement" and "incoming exactly centred", so
// dragging back past the start does not pull a third, non-existent screen
// into view, and overshooting cannot push the incoming one past centre.
static int clampDragOffset(int v) {
  if (dragTravel > 0) return v < 0 ? 0 : (v > dragTravel ? dragTravel : v);
  return v > 0 ? 0 : (v < dragTravel ? dragTravel : v);
}

// Renders a screen into one of the presenter's spare canvases. The renderer
// is pointed at the spare and back again around the call - and it must be
// put back even when the render fails, or every later screen would be drawn
// into a buffer nobody displays.
static bool renderIntoSlot(int slot, int screenIndex) {
  if (screenRenderer == nullptr || !canvasPresenter.canTransition()) return false;
  screenRenderer->setCanvas(&canvasPresenter.slotCanvas(slot));
  const bool ok = screenRenderer->renderScreen(screenIndex);
  screenRenderer->setCanvas(&canvasPresenter.canvas());
  canvasPresenter.setSlotScreen(slot, ok ? screenIndex : -1);
  return ok;
}

// Keeps both neighbours of the current screen rendered and waiting, so that
// starting a drag costs nothing. One screen per call: each render blocks the
// loop for as long as a screen takes (165ms on a real project), and doing
// both back to back would leave a third of a second in which a swipe cannot
// be seen - which is the very fault this exists to remove.
//
// Only while nothing is happening: no drag, no settle, no finger on the
// glass, no menu, and a quiet spell since the last touch. The quiet spell
// matters most - a user paging repeatedly leaves roughly a second between
// gestures, comfortably more than one render, and this must land inside
// that gap rather than under their next swipe.
#if INPUT_DEBUG
// ------------------------------------------------- Phasen-Uhr
//
// "Meistens flutscht es, aber manchmal haengt es sekundenlang" ist mit einer
// Latenz-Spur allein nicht zu klaeren: die zeigt, dass zwischen zwei Marken
// Zeit vergangen ist, nicht WORIN. Diese Schleife ist einfaedig, also blockiert
// in so einem Moment genau ein Aufruf alles andere mit - Touch, Rendern, MQTT.
//
// Deshalb wird jeder Schritt in loop() gestoppt und pro Schritt der schlimmste
// je gesehene Fall behalten, samt Zeitpunkt. Nach einem Haenger sagt
// GET /api/debug dann direkt, welcher Aufruf es war, statt dass man raten muss.
struct PhaseStat {
  const char *name;
  uint32_t worstMs;
  uint32_t worstAtMs;
  uint32_t calls;
};
static const int PHASE_MAX = 16;
static PhaseStat phaseStats[PHASE_MAX];
static int phaseCount = 0;
static uint32_t worstLoopMs = 0;
static uint32_t worstLoopAtMs = 0;

static void phaseRecord(const char *name, uint32_t ms) {
  for (int i = 0; i < phaseCount; i++) {
    if (phaseStats[i].name != name) continue;
    phaseStats[i].calls++;
    if (ms > phaseStats[i].worstMs) {
      phaseStats[i].worstMs = ms;
      phaseStats[i].worstAtMs = millis();
    }
    return;
  }
  if (phaseCount >= PHASE_MAX) return;
  phaseStats[phaseCount].name = name;
  phaseStats[phaseCount].worstMs = ms;
  phaseStats[phaseCount].worstAtMs = millis();
  phaseStats[phaseCount].calls = 1;
  phaseCount++;
}
#define PHASE(nm, stmt) do { const uint32_t _p0 = millis(); stmt; phaseRecord(nm, millis() - _p0); } while (0)
#else
#define PHASE(nm, stmt) do { stmt; } while (0)
#endif

#if INPUT_DEBUG
// ------------------------------------------------- Latenz-Spur
//
// Wo geht die Zeit zwischen einer Rastung und dem bewegten Zeiger hin? Von
// aussen ist das nicht zu messen: jede Messung von einem anderen Rechner
// enthaelt den Weg dorthin, und ein serieller Monitor setzt dieses Board beim
// Anstecken zurueck (USB_UART_CHIP_RESET). Also stempelt das Geraet selbst,
// und /api/debug gibt die Spur heraus.
//
// Vier Marken pro Rundlauf:
//   knob  eine Rastung wurde erkannt und zugestellt
//   pub   die MQTT-Nachricht ist rausgegangen
//   rx    ein abonnierter Wert ist angekommen
//   rnd   der Bildaufbau ist fertig
// Die Abstaende dazwischen sagen, welcher Abschnitt teuer ist.
struct LatEvent {
  uint32_t atMs;
  char tag[6];
  char info[14];
};
static const int LAT_LOG_SIZE = 32;
static LatEvent latLog[LAT_LOG_SIZE];
static uint32_t latWriteIndex = 0;

static void latMark(const char *tag, const char *info) {
  LatEvent &e = latLog[latWriteIndex % LAT_LOG_SIZE];
  e.atMs = millis();
  snprintf(e.tag, sizeof(e.tag), "%s", tag ? tag : "");
  snprintf(e.info, sizeof(e.info), "%s", info ? info : "");
  latWriteIndex++;
}

// Fremdtext, der in das Debug-JSON eingesetzt wird, muss escaped werden -
// und "fremd" heisst hier: eine MQTT-Nutzlast. Bis 2026-08-26 fiel das nicht
// auf, weil dieses Geraet nur Werte wie "0", "1" oder "+10" trug. Der erste
// JSON-Payload (pkw/tele/doorman, Lock-Screen) brachte Anfuehrungszeichen
// mit, und die 14 Zeichen, die latMark speichert, schnitten mitten hinein:
//
//   [1114801,"rx","{"locked":tru"]
//
// Danach war GET /api/debug fuer jeden Parser kaputt - ausgerechnet die
// Flaeche, ueber die dieses Board diagnostiziert wird, weil sein serieller
// Monitor es beim Anstecken zurücksetzt. Bewusst nur die sechs Zeichen, die
// RFC 8259 zwingend verlangt: mehr braucht es fuer diese Quellen nicht, und
// weniger ist kaputt.
static String jsonEscape(const String &roh) {
  String out;
  out.reserve(roh.length() + 8);
  for (size_t i = 0; i < roh.length(); i++) {
    const char c = roh[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if ((uint8_t)c < 0x20) {
          char u[7];
          snprintf(u, sizeof(u), "\\u%04x", (unsigned)(uint8_t)c);
          out += u;
        } else {
          out += c;
        }
    }
  }
  return out;
}
#else
static inline void latMark(const char *, const char *) {}
#endif

// ------------------------------------------------------ display blanking
//
// The screen turns off - backlight included - after a configured stretch
// with no *human* input. See DeviceSettings.h for why MQTT traffic does
// not count and why the setting lives on the device rather than in the
// project.
//
// The first input afterwards only wakes the screen. It does not press the
// button it happens to land on: this device controls heating and air
// conditioning, and reaching for a dark panel to see what it says must not
// switch something. That is the same rule the reserved setup hold follows
// from the other direction - a hold is unambiguous, a stab in the dark is
// not.
static bool displayIsOff = false;
static uint32_t lastHumanInputMs = 0;
static uint32_t displayOffAfterMs = 0;  // 0 = never, cached from NVS

// The screen this device comes up on and returns to when it goes dark, held
// as the project's own screen *id* and resolved against whatever project is
// actually loaded. See DeviceSettings.h for why an id and not an index: the
// whole value of the feature is that the panel is never found sitting on a
// screen where a mistaken touch matters, and an index that a redeploy
// quietly repoints would deliver exactly that.
static String idleScreenId;  // «On wake»; empty = Last screen, cached from NVS
// The night screen (designer docs/2026-12-06-night-screen.md): «Then», empty
// for Display off, and «Idle brightness», cached from NVS with the timer.
static String nightScreenId;
static uint8_t idleBrightness = DeviceSettings::DEFAULT_IDLE_BRIGHTNESS;
// Awake, night, saver or dark: idlestate::IdleState decides, the functions
// below carry it out. While the saver shows, displayIsOff is set with the
// panel lit, so nothing of the project draws over it.
static idlestate::IdleState idleState;
static bool saverShown = false;
static uint32_t saverStep = 0, saverMovedMs = 0;
// ?set=saver=<s>: the saver's 24 h shortened, for hil/night-screen.js.
static uint32_t saverAfterMs = 24UL * 3600UL * 1000UL;

// -1 when nothing is configured, no project is loaded, or the saved id is
// not in this project. Every caller treats -1 as "leave the screen alone",
// which is what the device did before this existed - an id the installed
// project does not have is not a reason to guess at a substitute.
static int resolveScreenIndex(const String &id) {
  if (id.isEmpty()) return -1;
  if (!projectLoader.isLoaded()) return -1;
  const ProjectConfig &project = projectLoader.getProject();
  for (size_t i = 0; i < project.screens.size(); i++) {
    if (project.screens[i].id == id) return (int)i;
  }
  return -1;
}
static int resolveIdleScreenIndex() { return resolveScreenIndex(idleScreenId); }

static idlestate::Config idleConfig() {
  idlestate::Config c;
  c.idleAfterMs = displayOffAfterMs;
  c.nightIndex = resolveScreenIndex(nightScreenId);
  c.wakeIndex = resolveIdleScreenIndex();
  c.amoled = BOARD_AMOLED;
  c.saverAfterMs = saverAfterMs;
  return c;
}

// The screen list the Device tab's dropdown is built from, served by both
// web servers. ArduinoJson rather than hand-built strings because screen
// names are free text from the designer and a quote in one would otherwise
// produce a broken document.
static String buildScreenListJson() {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  if (projectLoader.isLoaded()) {
    const ProjectConfig &project = projectLoader.getProject();
    for (const auto &screen : project.screens) {
      JsonObject o = arr.add<JsonObject>();
      o["id"] = screen.id;
      o["name"] = screen.name;
    }
  }
  String out;
  serializeJson(doc, out);
  return out;
}

// WiFi-Stromsparen: aus, solange jemand hinschaut.
//
// Der ESP32 startet mit WIFI_PS_MIN_MODEM. Das Funkmodul schlaeft dann
// zwischen den Beacons des Routers und holt eingehende Pakete erst beim
// naechsten Aufwachen ab. Ausgehend stoert das nicht - eine Knopfdrehung geht
// sofort raus - aber die Antwort mit dem neuen Wert wartet, und das ist genau
// die Verzoegerung, die man beim Drehen als Zaehigkeit spuert.
//
// Gemessen am 2026-08-24 ueber HTTP: das Panel antwortete in 0,76-1,83s bei
// starker Streuung, der Pi im selben Netz und auf demselben Weg in 0,012-0,019s.
// Der Node-RED-Anteil des Rundlaufs betrug 11ms - die Zeit ging also
// vollstaendig im schlafenden Funkmodul verloren.
//
// Dauerhaft aus, nicht nur waehrend die Anzeige an ist. Die Kopplung an das
// Display war der erste Versuch und ist am 2026-08-24 gemessen durchgefallen:
// bei dunklem Schirm antwortete das Geraet in 0,5-6,4s und lief mehrfach in
// einen 8s-Timeout, also SCHLECHTER als der Werksstandard. WiFi.setSleep(true)
// bildet in diesem Arduino-Core nicht auf WIFI_PS_MIN_MODEM ab, sondern auf
// den aggressiveren Modus, der ueber mehrere Beacon-Zyklen durchschlaeft.
//
// Und das Display ist die meiste Zeit dunkel - genau dann muessen Deploy und
// Geraeteerkennung des Designers das Panel aber erreichen. Ein Panel, das im
// Ruhezustand acht Sekunden schweigt, ist keins.
//
// Der Preis sind grob 20-40mA Ruhestrom. Zum Vergleich: die Anzeige zieht mit
// Hintergrundbeleuchtung rund 150mA, ohne rund 80mA.
//
// Seit 2026-11-28 setzt es WiFiSupervisor (WiFiSupervisor.h) bei jedem
// Verbindungsaufbau aus, wie auf den anderen Boards.

static void wakeDisplay() {
  lastHumanInputMs = millis();
  if (!displayIsOff) return;
  displayIsOff = false;
  boardPanelLit(true);
  // At the level a dim command set, full until one did.
  boardPanelBrightness(naming.level());
  naming.displayChanged(true);
  // Repaint before the backlight would reveal a stale frame - the panel
  // keeps whatever it last received, and that is the screen from before it
  // went dark, which may be minutes old.
  if (settingsOpen) drawSettings();
  else renderScreenIndex(currentScreenIndex);
  Serial.println("[display] woke");
}

static void blankDisplay() {
  if (displayIsOff) return;
  displayIsOff = true;
  boardPanelLit(false);
  naming.displayChanged(false);
  Serial.println("[display] off");
  // Dark, every guarded control locks (E2).
  guards.clear();
  // The settings close without saving (the spec's edge cases); with no
  // project they stay, on their main page - there is nothing to go back to.
  if (settingsOpen) settingsClose("display off");
  // Where it wakes is the wake's business («On wake», or the screen it was
  // on): the screen stays as it is while dark.
}

static const char *idleStateName() {
  switch (idleState.state()) {
    case idlestate::State::Night: return "night";
    case idlestate::State::Saver: return "saver";
    case idlestate::State::Dark: return "dark";
    default: return "awake";
  }
}

// What the state machine decided, done.
static void applyIdleStep(const idlestate::Step &s) {
  using idlestate::Kind;
  switch (s.kind) {
    case Kind::ShowNight:
      // As going dark: guards lock, the settings close unsaved; then the
      // night screen, lit at the idle brightness.
      guards.clear();
      if (settingsOpen) settingsClose("night screen");
      if (displayIsOff) {
        displayIsOff = false;
        boardPanelLit(true);
        naming.displayChanged(true);
      }
      boardPanelBrightness(idleBrightness);
      openPopup = -1;
      if (s.screen >= 0) renderScreenIndex(s.screen);
      naming.idleChanged(true);
      Serial.printf("[display] night screen %d\n", s.screen);
      break;
    case Kind::ShowSaver:
      // Lit, but nothing of the project: displayIsOff keeps it from drawing.
      guards.clear();
      if (settingsOpen) settingsClose("screen saver");
      displayIsOff = true;
      saverShown = true;
      // The state says on (decision 8), not idle: what is shown is no screen of the project.
      if (naming.idle()) naming.idleChanged(false);
      saverStep = 0;
      saverMovedMs = millis();
      displayAdapter.showSaver(saverStep);
      Serial.println("[display] screen saver");
      break;
    case Kind::GoDark:
      if (naming.idle()) naming.idleChanged(false);
      if (saverShown) {
        saverShown = false;
        displayIsOff = false;  // so blankDisplay darkens the panel
      }
      blankDisplay();
      break;
    case Kind::Wake:
      if (naming.idle()) naming.idleChanged(false);
      openPopup = -1;
      if (s.fromDark) {
        // The panel was dark: lit at the kept level, on the wake screen.
        if (s.screen >= 0) currentScreenIndex = s.screen;
        wakeDisplay();
      } else {
        // From the night screen or the saver: lit all along.
        saverShown = false;
        displayIsOff = false;
        lastHumanInputMs = millis();
        boardPanelBrightness(naming.level());
        renderScreenIndex(s.screen >= 0 ? s.screen : currentScreenIndex);
        Serial.println("[display] woke from the night screen");
      }
      break;
    default:
      break;
  }
}

// Asleep: dark, the night screen or the saver - a touch there only wakes.
static bool idleAsleep() { return idleState.state() != idlestate::State::Awake; }
static void idleWakeByTouch() { applyIdleStep(idleState.touch(millis(), currentScreenIndex)); }

static void updateDisplayBlanking() {
  idleState.touchedAt(lastHumanInputMs);
  applyIdleStep(idleState.tick(millis(), currentScreenIndex));
  // The saver moves on every minute.
  if (saverShown && millis() - saverMovedMs >= 60000) {
    saverMovedMs = millis();
    displayAdapter.showSaver(++saverStep);
  }
}

// Re-read what the Device tab just saved, so it takes effect without a
// restart - someone who sets a timeout wants to watch it work, and a
// setting that needs a reboot invites power-cycling a device that is
// running fine. Registered with both web servers, because either can be
// the one serving the form (see DeviceSettingsHTML.h).
//
// Deliberately does not jump to a newly chosen idle screen. The person
// saving this is looking at a browser, not at the panel; moving the device
// under them would be a surprise, and the next blank puts it there anyway.
static void applyDeviceSettings() {
  displayOffAfterMs = DeviceSettings::displayOffAfterSeconds() * 1000UL;
  idleScreenId = DeviceSettings::idleScreenId();
  nightScreenId = DeviceSettings::nightScreenId();
  idleBrightness = DeviceSettings::idleBrightness();
  idleState.configure(idleConfig());
  lastHumanInputMs = millis();
  applyIdleStep(idleState.displayOn(millis(), currentScreenIndex));
  wakeDisplay();
  Serial.printf("[display] blanking now after %us, idle screen \"%s\" (index %d)\n",
                (unsigned)(displayOffAfterMs / 1000), idleScreenId.c_str(),
                resolveIdleScreenIndex());
}

static const uint32_t PRERENDER_IDLE_MS = 400;
static uint32_t lastTouchActivityMs = 0;

static void prerenderNeighbours() {
  if (dragActive || dragAnimating || touchDown || openPopup >= 0) return;
  if (!projectLoader.isLoaded() || screenRenderer == nullptr) return;
  if (!canvasPresenter.canTransition()) return;
  if (millis() - lastTouchActivityMs < PRERENDER_IDLE_MS) return;

  // The screens a swipe here leads to (designer device contract 2.10), the
  // row's before the one below and above: two spares, so a third is drawn
  // when its swipe starts.
  const ProjectConfig &project = projectLoader.getProject();
  int wanted[2] = {-1, -1};
  int n = 0;
  for (screengraph::Edge side : {screengraph::Edge::Right, screengraph::Edge::Left, screengraph::Edge::Down, screengraph::Edge::Up}) {
    if (n == 2) break;
    if (!screengraphproject::swipeLeadsToNeighbour(project, currentScreenIndex, screengraph::swipeFor(side))) continue;
    const int target = screengraphproject::neighbourIndex(project, currentScreenIndex, side);
    if (target >= 0 && target != currentScreenIndex) wanted[n++] = target;
  }
  for (int i = 0; i < n; i++) {
    if (canvasPresenter.slotHolding(wanted[i]) >= 0) continue;
    renderIntoSlot(canvasPresenter.slotToRenderInto(wanted[i]), wanted[i]);
    return;  // one per pass
  }
}

static void tryStartDrag(int dx, int dy) {
  dragDecided = true;
  // The screen slides as its still picture.
  energyLiftDots();
  // A swipe on an open popup closes it at release; it never pages.
  if (openPopup >= 0) return;
  if (!canvasPresenter.canTransition() || screenRenderer == nullptr) return;
  if (!projectLoader.isLoaded()) return;
  const ProjectConfig &project = projectLoader.getProject();
  const int count = (int)project.screens.size();
  if (count < 2) return;

  const bool horizontal = abs(dx) > abs(dy);
  const char *id;
  if (horizontal) id = dx > 0 ? "swipe-right" : "swipe-left";
  else id = dy > 0 ? "swipe-down" : "swipe-up";

  // Follows exactly where the swipe leads to the neighbour it pulls in -
  // where the pull tab stands (designer device contract 2.10). Anything
  // else, a wrap from the row's last page among it, is the release's.
  if (!screengraphproject::swipeLeadsToNeighbour(project, currentScreenIndex, String(id))) return;
  screengraph::Edge side;
  screengraph::sideOfSwipe(id, side);

  // The incoming screen enters from the edge the finger is heading toward,
  // regardless of *which* screen it is. A project that binds swipe-left to
  // previous-screen still sees it come in from the right, because that is
  // where the finger is pulling from - the motion follows the hand, not the
  // index arithmetic.
  const int16_t base = (int16_t)((horizontal ? (dx > 0 ? -1 : 1) : (dy > 0 ? -1 : 1)) * SCREEN_SIZE);

  const int target = screengraphproject::neighbourIndex(project, currentScreenIndex, side);
  if (target < 0 || target == currentScreenIndex) return;

  // Usually already there, rendered while the device was idle - which is the
  // whole point. Rendering here blocks the loop for as long as a screen
  // takes, and the panel is not read at all meanwhile, so the rest of the
  // gesture is lost.
  const uint32_t stallStart = millis();
  int slot = canvasPresenter.slotHolding(target);
  if (slot < 0) {
    slot = canvasPresenter.slotToRenderInto(target);
    if (!renderIntoSlot(slot, target)) return;
  }
#if INPUT_DEBUG
  lastStartStallMs = millis() - stallStart;
  if (lastStartStallMs > worstStartStallMs) worstStartStallMs = lastStartStallMs;
#endif

  dragTargetIndex = target;
  dragHorizontal = horizontal;
  dragTravel = -base;
  canvasPresenter.beginTransition(slot, horizontal ? base : 0, horizontal ? 0 : base);
  dragActive = true;
#if INPUT_DEBUG
  gestureDragStarted = true;
#endif
  applyDragOffset(0);
}

// Runs the settle after the finger lifts - to the destination if the drag
// earned it, back to the start if not. Hand-rolled rather than an lv_anim
// because it finishes by calling renderScreenIndex, which pumps LVGL: doing
// that from an animation's ready callback would re-enter lv_timer_handler.
// Watches for the exact symptom reported from hardware on 2026-08-22: the
// screen left sitting part-way across once a swipe has finished. Anything
// other than dead centre while no transition is running is that fault, so it
// is recorded rather than reasoned about - a state that only lasts a frame
// and one that persists look identical in a screenshot, and completely
// different here.
#if INPUT_DEBUG
static uint32_t offCentreTicks = 0;
static int16_t offCentreLastX = 0, offCentreLastY = 0;
static uint32_t offCentreRunStartMs = 0;
static uint32_t offCentreLongestMs = 0;
#endif

static void watchForOffCentre() {
#if INPUT_DEBUG
  if (dragActive || dragAnimating) {
    offCentreRunStartMs = 0;
    return;
  }
  const int16_t x = canvasPresenter.imageX();
  const int16_t y = canvasPresenter.imageY();
  if (x == 0 && y == 0) {
    offCentreRunStartMs = 0;
    return;
  }
  offCentreTicks++;
  offCentreLastX = x;
  offCentreLastY = y;
  const uint32_t now = millis();
  if (offCentreRunStartMs == 0) offCentreRunStartMs = now;
  const uint32_t runMs = now - offCentreRunStartMs;
  if (runMs > offCentreLongestMs) offCentreLongestMs = runMs;
#endif
}

static void updateDragAnimation() {
  if (!dragAnimating) return;
  const uint32_t elapsed = millis() - dragAnimStartMs;
  if (elapsed < DRAG_SETTLE_MS) {
    // Ease-out: fast away from the finger, gentle into place. Integer math
    // in thousandths - no float, and no overflow at these magnitudes.
    const int32_t t = (int32_t)((elapsed * 1000) / DRAG_SETTLE_MS);
    const int32_t e = 1000 - ((1000 - t) * (1000 - t)) / 1000;
    applyDragOffset(dragAnimFrom + (int)(((int32_t)(dragAnimTo - dragAnimFrom) * e) / 1000));
    return;
  }
  applyDragOffset(dragAnimTo);
  dragAnimating = false;
  // Everything from here to endTransition runs with the display frozen -
  // nothing pumps LVGL in between - so it must be short. Copying the pixels
  // the transition canvas already holds is ~10ms; re-rendering that screen,
  // which is what this did first, is however long the project takes, and on
  // a real one that was 181ms of the screen sitting visibly part-way across
  // at the end of every swipe. Reported from hardware, and the reason the
  // first fix for "not centred" was not enough: the position was right, the
  // display was just still showing the pose from before it was set.
  const uint32_t stallStart = millis();
  if (dragAnimCommits && canvasPresenter.adoptTransitionCanvas()) {
    currentScreenIndex = dragTargetIndex;
  }
  canvasPresenter.endTransition();
#if INPUT_DEBUG
  lastCommitStallMs = millis() - stallStart;
  if (lastCommitStallMs > worstCommitStallMs) worstCommitStallMs = lastCommitStallMs;
#endif
  dragActive = false;
}

// Works from sampleTouch()'s cached reading, never from boardTouchRead() - see
// its comment for why a second read would find nothing.
// Was ein Antippen trifft - und was es dann ausloest.
//
// Bis hierher konnte dieses Geraet nur Wischen und Knopfdrehen: die einzige
// Erwaehnung von SoftwareButton in dieser Datei war ein Kommentar "(later)".
// Switch und SoftwareButton wurden also gezeichnet und zeigten sogar ihren
// Zustand richtig an - der kommt ueber MQTT - aber ein Tipp darauf verpuffte.
//
// Gesucht wird in Zeichenreihenfolge, und zwar durch den ganzen Baum -
// ColorScreenRenderer::hitTestTappable() macht das, weil dort schon steht,
// welches Panel eines tab-control sichtbar ist und um wieviel dessen Kinder
// verschoben gezeichnet werden.
//
// Bis 2026-08-27 lief hier eine eigene Schleife nur ueber screen.objects.
// Das war als bekannte Luecke stehengelassen worden ("ungetestet zu bauen
// hiesse, einen Fehler einzubauen, den heute niemand bemerkt"), weil kein
// Projekt einen Switch in einem Panel hatte. Die Luefterseite im Fahrzeug
// hat vier davon: Ein-/Auszug und Deckel liegen in den Panels, der
// Modusschalter darueber auf der obersten Ebene. Genau das war das
// Krankheitsbild - der obere Schalter ging, die vier darunter nicht, und
// nichts deutete darauf hin, dass die Verschachtelung der Unterschied war.
static void presentKeyboard() {
  screenRenderer->renderKeyboard(keyboardState, keyboardField, keyboardFrame);
  presentCanvas();
}

static void openKeyboard(const ScreenObject &field) {
  keyboard::Layout layout = keyboard::Layout::EnUS;
  keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), layout);
  keyboardField = field;
  keyboardState = keyboard::State();
  keyboardState.layout = layout;
  if (field.properties.keyboard == "digits") keyboardState.layer = keyboard::Layer::Symbols;
  keyboardState.bounds = textfield::bounds(field.properties.minLength, field.properties.maxLength);
  String shown = screenRenderer->askedValueFor(field.properties.topic);
  if (shown.isEmpty() && projectLoader.hasTopicValue(field.properties.topic)) shown = projectLoader.getTopicValue(field.properties.topic);
  keyboardState.text = textfield::clampText(shown.c_str(), keyboardState.bounds.maxLength);
  const ProjectConfig &project = projectLoader.getProject();
  keyboardFrame = keyboard::frameFor(project.screenWidth, project.screenHeight, true);
  keyboardOpen = true;
  canvasPresenter.invalidateSlots();
  presentKeyboard();
}

// OK sends the text as it is, not retained, and the field shows it until
// its topic answers (the asked value, levelAskedTopic) - as on the 4.3B.
static String levelAskedTopic;
static void closeKeyboard(bool send) {
  keyboardOpen = false;
  if (send) {
    const String text(keyboardState.text.c_str());
    writeProjectTopic(keyboardField.properties.writeTopic, text);
    levelAskedTopic = keyboardField.properties.topic;
    screenRenderer->setAskedValue(levelAskedTopic, text);
    Serial.printf("[tap] text field \"%s\" -> %s = %s\n", keyboardField.id.c_str(),
                  keyboardField.properties.writeTopic.c_str(), text.c_str());
  }
  canvasPresenter.invalidateSlots();
  renderScreenIndex(currentScreenIndex);
}

static void keyboardTouch(int16_t x, int16_t y) {
  const std::vector<keyboard::KeyRect> keys = keyboard::layoutKeys(
      keyboardState, keyboardFrame.keysX, keyboardFrame.keysY, keyboardFrame.keysW, keyboardFrame.keysH, keyboardFrame.gap);
  const keyboard::Key *key = keyboard::keyAt(keys, x, y);
  if (key == nullptr) return;
  const keyboard::Outcome outcome = keyboard::press(keyboardState, *key);
  if (outcome == keyboard::Outcome::Send) closeKeyboard(true);
  else if (outcome == keyboard::Outcome::Cancel) closeKeyboard(false);
  else presentKeyboard();
}

static void presentPicker() {
  screenRenderer->renderTimePicker(pickerState, pickerField, pickerFrame);
  presentCanvas();
}

static void openPicker(const ScreenObject &field) {
  pickerField = field;
  String shown = screenRenderer->askedValueFor(field.properties.topic);
  if (shown.isEmpty() && projectLoader.hasTopicValue(field.properties.topic)) shown = projectLoader.getTopicValue(field.properties.topic);
  timefield::TimeOfDay t;
  const bool known = timefield::parse(shown.c_str(), t);
  pickerState = timepicker::open(known ? &t : nullptr, field.properties.minuteStep);
  const ProjectConfig &project = projectLoader.getProject();
  pickerFrame = timepicker::frameFor(project.screenWidth, project.screenHeight, true, timepicker::Style::Wheels);
  pickerOpen = true;
  pickerWheel = nullptr;
  canvasPresenter.invalidateSlots();
  presentPicker();
}

static void closePicker(bool send) {
  pickerOpen = false;
  pickerWheel = nullptr;
  if (send) {
    const String payload(timefield::payload(timepicker::value(pickerState)).c_str());
    writeProjectTopic(pickerField.properties.writeTopic, payload);
    levelAskedTopic = pickerField.properties.topic;
    screenRenderer->setAskedValue(levelAskedTopic, payload);
    Serial.printf("[tap] time field \"%s\" -> %s = %s\n", pickerField.id.c_str(),
                  pickerField.properties.writeTopic.c_str(), payload.c_str());
  }
  canvasPresenter.invalidateSlots();
  renderScreenIndex(currentScreenIndex);
}

// As on the 4.3B: a wheel follows the finger, OK and Cancel act on the press.
static void pickerTouch(int16_t x, int16_t y, bool down, bool fresh) {
  const uint32_t now = millis();
  if (down && fresh) {
    const timepicker::Part part = timepicker::partAt(pickerFrame, x, y);
    if (part == timepicker::Part::Ok) return closePicker(true);
    if (part == timepicker::Part::Cancel) return closePicker(false);
    pickerWheel = part == timepicker::Part::Hour ? &pickerState.hour : part == timepicker::Part::Minute ? &pickerState.minute : nullptr;
    pickerStartY = pickerLastY = y;
    pickerMoved = false;
    pickerSamples = 0;
  }
  if (pickerWheel == nullptr) return;
  if (down) {
    if (abs(y - pickerStartY) >= 4) pickerMoved = true;
    const int16_t dy = y - pickerLastY;
    pickerLastY = y;
    const int slot = pickerSamples % 6;
    pickerSampleY[slot] = y;
    pickerSampleMs[slot] = now;
    pickerSamples++;
    if (dy != 0 && pickerMoved) {
      timepicker::drag(*pickerWheel, dy, pickerFrame.itemH);
      presentPicker();
    }
    return;
  }
  if (!pickerMoved) {
    const timepicker::Rect &r = pickerWheel == &pickerState.hour ? pickerFrame.hour : pickerFrame.minute;
    const int k = timepicker::neighbourAt(r, pickerFrame.itemH, pickerStartY);
    if (k != 0) timepicker::nudge(*pickerWheel, k, pickerFrame.itemH, now);
  } else {
    float velocity = 0;
    if (pickerSamples >= 2) {
      const int newest = (pickerSamples - 1) % 6;
      const int oldest = pickerSamples > 6 ? pickerSamples % 6 : 0;
      const uint32_t dt = pickerSampleMs[newest] - pickerSampleMs[oldest];
      if (dt > 0) velocity = (float)(pickerSampleY[newest] - pickerSampleY[oldest]) / (float)dt;
    }
    timepicker::release(*pickerWheel, velocity, pickerFrame.itemH, now);
  }
  pickerWheel = nullptr;
}

static bool dispatchTapAt(int16_t x, int16_t y) {
  if (!projectLoader.isLoaded()) return false;
  if (screenRenderer == nullptr) return false;

  // Absolute Ecke des Treffers: bei einem Objekt in einem Panel ist das
  // NICHT treffer->x/y, und die Segmentrechnung weiter unten haengt daran.
  int16_t objX = 0;
  int16_t objY = 0;
  const ScreenObject *treffer = screenRenderer->hitTestTappable(activeScreen(), x, y, objX, objY);
  if (treffer == nullptr) return false;
  // A guarded control switches only while its cover waits; each change tops
  // the wait up (designer docs/2026-11-15-guard.md, decision 13).
  if (treffer->guard.on) {
    if (!guards.unlocked(treffer->id)) return false;
    guards.changed(treffer->id, millis());
  }

  // A node of an energy diagram with an action (contract 2.8): the hit test
  // only lets a diagram catch a tap on one. As on the 4.3B.
  if (treffer->type == "energy-diagram") {
    // Its own switch first, as on the 4.3B (designer docs/2026-11-11-energy-mode-switch.md).
    const int asked = screenRenderer->energySwitchAt(*treffer, x - objX, y - objY);
    if (asked != 0) {
      Serial.printf("[tap] energy diagram \"%s\" shows %s\n", treffer->id.c_str(), asked == 2 ? "sankey" : "flow");
      if (screenRenderer->energyShowMode(*treffer, asked == 2) &&
          screenRenderer->renderScreenRegion(activeScreen(), objX, objY, treffer->width, treffer->height))
        canvasPresenter.presentRegion(objX, objY, objX + treffer->width - 1, objY + treffer->height - 1);
      return true;
    }
    const ButtonAction *action = screenRenderer->energyActionAt(*treffer, x - objX, y - objY);
    if (action == nullptr) return false;
    Serial.printf("[tap] energy diagram \"%s\" action %s\n", treffer->id.c_str(), action->type.c_str());
    popupOriginKnown = true;
    popupOriginX = x - 20;
    popupOriginY = y - 20;
    popupOriginW = 40;
    popupOriginH = 40;
    const ButtonAction copy = *action;
    dispatchButtonAction(copy);
    popupOriginKnown = false;
    return true;
  }

  if (treffer->type == "button") {
    Serial.printf("[tap] button \"%s\"\n", treffer->id.c_str());
    // Where a popup it opens grows from.
    popupOriginKnown = true;
    popupOriginX = objX;
    popupOriginY = objY;
    popupOriginW = treffer->width;
    popupOriginH = treffer->height;
    dispatchButtonAction(treffer->properties.action);
    popupOriginKnown = false;
    return true;
  }

  if (treffer->type == "time-field") {
    Serial.printf("[tap] time field \"%s\" - picker\n", treffer->id.c_str());
    openPicker(*treffer);
    return true;
  }

  if (treffer->type == "text-field") {
    Serial.printf("[tap] text field \"%s\" - keyboard\n", treffer->id.c_str());
    openKeyboard(*treffer);
    return true;
  }

  // Switch: gleich breite Segmente ueber die Objektbreite, wie sie
  // ColorScreenRenderer::renderSwitch() auch zeichnet. Weicht das hier ab,
  // trifft der Finger ein anderes Segment als das, auf das er zeigt.
  const int anzahl = (int)treffer->properties.states.size();
  if (anzahl <= 0 || treffer->properties.writeTopic.isEmpty()) return false;

  // Which state a tap picks is one rule, in switchshape::stateIndexForTap -
  // the designer's own switchStateIndexForTap, mirrored. In the switch form
  // two states toggle wherever they are hit, more take the slot under the
  // finger (or advance, beside the track); a group takes the segment. Written
  // out here a second time it would drift, and a finger would hit something
  // other than what it points at.
  const int aktiv = screenRenderer == nullptr ? -1 : screenRenderer->getActiveSwitchStateIndex(*treffer);
  // In the object's own coordinates: a Switch inside a panel carries
  // coordinates relative to its tab-control, while the finger is in screen
  // ones. objX is where the hit test found the object, so this is the offset
  // between the two.
  const int lokalX = x - objX + treffer->x;
  const int index = switchshape::stateIndexForTap(*treffer, lokalX, aktiv);
  if (index < 0 || index >= anzahl) return false;

  const String &wert = treffer->properties.states[index].writeValue;
  if (wert.isEmpty()) return false;

  Serial.printf("[tap] Switch \"%s\" Segment %d -> %s = %s\n", treffer->id.c_str(), index,
                treffer->properties.writeTopic.c_str(), wert.c_str());
  // Nicht retained: das ist ein Befehl, kein Zustand. Der Zustand kommt ueber
  // das Lese-Topic zurueck und faerbt das Segment - so zeigt der Schalter,
  // was wirklich passiert ist, statt was er zu tun glaubte.
  writeProjectTopic(treffer->properties.writeTopic, wert);
  return true;
}

// ------------------------------------------- bedienbarer Balken am Finger
//
// Ein level-indicator mit Schreibtopic ist bedienbar
// (docs/2026-09-17-settable-level.md im Designer-Repo). Der Druck setzt den
// Wert unter dem Finger, das Ziehen folgt ihm, das Loslassen schickt, worauf
// er stehen geblieben ist.
//
// Der Finger bewegt den MARKER, nicht die Fuellung (Entscheidung 6c): die
// Fuellung zeigt weiter, was die Anlage meldet, der Marker, was angefordert
// wurde. Sind beide gleich, ist der Befehl angekommen - dieselbe Anzeige, die
// ein Thermostatknopf hat.
//
// Vorher setzte der Finger hier den Istwert lokal. Das sah schneller aus, war
// aber eine Behauptung: es zeigte den Wunsch als Messung. Am Geraet gemerkt
// (2026-09-17: "ich verschiebe den Balken und nicht den Marker").
//
// Der angeforderte Wert lebt im Renderer (setAskedValue) und wird verworfen,
// sobald auf dem Lese-Topic etwas ankommt - dann gilt wieder, was die Anlage
// sagt, auch wenn sie widerspricht.
static String levelDragObjId;
static String levelDragTopic;
static String levelDragWriteTopic;
static std::optional<scaled::WriteFormat> levelDragWriteFormat;
static String levelDragPayload;
// Das Lese-Topic, dessen naechste Nachricht die Anforderung beendet. Getrennt
// von levelDragTopic, weil die Anforderung den Finger ueberlebt. Declared
// with the keyboard above dispatchTapAt, which needs it too.
// Nach dem Loslassen: der Wert, dessen Antwort die Anforderung beendet, und
// bis wann auf sie gewartet wird (endLevelDrag, MQTT-Callback, loop()).
static String levelAwaitValue;
static unsigned long levelAwaitUntilMs = 0;
static const unsigned long LEVEL_AWAIT_MS = 2500;
static unsigned long levelDragLastPublishMs = 0;
// Ein Zug soll nicht dreissig Nachrichten schicken. 100 ms, zehn in der
// Sekunde: naeher kann das Licht dem Finger nicht folgen, und 250 ms wirkten
// auf dem 4.3B wie ein Nachhinken. Pekaway verkraftet das - es legt einen
// Dimmerwert ohnehin erst 200 ms nach dem letzten Befehl ab.
static const unsigned long LEVEL_PUBLISH_MIN_MS = 100;

// Ganze Zahlen ohne Komma, wie der Designer sie schreibt; eine Stufe von 0,5
// braucht die Stelle dahinter.
static String formatLevelPayload(float value) {
  if (fabsf(value - roundf(value)) < 0.001f) return String((long)roundf(value));
  String out = String(value, 2);
  while (out.endsWith("0")) out.remove(out.length() - 1);
  if (out.endsWith(".")) out.remove(out.length() - 1);
  return out;
}

static void applyLevelDragValue(const String &payload, bool force) {
  if (payload.isEmpty()) return;
  const bool changed = payload != levelDragPayload;
  if (changed) {
    levelDragPayload = payload;
    if (screenRenderer != nullptr) {
      // Am Marker-Topic dieses Objekts: dem Sollwert-Topic, wo es eines gibt,
      // sonst dem Lese-Topic (levelAskedTopic).
      screenRenderer->setAskedValue(levelAskedTopic, payload);
      // Andere Bildschirme zeigen dasselbe Objekt - ihre vorgerenderten
      // Nachbarn sind damit veraltet.
      canvasPresenter.invalidateSlots();
      renderScreenIndex(currentScreenIndex);
    }
  }
  const unsigned long now = millis();
  if (!force && now - levelDragLastPublishMs < LEVEL_PUBLISH_MIN_MS) return;
  if (!force && !changed) return;
  levelDragLastPublishMs = now;
  // Nicht retained: ein Befehl, kein Zustand - genau wie beim Switch.
  String gesendet;
  if (levelWritePayload(levelDragWriteFormat, payload, gesendet)) writeProjectTopic(levelDragWriteTopic, gesendet);
}

// Faengt dieser Druck einen bedienbaren Balken? Dann gehoert ihm die Geste,
// und das Blaettern faengt nicht an (Entscheidung 8).
static bool beginLevelDrag(int16_t x, int16_t y) {
  levelDragObjId = "";
  levelDragTopic = "";
  levelDragWriteTopic = "";
  levelDragPayload = "";
  // Ein neuer Finger: worauf das letzte Loslassen wartete, zaehlt nicht mehr.
  levelAwaitValue = "";
  if (!projectLoader.isLoaded() || screenRenderer == nullptr) return false;

  int16_t objX = 0;
  int16_t objY = 0;
  const ScreenObject *treffer = screenRenderer->hitTestTappable(activeScreen(), x, y, objX, objY);
  if (treffer == nullptr || !ColorScreenRenderer::isSettableLevel(*treffer)) return false;

  levelDragObjId = treffer->id;
  levelDragTopic = treffer->properties.topic;
  levelDragWriteTopic = treffer->properties.writeTopic;
  levelDragWriteFormat = treffer->properties.writeFormat;
  // Die Anforderung endet, wenn die Anlage ueber DIESEN Sollwert spricht - das
  // Sollwert-Topic, wo es eines gibt, sonst das Lese-Topic.
  levelAskedTopic = treffer->properties.setpointTopic.isEmpty() ? treffer->properties.topic
                                                                : treffer->properties.setpointTopic;
  levelDragLastPublishMs = 0;
  Serial.printf("[level] \"%s\" am Finger -> %s\n", treffer->id.c_str(), levelDragWriteTopic.c_str());
  applyLevelDragValue(formatLevelPayload(screenRenderer->settableLevelValueAt(*treffer, x, y, objX, objY)), true);
  return true;
}

static void updateLevelDrag(int16_t x, int16_t y) {
  if (levelDragObjId.isEmpty() || screenRenderer == nullptr) return;
  int16_t objX = 0;
  int16_t objY = 0;
  const ScreenObject *treffer = screenRenderer->hitTestTappable(activeScreen(), x, y, objX, objY);
  // Der Finger darf ueber den Rand hinaus - er setzt dann den Endwert, statt
  // die Kontrolle abzugeben. Deshalb wird der Wert am gemerkten Objekt
  // gerechnet, nicht an dem unter dem Finger.
  if (treffer == nullptr || treffer->id != levelDragObjId) {
    const ScreenObject *held = screenRenderer->findObjectById(activeScreen(), levelDragObjId, objX, objY);
    if (held == nullptr) return;
    applyLevelDragValue(formatLevelPayload(screenRenderer->settableLevelValueAt(*held, x, y, objX, objY)), false);
    return;
  }
  applyLevelDragValue(formatLevelPayload(screenRenderer->settableLevelValueAt(*treffer, x, y, objX, objY)), false);
}

// Loslassen: was stehen geblieben ist, geht raus - auch wenn die Sammelzeit
// es gerade schon geschickt hat (Entscheidung 3).
static void endLevelDrag() {
  if (levelDragObjId.isEmpty()) return;
  if (!levelDragPayload.isEmpty() && !levelDragWriteTopic.isEmpty()) {
    String gesendet;
    if (levelWritePayload(levelDragWriteFormat, levelDragPayload, gesendet)) writeProjectTopic(levelDragWriteTopic, gesendet);
    Serial.printf("[level] losgelassen auf %s = %s\n", levelDragWriteTopic.c_str(), levelDragPayload.c_str());
    levelAwaitValue = levelDragPayload;
    levelAwaitUntilMs = millis() + LEVEL_AWAIT_MS;
  }
  levelDragObjId = "";
  // Schon beantwortet, waehrend der Finger ruhte: eine Bruecke meldet nur
  // Aenderungen, eine zweite Antwort kommt also nicht - jetzt beenden statt
  // nach der Wartezeit.
  const String gemeldet = projectLoader.getTopicValue(levelAskedTopic);
  if (!levelAwaitValue.isEmpty() && !levelAskedTopic.isEmpty() && !gemeldet.isEmpty() &&
      screenRenderer != nullptr && fabsf(gemeldet.toFloat() - levelAwaitValue.toFloat()) <= 0.001f) {
    levelAwaitValue = "";
    screenRenderer->clearAskedValue();
    levelAskedTopic = "";
    canvasPresenter.invalidateSlots();
    renderScreenIndex(currentScreenIndex);
  }
}

// Eine Raste am Ring (oder eine Taste mit "adjust-level"): der Regler geht
// eine Stufe weiter, und geschrieben wird der absolute Wert - wie beim
// Loslassen eines Fingers, nur ohne Zug. Gezaehlt wird vom Wert, den der
// Regler zeigt: dem angeforderten, solange einer gilt, sonst dem gemeldeten.
// Sonst ginge beim schnellen Drehen jede Raste vom selben alten Wert aus, und
// Rasten gingen verloren. Am Ende des Bereichs passiert nichts, und ohne
// bekannten Wert auch nicht.
//
// `steps` Rasten auf einmal: was beim schnellen Drehen auflief, waehrend der
// Screen gezeichnet wurde. Sie werden ein Sprung, ein Bild, ein Write - eine
// Raste kostet 70-100 ms Zeichnen, und einzeln abgearbeitet hinkte der Regler
// dem Ring hinterher (2026-10-04, am Geraet: "etwas sluggisch").
static void adjustLevel(const ButtonAction &action, int32_t steps) {
  if (screenRenderer == nullptr || !projectLoader.isLoaded()) return;
  // Liegt ein Finger auf einem Regler, gehoert ihm der Wert.
  if (!levelDragObjId.isEmpty()) return;
  const ScreenObject *level = screenRenderer->adjustableLevel(activeScreen(), action.targetObjectId);
  if (level == nullptr || level->properties.writeTopic.isEmpty()) return;

  const String markerTopic =
      level->properties.setpointTopic.isEmpty() ? level->properties.topic : level->properties.setpointTopic;
  String current = screenRenderer->askedValueFor(markerTopic);
  if (current.isEmpty()) current = projectLoader.getTopicValue(markerTopic);
  bool moved = false;
  for (int32_t i = 0; i < steps; i++) {
    float next = 0.0f;
    if (!ColorScreenRenderer::adjustedLevelValue(*level, current, action.direction != "down", next)) break;
    current = formatLevelPayload(next);
    moved = true;
  }
  if (!moved) return;
  const String payload = current;

  levelAskedTopic = markerTopic;
  screenRenderer->setAskedValue(levelAskedTopic, payload);
  canvasPresenter.invalidateSlots();
  renderScreenIndex(currentScreenIndex);
  String gesendet;
  if (levelWritePayload(level->properties.writeFormat, payload, gesendet)) writeProjectTopic(level->properties.writeTopic, gesendet);
  Serial.printf("[level] %d Raste(n) %s -> %s = %s\n", (int)steps, action.direction.c_str(),
                level->properties.writeTopic.c_str(), payload.c_str());
  levelAwaitValue = payload;
  levelAwaitUntilMs = millis() + LEVEL_AWAIT_MS;
}

// The way through the screen graph without a navigator (designer
// docs/2026-10-17-screen-graph.md, decisions 6 and 15; GraphOverlays.h): the
// hints while a swipe is made, and the map on a swipe that ends in a pause.
// A swipe is SWIPE_MIN_DISTANCE at least, so the setup hold - which lets a
// finger drift 40px - is never taken for one; while the map is open that hold
// does not count.
static GraphHints graphHints;
static GraphMapView graphMap;
static const unsigned long MAP_PAUSE_MS = 400;
static const int MAP_STILL_PX = 6;
static int16_t mapStillX = 0, mapStillY = 0;
static unsigned long mapStillMs = 0;
static bool overlaysTriedThisContact = false;
static bool mapTriedThisContact = false;

static void pollTouchGesturesInner() {
  // The picker takes every contact while it is open.
  if (pickerOpen) {
    if (touchIsDown) {
      const bool fresh = !touchDown;
      touchDown = true;
      const bool wasOff = fresh && idleAsleep();
      if (wasOff) idleWakeByTouch();
      else if (fresh) wakeDisplay();
      if (!wasOff) pickerTouch(touchX, touchY, true, fresh);
    } else if (touchDown) {
      touchDown = false;
      pickerTouch(touchX, touchY, false, false);
    }
    return;
  }
  // The keyboard takes every contact while it is open, a key on its press:
  // no swipe, no setup hold, nothing under it.
  if (keyboardOpen) {
    if (touchIsDown && !touchDown) {
      touchDown = true;
      const bool wasOff = idleAsleep();
      if (wasOff) idleWakeByTouch();
      else wakeDisplay();
      if (!wasOff) keyboardTouch(touchX, touchY);
    } else if (!touchIsDown) {
      touchDown = false;
    }
    return;
  }
  if (touchIsDown) {
#if INPUT_DEBUG
    touchSampleCount++;
    gestureSamples++;
    lastTouchSampleX = touchX;
    lastTouchSampleY = touchY;
#endif
    const bool justWentDown = !touchDown;
    if (!touchDown) {
      touchDown = true;
      touchStartX = touchX;
      touchStartY = touchY;
      touchStartMs = millis();
      setupHoldAnchorX = touchX;
      setupHoldAnchorY = touchY;
      setupHoldAnchorMs = touchStartMs;
      dragDecided = false;
      wokeOnThisContact = false;
      setupHoldCountdownShown = false;
      setupHoldLastSecond = -1;
      setupHoldConsumed = false;
      mapStillX = touchX;
      mapStillY = touchY;
      mapStillMs = touchStartMs;
      overlaysTriedThisContact = false;
      mapTriedThisContact = false;
#if INPUT_DEBUG
      gestureSamples = 0;
      gestureDragStarted = false;
      gestureMaxFingers = 0;
      gestureFingerMask = 0;
#endif
    }
    touchLastX = touchX;
    touchLastY = touchY;
    touchLastDownMs = millis();
    lastTouchActivityMs = touchLastDownMs;

    // Human input: keeps the screen alive, and wakes it if it had gone
    // dark. A wake swallows the rest of this contact - see wakeDisplay.
    const bool wasOff = idleAsleep();
    if (wasOff) idleWakeByTouch();
    else wakeDisplay();
    if (!wasOff && justWentDown) {
      // Vor allem anderen: ein bedienbarer Balken nimmt den Druck sofort an,
      // damit ein Tipp auf drei Viertel auch drei Viertel bedeutet.
      // An open popup's close button takes the contact before anything under it.
      const bool onCloseBadge =
          openPopup >= 0 && screenRenderer && screenRenderer->popupCloseBadge().contains(touchX, touchY);
      // A guarded control not unlocked: its cover takes the contact - no
      // tap, no swipe, no map (designer docs/2026-11-15-guard.md, E6).
      int16_t gx = 0, gy = 0;
      const ScreenObject *under =
          !onCloseBadge && screenRenderer ? screenRenderer->hitTestTappable(activeScreen(), touchX, touchY, gx, gy) : nullptr;
      if (under != nullptr && guards.down(*under, activeScreen(), gx, gy, touchX, touchY, millis())) dragDecided = true;
      else if (!onCloseBadge && beginLevelDrag(touchX, touchY)) dragDecided = true;
    }
    if (wasOff) {
      // Marking dragDecided alone was not enough - that only stops the
      // interactive drag from starting, while the release classifier still
      // dispatched a swipe, so the first swipe on a dark screen paged
      // anyway (caught by the HIL suite, 2026-08-23). The contact has to be
      // swallowed at release too, which is what wokeOnThisContact does.
      wokeOnThisContact = true;
      dragDecided = true;
    }

    const int dx = touchX - touchStartX;
    const int dy = touchY - touchStartY;

    // A cover's contact follows the finger up and is nothing else (E6).
    if (guards.fingerActive()) {
      guards.move(touchX, touchY, millis());
      return;
    }

    // The map, while it is open, is the finger's: a pointer over its tiles.
    if (graphMap.isOpen()) {
      graphMap.pointer(touchX, touchY, millis());
      return;
    }
    // A swipe that ends in a pause opens it.
    if (abs(touchX - mapStillX) > MAP_STILL_PX || abs(touchY - mapStillY) > MAP_STILL_PX) {
      mapStillX = touchX;
      mapStillY = touchY;
      mapStillMs = millis();
    }
    if (!mapTriedThisContact && !wokeOnThisContact && levelDragObjId.isEmpty() && openPopup < 0 && !dragAnimating &&
        (abs(dx) >= SWIPE_MIN_DISTANCE || abs(dy) >= SWIPE_MIN_DISTANCE) && millis() - mapStillMs >= MAP_PAUSE_MS &&
        projectLoader.isLoaded()) {
      mapTriedThisContact = true;
      if (dragActive) {
        // The screen goes back where it was, under the map.
        canvasPresenter.endTransition();
        dragActive = false;
      }
      graphHints.hide();
      if (graphMap.open(projectLoader.getProject(), currentScreenIndex, SCREEN_SIZE)) {
        graphMap.pointer(touchX, touchY, millis());
        return;
      }
    }

    // The reserved setup gesture, checked before anything else can claim
    // this contact.
    const int restDx = touchX - setupHoldAnchorX;
    const int restDy = touchY - setupHoldAnchorY;
    if (!setupHoldCountdownShown && (abs(restDx) > SETUP_HOLD_MAX_DRIFT || abs(restDy) > SETUP_HOLD_MAX_DRIFT)) {
      setupHoldAnchorX = touchX;
      setupHoldAnchorY = touchY;
      setupHoldAnchorMs = millis();
    }
    // Only where the project has no button «Open device settings» (decision
    // 7): there a long hold on a dial is just that, with no countdown.
    const bool holdOpensSettings = !projectLoader.isLoaded() || !projectLoader.getProject().opensDeviceSettings;
    if (holdOpensSettings && abs(touchX - setupHoldAnchorX) <= SETUP_HOLD_MAX_DRIFT &&
        abs(touchY - setupHoldAnchorY) <= SETUP_HOLD_MAX_DRIFT) {
      const unsigned long held = millis() - setupHoldAnchorMs;
      if (held >= SETUP_HOLD_MS) {
        setupHoldConsumed = true;
        settingsOpenByHand();
        return;
      }
      if (held >= SETUP_HOLD_FEEDBACK_MS) {
        setupHoldConsumed = true;
        const int secondsLeft = (int)((SETUP_HOLD_MS - held + 999) / 1000);
        if (secondsLeft != setupHoldLastSecond) {
          showSetupHoldCountdown(secondsLeft);
          setupHoldLastSecond = secondsLeft;
          setupHoldCountdownShown = true;
        }
        return;  // nothing else may act on this contact any more
      }
    } else if (setupHoldCountdownShown) {
      // Drifted out of the hold after the countdown had started - treat it
      // as a cancel rather than letting it become a swipe, since the user
      // was told a countdown was running.
      setupHoldConsumed = true;
    }
    // Der Balken hat die Geste: dem Finger folgen und sonst nichts.
    if (!levelDragObjId.isEmpty()) {
      updateLevelDrag(touchX, touchY);
      return;
    }
    // Offered once per gesture, at the first movement worth calling a drag.
    // Once refused - unbound direction, single-screen project, no second
    // canvas - it is not reconsidered, so the decision cannot flip halfway
    // through and start a transition from a stale origin.
    // The hints, once the touch moves as far as a drag starts: never on a
    // tap, never on a popup.
    if (!overlaysTriedThisContact && !wokeOnThisContact && openPopup < 0 && projectLoader.isLoaded() &&
        (abs(dx) >= DRAG_START_PX || abs(dy) >= DRAG_START_PX)) {
      overlaysTriedThisContact = true;
      graphHints.show(projectLoader.getProject(), currentScreenIndex);
    }
    if (graphHints.shown()) graphHints.setTravel(max(abs(dx), abs(dy)));
    if (!dragDecided && !dragAnimating &&
        (abs(dx) >= DRAG_START_PX || abs(dy) >= DRAG_START_PX)) {
      tryStartDrag(dx, dy);
    }
    // Not while the settle is running. This panel latches its last gesture
    // for ~450ms after a lift (see sampleTouch's probe notes), which is
    // longer than the settle - so a phantom touch lands mid-animation, with
    // touchStart taken from its frozen coordinates, and yanks the pair to a
    // raw offset the animation then fights for the rest of its run.
    if (dragActive && !dragAnimating) applyDragOffset(clampDragOffset(dragHorizontal ? dx : dy));
    return;
  }
  if (!touchDown) return;
  // Not-down could be a mid-drag scan gap - only a sustained idle reading
  // is a real release (see RELEASE_DEBOUNCE_MS).
  if (millis() - touchLastDownMs < RELEASE_DEBOUNCE_MS) return;
  touchDown = false;
  graphHints.hide();

  // A cover's contact: lifted before it locked in, the cover goes (a plain
  // tap shows the hint); after, nothing. Never a tap or a swipe.
  if (guards.fingerActive()) {
    guards.up(millis());
    wokeOnThisContact = false;
    return;
  }

  // Lifted over the map: to the lit tile's screen, or - over the current
  // one, or off every tile - nowhere.
  if (graphMap.isOpen()) {
    const int chosen = graphMap.close();
#if INPUT_DEBUG
    touchReleaseCount++;
    lastReleaseVerdict = chosen >= 0 ? "map-jump" : "map-cancel";
#endif
    if (chosen >= 0) renderScreenIndex(chosen);
    return;
  }

  // Ein Zug am Balken ist weder Tipp noch Wisch - er endet hier.
  if (!levelDragObjId.isEmpty()) {
    endLevelDrag();
    return;
  }

  int dx = touchLastX - touchStartX;
  int dy = touchLastY - touchStartY;
  unsigned long duration = touchLastDownMs - touchStartMs;

  // The setup hold owned this contact: cancelled by releasing, or already
  // acted on. Either way nothing downstream may treat it as a tap or a
  // swipe - see SETUP_HOLD_MS.
  // Woke the screen and nothing more - see wokeOnThisContact. Checked
  // before the setup hold, which has its own reason to swallow a contact.
  if (wokeOnThisContact) {
    wokeOnThisContact = false;
    setupHoldConsumed = false;
#if INPUT_DEBUG
    lastReleaseVerdict = "woke-display-only";
#endif
    return;
  }

  if (setupHoldConsumed) {
    setupHoldConsumed = false;
    if (setupHoldCountdownShown) {
      // Put the screen back the way it was; the countdown painted over it.
      setupHoldCountdownShown = false;
      renderScreenIndex(currentScreenIndex);
    }
#if INPUT_DEBUG
    lastReleaseVerdict = "setup-hold-cancelled";
#endif
    return;
  }
#if INPUT_DEBUG
  touchReleaseCount++;
  lastReleaseDx = dx;
  lastReleaseDy = dy;
  lastReleaseDurationMs = duration;
  lastReleaseVerdict = "tap-or-none";
#endif

  // The axis was chosen from the first 12px of movement, which on a real
  // finger is mostly noise: a swipe up that begins with a slight sideways
  // drift looks horizontal at that point and locks the drag to the wrong
  // axis. It then swallows the gesture - the classifier below never runs -
  // so the action actually bound to the swipe never fires. Found on
  // hardware 2026-08-22 as "swipe up no longer opens the screen menu";
  // measured, a 14px sideways start followed by 220px straight up.
  //
  // Judged again here, on the whole gesture, where the intent is
  // unambiguous. The transition is dropped rather than settled: the offset
  // is whatever the wrong axis picked up, a few pixels, so snapping it back
  // is invisible, and it has to be gone before the classifier runs or a
  // paging action from it would be discarded by navigateToScreen.
  if (dragActive && (dragHorizontal ? abs(dy) > abs(dx) : abs(dx) > abs(dy))) {
    canvasPresenter.endTransition();
    dragActive = false;
#if INPUT_DEBUG
    dragAxisAbandoned++;
#endif
  }

  // A followed drag has already done the navigating; all that is left is
  // to settle it one way or the other. It must never also fall through to
  // the classifier below, or the screen would page twice from one gesture.
  if (dragActive) {
    // Measured from the finger, not from dragOffset. The two are the same
    // only while the loop keeps up: rendering the incoming screen blocks it
    // for as long as that project's screen takes (181ms on a real one), and
    // a quick flick delivered during that block would be judged on an offset
    // still sitting near zero and cancelled - the swipe simply doing
    // nothing.
    const int travelled = abs(dragHorizontal ? dx : dy);
    // Guarded by DRAG_START_PX so that jitter over a millisecond - which is
    // arbitrarily fast - cannot page a screen; it has to be movement that
    // was deliberate enough to have started the drag in the first place.
    // Floored at half a normal swipe. The speed rule exists to rescue a fast
    // gesture whose travel was cut short, and pre-rendering the neighbours
    // removed the thing that cut it short - so its job now is only genuinely
    // quick short swipes. At the old floor (the 12px that starts a drag at
    // all) a 14px brush across the glass paged a screen, recorded on
    // hardware in the same run that found the off-axis rule above.
    const bool flicked = travelled >= DRAG_FLICK_PX / 2 &&
                         (unsigned long)(travelled * 1000) >= (unsigned long)FLICK_PX_PER_SECOND * duration;
    const bool commit = travelled >= DRAG_COMMIT_PX ||
                        (duration <= DRAG_FLICK_MS && travelled >= DRAG_FLICK_PX) ||
                        flicked;
    dragAnimFrom = dragOffset;
    dragAnimTo = commit ? dragTravel : 0;
    dragAnimCommits = commit;
    dragAnimStartMs = millis();
    dragAnimating = true;
#if INPUT_DEBUG
    lastReleaseVerdict = commit ? (flicked && travelled < DRAG_COMMIT_PX ? "drag-flick" : "drag-commit")
                                : "drag-cancel";
    lastFlickPxPerSecond = duration > 0 ? (int)((travelled * 1000L) / (long)duration) : 0;
#endif
    return;
  }

  bool isSwipe = duration <= SWIPE_MAX_MS &&
                 (abs(dx) >= SWIPE_MIN_DISTANCE || abs(dy) >= SWIPE_MIN_DISTANCE);

  if (!isSwipe) {
    // A tap on an open popup's close button, or beside the popup, closes it
    // and does nothing else.
    if (openPopup >= 0 && screenRenderer && screenRenderer->popupCloseBadge().contains(touchLastX, touchLastY)) {
      closePopup("close button");
#if INPUT_DEBUG
      lastReleaseVerdict = "tap-close-button";
#endif
      return;
    }
    if (openPopup >= 0 && !projectLoader.getProject().popupFence.contains(touchLastX, touchLastY)) {
      closePopup("tap outside");
#if INPUT_DEBUG
      lastReleaseVerdict = "tap-outside-popup";
#endif
      return;
    }
    // Ausserhalb des Menues: trifft der Tipp ein bedienbares Objekt?
    if (dispatchTapAt(touchLastX, touchLastY)) {
#if INPUT_DEBUG
      lastReleaseVerdict = "tap-object";
#endif
    }
    return;
  }

  const char *buttonId = nullptr;
  if (abs(dx) > abs(dy)) {
    if (abs(dx) >= abs(dy) * SWIPE_AXIS_RATIO) buttonId = dx > 0 ? "swipe-right" : "swipe-left";
  } else {
    if (abs(dy) >= abs(dx) * SWIPE_AXIS_RATIO) buttonId = dy > 0 ? "swipe-down" : "swipe-up";
  }
#if INPUT_DEBUG
  lastReleaseVerdict = buttonId ? buttonId : "off-axis";
#endif
  if (!buttonId) return;

  // Any swipe closes an open popup and does nothing else (designer
  // docs/device-contract.md 2.5).
  if (openPopup >= 0) {
    closePopup("swipe");
    return;
  }
  dispatchInput(buttonId);
}

// One row per released gesture, whichever of the inner function's several
// exits produced it. Wrapping is deliberate: the release path returns from
// half a dozen places (settled drag, tap, off-axis, menu kept open,
// dispatch) and threading a log call through all of them is how one gets
// missed. touchReleaseCount changing is the single reliable "a gesture just
// ended" signal, and lastReleaseVerdict is final by then.
static void pollTouchGesturesRecorded() {
#if INPUT_DEBUG
  const uint32_t releasesBefore = touchReleaseCount;
  const uint32_t abandonedBefore = dragAxisAbandoned;
  const bool menuWasOpen = false;  // the screen menu is gone (contract 2.10)
  const uint16_t samples = gestureSamples;
  const bool dragStarted = gestureDragStarted;
  const uint8_t maxFingers = gestureMaxFingers;
  const uint8_t fingerMask = gestureFingerMask;
  pollTouchGesturesInner();
  if (touchReleaseCount == releasesBefore) return;
  GestureRecord &g = gestureLog[gestureLogIndex % GESTURE_LOG_SIZE];
  g.dx = (int16_t)lastReleaseDx;
  g.dy = (int16_t)lastReleaseDy;
  g.durationMs = (uint16_t)lastReleaseDurationMs;
  g.samples = samples;
  g.dragStarted = dragStarted;
  g.dragAbandoned = dragAxisAbandoned != abandonedBefore;
  g.menuWasOpen = menuWasOpen;
  g.maxFingers = maxFingers;
  g.fingerMask = fingerMask;
  strncpy(g.verdict, lastReleaseVerdict, sizeof(g.verdict) - 1);
  g.verdict[sizeof(g.verdict) - 1] = ' ';
  g.atMs = millis();
  gestureLogIndex++;
#else
  pollTouchGesturesInner();
#endif
}


#if INPUT_DEBUG
// Waveform recorder for the encoder pins, retrieved over GET /api/debug -
// deliberately NOT serial, because on this board serial monitoring is not
// a neutral observer: every "crash" observed while turning was rst:0x15,
// USB_UART_CHIP_RESET, a reset issued by the USB peripheral itself, and
// the serial monitor's DTR/RTS handling is the prime suspect. Reading over
// HTTP needs no COM port open at all; if the uptime below never goes
// backwards while nothing touches COM, the "crash" was the observer.
//
// The recorder's original question - why the pin scan showed a ~7:1 edge
// ratio between the channels - was answered by Waveshare's own demo before
// this ever ran: the knob is a direction-pulse encoder, not quadrature,
// so only the turned direction's channel pulses (see
// RotaryEncoderReader.h). It stays armed to verify the new decoder from
// the raw pin side, and coexists with it: the recorder uses edge
// interrupts, the decoder polls from an esp_timer, neither claims the
// pins exclusively.
// Named by GPIO number, not A/B: with the pulse-encoder model the roles
// are directional (gpio8 pulses = right, gpio7 = left), and A/B naming is
// exactly how the quadrature assumption snuck in unquestioned.
// On another board than the knob the fields hold its own encoder pins
// (BOARD_ENC_PIN_A/B), and /api/debug names them by their numbers.
struct EdgeEvent {
  uint32_t micros;
  uint8_t gpio7;
  uint8_t gpio8;
};
static const int EDGE_BUF_SIZE = 512;
static volatile EdgeEvent edgeBuf[EDGE_BUF_SIZE];
static volatile uint32_t edgeWriteIndex = 0;  // total events ever, ring = % EDGE_BUF_SIZE
static volatile uint32_t edgeCountGpio7 = 0, edgeCountGpio8 = 0;

static void IRAM_ATTR recordEdge() {
  uint32_t i = edgeWriteIndex % EDGE_BUF_SIZE;
  edgeBuf[i].micros = (uint32_t)esp_timer_get_time();
  edgeBuf[i].gpio7 = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_A);
  edgeBuf[i].gpio8 = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_B);
  edgeWriteIndex = edgeWriteIndex + 1;
}
static void IRAM_ATTR recordEdgeGpio7() { edgeCountGpio7++; recordEdge(); }
static void IRAM_ATTR recordEdgeGpio8() { edgeCountGpio8++; recordEdge(); }

static void beginWaveformRecorder() {
  pinMode(BOARD_ENC_PIN_A, INPUT_PULLUP);
  pinMode(BOARD_ENC_PIN_B, INPUT_PULLUP);
  attachInterrupt(BOARD_ENC_PIN_A, recordEdgeGpio7, CHANGE);
  attachInterrupt(BOARD_ENC_PIN_B, recordEdgeGpio8, CHANGE);
}

// Cumulative end-to-end counters (decoder detents that actually reached
// dispatchInput), so the full pin -> decoder -> dispatch path can be
// verified over HTTP by turning the knob and polling GET /api/debug.
static uint32_t dispatchedRight = 0, dispatchedLeft = 0;
// Presses of the push key that reached dispatch (boards with one).
static uint32_t dispatchedPresses = 0;

// WLAN-Zustand fuer die Aufsicht und fuer das Debug-JSON. Hier oben, weil
// buildDebugJson() ihn ausgibt; die Logik dazu steht unter "wifi" weiter
// unten (onWiFiEvent), samt der Begruendung, warum es die Aufsicht gibt; die
// Aufsicht selbst ist seit 2026-11-28 WiFiSupervisor (WiFiSupervisor.h).
static uint8_t wifiLastDisconnectReason = 0;
static uint32_t wifiLastDisconnectAtMs = 0;
static uint32_t wifiDisconnectCount = 0;
static uint32_t wifiGotIpCount = 0;

// Signalmodus - Zustand hier oben, Logik unter "signalmodus" weiter unten.
// Hier, weil onMqttMessage() und buildDebugJson() ihn brauchen und beide
// frueher im File stehen.
static bool signalModeActive = false;

// Light or dark, as schaltli/state/theme last said (the designer's
// docs/2026-09-26-device-switch.md). Kept apart from the project because the
// retained value can arrive before the project is loaded, and must still hold
// for it once it is.
static bool wantedThemeDark = false;
static uint32_t signalModeUntilMs = 0;
static uint32_t signalModeLastDrawMs = 0;
static int8_t signalModeBest = 0;
static int8_t signalModeWorst = 0;
static bool signalModeHaveSample = false;

// Dumps uptime (a reboot detector - if this goes backwards between polls,
// the device reset), the edge counters, and the most recent events with
// microsecond deltas.
static String buildDebugJson() {
  String out = "{\"uptimeMs\":" + String(millis());
  // The firmware facts the 4.3B and PaperS3 print as text lines (BootReport.h,
  // FirmwareImage.h), as fields here: which image runs, from which slot, why
  // the board last started, and which images it installs. hil/firmware-*.js
  // read them to tell an update that landed from one that did not.
  out += ",\"firmwareMd5\":\"" + ESP.getSketchMD5() + "\"";
  out += ",\"lastReset\":\"" + String(BootReport::resetReason()) + "\"";
  out += ",\"restarts\":\"" + String(RestartLog::line().c_str()) + "\"";  // settings/RestartLog.h, #86
  {
    const esp_partition_t *runningSlot = esp_ota_get_running_partition();
    out += ",\"runningFrom\":\"" + String(runningSlot ? runningSlot->label : "?") + "\"";
  }
  out += ",\"firmwareBuild\":\"" FIRMWARE_BUILD "\"";
  out += ",\"energyMotion\":\"" + energyReport() + "\"";
  if (screenRenderer) out += ",\"energyDraw\":\"" + screenRenderer->energyProfile() + "\"";
  out += ",\"installsOnlyFor\":\"" DEVICE_ID "\"";
  // The same words as the 4.3B's "popup:" line, for hil/popup.js.
  out += ",\"popup\":\"" +
         jsonEscape((openPopup >= 0 ? String("open, index ") + String(openPopup) : String("none open")) +
                    " - last: " + lastPopup) +
         "\"";
  // What schaltli/state/theme asked for, and what the loaded project shows.
  out += String(",\"theme\":\"") + (wantedThemeDark ? "dark" : "light") + "\"";
  out += String(",\"themeShown\":\"") +
         (projectLoader.isLoaded() && projectLoader.getProject().themeDark ? "dark" : "light") + "\"";
  out += ",\"edgeCountGpio" + String(BOARD_ENC_PIN_A) + "\":" + String(edgeCountGpio7);
  out += ",\"edgeCountGpio" + String(BOARD_ENC_PIN_B) + "\":" + String(edgeCountGpio8);
  out += ",\"dispatchedRight\":" + String(dispatchedRight);
  out += ",\"dispatchedLeft\":" + String(dispatchedLeft);
  out += ",\"dispatchedPresses\":" + String(dispatchedPresses);
  out += ",\"touchSampleCount\":" + String(touchSampleCount);
  out += ",\"lastTouchX\":" + String(lastTouchSampleX);
  out += ",\"lastTouchY\":" + String(lastTouchSampleY);
  out += ",\"touchReleaseCount\":" + String(touchReleaseCount);
  out += ",\"lastReleaseDx\":" + String(lastReleaseDx);
  out += ",\"lastReleaseDy\":" + String(lastReleaseDy);
  out += ",\"lastReleaseDurationMs\":" + String(lastReleaseDurationMs);
  out += ",\"lastReleaseVerdict\":\"" + String(lastReleaseVerdict) + "\"";
  out += ",\"touchPeriodMs\":" + String(touchPeriodMs);
  out += ",\"touchReadCount\":" + String(touchReadCount);
  out += ",\"touchI2cErrorCount\":" + String(touchI2cErrorCount);
  closeOpenFrame();
  out += ",\"frameCount\":" + String(frameLogWriteIndex);
  out += ",\"totalChunks\":" + String(totalChunks);
  out += ",\"totalQspiMs\":" + String(totalQspiUs / 1000);
  out += ",\"totalLvglMs\":" + String(totalLvglUs / 1000);
  out += ",\"drawBufInternal\":" + String(drawBufInternal ? "true" : "false");
  out += ",\"navFrameMs\":" + String(navFrameMs);
  out += ",\"dragActive\":" + String(dragActive ? "true" : "false");
  // The screen graph's hints and map (GraphOverlays.h), for a test to drive.
  out += ",\"graphHints\":\"" + graphHints.sides() + "\"";
  out += ",\"graphMap\":" + graphMap.debugJson();
  out += ",\"dragAnimating\":" + String(dragAnimating ? "true" : "false");
  out += ",\"dragOffset\":" + String(dragOffset);
  out += ",\"dragTargetIndex\":" + String(dragTargetIndex);
  out += ",\"imageX\":" + String(canvasPresenter.imageX());
  out += ",\"imageY\":" + String(canvasPresenter.imageY());
  out += ",\"transitionX\":" + String(canvasPresenter.transitionImageX());
  out += ",\"transitionY\":" + String(canvasPresenter.transitionImageY());
  out += ",\"transitionHidden\":" + String(canvasPresenter.transitionImageHidden() ? "true" : "false");
  out += ",\"offCentreTicks\":" + String(offCentreTicks);
  out += ",\"offCentreLastX\":" + String(offCentreLastX);
  out += ",\"offCentreLastY\":" + String(offCentreLastY);
  out += ",\"offCentreLongestMs\":" + String(offCentreLongestMs);
  out += ",\"lastCommitStallMs\":" + String(lastCommitStallMs);
  out += ",\"worstCommitStallMs\":" + String(worstCommitStallMs);
  // Pixels where the glass disagrees with what was drawn. Computed here
  // rather than by downloading both bitmaps, because each of those is 388KB
  // and streams for about a second with the loop blocked - far too coarse to
  // measure how long a stale region survives, which is the whole question.
  {
    uint32_t diff = 0;
    if (panelShadow != nullptr) {
      const uint16_t *drawn = canvasPresenter.canvas().getBuffer();
      const uint32_t n = (uint32_t)SCREEN_SIZE * SCREEN_SIZE;
      for (uint32_t i = 0; i < n; i++) {
        if (panelShadow[i] != drawn[i]) diff++;
      }
    }
    out += ",\"panelDiffPixels\":" + String(diff);
    // A cheap fingerprint of the canvas, so "is anything still redrawing
    // the screen?" can be answered by polling instead of by downloading a
    // 388KB bitmap twice and hoping nothing moved in between.
    uint32_t hash = 2166136261u;
    const uint16_t *drawnPixels = canvasPresenter.canvas().getBuffer();
    for (uint32_t i = 0; i < (uint32_t)SCREEN_SIZE * SCREEN_SIZE; i += 7) {
      hash = (hash ^ drawnPixels[i]) * 16777619u;
    }
    out += ",\"canvasHash\":" + String(hash);
    out += ",\"scrollX\":" + String(lv_obj_get_scroll_x(lv_scr_act()));
    out += ",\"scrollY\":" + String(lv_obj_get_scroll_y(lv_scr_act()));
    out += ",\"flushes\":[";
    {
      uint32_t total = flushLogIndex;
      uint32_t n = total < (uint32_t)FLUSH_LOG_SIZE ? total : (uint32_t)FLUSH_LOG_SIZE;
      for (uint32_t k = 0; k < n; k++) {
        const FlushArea &fa = flushLog[(total - n + k) % FLUSH_LOG_SIZE];
        if (k > 0) out += ",";
        out += "[" + String(fa.x1) + "," + String(fa.y1) + "," + String(fa.x2) + "," +
               String(fa.y2) + "," + String(fa.atMs) + "]";
      }
    }
    out += "]";
  }
  out += ",\"lastFlickPxPerSecond\":" + String(lastFlickPxPerSecond);
  out += ",\"dragAxisAbandoned\":" + String(dragAxisAbandoned);
  // The reserved setup hold, visible so a spurious arming is diagnosable
  // rather than only observable as "the device opened its settings and I
  // do not know why".
  out += ",\"setupHoldArmed\":" + String(setupHoldCountdownShown ? "true" : "false");
  out += ",\"setupHoldMs\":" + String(touchDown ? (millis() - touchStartMs) : 0);
  out += ",\"displayOffAfterSeconds\":" + String(displayOffAfterMs / 1000);
  // The name and whether another device online carries it (designer
  // docs/2026-12-02-device-name-and-commands.md), for hil/device-name.js.
  out += ",\"deviceName\":\"" + naming.name() + "\",\"nameTaken\":" + String(naming.duplicate() ? "true" : "false");
  out += ",\"displayIsOff\":" + String(displayIsOff ? "true" : "false");
  // Both the stored id and what it resolves to right now: a setting that
  // saved fine but names a screen this project does not have looks exactly
  // like one that was never set, unless the two are reported apart.
  out += ",\"idleScreenId\":\"" + jsonEscape(idleScreenId) + "\"";
  out += ",\"idleScreenIndex\":" + String(resolveIdleScreenIndex());
  out += ",\"idleMs\":" + String(millis() - lastHumanInputMs);
  // The night screen (hil/night-screen.js).
  out += ",\"idleState\":\"" + String(idleStateName()) + "\",\"nightScreenId\":\"" + jsonEscape(nightScreenId) +
         "\",\"currentScreen\":" + String(currentScreenIndex);
  out += ",\"nowMs\":" + String(millis());
  out += ",\"worstLoopMs\":" + String(worstLoopMs);
  out += ",\"camera\":\"" + jsonEscape(cameraReport()) + "\"";
  out += ",\"instrument\":\"instrument frames " + String(instrumentFrames) + ", worst " + String(instrumentWorstFrameUs / 1000.0f, 1) + " ms, last swing " + String(instrumentMotion.lastSwingFrames()) + " frames in " + String(instrumentMotion.lastSwingMs()) + " ms" + (instrumentMotion.moving() ? " (swinging)" : "") + "\"";
  out += ",\"mqttReconnects\":" + String(mqttClient.reconnectCount());
  out += ",\"mqttConnects\":" + String(mqttClient.connectCount());
  out += ",\"mqttLastState\":" + String(mqttClient.lastDisconnectState());
  // WLAN. Der Abbruchgrund ist der Wert, um den es geht: der Core wiederholt
  // nur eine feste Liste davon, und WIFI_REASON_ASSOC_LEAVE (8) gehoert nicht
  // dazu. Bis 2026-08-26 war er von hier aus ueberhaupt nicht zu sehen - der
  // Core loggt ihn per log_w, aber CORE_DEBUG_LEVEL ist nicht gesetzt, also
  // wird die Zeile wegkompiliert, und der serielle Monitor scheidet auf
  // diesem Board ohnehin aus. Ein Ausfall im Feld liess sich damit nur
  // nachstellen, nicht ablesen.
  out += ",\"wifiStatus\":" + String((int)WiFi.status());
  out += ",\"wifiRssi\":" + String(WiFi.isConnected() ? WiFi.RSSI() : 0);
  out += ",\"wifiLastDisconnectReason\":" + String((unsigned)wifiLastDisconnectReason);
  out += ",\"wifiLastDisconnectReasonName\":\"" +
         jsonEscape(String(wifiLastDisconnectReason
                               ? WiFi.STA.disconnectReasonName((wifi_err_reason_t)wifiLastDisconnectReason)
                               : "none yet")) +
         "\"";
  out += ",\"wifiLastDisconnectAtMs\":" + String(wifiLastDisconnectAtMs);
  out += ",\"wifiDisconnects\":" + String(wifiDisconnectCount);
  out += ",\"wifiGotIps\":" + String(wifiGotIpCount);
  // Wie oft die Aufsicht selbst eingegriffen hat. Groesser 0 heisst: der
  // Core hatte aufgegeben, und ohne diesen Code waere das Panel bis zum
  // naechsten Neustart weg gewesen.
  out += ",\"wifiOwnRetries\":" + String(wifi.retries());
  out += ",\"wifiDownMs\":" + String(wifi.downMs());
  out += ",\"lateWifiBootSeconds\":" + String(lateWifiBootSeconds);
  out += ",\"settingsOpen\":" + String(settingsOpen ? "true" : "false");
  out += ",\"settingsPage\":\"" + String(deviceui::pageName(settingsPage)) + "\"";
  out += ",\"signalMode\":" + String(signalModeActive ? "true" : "false");
  out += ",\"worstLoopAtMs\":" + String(worstLoopAtMs);
  out += ",\"phases\":[";
  for (int i = 0; i < phaseCount; i++) {
    if (i > 0) out += ",";
    out += "[\"" + String(phaseStats[i].name) + "\"," + String(phaseStats[i].worstMs) + "," +
           String(phaseStats[i].worstAtMs) + "," + String(phaseStats[i].calls) + "]";
  }
  out += "]";
  out += ",\"lat\":[";
  {
    uint32_t total = latWriteIndex;
    uint32_t n = total < (uint32_t)LAT_LOG_SIZE ? total : (uint32_t)LAT_LOG_SIZE;
    for (uint32_t k = 0; k < n; k++) {
      const LatEvent &e = latLog[(total - n + k) % LAT_LOG_SIZE];
      if (k > 0) out += ",";
      // info traegt MQTT-Nutzlasten, also Fremdtext - siehe jsonEscape().
      out += "[" + String(e.atMs) + ",\"" + jsonEscape(String(e.tag)) + "\",\"" +
             jsonEscape(String(e.info)) + "\"]";
    }
  }
  out += "]";
  out += ",\"slotScreens\":[" + String(canvasPresenter.slotScreen(0)) + "," +
         String(canvasPresenter.slotScreen(1)) + "]";
  out += ",\"gestureCount\":" + String(gestureLogIndex);
  out += ",\"gestures\":[";
  {
    uint32_t total = gestureLogIndex;
    uint32_t n = total < (uint32_t)GESTURE_LOG_SIZE ? total : (uint32_t)GESTURE_LOG_SIZE;
    for (uint32_t k = 0; k < n; k++) {
      const GestureRecord &g = gestureLog[(total - n + k) % GESTURE_LOG_SIZE];
      if (k > 0) out += ",";
      out += "{\"dx\":" + String(g.dx) + ",\"dy\":" + String(g.dy);
      out += ",\"ms\":" + String(g.durationMs) + ",\"samples\":" + String(g.samples);
      out += ",\"dragStarted\":" + String(g.dragStarted ? "true" : "false");
      out += ",\"dragAbandoned\":" + String(g.dragAbandoned ? "true" : "false");
      out += ",\"menuWasOpen\":" + String(g.menuWasOpen ? "true" : "false");
      out += ",\"maxFingers\":" + String(g.maxFingers);
      out += ",\"fingerMask\":" + String(g.fingerMask);
      out += ",\"verdict\":\"" + String(g.verdict) + "\",\"at\":" + String(g.atMs) + "}";
    }
  }
  out += "]";
  out += ",\"lastStartStallMs\":" + String(lastStartStallMs);
  out += ",\"worstStartStallMs\":" + String(worstStartStallMs);
  // Which screen the device believes it is on. Without it the only way to
  // check where a burst of navigation ended is to stream a 260KB snapshot
  // and read pixels, which needs a fixture whose screens differ visibly -
  // far too much machinery for "did the rate limit lose the last detent".
  out += ",\"screenIndex\":" + String(currentScreenIndex);
  out += ",\"pendingScreenRender\":" + String(pendingScreenRender ? "true" : "false");
  out += ",\"freeInternalHeap\":" + String((uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  // The low-water mark since boot: the knob lost its network when this
  // reached a few hundred bytes - WiFi and lwIP had no room for their
  // buffers (2026-10-14). hil/internal-heap.js holds it up.
  out += ",\"minFreeInternalHeap\":" + String((uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  // Newest last. gapMs is the wall-clock distance from the previous screen
  // change, so a fast bezel spin shows up as a run of small gaps - if gapMs
  // is consistently below render+lvgl+qspi, input is arriving faster than
  // the panel can be repainted, which is the tearing everyone sees.
  out += ",\"frames\":[";
  {
    uint32_t total = frameLogWriteIndex;
    uint32_t n = total < (uint32_t)FRAME_LOG_SIZE ? total : (uint32_t)FRAME_LOG_SIZE;
    uint32_t start = total - n;
    for (uint32_t k = 0; k < n; k++) {
      const FrameTiming &f = frameLog[(start + k) % FRAME_LOG_SIZE];
      if (k > 0) out += ",";
      out += "{\"renderUs\":" + String(f.renderUs);
      out += ",\"lvglUs\":" + String(f.lvglUs);
      out += ",\"qspiUs\":" + String(f.qspiUs);
      out += ",\"chunks\":" + String(f.chunks);
      out += ",\"gapMs\":" + String(f.gapMs) + "}";
    }
  }
  out += "]";
  out += ",\"touchProbe\":[";
  {
    uint32_t total = touchProbeWriteIndex;
    uint32_t n = total < (uint32_t)TOUCH_PROBE_SIZE ? total : (uint32_t)TOUCH_PROBE_SIZE;
    uint32_t start = total - n;
    uint32_t prevT = 0;
    for (uint32_t k = 0; k < n; k++) {
      const TouchProbe &p = touchProbeBuf[(start + k) % TOUCH_PROBE_SIZE];
      if (k > 0) out += ",";
      out += "{\"dt\":" + String(k == 0 ? 0 : p.ms - prevT);
      out += ",\"b1\":" + String(p.b1) + ",\"b2\":" + String(p.b2);
      out += ",\"x\":" + String(p.x) + ",\"y\":" + String(p.y) + "}";
      prevT = p.ms;
    }
  }
  out += "]";
  out += ",\"events\":[";
  uint32_t total = edgeWriteIndex;
  uint32_t n = total < (uint32_t)EDGE_BUF_SIZE ? total : (uint32_t)EDGE_BUF_SIZE;
  uint32_t start = total - n;
  uint32_t prevT = 0;
  for (uint32_t k = 0; k < n; k++) {
    const volatile EdgeEvent &e = edgeBuf[(start + k) % EDGE_BUF_SIZE];
    if (k > 0) out += ",";
    out += "{\"dt\":" + String(k == 0 ? 0 : e.micros - prevT);
    out += ",\"gpio" + String(BOARD_ENC_PIN_A) + "\":" + String(e.gpio7) + ",\"gpio" + String(BOARD_ENC_PIN_B) + "\":" + String(e.gpio8) + "}";
    prevT = e.micros;
  }
  out += "]}";
  return out;
}
#endif

// Detents and presses sent over USB (hil-turn, hil-press): taken by
// pollEncoder and pollKey as the hardware's are.
static volatile int32_t usbDetents = 0;
static volatile bool usbPress = false;

static void pollEncoder() {
  int32_t detents = boardEncoderDetents();
  if (usbDetents != 0) {
    detents += usbDetents;
    usbDetents = 0;
  }
  if (detents == 0) return;

#if INPUT_DEBUG
  if (detents > 0) dispatchedRight += detents; else dispatchedLeft += -detents;
#endif

  // One dispatch per detent, so a fast turn still sends one value change
  // per click rather than a burst proportional to speed. Positive = right
  // per the reader's contract; button-1 is "Rotate Right" in the DDF
  // adornment SVG, button-0 "Rotate Left".
  // Turning the knob is human input: it keeps the screen alive, and the
  // first detent on a dark screen only wakes it rather than also paging.
  const bool wasOff = idleAsleep();
  if (wasOff) idleWakeByTouch();
  else wakeDisplay();
  if (wasOff) return;
  // The device settings take the ring (K2); it does nothing while the
  // keyboard or the picker is open.
  if (settingsOpen) {
    settingsTurn(detents);
    return;
  }
  if (keyboardOpen || pickerOpen) return;

  const char *buttonId = detents > 0 ? "button-1" : "button-0";
  latMark("knob", buttonId);
  dispatchDetents(buttonId, abs(detents));
}

// The push key of a board that has one (BOARD_KEY_PIN, the T-Encoder Pro's
// ring): one press is button-2 «Press» in the adornment, dispatched when the
// key goes down, held or not. Like a detent, a press on a dark screen only
// wakes it, and it does nothing while the keyboard or the picker is open.
// 25 ms debounce, polled from loop(): a press lasts far longer than a pass.
static void pollKey() {
#if BOARD_KEY_PIN >= 0
  static bool begun = false;
  static bool pressed = false;
  static bool lastRaw = false;
  static uint32_t rawSinceMs = 0;
  if (!begun) {
    pinMode(BOARD_KEY_PIN, INPUT_PULLUP);
    begun = true;
    return;
  }
  const bool raw = digitalRead(BOARD_KEY_PIN) == LOW;
  const uint32_t now = millis();
  if (raw != lastRaw) {
    lastRaw = raw;
    rawSinceMs = now;
    return;
  }
  const bool fromUsb = usbPress;
  usbPress = false;
  if (!fromUsb) {
    if (raw == pressed || now - rawSinceMs < 25) return;
    pressed = raw;
    if (!pressed) return;
  }
  const bool wasOff = idleAsleep();
  if (wasOff) idleWakeByTouch();
  else wakeDisplay();
  if (wasOff) return;
  if (settingsOpen) {
    settingsPress();
    return;
  }
  if (keyboardOpen || pickerOpen) return;
#if INPUT_DEBUG
  dispatchedPresses++;
#endif
  latMark("key", "button-2");
  dispatchInput("button-2");
#endif
}

// Mehrere Rasten auf einmal: ein Regler nimmt sie als einen Sprung
// (adjustLevel), jede andere Aktion laeuft einmal pro Raste, wie bisher.
static void dispatchDetents(const char *buttonId, int32_t count) {
  if (!projectLoader.isLoaded() || count <= 0) return;
  const ButtonAction action = projectLoader.getButtonAction(activeScreen(), String(buttonId));
  if (action.type == "adjust-level") {
    adjustLevel(action, count);
    return;
  }
  for (int32_t i = 0; i < count; i++) dispatchInput(buttonId);
}

static void dispatchInput(const char *buttonId) {
  if (!projectLoader.isLoaded()) return;
  dispatchButtonAction(projectLoader.getButtonAction(activeScreen(), String(buttonId)));
}

static void loadAndRenderProject() {
  if (!LittleFS.exists("/PROJECT/project.json")) {
    Serial.println("[project] none installed yet - deploy one, or POST /api/project");
    return;
  }
  if (!projectLoader.loadProject("/PROJECT/project.json")) {
    Serial.println("[project] failed to load /PROJECT/project.json");
    return;
  }
  // The theme may have been reported before there was a project to show it.
  projectLoader.applyThemeVariant(wantedThemeDark);
  const ProjectConfig &project = projectLoader.getProject();
  Serial.printf("[project] loaded \"%s\", %d screen(s)\n", project.name.c_str(), (int)project.screens.size());

  // Icon paths are screen-id-based, not content-hashed, so a redeploy can
  // change what a path's bytes are - the cache must not survive a reload.
  ColorAssetLoader::clearGrayscaleMaskCache();
  canvasPresenter.invalidateSlots();
  if (screenRenderer == nullptr) {
    screenRenderer = new ColorScreenRenderer(projectLoader, &canvasPresenter.canvas());
    screenRenderer->setChartFeed(&chartFeed);
    screenRenderer->setInstrumentMotion(&instrumentMotion);
    screenRenderer->setClockSource([](int64_t &local) { return clockSync.now(local); });
    screenRenderer->setCameraFeed(&cameraFeed);
    // {device:id} in a text (designer docs/2026-10-05-placeholder-devices.md).
    // The id is fixed at construction, so it is there before the first draw.
    screenRenderer->setDeviceId(mqttClient.getClientId());
    // An open popup shows a close button where the fence's rim meets the
    // diagonal to the top right (designer docs/device-contract.md 2.5). 36 px
    // across, about 4.6 mm: any bigger and the round glass cuts it. The DDF
    // says the same (screen.popupCloseRadius).
    screenRenderer->setPopupCloseBadgeRadius(18);
    // A cover moved: only where it was and is, drawn and handed to LVGL.
    guards.begin(screenRenderer, [](int16_t x, int16_t y, int16_t w, int16_t h, const char *) {
      if (screenRenderer->renderScreenRegion(activeScreen(), x, y, w, h)) canvasPresenter.presentRegion(x, y, x + w - 1, y + h - 1);
    });
  }
  // A reload locks every guarded control (E2).
  guards.clear();
  // Before the first render, so no render - and in particular no
  // neighbour pre-render during a drag - ever pays for a font parse.
  // A Camera's pictures first: the fonts would take the PSRAM it needs.
  for (const Screen &screen : projectLoader.getProject().screens)
    for (const ScreenObject &o : screen.objects)
      if (o.properties.camera && !cameraFeed.allocate()) Serial.println("[camera] no PSRAM for the pictures");
  screenRenderer->preloadFonts();

  topicsSubscribed = false;
  chartFeed.onProjectLoaded(mqttClient);
  // Onto the idle screen, for the same reason blanking returns to it: the
  // device should come up on something harmless rather than on whatever
  // happens to be first in the project. Falls back to screen 0 when nothing
  // is configured or the saved id is not in this project - which is exactly
  // what this did before the setting existed.
  // Without one, the main row's first (designer device contract 2.10).
  const int startIndex = resolveIdleScreenIndex();
  const int firstScreen = startIndex < 0 ? screengraphproject::startIndex(projectLoader.getProject()) : startIndex;
  if (!renderScreenIndex(firstScreen)) {
    Serial.printf("[project] renderScreen(%d) failed\n", firstScreen);
    return;
  }
  Serial.printf("[project] rendered screen %d%s\n", firstScreen,
                startIndex < 0 ? "" : " (idle screen)");
}

// ------------------------------------------------------------------- mqtt

// A topic may carry a "#path.into.json" suffix; subscriptions compare bare.
static String stripJsonPath(const String &topicOrPath) {
  int hashIndex = topicOrPath.indexOf('#');
  return hashIndex == -1 ? topicOrPath : topicOrPath.substring(0, hashIndex);
}

// Recurses into children so nested objects (tab-control -> panel) do not
// silently miss their subscriptions.
//
// Both bindings, not just the first. An arc-level carries a second one -
// setpointTopic, the marker's own value - and walking only properties.topic
// meant this board never subscribed to it at all. The marker then sat on
// whatever the project's first example said and never moved again, for the
// life of the device, with no error anywhere: the topic exists, the value
// reads back, it is simply the initial one (ProjectLoader seeded currentValue
// from examples[0] until 2026-09-15; topics now start empty).
//
// Found 2026-09-10 by the generated type-coverage run, which publishes a
// different setpoint per combination and noticed the device never reported
// the new one back. The 4.3B does not have this bug because it subscribes to
// project.topics wholesale rather than walking objects; the designer's own
// hil/combinations.js had the identical gap and fixed it on 2026-08-23.
static void addTopic(const String &binding, std::vector<String> &outTopics) {
  if (binding.isEmpty()) return;
  String realTopic = stripJsonPath(binding);
  for (const auto &existing : outTopics) {
    if (existing == realTopic) return;
  }
  outTopics.push_back(realTopic);
}

static void collectTopics(const std::vector<ScreenObject> &objects, std::vector<String> &outTopics) {
  const auto &combinedTopics = projectLoader.getProject().combinedTopics;
  for (const auto &obj : objects) {
    // And every topic a live value reads, a combined topic's down to the
    // topics under it (designer docs/device-contract.md 2.6).
    for (const std::string &topic : ColorScreenRenderer::liveTopics(obj, combinedTopics)) {
      addTopic(String(topic.c_str()), outTopics);
    }
    addTopic(obj.properties.topic, outTopics);
    addTopic(obj.properties.setpointTopic, outTopics);
    // And every topic a text's placeholder names - a text has no binding, so
    // without this its topics were never subscribed and it showed `??` for
    // good (designer docs/2026-10-05-placeholder-devices.md).
    if (obj.type == "text" && placeholders::mayContainPlaceholder(obj.properties.text.c_str())) {
      for (const std::string &reference : placeholders::referencedTopics(obj.properties.text.c_str())) {
        addTopic(String(reference.c_str()), outTopics);
      }
    }
    if (!obj.children.empty()) collectTopics(obj.children, outTopics);
  }
}

// Same two bindings, for the same reason: this decides whether an arriving
// value is worth redrawing the current screen for, so missing setpointTopic
// here would leave a subscribed value that changes nothing on the glass.
static bool screenUsesTopic(const std::vector<ScreenObject> &objects, const String &topic) {
  for (const auto &obj : objects) {
    if (!obj.properties.topic.isEmpty() && stripJsonPath(obj.properties.topic) == topic) return true;
    if (!obj.properties.setpointTopic.isEmpty() && stripJsonPath(obj.properties.setpointTopic) == topic) return true;
    if (ColorScreenRenderer::readsTopic(obj, topic, projectLoader.getProject().combinedTopics)) return true;
    if (!obj.children.empty() && screenUsesTopic(obj.children, topic)) return true;
  }
  return false;
}

static String deviceTopic(const char *leaf) {
  return String(TOPIC_PREFIX) + "/" + mqttClient.getClientId() + "/" + leaf;
}

static void subscribeToAllTopics() {
  if (topicsSubscribed || !projectLoader.isLoaded() || !mqttClient.isConnected()) return;
  const ProjectConfig &project = projectLoader.getProject();
  std::vector<String> topics;
  for (const auto &screen : project.screens) collectTopics(screen.objects, topics);
  // A popup's objects read their topics as a screen's do; until 2026-10-06
  // only the screens were walked, and a popup's switch never heard its state.
  for (const auto &popup : project.popups) collectTopics(popup.objects, topics);
  // A local topic is the display's own and never subscribed (contract 2.9).
  topics.erase(std::remove_if(topics.begin(), topics.end(), [](const String &t) { return projectLoader.isLocalTopic(t); }), topics.end());
  if (!topics.empty()) mqttClient.subscribeToKeys(topics);
  topicsSubscribed = true;
  Serial.printf("[mqtt] subscribed to %d project topic(s)\n", (int)topics.size());
}

static void publishHello() {
  // DeviceProtocol's since 2026-12-02, with the name and the project
  // (designer docs/2026-12-02-device-name-and-commands.md); the copy that was
  // here is gone.
  const bool loaded = projectLoader.isLoaded();
  protocol.publishHello(naming.name(), loaded, loaded ? projectLoader.getProject().name : String(),
                        loaded ? projectLoader.getProject().exportedAt : String());
  Serial.println("[mqtt] published hello");
  // Where the test interface answers, for HIL only (DeviceProtocol.h's
  // publishTestInterface, contract §6).
  protocol.publishTestInterface(testInterface.isRunning() ? "http://" + WiFi.localIP().toString() : "");
}

static void publishDeployStatus(const String &deployId, const String &state, const String &error, int percent) {
  JsonDocument doc;
  doc["deployId"] = deployId;
  doc["state"] = state;
  if (!error.isEmpty()) doc["error"] = error;
  // Optional per the contract, but the deploy dialog reads
  // `status.percent ?? 0` - never publishing one leaves its progress bar
  // visibly stuck at 0 for the whole deploy even when it works.
  if (percent >= 0) doc["percent"] = percent;
  String payload;
  serializeJson(doc, payload);
  mqttClient.publish(deviceTopic("deploy-status"), payload, false);
}

// The deploy topic is retained, so the broker redelivers the last trigger on
// every fresh subscribe - including the one after the reboot that ends a
// successful deploy. Without clearing it, a deploy loops forever.
static void clearDeployTrigger() {
  mqttClient.publish(deviceTopic("deploy"), "", true);
}

// Zeichnet nur die Teile neu, die sich durch einen neuen Topic-Wert aendern.
//
// Gemessen am 2026-08-24: ein Vollbild kostet 250-400ms, je nachdem wie viel
// auf dem Screen liegt, weil pixelBands() jedes Ringpixel 16-fach abtastet.
// Netz und Node-RED zusammen brauchen 16ms. Die Zaehigkeit beim Drehen steckt
// also vollstaendig im Zeichnen.
//
// Die erste Fassung verlangte GENAU EIN Objekt am Topic und fiel sonst aufs
// Vollbild zurueck. Das hielt genau so lange, bis jemand ein zweites Objekt
// an dieselbe Helligkeit band - ein Zahlenfeld neben den Ring - und die
// Abkuerzung lautlos wegfiel. Der Nutzer merkte es als "die Zaehigkeit ist
// zurueck", und die Spur zeigte rnd statt prt. Deshalb jetzt: beliebig viele
// Objekte, jedes bekommt sein eigenes Rechteck.
//
// Liefert false, wenn der Fall nicht sicher eingegrenzt werden kann; dann
// zeichnet der Aufrufer ein Vollbild.
static bool renderTopicChangePartial(const String &topic, const String &oldValue) {
  if (screenRenderer == nullptr || !projectLoader.isLoaded()) return false;
  // Over an open popup a value is drawn as a whole picture: the rectangles
  // here belong to the screen underneath, and drawn plain they would land on
  // top of the popup.
  if (openPopup >= 0) return false;

  const ProjectConfig &project = projectLoader.getProject();
  if (currentScreenIndex < 0 || currentScreenIndex >= (int)project.screens.size()) return false;
  const Screen &screen = project.screens[currentScreenIndex];

  // Hoechstens so viele Rechtecke; darueber lohnt das Vollbild ohnehin.
  const int MAX_RECHTECKE = 6;
  int16_t rx[MAX_RECHTECKE], ry[MAX_RECHTECKE], rw[MAX_RECHTECKE], rh[MAX_RECHTECKE];
  int anzahl = 0;

  // What reads the topic in a way this board knows of; one that does and
  // gets no rectangle below leaves the whole picture to be drawn.
  auto reads = [&](const ScreenObject &obj) {
    return stripJsonPath(obj.properties.topic) == topic || stripJsonPath(obj.properties.setpointTopic) == topic ||
           stripJsonPath(obj.properties.writeTopic) == topic ||
           ColorScreenRenderer::readsTopic(obj, topic, project.combinedTopics);
  };
  // A switcher's objects lie in its visible panel, their coordinates relative
  // to the switcher (as hitTestWalk reads them). Until 2026-10-30 any object
  // with children sent every value to a full picture, as on the 4.3B.
  std::function<bool(const std::vector<ScreenObject> &, int16_t, int16_t)> visit;
  visit = [&](const std::vector<ScreenObject> &objects, int16_t dx, int16_t dy) -> bool {
    for (const auto &source : objects) {
      ScreenObject obj = source;
      obj.x += dx;
      obj.y += dy;
      const int vorher = anzahl;
      const bool liest = reads(obj);
      if (obj.type == "switcher") {
        // Its own topic picks the panel: the whole switcher anew.
        if (liest) {
          if (anzahl + 1 > MAX_RECHTECKE) return false;
          rx[anzahl] = obj.x;
          ry[anzahl] = obj.y;
          rw[anzahl] = obj.width;
          rh[anzahl] = obj.height;
          anzahl++;
          continue;
        }
        const ScreenObject *shown = screenRenderer->visiblePanel(source);
        if (shown != nullptr && !visit(shown->children, obj.x, obj.y)) return false;
        continue;
      }
      if (!obj.children.empty()) return false;
      // 1: bounded (a rectangle, or nothing to draw), 0: not.
      auto bound = [&]() -> int {
        // Ein Text, dessen Platzhalter das Topic nennt: sein ganzes Feld, wie
        // jedes Textfeld. Er hat keine Bindung und fiele unten durch - und neben
        // einem gebundenen Objekt am selben Topic wurde nur dieses neu
        // gezeichnet, der Text behielt den alten Wert (wie auf dem 4.3B,
        // 2026-10-05).
        // A live icon, or a text through a live value, the same way (contract
        // 2.6) - also through a combined topic the changed topic feeds.
        if (ColorScreenRenderer::readsTopic(obj, topic, project.combinedTopics)) {
          if (anzahl + 1 > MAX_RECHTECKE) return 0;
          // Accents above a text's box belong to it (textOverhangLimit).
          const int16_t over = obj.type == "text" ? std::min<int16_t>(screenRenderer->textOverhangLimit(obj), obj.y) : 0;
          rx[anzahl] = obj.x;
          ry[anzahl] = obj.y - over;
          rw[anzahl] = obj.width;
          rh[anzahl] = obj.height + over;
          anzahl++;
          return 1;
        }
        if (obj.properties.topic.isEmpty()) return 1;
        if (stripJsonPath(obj.properties.topic) != topic) return 1;
        // Der erste Wert eines gebundenen Objekts: nichts, wogegen sich ein
        // Ausschnitt abgrenzen liesse. Ein Text oben braucht keinen alten Wert.
        if (oldValue.isEmpty()) return 0;

        if (objecttypes::isArc(obj.type)) {
          const String newValue = projectLoader.getTopicValue(obj.properties.topic);
          if (newValue.isEmpty() || newValue == oldValue) return 0;
          if (anzahl + 2 > MAX_RECHTECKE) return 0;
          // Der bewegte Bogenabschnitt und die Zahl in der Mitte, getrennt: ihre
          // gemeinsame Huelle waere fast das ganze Bild, weil das eine aussen und
          // das andere in der Mitte liegt.
          if (!screenRenderer->arcLevelDirtyRect(obj, oldValue, newValue, &rx[anzahl], &ry[anzahl],
                                                 &rw[anzahl], &rh[anzahl])) {
            return 0;
          }
          anzahl++;
          if (screenRenderer->arcLevelTextRect(obj, oldValue, newValue, &rx[anzahl], &ry[anzahl],
                                               &rw[anzahl], &rh[anzahl])) {
            anzahl++;
          }
        } else {
          // Alles andere: sein eigenes Rechteck. Ein Zahlenfeld oder ein Schalter
          // ist klein, und ihn ganz neu zu zeichnen kostet nichts gegen den Ring.
          if (anzahl + 1 > MAX_RECHTECKE) return 0;
          rx[anzahl] = obj.x;
          ry[anzahl] = obj.y;
          rw[anzahl] = obj.width;
          rh[anzahl] = obj.height;
          anzahl++;
        }
        return 1;
      };
      if (!bound()) return false;
      if (liest && anzahl == vorher) return false;
    }
    return true;
  };
  if (!visit(screen.objects, 0, 0)) return false;
  if (anzahl == 0) return false;

  for (int i = 0; i < anzahl; i++) {
    if (!screenRenderer->renderScreenRegion(currentScreenIndex, rx[i], ry[i], rw[i], rh[i])) return false;
  }

  latMark("prt", (String(anzahl) + "rect").c_str());
  return true;
}

static String themeTopic() { return String(TOPIC_PREFIX) + "/state/theme"; }

// Shows the loaded project in the variant schaltli/state/theme asked for, and
// redraws it whole: every colour, the screen background and every baked
// bitmap change at once, and so do the pre-rendered neighbours and the menu's
// backdrop, which are pictures of the old variant.
static void applyWantedTheme() {
  if (!projectLoader.isLoaded()) return;
  if (projectLoader.getProject().themeDark == wantedThemeDark) return;
  projectLoader.applyThemeVariant(wantedThemeDark);
  canvasPresenter.invalidateSlots();
  if (signalModeActive) return;
  if (currentScreenIndex < 0 || currentScreenIndex >= (int)projectLoader.getProject().screens.size()) return;
  renderScreenIndex(currentScreenIndex);
}

static void applyTopicValue(const String &topic, const String &payload);

// Local topics (designer contract 2.9): a write to one waits here for
// loop(), which applies it as an arriving message - never from inside a
// touch or a button handler, where drawing is not this code's to do.
static std::vector<std::pair<String, String>> localWrites;

// When /api/debug?set=restart asked for one; 0 = not asked.
static unsigned long restartAtMs = 0;

// Every write to a project topic: a local one is this display's value, any
// other goes to the broker - not retained, a command, not a state.
static void writeProjectTopic(const String &topic, const String &payload) {
  // The device's own value is only read (contract 2.18).
  if (projectLoader.isLoaded() && projectLoader.isDeviceTopic(topic)) return;
  if (projectLoader.isLoaded() && projectLoader.isLocalTopic(topic)) {
    localWrites.push_back({topic, payload});
    return;
  }
  mqttClient.publish(topic, payload, false);
}

static void onMqttMessage(const String &topic, const String &payload) {
  // The name and the commands to it, before anything else sees them.
  if (naming.onMessage(topic, payload)) return;
  // The charts' history (contract 2.13): held for the shown screen, drawn
  // from loop().
  if (chartFeed.onMessage(topic, payload)) return;
  // Light or dark for the whole installation. Handled before the project's
  // own topics: it is not one of them unless a Theme switch reads it too, in
  // which case the switch gets the value as well.
  if (topic == themeTopic()) {
    wantedThemeDark = themevariant::isDarkPayload(payload);
    if (projectLoader.isLoaded()) projectLoader.setTopicValue(topic, payload);
    applyWantedTheme();
    return;
  }
  // Device-level control topic - routed to DeployManager rather than falling
  // through to setTopicValue(), which would try to display the deploy JSON.
  //
  // Deferred to loop(), not handled here: this callback runs nested inside
  // PubSubClient's own packet-parsing call stack, and a deploy publishes
  // status ~100 times. PubSubClient shares one buffer between publishing and
  // incoming parsing, so those publishes look fine locally while nothing
  // watching the broker ever sees them.
  // Firmware over the air: stored here, run from loop(), for the same reason.
  if (deviceRequests.onMessage(topic)) return;
    if (clockSync.onMessage(topic, payload)) return;
  if (topic == deviceTopic("firmware")) {
    firmwareUpdater.onMessage(payload);
    return;
  }
  if (topic == deviceTopic("deploy")) {
    pendingDeployPayload = payload;
    pendingDeploy = true;
    return;
  }

  if (!projectLoader.isLoaded()) return;
  // A real topic under a local topic's name does not reach the display
  // (contract 2.9) - a subscription from an earlier project, say.
  if (projectLoader.isLocalTopic(topic)) return;
  applyTopicValue(topic, payload);
}

// A project topic's new value, from the broker or - for a local topic - from
// a write on this display (writeProjectTopic, applied from loop()): kept,
// and drawn as an arriving message is.
static void applyTopicValue(const String &topic, const String &payload) {
  latMark("rx", payload.c_str());
  // Vor dem Ueberschreiben merken - der Ausschnitt ergibt sich aus der
  // Differenz zwischen altem und neuem Wert.
  // Was die Anlage meldet, beendet die Anforderung: der Marker verschwindet,
  // die Fuellung zeigt den gemeldeten Wert - auch wenn er nicht der
  // angeforderte ist (Entscheidung 6c). Waehrend der Finger noch liegt,
  // bleibt der Marker, wo er ist: er haengt am Objekt, nicht am Topic.
  if (screenRenderer != nullptr && !levelAskedTopic.isEmpty() && topic == levelAskedTopic) {
    // Solange der Finger liegt, beendet keine Antwort die Anforderung - der
    // Finger fragt ja noch. Und nach dem Loslassen nur die Antwort auf den
    // Wert, auf dem er losgelassen hat: die Antworten auf die Werte, ueber
    // die der Zug lief, sind dann noch unterwegs. Beides gespeichert, nicht
    // gezeichnet. Wie auf dem 4.3B (2026-09-27, im Van: der Anfasser sprang
    // nach dem Loslassen auf einen Zwischenwert zurueck und dann weiter).
    const bool fingerLiegt = !levelDragObjId.isEmpty();
    const bool wartet = !levelAwaitValue.isEmpty() && (long)(levelAwaitUntilMs - millis()) > 0 &&
                        fabsf(payload.toFloat() - levelAwaitValue.toFloat()) > 0.001f;
    if (fingerLiegt || wartet) {
      projectLoader.setTopicValue(topic, payload);
      return;
    }
    screenRenderer->clearAskedValue();
    levelAskedTopic = "";
    levelAwaitValue = "";
  }

  const String oldValue = projectLoader.getTopicValue(topic);
  projectLoader.setTopicValue(topic, payload);
  // Any screen may show this value, so every pre-rendered neighbour is now
  // a picture of how that screen used to look - including the menu's
  // backdrop, which is one of those slots.
  canvasPresenter.invalidateSlots();

  // While the keyboard, the picker or the device settings are open nothing is
  // drawn: closing draws the screen.
  if (keyboardOpen || pickerOpen || settingsOpen) return;

  // Im Signalmodus gehoert die Anzeige dem Pegel. Der Wert wird oben
  // trotzdem uebernommen, damit nach dem Ausschalten sofort der richtige
  // Stand dasteht - nur gezeichnet wird nicht, sonst blinkt bei jedem
  // eintreffenden Topic die Messung weg.
  if (signalModeActive) return;

  const ProjectConfig &project = projectLoader.getProject();
  if (currentScreenIndex < 0 || currentScreenIndex >= (int)project.screens.size()) return;
  // With a popup open, a value for it or for the screen underneath is drawn
  // as a whole picture (renderTopicChangePartial stands down).
  const bool popupUses = openPopup >= 0 && screenUsesTopic(screenOrPopupAt(project, openPopup)->objects, topic);
  if (!popupUses && !screenUsesTopic(project.screens[currentScreenIndex].objects, topic)) return;
  energyLiftDots();
  if (renderTopicChangePartial(topic, oldValue)) {
    // Der Bildschirmpuffer ist jetzt teilweise neu; das Bild muss trotzdem
    // aufs Panel. present() schiebt den Puffer, closeOpenFrame() haelt die
    // Bildzaehlung im Debug-JSON stimmig.
    canvasPresenter.present();
    closeOpenFrame();
    return;
  }
  renderScreenIndex(currentScreenIndex);
}

// Wired up with or without a broker: one entered in the settings later
// connects without a restart (designer docs/2026-11-18-device-settings.md
// decision 3).
static void setupMqtt(const WiFiCredentials &creds) {
  if (creds.mqttHost.isEmpty()) {
    Serial.println("[mqtt] no broker configured - the device settings show it");
  } else {
    brokerHost = creds.mqttHost;
    brokerPort = (uint16_t)creds.mqttPort;
    mqttClient.configure(creds.mqttHost, (uint16_t)creds.mqttPort, creds.mqttUsername, creds.mqttPassword);
  }
  deployManager.setPublishStatusHandler(publishDeployStatus);
  deployManager.setClearTriggerHandler(clearDeployTrigger);
  // As for a firmware update below: lit, and said.
  deployManager.setStartHandler([]() {
    applyIdleStep(idleState.displayOn(millis(), currentScreenIndex));
    wakeDisplay();
    displayAdapter.showLines({"Installing project", "do not switch off"});
  });
  deployManager.setFailedHandler([]() {
    if (settingsOpen) drawSettings();
    else renderScreenIndex(currentScreenIndex);
  });
  // Subscribed here rather than from the connected callback: connect()
  // replays its own subscription list on every reconnect, so queueing it once
  // up front covers every later connection too.
  mqttClient.subscribe(deviceTopic("deploy"));
  naming.begin({
      []() { publishHello(); },
      [](const String &name) {
        pendingHostname = name;
        pendingHostnameAtMs = millis() + 500;
        if (pendingHostnameAtMs == 0) pendingHostnameAtMs = 1;
        if (settingsOpen && settingsPage == deviceui::Page::Main) drawSettings();
      },
      []() { restartAtMs = millis() + 500; },
      []() { applyIdleStep(idleState.displayOn(millis(), currentScreenIndex)); },
      []() { applyIdleStep(idleState.displayOff(millis())); },
      [](int percent) { boardPanelBrightness(percent); },
      []() {
        // Not over the keyboard or the picker: someone is typing.
        if (!keyboardOpen && !pickerOpen) applyIdleStep(idleState.idleNow(millis(), currentScreenIndex));
      },
  });
  deviceRequests.subscribe();
  clockSync.subscribe();
  // Firmware over the air (FirmwareUpdater.h), reporting on deploy-status like a
  // project deploy.
  firmwareUpdater.setPublishStatusHandler(publishDeployStatus);
  firmwareUpdater.setClearTriggerHandler([]() { mqttClient.publish(deviceTopic("firmware"), "", true); });
  // Lit first: the display goes dark after inactivity, and a notice nobody can
  // see does not stop anyone pulling the plug.
  firmwareUpdater.setStartHandler([]() {
    applyIdleStep(idleState.displayOn(millis(), currentScreenIndex));
    wakeDisplay();
    displayAdapter.showLines({"Firmware update", "do not switch off"});
  });
  firmwareUpdater.setFailedHandler([]() {
    if (settingsOpen) drawSettings();
    else renderScreenIndex(currentScreenIndex);
  });
  mqttClient.subscribe(deviceTopic("firmware"));
  // Retained, so the broker answers with the current theme on every connect.
  mqttClient.subscribe(themeTopic());
  mqttClient.setConnectedCallback([]() {
    publishHello();
    naming.onConnected();
  });
  mqttClient.setCallback(onMqttMessage);
  if (creds.mqttHost.isEmpty()) return;
  mqttClient.connect();
  Serial.printf("[mqtt] %s:%d as %s\n", creds.mqttHost.c_str(), creds.mqttPort, mqttClient.getClientId().c_str());
}

// ------------------------------------------------------------------- wifi

// Warum es diesen ganzen Abschnitt gibt (2026-08-26):
//
// setupWiFi() lief einmal aus setup() und danach schaute niemand mehr hin -
// in loop() stand kein einziges WiFi.status(). Der Arduino-Core faengt zwar
// selbst wieder ab, aber nur fuer Gruende aus einer festen Liste
// (_is_staReconnectableReason in STA.cpp). WIFI_REASON_ASSOC_LEAVE (8) steht
// NICHT drin - "Voluntarily disconnected. Don't reconnect!" - und genau den
// schickt ein Access Point, wenn er einen Client abmeldet: Router-Neustart,
// Kanalwechsel, Deauth.
//
// Ergebnis am echten Fahrzeug: das Panel fiel zweimal an einem Tag komplett
// vom Netz (kein Ping, kein ARP, LWT gefeuert) und kam erst nach einem
// Neustart zurueck. Aus der Reichweite laufen loeste es NICHT aus - das gibt
// BEACON_TIMEOUT (200), und der steht in der Liste, weshalb der naheliegende
// Test sich immer brav wieder einrenkte.
//
// Diese Aufsicht laesst dem Core seinen Vorlauf und greift erst danach ein.
// Sie startet bewusst NICHT neu: ein Fahrzeug, das ausserhalb jeder
// Funkreichweite steht, wuerde sonst im Zehnminutentakt booten.
//
// Seit 2026-11-28 ist diese Aufsicht WiFiSupervisor (WiFiSupervisor.h), die
// Kopie, die der 4.3B und der PaperS3 2026-09-14 von hier bekamen: dieselbe
// Frist, dieselben Neuversuche, das Stromsparen nach jedem Aufbau wieder aus.
// Dazu wartet der Start nicht mehr 30 s auf das WLAN und oeffnet keinen
// Access Point mehr, wenn es nicht kommt: die Geraeteeinstellungen zeigen es,
// waehrend die Aufsicht weiter versucht (designer
// docs/2026-11-18-device-settings.md, Entscheidung 5).

// Laeuft auf dem WiFi-Event-Task, nicht in loop(). Deshalb hier nur Zahlen
// schreiben: kein Rendern, kein NVS, kein Serial-Gewitter.
static void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      wifiLastDisconnectReason = info.wifi_sta_disconnected.reason;
      wifiLastDisconnectAtMs = millis();
      wifiDisconnectCount++;
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      wifiGotIpCount++;
      // Nach einer Neuverbindung darf das Stromsparen nicht zurueckkommen
      // (gemessen 2026-08-26: 8,3 s fuer die erste Anfrage nach Leerlauf).
      // WiFiSupervisor::tick() setzt es aus, im Schleifen-Task.
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------- signalmodus
//
// Das Panel zeigt seinen eigenen Empfangspegel gross auf dem eigenen
// Display. Gebaut am 2026-08-26, weil die Suche nach den fehlenden ~32 dB
// (Chipantenne CA-C03 plus CNC-Aluminiumgehaeuse) darin besteht, das Geraet
// in die Hand zu nehmen, das Gehaeuse zu oeffnen und damit durchs Fahrzeug
// zu laufen. Wer dabei auf einen Laptop schauen muss, misst nicht das, was
// er gerade tut - und ein Wert, der ueber Netz kaeme, faellt genau dann aus,
// wenn es spannend wird.
//
// Min und Max seit dem Einschalten sind der eigentliche Nutzen: man dreht,
// oeffnet, geht ein paar Schritte - und liest hinterher ab, was das Beste
// und das Schlechteste war, ohne die ganze Zeit hinsehen zu muessen.
// Von selbst aus, damit ein vergessener Signalmodus nicht dauerhaft das
// Panel belegt. Grosszuegig bemessen: eine Messrunde durchs Fahrzeug soll
// nicht mittendrin abbrechen.
static const uint32_t SIGNAL_MODE_TIMEOUT_MS = 30UL * 60UL * 1000UL;
static const uint32_t SIGNAL_MODE_DRAW_INTERVAL_MS = 500;

static void setSignalMode(bool an) {
  if (an == signalModeActive) {
    if (an) signalModeUntilMs = millis() + SIGNAL_MODE_TIMEOUT_MS;
    return;
  }
  signalModeActive = an;
  if (an) {
    signalModeUntilMs = millis() + SIGNAL_MODE_TIMEOUT_MS;
    signalModeHaveSample = false;
    signalModeLastDrawMs = 0;  // sofort zeichnen, nicht erst nach 500ms
    Serial.println("[signal] Signalmodus an");
  } else {
    Serial.println("[signal] Signalmodus aus");
    // Zurueck auf das, was vorher zu sehen war.
    renderScreenIndex(currentScreenIndex);
  }
}

static void updateSignalMode() {
  if (!signalModeActive) return;

  const uint32_t now = millis();
  if ((int32_t)(now - signalModeUntilMs) >= 0) {
    setSignalMode(false);
    return;
  }

  // Die Anzeige waehrend einer Messrunde ausgehen zu lassen waere genau
  // falsch herum - man haelt das Geraet in der Hand und schaut drauf, ohne
  // es zu beruehren.
  lastHumanInputMs = now;

  if (now - signalModeLastDrawMs < SIGNAL_MODE_DRAW_INTERVAL_MS) return;
  signalModeLastDrawMs = now;

  if (!WiFi.isConnected()) {
    displayAdapter.showLines({"Signal", "no WiFi", String("Reason ") + String((unsigned)wifiLastDisconnectReason)});
    return;
  }

  const int8_t rssi = (int8_t)WiFi.RSSI();
  if (!signalModeHaveSample) {
    signalModeBest = rssi;
    signalModeWorst = rssi;
    signalModeHaveSample = true;
  } else {
    if (rssi > signalModeBest) signalModeBest = rssi;
    if (rssi < signalModeWorst) signalModeWorst = rssi;
  }

  // Ein Balken aus Blockzeichen, weil showLines() mit der eingebauten
  // Adafruit-Schrift zeichnet und keine Grafik anbietet - und weil eine
  // Zahl allein aus zwei Metern Entfernung schlechter zu erfassen ist als
  // eine Laenge. Skala -100 bis -40 dBm auf 12 Stellen.
  int stufen = ((int)rssi + 100) / 5;
  if (stufen < 0) stufen = 0;
  if (stufen > 12) stufen = 12;
  String balken;
  for (int i = 0; i < 12; i++) balken += (i < stufen) ? '#' : '.';

  displayAdapter.showLines({
      String(rssi) + " dBm",
      balken,
      String("max ") + String(signalModeBest),
      String("min ") + String(signalModeWorst),
  });
}

// ---------------------------------------------------- the device settings
//
// Designer docs/2026-11-18-device-settings.md, tasks/device-settings-todo.md
// K1: the same pages as on the rgbpanel boards (src/boards/rgbpanel/main.cpp),
// from the same core (settings/DeviceUi.h), laid out in the square inside the
// round glass and drawn into the canvas LVGL shows (CanvasPresenter).

static const bool SETTINGS_ROUND = true;

// What the settings show of the device right now.
static deviceui::Status settingsStatus() {
  deviceui::Status st;
  st.deviceName = naming.name().c_str();
  st.nameTaken = naming.duplicate();
  st.firmware = FIRMWARE_BUILD;
  static const std::string hardware = hardwareLine();  // settings/HardwareLine.h, #86
  st.hardware = hardware;
  st.restarts = RestartLog::line();
  st.hasProject = projectLoader.isLoaded();
  // Running, not stored: no NVS read twice a second (as on the rgbpanel boards).
  st.testInterfaceOn = testInterface.isRunning();
  if (wifiBegunMs == 0) {
    st.wifi = deviceui::WifiState::NotSetUp;
  } else if (wifi.up()) {
    st.wifi = deviceui::WifiState::Up;
    st.ssid = WiFi.SSID().c_str();
    st.ip = WiFi.localIP().toString().c_str();
    st.rssi = WiFi.RSSI();
  } else {
    st.ssid = wifi.ssid().c_str();
    // Connecting for the first 15 s after it began; after that, or once it
    // was up and went, it does not answer.
    st.wifi = (wifi.ups() == 0 && millis() - wifiBegunMs < 15000) ? deviceui::WifiState::Connecting
                                                                    : deviceui::WifiState::Lost;
  }
  if (brokerHost.isEmpty()) {
    st.mqtt = deviceui::MqttState::NotSetUp;
  } else {
    st.mqttHost = brokerHost.c_str();
    st.mqttPort = brokerPort;
    if (mqttClient.isConnected()) {
      st.mqtt = deviceui::MqttState::Up;
      mqttDownSinceMs = 0;
    } else {
      if (mqttDownSinceMs == 0) mqttDownSinceMs = millis() | 1;
      st.mqtt = (wifi.up() && millis() - mqttDownSinceMs < 8000) ? deviceui::MqttState::Connecting
                                                                 : deviceui::MqttState::Unreachable;
    }
  }
  return st;
}

static std::vector<deviceui::Item> settingsLayout() {
  const int S = SCREEN_SIZE;
  switch (settingsPage) {
    case deviceui::Page::TestPattern:
      return deviceui::layoutTestPattern(S, S, SETTINGS_ROUND);
    case deviceui::Page::Wifi:
      return deviceui::layoutWifi(wifiPage, S, S, SETTINGS_ROUND);
    case deviceui::Page::WifiPassword:
      return deviceui::layoutKeyboard(wifiKeys, "Password for " + wifiPick.ssid, false, S, S, SETTINGS_ROUND);
    case deviceui::Page::Mqtt:
      return deviceui::layoutMqtt(mqttForm, S, S, SETTINGS_ROUND);
    case deviceui::Page::Display:
      return deviceui::layoutDisplay(displayForm, S, S, SETTINGS_ROUND);
    case deviceui::Page::Pin:
      return deviceui::layoutPin(pinPad, millis(), S, S, SETTINGS_ROUND);
    case deviceui::Page::Name:
      return deviceui::layoutName(nameKeys, nameRefusal, S, S, SETTINGS_ROUND);
    case deviceui::Page::MqttField:
      return deviceui::layoutKeyboard(mqttKeys, deviceui::fieldName(mqttField),
                                      mqttField == deviceui::MqttField::Password, S, S, SETTINGS_ROUND);
    default:
      settingsPage = deviceui::Page::Main;
      return deviceui::layoutMain(settingsStatus(), S, S, SETTINGS_ROUND);
  }
}

// The page as laid out, the ring's focus on it: kept on the same page (on
// the item that acts nearest where it was, should the page have changed
// under it), dropped on a new one.
static std::vector<deviceui::Item> settingsLayoutFocused() {
  std::vector<deviceui::Item> items = settingsLayout();
  if (settingsPage != settingsFocusPage) {
    settingsFocusPage = settingsPage;
    settingsFocus = -1;
  }
  if (settingsFocus >= 0) settingsFocus = deviceui::moveFocus(items, settingsFocus, 0);
  deviceui::applyFocus(items, settingsFocus);
  return items;
}

// The page into the canvas, and the canvas to the glass.
static void drawSettings() {
  ClippedCanvas16 &c = canvasPresenter.canvas();
  if (c.getBuffer() == nullptr) return;
  const int S = SCREEN_SIZE;
  // The energy diagram's dots stay off it (energyStep stands down while open).
  energyLiftDots();
  if (canvasPresenter.transitionActive()) canvasPresenter.endTransition();
  settingsItems = settingsLayoutFocused();
  const uint32_t t0 = micros();
  if (settingsPage == deviceui::Page::TestPattern) {
    testpattern::drawBase(c, settingsFonts, settingsItems, S, S);
    const size_t bytes = (size_t)S * S * sizeof(uint16_t);
    if (patternBase == nullptr) patternBase = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (patternBase != nullptr) memcpy(patternBase, c.getBuffer(), bytes);
    testpattern::drawFingers(c, settingsFonts, &patternX, &patternY, patternFingers, S, S);
  } else {
    panelpainter::drawPage(c, settingsFonts, wantedThemeDark ? panelpainter::dark() : panelpainter::light(),
                           settingsItems, S, S, deviceui::frameBand(S, S, SETTINGS_ROUND));
    settingsCaret.restart(millis());
  }
  canvasPresenter.present();
  pumpLvgl();
  settingsDrawn = deviceui::describe(settingsPage, settingsItems);
  settingsDrawnDark = wantedThemeDark;
  Serial.printf("[settings] drew %s in %u ms\n", deviceui::pageName(settingsPage), (unsigned)((micros() - t0) / 1000));
}

// The page the settings open on: the PIN pad where the installed project has
// a PIN not yet given, else the main page. No project, no PIN.
static deviceui::Page settingsFirstPage() {
  const bool pin = projectLoader.isLoaded() && !projectLoader.getProject().settingsPin.isEmpty() && !pinPassed;
  if (pin) pinPad.entered.clear();
  return pin ? deviceui::Page::Pin : deviceui::Page::Main;
}

// --- The WiFi page

static void wifiStartScan() {
  wifi.startScan();  // WiFiSupervisor.h: also while its own network is missing (#96)
  wifiPage.scanning = true;
  wifiPage.first = 0;
}

static void wifiPollScan() {
  if (!wifiPage.scanning) return;
  if (wifi.scan() == WiFiSupervisor::Scan::Running) return;
  wifiPage.failed = wifi.scan() != WiFiSupervisor::Scan::Done;
  const int n = wifiPage.failed ? 0 : WiFi.scanComplete();
  std::vector<deviceui::Network> found;
  for (int i = 0; i < n; i++)
    found.push_back({WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
  WiFi.scanDelete();
  wifiPage.current = (wifi.up() ? WiFi.SSID() : wifi.ssid()).c_str();
  wifiPage.networks = deviceui::listNetworks(found, wifiPage.current);
  wifiPage.scanning = false;
  Serial.printf("[settings] wifi scan: %d network(s)%s\n", n < 0 ? 0 : n, wifiPage.failed ? ", the search failed" : "");
  if (settingsPage == deviceui::Page::Wifi) drawSettings();
}

static void wifiTry(const String &ssid, const String &pass) {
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

// Connected: saved, the MQTT part left as it was. Not in time: the old
// network back, or none, and the page says so.
static void wifiPollTry() {
  if (!wifiTrying) return;
  lastHumanInputMs = millis();  // someone waits for the answer
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == wifiTrySsid) {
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
  if (configStorage.loadWiFiCredentials(old) && !old.ssid.isEmpty()) {
    WiFi.disconnect(false);
    wifi.begin(old.ssid, old.password);
    wifiBegunMs = millis() | 1;
  } else {
    wifi.stop();
    wifiBegunMs = 0;
  }
  wifiPage.message = {std::string("Could not connect to ") + wifiTrySsid.c_str(), deviceui::Tone::Alarm};
  Serial.printf("[settings] wifi: \"%s\" did not connect - the old network kept\n", wifiTrySsid.c_str());
  drawSettings();
}

// --- The MQTT page

static void mqttOpen() {
  WiFiCredentials creds;
  configStorage.loadWiFiCredentials(creds);
  mqttForm = deviceui::MqttForm();
  mqttForm.host = creds.mqttHost.c_str();
  mqttForm.port = std::to_string(creds.mqttPort > 0 ? creds.mqttPort : 1883);
  mqttForm.user = creds.mqttUsername.c_str();
  mqttForm.password = creds.mqttPassword.c_str();
  settingsPage = deviceui::Page::Mqtt;
}

static void mqttTry() {
  mqttTrying = true;
  mqttTryMs = millis();
  const String host = mqttForm.host.c_str();
  const uint16_t port = (uint16_t)atoi(mqttForm.port.c_str());
  mqttForm.message = "Connecting to " + mqttForm.host + ":" + mqttForm.port + "...";
  drawSettings();
  Serial.printf("[settings] mqtt: trying %s:%u\n", host.c_str(), (unsigned)port);
  mqttClient.reconfigure(host, port, mqttForm.user.c_str(), mqttForm.password.c_str());
}

// Connected: saved, brokerHost the new one, the project's topics subscribed
// again. Not in time: the old broker back, the page says so.
static void mqttPollTry() {
  if (!mqttTrying) return;
  lastHumanInputMs = millis();
  if (mqttClient.isConnected()) {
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

// --- Opening and closing

// By a person: the setup hold, or the project's button.
static void settingsOpenByHand() {
  if (settingsOpen) return;
  settingsOpen = true;
  settingsAuto = false;
  settingsPage = settingsFirstPage();
  if (projectLoader.isLoaded()) settingsKeepMagic = SETTINGS_KEEP_MAGIC;
  openPopup = -1;
  guards.clear();
  if (keyboardOpen) closeKeyboard(false);
  if (pickerOpen) closePicker(false);
  // The gesture code forgets the contact that opened them; if a finger is
  // still down (the hold), its lift must not tap the main page.
  touchDown = false;
  setupHoldConsumed = false;
  setupHoldCountdownShown = false;
  settingsContact = touchIsDown;
  settingsSwallow = touchIsDown;
  Serial.println("[settings] opened");
  drawSettings();
}

// Back to the project; with none, only back to the main page.
static void settingsClose(const char *why) {
  if (patternBase != nullptr) heap_caps_free(patternBase);
  patternBase = nullptr;
  settingsPage = deviceui::Page::Main;
  wifiTrying = false;
  mqttTrying = false;
  pinPassed = false;
  if (!projectLoader.isLoaded()) {
    Serial.printf("[settings] %s: no project to go back to, the main page\n", why);
    return;
  }
  settingsOpen = false;
  settingsAuto = false;
  settingsKeepMagic = 0;
  canvasPresenter.invalidateSlots();
  Serial.printf("[settings] closed (%s)\n", why);
}

// --- The Display page: every choice saved and in effect at the tap.

static void displayOpen() {
  displayForm = deviceui::DisplayForm();
  displayForm.displayOffSeconds = DeviceSettings::displayOffAfterSeconds();
  displayForm.idleScreenId = DeviceSettings::idleScreenId().c_str();
  displayForm.nightScreenId = DeviceSettings::nightScreenId().c_str();
  displayForm.idleBrightness = DeviceSettings::idleBrightness();
  displayForm.dims = naming.canDim();
  keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), displayForm.layout);
  if (projectLoader.isLoaded()) {
    for (const auto &screen : projectLoader.getProject().screens) {
      displayForm.screenIds.push_back(screen.id.c_str());
      displayForm.screenNames.push_back(screen.name.c_str());
    }
  }
  settingsPage = deviceui::Page::Display;
}

static void displayChoose(int index) {
  deviceui::nextChoice(displayForm, index);
  if (index == 0) DeviceSettings::setDisplayOffAfterSeconds(displayForm.displayOffSeconds);
  if (index == 1) DeviceSettings::setIdleScreenId(displayForm.idleScreenId.c_str());
  if (index == 2) DeviceSettings::setKeyboardLayout(keyboard::layoutName(displayForm.layout));
  if (index == 4) DeviceSettings::setNightScreenId(displayForm.nightScreenId.c_str());
  if (index == 5) DeviceSettings::setIdleBrightness(displayForm.idleBrightness);
  applyDeviceSettings();
}

static void settingsAct(const deviceui::Item &item) {
  const int S = SCREEN_SIZE;
  Serial.printf("[settings] %s: %s\n", deviceui::pageName(settingsPage), deviceui::logLabel(item).c_str());
  switch (item.action) {
    case deviceui::Action::Restart:
      // A restart is a fresh start: on the project, if there is one.
      settingsKeepMagic = 0;
      delay(100);
      ESP.restart();
      break;
    case deviceui::Action::Close:
      if (!projectLoader.isLoaded()) break;
      settingsClose("Close");
      renderScreenIndex(currentScreenIndex);
      break;
    case deviceui::Action::OpenDisplay:
      displayOpen();
      drawSettings();
      break;
    case deviceui::Action::PinDigit:
    case deviceui::Action::PinBackspace:
    case deviceui::Action::PinOk: {
      const std::string pin = projectLoader.getProject().settingsPin.c_str();
      const deviceui::PinOutcome outcome = deviceui::pressPin(pinPad, item.action, item.index, pin, millis());
      if (outcome == deviceui::PinOutcome::Accepted) {
        pinPassed = true;
        settingsPage = deviceui::Page::Main;
        Serial.println("[settings] PIN accepted");
      } else if (outcome == deviceui::PinOutcome::Wrong || outcome == deviceui::PinOutcome::Locked) {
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
      if (!wifiTrying) {
        wifiPage.message = {};
        wifiStartScan();
      }
      drawSettings();
      break;
    case deviceui::Action::PreviousPage:
    case deviceui::Action::NextPage: {
      const int rows = deviceui::networkRows(S, S, SETTINGS_ROUND);
      wifiPage.first = max(0, wifiPage.first + (item.action == deviceui::Action::NextPage ? rows : -rows));
      drawSettings();
      break;
    }
    case deviceui::Action::PickNetwork:
      if (item.index < 0 || item.index >= (int)wifiPage.networks.size() || wifiTrying) break;
      wifiPick = wifiPage.networks[item.index];
      if (!wifiPick.secure) {
        wifiTry(wifiPick.ssid.c_str(), "");
        break;
      }
      wifiKeys = keyboard::State();
      keyboard::parseLayout(DeviceSettings::keyboardLayoutOrDefault().c_str(), wifiKeys.layout);
      wifiKeys.bounds = textfield::bounds(8, 63);  // WPA's own bounds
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
    case deviceui::Action::KeyPress: {
      if (settingsPage == deviceui::Page::Name) {
        const keyboard::Key *key = deviceui::keyOf(nameKeys, item.index, S, S, SETTINGS_ROUND);
        if (key == nullptr) break;
        const keyboard::Outcome outcome = keyboard::press(nameKeys, *key);
        if (outcome == keyboard::Outcome::Cancel) settingsPage = deviceui::Page::Main;
        if (outcome == keyboard::Outcome::Send) {
          const devicename::Problem p = naming.rename(nameKeys.text.c_str());
          nameRefusal = devicename::reason(p);
          if (p == devicename::Problem::None) settingsPage = deviceui::Page::Main;
          Serial.printf("[settings] name: %s\n", p == devicename::Problem::None ? naming.name().c_str() : nameRefusal.c_str());
        }
        drawSettings();
        break;
      }
      if (settingsPage == deviceui::Page::MqttField) {
        const keyboard::Key *key = deviceui::keyOf(mqttKeys, item.index, S, S, SETTINGS_ROUND);
        if (key == nullptr) break;
        const keyboard::Outcome outcome = keyboard::press(mqttKeys, *key);
        if (outcome == keyboard::Outcome::Send) deviceui::takeField(mqttForm, mqttField, mqttKeys.text);
        if (outcome != keyboard::Outcome::None) settingsPage = deviceui::Page::Mqtt;
        drawSettings();
        break;
      }
      const keyboard::Key *key = deviceui::keyOf(wifiKeys, item.index, S, S, SETTINGS_ROUND);
      if (key == nullptr) break;
      const keyboard::Outcome outcome = keyboard::press(wifiKeys, *key);
      if (outcome == keyboard::Outcome::Cancel) settingsPage = deviceui::Page::Wifi;
      if (outcome == keyboard::Outcome::Send) {
        wifiTry(wifiPick.ssid.c_str(), wifiKeys.text.c_str());
        break;
      }
      drawSettings();
      break;
    }
    case deviceui::Action::Back:
      if (settingsPage == deviceui::Page::Pin) {
        // No PIN, no settings: back to the project.
        settingsClose("PIN not given");
        renderScreenIndex(currentScreenIndex);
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
      // Off is harmless, so it asks for nothing (decision 15); as hil-off does.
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

// The finger, as the settings see it: down while the chip reports it, and
// for RELEASE_DEBOUNCE_MS after - a shorter silence is a scan gap.
static bool settingsFinger(unsigned long now) {
  if (touchIsDown) {
    settingsLastDownMs = now;
    settingsLastX = touchX;
    settingsLastY = touchY;
    return true;
  }
  return settingsLastDownMs != 0 && now - settingsLastDownMs < RELEASE_DEBOUNCE_MS;
}

// The test pattern's pass: the finger drawn where it lies (this chip reports
// one), as often as the panel takes it; a long press goes back (decision 11).
static void testPatternLoop(unsigned long now, bool finger) {
  if (finger) {
    if (idleAsleep()) idleWakeByTouch();
    else if (displayIsOff) wakeDisplay();
    lastHumanInputMs = now;
  }
  if (patternBack.sample(finger ? 1 : 0, settingsLastX, settingsLastY, now)) {
    settingsPage = deviceui::Page::Main;
    if (patternBase != nullptr) heap_caps_free(patternBase);
    patternBase = nullptr;
    // The finger that held is still down: its lift must not tap the main page.
    settingsContact = true;
    settingsSwallow = true;
    Serial.println("[settings] test pattern: long press, back to the main page");
    drawSettings();
    return;
  }
  const uint8_t n = finger ? 1 : 0;
  const bool changed = n != patternFingers || (n && (patternX != settingsLastX || patternY != settingsLastY));
  if (!changed || now - patternDrawnMs < 33 || patternBase == nullptr) return;
  patternFingers = n;
  patternX = settingsLastX;
  patternY = settingsLastY;
  ClippedCanvas16 &c = canvasPresenter.canvas();
  memcpy(c.getBuffer(), patternBase, (size_t)SCREEN_SIZE * SCREEN_SIZE * sizeof(uint16_t));
  testpattern::drawFingers(c, settingsFonts, &patternX, &patternY, patternFingers, SCREEN_SIZE, SCREEN_SIZE);
  canvasPresenter.present();
  patternDrawnMs = now;
}

// The ring on the settings (K2): each detent moves the focus to the next
// item that acts, or the one before; the first shows it where it starts.
static void settingsTurn(int32_t detents) {
  if (settingsPage == deviceui::Page::TestPattern || settingsItems.empty()) return;
  lastHumanInputMs = millis();
  settingsFocus = deviceui::moveFocus(settingsItems, settingsFocus, (int)detents);
  drawSettings();
}

// The key (the T-Encoder Pro's ring), or a tap beside every item: the
// focused item acts as a tap on it would; with none shown yet, it shows.
static void settingsPress() {
  if (settingsPage == deviceui::Page::TestPattern) return;
  lastHumanInputMs = millis();
  if (settingsFocus < 0 || settingsFocus >= (int)settingsItems.size()) {
    settingsTurn(1);
    return;
  }
  const deviceui::Item item = settingsItems[settingsFocus];
  Serial.printf("[settings] press on \"%s\"\n", deviceui::logLabel(item).c_str());
  settingsAct(item);
}

// The keyboard whose line the open page shows, or nullptr.
static keyboard::State *settingsKeys() {
  if (settingsPage == deviceui::Page::WifiPassword) return &wifiKeys;
  if (settingsPage == deviceui::Page::MqttField) return &mqttKeys;
  if (settingsPage == deviceui::Page::Name) return &nameKeys;
  return nullptr;
}

// The cursor to `back` characters before the end: the line alone is drawn,
// so it follows a finger.
static void settingsMoveCaret(int back) {
  keyboard::State *keys = settingsKeys();
  if (keys == nullptr) return;
  settingsCaret.restart(millis());
  if (keys->back == back) return;
  keys->back = back;
  settingsItems = settingsLayoutFocused();
  settingsDrawn = deviceui::describe(settingsPage, settingsItems);
  const deviceui::Item *line = deviceui::typedLine(settingsItems);
  if (line == nullptr) return;
  panelpainter::drawTypedLine(canvasPresenter.canvas(), settingsFonts,
                              wantedThemeDark ? panelpainter::dark() : panelpainter::light(), *line, true);
  canvasPresenter.presentRegion(line->x, line->y, line->x + line->w - 1, line->y + line->h - 1);
}

// Every pass while the settings are open: the state looked at twice a second
// and drawn again when what it says changed; a tap acts where it went down
// and came up on the same item.
static void settingsLoop() {
  const unsigned long now = millis();
  wifiPollScan();
  wifiPollTry();
  mqttPollTry();
  const bool finger = settingsFinger(now);
  if (settingsPage == deviceui::Page::TestPattern) {
    testPatternLoop(now, finger);
    return;
  }
  if (now - settingsCheckMs >= 500) {
    settingsCheckMs = now;
    if (deviceui::describe(settingsPage, settingsLayoutFocused()) != settingsDrawn || settingsDrawnDark != wantedThemeDark)
      drawSettings();
  }
  // The cursor's blink, between two drawings of the page: it alone, so a key
  // pressed meanwhile waits for nothing.
  if (!idleAsleep() && settingsCaret.tick(now)) {
    const deviceui::Item *typed = deviceui::typedLine(settingsItems);
    if (typed != nullptr) {
      const panelpainter::Palette palette = wantedThemeDark ? panelpainter::dark() : panelpainter::light();
      ClippedCanvas16 &c = canvasPresenter.canvas();
      panelpainter::drawTypedLine(c, settingsFonts, palette, *typed, settingsCaret.on);
      const panelpainter::Box box = panelpainter::typedGeometry(settingsFonts, *typed).caret;
      canvasPresenter.presentRegion(box.x, box.y, box.x + box.w - 1, box.y + box.h - 1);
    }
  }
  if (finger && !settingsContact) {
    settingsContact = true;
    settingsDownX = settingsLastX;
    settingsDownY = settingsLastY;
    settingsSwallow = idleAsleep();  // a first touch on a dark display only wakes it
    if (settingsSwallow) idleWakeByTouch();
    lastHumanInputMs = now;
    // A keyboard's key types as the finger lands; its lift is then nothing.
    if (!settingsSwallow) {
      const deviceui::Item *line = deviceui::typedLine(settingsItems);
      const deviceui::Item *at = deviceui::itemAt(settingsItems, settingsDownX, settingsDownY);
      if (line != nullptr && settingsKeys() != nullptr && deviceui::takesCaret(*line, settingsDownX, settingsDownY)) {
        settingsSwallow = true;
        const int back = panelpainter::caretAt(settingsFonts, *line, settingsDownX);
        settingsCaretDrag.begin(settingsDownX, back);
        settingsMoveCaret(back);
      } else if (at != nullptr && deviceui::actsOnPress(*at)) {
        settingsSwallow = true;
        if (settingsFocus >= 0) settingsFocus = (int)(at - settingsItems.data());
        const deviceui::Item key = *at;  // the page is laid out anew while it acts
        settingsAct(key);
      }
    }
  } else if (finger) {
    lastHumanInputMs = now;
    const keyboard::State *keys = settingsKeys();
    if (settingsCaretDrag.active && keys != nullptr)
      settingsMoveCaret(settingsCaretDrag.at(settingsLastX, textfield::textLength(keys->text)));
  } else if (settingsContact) {
    settingsContact = false;
    settingsCaretDrag.active = false;
    if (!settingsSwallow) {
      const deviceui::Item *down = deviceui::itemAt(settingsItems, settingsDownX, settingsDownY);
      const deviceui::Item *up = deviceui::itemAt(settingsItems, settingsLastX, settingsLastY);
      if (down != nullptr && down == up) {
        // On an item: it acts, and the ring goes on from there.
        if (settingsFocus >= 0) settingsFocus = (int)(down - settingsItems.data());
        settingsAct(*down);
      } else if (down == nullptr && up == nullptr && settingsFocus >= 0) {
        // Beside every item, with the ring's focus shown: the tap is the
        // knob's press (it has no key), the focused item acts (K2).
        settingsPress();
      }
    }
    settingsSwallow = false;
  }
}

// The touch lines over USB (TestInterfaceSwitch.h): registered at boot,
// before the network, since a first setup has none. One finger: the chip
// reports one.
static void setupUsbTouch() {
  testInterfaceSwitch.setTurn([](int detents) { usbDetents += detents; });
#if BOARD_KEY_PIN >= 0
  testInterfaceSwitch.setPress([]() { usbPress = true; });
#endif
  testInterfaceSwitch.setUi([]() -> String {
    return settingsOpen ? String(deviceui::describe(settingsPage, settingsItems).c_str()) : String();
  });
  testInterfaceSwitch.setFrame([]() -> const ClippedCanvas16 * { return canvasPresenter.hasCanvas() ? &canvasPresenter.canvas() : nullptr; });
  testInterfaceSwitch.setTouch([](const int16_t *xs, const int16_t *ys, uint8_t n, bool down) {
    if (down && n > 0) {
      touchX = xs[0];
      touchY = ys[0];
    }
    touchIsDown = down && n > 0;
    // Held against the real chip, which reads idle, for as long as the line
    // keeps refreshing it; a lift ends it at once.
    touchInjectUntilMs = touchIsDown ? millis() + TOUCH_INJECT_HOLD_MS : 0;
  });
}

static void setupWiFi() {
  WiFiCredentials creds;
  const bool haveCreds = configStorage.loadWiFiCredentials(creds) && !creds.ssid.isEmpty();
  // Before WiFi.begin(), so a failure on the first attempt leaves its reason too.
  WiFi.onEvent(onWiFiEvent);

  if (!haveCreds) {
    // No access point any more (decision 1): the settings say WiFi is not set
    // up. The radio and the network stack come up all the same, without
    // joining anything - the test interface below opens a socket, and lwIP
    // asserts on one opened before its stack exists; the scan needs station
    // mode anyway.
    Serial.println("[wifi] no credentials - the device settings show it");
    wifiStation();
  } else {
    displayAdapter.showLines({"Connecting", "to WiFi...", creds.ssid});
    uint32_t holdBackMs = 0;
    if (lateWifiMagic == LATE_WIFI_MAGIC) {
      lateWifiMagic = 0;
      lateWifiBootSeconds = lateWifiSeconds;
      holdBackMs = lateWifiSeconds * 1000UL;
      Serial.printf("[wifi] held back %us by ?set=latewifi\n", (unsigned)lateWifiSeconds);
    }
    // The name goes out with the first DHCP request (designer
    // docs/2026-12-02-device-name-and-commands.md).
    wifi.setHostname(DeviceSettings::effectiveDeviceName(mqttClient.getClientId()));
    wifi.begin(creds.ssid, creds.password, holdBackMs);
    wifiBegunMs = millis() | 1;
    // A wait, not a verdict: ten seconds, then on either way.
    for (int i = 0; i < 40 && !wifi.up(); i++) {
      wifi.tick();
      delay(250);
    }
    if (wifi.up()) {
      creds.lastIP = WiFi.localIP().toString();
      creds.lastRSSI = WiFi.RSSI();
      configStorage.saveWiFiCredentials(creds);
      Serial.printf("[wifi] connected: %s (%d dBm)\n", creds.lastIP.c_str(), creds.lastRSSI);
    } else {
      Serial.println("[wifi] no WiFi yet - carrying on, the supervisor keeps trying");
    }
  }

  // The settings open by themselves with no WiFi (decision 5) or no project,
  // and again after a deploy that came while a person had them open. Decided
  // before the project loads, so it is not drawn first and then covered.
  const bool kept = settingsKeepMagic == SETTINGS_KEEP_MAGIC;
  settingsOpen = kept || !wifi.up();
  settingsAuto = !kept;

  setupMqtt(creds);
  loadAndRenderProject();
  if (!projectLoader.isLoaded()) {
    // No project: the status screen of #80. Nothing to go back to.
    settingsOpen = true;
    settingsAuto = true;
  }
  if (settingsOpen) {
    settingsPage = settingsFirstPage();
    drawSettings();
  }
  subscribeToAllTopics();

  testInterface.setScreenSwitchHandler(renderScreenIndex);
  testInterface.setTopicValueHandler([](const String &topic) { return projectLoader.getTopicValue(topic); });
#if INPUT_DEBUG
  testInterface.setPanelShadowHandler([]() -> const uint16_t * { return panelShadow; });
  // Guarded with the rest of the diagnosis surface: the suppression
  // window it writes to only exists in that build, so registering it
  // unconditionally would break the moment INPUT_DEBUG is turned off -
  // a build failure hiding in a flag nobody flips often.
  testInterface.setTouchHandler([](int16_t x, int16_t y, bool down) {
    touchX = x;
    touchY = y;
    touchIsDown = down;
    // A lift ends the hold rather than extending it, so the release
    // debounce runs against the real panel (also reading idle) instead
    // of against 400ms of frozen injected state.
    touchInjectUntilMs = down ? millis() + TOUCH_INJECT_HOLD_MS : 0;
  });
#endif
  // Apply a saved setting immediately. Without this the value sits in
  // NVS and the running firmware keeps the one it read at boot -
  // someone changes the timeout, watches nothing happen, and concludes
  // it did not save.
  testInterface.setSignalModeHandler([](int wunsch) -> bool {
    setSignalMode(wunsch < 0 ? !signalModeActive : (wunsch != 0));
    return signalModeActive;
  });
  testInterface.setSettingsChangedHandler(applyDeviceSettings);
  testInterface.setScreenListHandler(buildScreenListJson);
  testInterface.setInputHandler([](const String &buttonId, bool deferRender, int count) {
    dispatchDetents(buttonId.c_str(), count);
    // The navigation rate limit is there for a physical turn, where the
    // next detent is milliseconds away. An HTTP caller is not turning
    // anything: it dispatches one input and photographs the panel the
    // moment this returns, so a withheld frame would hand it the
    // previous screen - a race that reads exactly like "the action never
    // ran". Forced out here rather than left to the leading edge, which
    // only happens to cover it while navFrameMs stays below the time a
    // snapshot takes.
    if (!deferRender) renderPendingScreen();
  });
#if INPUT_DEBUG
  // GET /api/debug?set=touchPeriodMs=30 adjusts the touch sample
  // period per request - the polling-rate hypothesis is tested over
  // HTTP rather than one reflash per candidate value.
  testInterface.setPickerHandler([]() -> String {
    if (!pickerOpen) return String("{\"open\":false}");
    return String(timepicker::describe(pickerState, pickerFrame).c_str());
  });
  testInterface.setKeyboardHandler([]() -> String {
    if (!keyboardOpen) return String("{\"open\":false}");
    return String(keyboard::describe(keyboardState, keyboardFrame).c_str());
  });
  testInterface.setDebugHandler([](const String &setArg) {
    // ?set=clock...: the board's clock (ClockSync::debug).
    {
      const String c = clockSync.debug(setArg);
      if (c.length()) return c;
    }
    // ?set=saver=<s>: the screen saver after s seconds instead of 24 h.
    // Only an AMOLED answers: hil/night-screen.js asks to know whether a saver is there.
    if (BOARD_AMOLED && setArg.startsWith("saver=")) {
      const long v = setArg.substring(6).toInt();
      if (v >= 1 && v <= 86400) {
        saverAfterMs = (uint32_t)v * 1000UL;
        idleState.configure(idleConfig());
      }
      return String(String("saver after ") + String(saverAfterMs / 1000) + " s\n");
    }
    if (setArg.startsWith("touchPeriodMs=")) {
      long v = setArg.substring(14).toInt();
      if (v >= 1 && v <= 500) touchPeriodMs = (uint32_t)v;
    } else if (setArg.startsWith("navFrameMs=")) {
      // 0 lifts the limit entirely (every detent repaints), which is how
      // the before/after can be compared without reflashing.
      long v = setArg.substring(11).toInt();
      if (v >= 0 && v <= 2000) navFrameMs = (uint32_t)v;
    }
    // Plain text rather than the JSON blob: this one is read by a human
    // who is asking why something did not appear.
    // set=theme=dark|light: what schaltli/state/theme would do, without
    // a broker - for the HIL dark pass and for looking at it by hand.
    if (setArg.startsWith("theme=")) {
      wantedThemeDark = themevariant::isDarkPayload(setArg.substring(6));
      applyWantedTheme();
    }
    // set=restart: a restart as after a power cut, half a second after
    // this answer - for the HIL checks that nothing is kept over one
    // (designer contract 2.9: a local topic starts at initial again).
    if (setArg == "restart") {
      restartAtMs = millis() + 500;
      return String("restarting");
    }
    // set=settings: the open settings page as hil-ui describes it over USB,
    // for a test that has only the network ("none" when none is open).
    if (setArg == "settings") {
      return settingsOpen ? String(deviceui::describe(settingsPage, settingsItems).c_str()) : String("none");
    }
    // set=latewifi=<s>: a restart whose WiFi.begin() is held back that long,
    // longer than the boot waits - a WiFi that does not answer, for the
    // settings' HIL (as on the rgbpanel boards, hil/settings-wifi-late.js).
    if (setArg.startsWith("latewifi=")) {
      lateWifiSeconds = (uint32_t)setArg.substring(9).toInt();
      lateWifiMagic = LATE_WIFI_MAGIC;
      restartAtMs = millis() + 500;
      return String(String("restarting with WiFi held back ") + String(lateWifiSeconds) + " s\n");
    }
    // set=charts: the charts' history it holds (ChartFeed::describe).
    if (setArg == "charts") return chartFeed.describe();
    // set=camerastats=reset, set=cameraperiod=<ms>: for the Camera's HIL.
    if (setArg == "camerastats=reset") cameraResetStats();
    if (setArg.startsWith("cameraperiod=")) cameraFeed.setMinPeriodMs((uint32_t)setArg.substring(13).toInt());
    // ?set=chartpulse=off stills the NowPoint for a test comparing pixels; =on again.
    if (setArg == "chartpulse=off" || setArg == "chartpulse=on") {
      chartFeed.setPulsing(setArg == "chartpulse=on");
      return chartFeed.describe();
    }
    if (setArg == "describe") {
      return screenRenderer ? screenRenderer->describeScreen(currentScreenIndex)
                            : String("no renderer\n");
    }
    return buildDebugJson();
  });
#endif
  // Bound with or without an address: it answers once the WiFi is there.
  if (testInterface.begin(canvasPresenter.canvas())) {
    Serial.println("[test] test interface on :80");
    // Said again now that it answers: MQTT may have connected before
    // it started, and the hello then emptied test-interface.
    if (mqttClient.isConnected()) publishHello();
  }
  // What hil-diag adds over USB: the broker connection and its history.
  testInterfaceSwitch.setDiag([]() {
    return wifi.report() + "hostname " + WiFiSupervisor::currentHostname() + ", name " + naming.name() +
           (naming.duplicate() ? " (another device is named the same)" : "") + "\n" + String("mqtt ") + (mqttClient.isConnected() ? "connected" : "down") +
           " (connects " + String(mqttClient.connectCount()) + ", reconnect attempts " + String(mqttClient.reconnectCount()) +
           ", last state " + String(mqttClient.lastDisconnectState()) + "), test interface " +
           (testInterface.isRunning() ? "running" : "off");
  });
}

// ------------------------------------------------------------------ entry

void setup() {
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
  delay(500);

  // Pin releases and the panel's power or backlight (BoardHardware.h).
  boardEarlyInit();
  displayOffAfterMs = DeviceSettings::displayOffAfterSeconds() * 1000UL;
  lastHumanInputMs = millis();
  // Read before the project loads, because loadAndRenderProject() renders
  // the idle screen and has to know which one that is.
  idleScreenId = DeviceSettings::idleScreenId();
  nightScreenId = DeviceSettings::nightScreenId();
  idleBrightness = DeviceSettings::idleBrightness();
  Serial.printf("[display] blanking after %us of inactivity%s\n",
                (unsigned)(displayOffAfterMs / 1000), displayOffAfterMs == 0 ? " (never)" : "");
  Serial.printf("[display] idle screen \"%s\"%s\n", idleScreenId.c_str(),
                idleScreenId.isEmpty() ? " (none - stays where it is)" : "");

  boardTouchBegin();

  // The clock is the board's (BoardHardware.h).
  bool gfxOk = boardPanelBegin();
  Serial.printf("gfx->begin() = %s\n", gfxOk ? "true" : "false");
  gfx->fillScreen(RGB565_BLACK);

  // Formats on first boot; holds /PROJECT and the staged upload zip.
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed - project install/load unavailable");
  }
  configStorage.begin();

  lv_init();
  // This buffer is read twice per chunk and from two directions: LVGL walks
  // the canvas into it, then draw16bitRGBBitmap streams it out to the panel.
  // In PSRAM both halves pay external-memory latency, and the DMA out of it
  // cannot run at full rate. Measured with it in PSRAM (2026-08-21): 24.6ms
  // of QSPI per full frame against a theoretical ~13ms at 40MHz x4.
  //
  // 360x60x2 = 43200 bytes, which internal DRAM has room for at ~50% static
  // usage. Falling back rather than failing if it does not: a slower flush
  // is a far better outcome than a device that will not start, and the
  // fallback is visible in GET /api/debug's drawBufInternal so a timing
  // measurement can never be read against the wrong allocation.
  size_t bufPixels = SCREEN_SIZE * 60;
  const size_t bufBytes = bufPixels * sizeof(lv_color_t);
  lvBuf1 = (lv_color_t *)heap_caps_malloc(bufBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  drawBufInternal = lvBuf1 != nullptr;
  if (!drawBufInternal) {
    Serial.printf("[lvgl] %u-byte draw buffer did not fit in internal RAM - using PSRAM (slower flush)\n",
                  (unsigned)bufBytes);
    lvBuf1 = (lv_color_t *)heap_caps_malloc(bufBytes, MALLOC_CAP_SPIRAM);
  }
  Serial.printf("[lvgl] draw buffer: %u bytes in %s RAM\n", (unsigned)bufBytes,
                drawBufInternal ? "internal" : "PS");
  lv_disp_draw_buf_init(&draw_buf, lvBuf1, NULL, bufPixels);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_SIZE;
  disp_drv.ver_res = SCREEN_SIZE;
  disp_drv.flush_cb = dispFlushCb;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = touchReadCb;
  lv_indev_drv_register(&indev_drv);

#if INPUT_DEBUG
  // Allocated before the first flush can happen. A failure is not fatal -
  // /panel.bmp simply says it has nothing, and everything else runs as
  // usual.
  panelShadow = (uint16_t *)heap_caps_malloc((size_t)SCREEN_SIZE * SCREEN_SIZE * sizeof(uint16_t),
                                             MALLOC_CAP_SPIRAM);
  if (panelShadow == nullptr) {
    Serial.println("[panel] no shadow buffer - GET /panel.bmp will be unavailable");
  } else {
    memset(panelShadow, 0, (size_t)SCREEN_SIZE * SCREEN_SIZE * sizeof(uint16_t));
  }
#endif

  if (!canvasPresenter.begin()) {
    Serial.println("FATAL: no canvas - nothing can be rendered");
    return;
  }

#if INPUT_DEBUG
  // Coexists with the decoder: the recorder is edge interrupts, the
  // decoder polls from its own esp_timer - see the recorder's comment.
  beginWaveformRecorder();
#endif
  boardEncoderBegin();

  setupUsbTouch();
  setupWiFi();
}

// ---------------------------------------------------------------------------
// The energy diagram's motion (designer docs/2026-10-11-energy-diagram.md,
// decision 10; device contract 2.8), as on the 4.3B: a Flow's dots running
// along its lines, a Sankey's wave through its bands, ten steps a second at
// the end of loop(), none while a finger is down, a popup or the screen
// menu is up, a swipe runs or the screen is dark.
//
// The difference is where the picture lives. LVGL shows the canvas itself
// (CanvasPresenter, zero-copy), so the dots go into the canvas, and a still
// copy of it puts their old boxes back. Whatever else writes the canvas
// lifts the dots first (energyLiftDots), so the canvas it leaves has none;
// its present() then says the still copy is old. Only the rectangle a step
// changed goes to LVGL (presentRegion).
// ---------------------------------------------------------------------------
static const uint32_t ENERGY_STEP_MS = 100;
static std::vector<ColorScreenRenderer::EnergyAnimation> energyAnims;
static uint32_t energySeenPresents = UINT32_MAX;
static int energySeenScreen = -1;
static uint16_t *energyStill = nullptr;  // the canvas without dots, SCREEN_SIZE x SCREEN_SIZE
static double energyWave = 0;
static std::vector<std::pair<std::string, double>> energyDotPhases;  // "<diagram>/<node>" -> phase
struct EnergyDotBox { int16_t x, y; };
static std::vector<EnergyDotBox> energyDotBoxes;
static const int16_t ENERGY_DOT_BOX = 10;  // DOT_R 3.5, its soft edge and a pixel either side
static unsigned long energyLastStepMs = 0, energyLastMotionMs = 0, energyWindowMs = 0;
static uint32_t energySteps = 0, energyWindowSteps = 0, energyDotsUs = 0, energyWaveUs = 0, energyFlushUs = 0;
static float energyStepsPerSecond = 0;
static size_t energyDotCount = 0;
// The longest step, apart: one that worked the moving parts out again after
// a redraw (the still copy, the Sankey's runs), and an ordinary one.
static uint32_t energyWorstStepUs = 0, energyWorstRecomputeUs = 0;

static double &energyDotPhase(const std::string &key) {
  for (auto &p : energyDotPhases)
    if (p.first == key) return p.second;
  energyDotPhases.push_back({key, 0.0});
  return energyDotPhases.back().second;
}

struct EnergyDirty {
  int16_t x0 = INT16_MAX, y0 = INT16_MAX, x1 = -1, y1 = -1;
  void add(int16_t ax, int16_t ay, int16_t bx, int16_t by) {
    x0 = std::min(x0, ax);
    y0 = std::min(y0, ay);
    x1 = std::max(x1, bx);
    y1 = std::max(y1, by);
  }
};

// The dots' old boxes back from the still copy.
static void energyRestoreDots(EnergyDirty &dirty) {
  if (energyStill == nullptr) {
    energyDotBoxes.clear();
    return;
  }
  uint16_t *dst = canvasPresenter.canvas().getBuffer();
  const int16_t W = SCREEN_SIZE, H = SCREEN_SIZE;
  for (const EnergyDotBox &b : energyDotBoxes) {
    const int16_t x0 = std::max<int16_t>(0, b.x), x1 = std::min<int16_t>(W, b.x + ENERGY_DOT_BOX);
    if (x1 <= x0) continue;
    for (int16_t y = std::max<int16_t>(0, b.y); y < std::min<int16_t>(H, b.y + ENERGY_DOT_BOX); y++)
      memcpy(dst + (size_t)y * W + x0, energyStill + (size_t)y * W + x0, (size_t)(x1 - x0) * sizeof(uint16_t));
    dirty.add(x0, b.y, x1 - 1, b.y + ENERGY_DOT_BOX - 1);
  }
  energyDotBoxes.clear();
}

static void energyLiftDots() {
  if (energyDotBoxes.empty()) return;
  EnergyDirty dirty;
  energyRestoreDots(dirty);
  canvasPresenter.presentRegion(dirty.x0, dirty.y0, dirty.x1, dirty.y1);
}

// The pull tabs' nudge (designer device contract 2.10): towards the middle
// and back once every 5 s, the tabs' rectangles redrawn while it moves. Not
// while a finger, a slide or a popup is up, the display is off, or the test
// interface runs - there the tabs stand still at rest, so a snapshot never
// catches one half way.
static int pullTabShownNudge = 0;
static int pullTabShownScreen = -1;

static void pullTabStep() {
  if (screenRenderer == nullptr || !projectLoader.isLoaded() || displayIsOff || touchIsDown || dragActive || dragAnimating ||
      signalModeActive || settingsOpen || pendingScreenRender || canvasPresenter.transitionActive() || openPopup >= 0)
    return;
  const int nudge = testInterface.isRunning() ? 0 : screengraph::nudgeAt((long)millis());
  if (currentScreenIndex != pullTabShownScreen) {
    // A screen drawn anew drew its tabs at the nudge in force.
    pullTabShownScreen = currentScreenIndex;
    pullTabShownNudge = screenRenderer->pullTabNudge();
  }
  if (nudge == pullTabShownNudge) return;
  screenRenderer->setPullTabNudge(nudge);
  pullTabShownNudge = nudge;
  for (const screengraph::Rect &r : screenRenderer->pullTabRegions(currentScreenIndex)) {
    if (!screenRenderer->renderScreenRegion(currentScreenIndex, r.x, r.y, r.width, r.height)) continue;
    canvasPresenter.presentRegion(r.x, r.y, r.x + r.width - 1, r.y + r.height - 1);
  }
}

// The NowPoint's pulse (designer docs/2026-10-16-charts.md decisions 9 and
// 13): a ring widening from it and fading, once every 1.8 s, about 20 frames
// a second - only the boxes around the points drawn again. Not while a finger
// is down, a slide runs, a popup is open or the display is off; stilled by
// ?set=chartpulse=off, and then drawn once without a ring.
static unsigned long chartPulseLastMs = 0;
static bool chartPulseShown = false;

static void chartPulseStep() {
  if (screenRenderer == nullptr || !projectLoader.isLoaded() || displayIsOff || touchIsDown || dragActive || dragAnimating ||
      signalModeActive || settingsOpen || pendingScreenRender || canvasPresenter.transitionActive() || openPopup >= 0)
    return;
  const unsigned long now = millis();
  if (now - chartPulseLastMs < 50) return;
  chartPulseLastMs = now;
  const bool on = chartFeed.pulsing();
  if (!on && !chartPulseShown) return;
  chartPulseShown = on;
  screenRenderer->setChartPulse(on ? (double)(now % chartshapes::PULSE_MS) / chartshapes::PULSE_MS : -1);
  const std::vector<ColorScreenRenderer::PulseBox> boxes = screenRenderer->chartPulseBoxes();
  for (const ColorScreenRenderer::PulseBox &b : boxes) {
    const int16_t x0 = max<int16_t>(0, b.x), y0 = max<int16_t>(0, b.y);
    const int16_t x1 = min<int16_t>(SCREEN_SIZE, b.x + b.w), y1 = min<int16_t>(SCREEN_SIZE, b.y + b.h);
    if (x1 <= x0 || y1 <= y0) continue;
    if (!screenRenderer->renderScreenRegion(currentScreenIndex, x0, y0, x1 - x0, y1 - y0)) continue;
    canvasPresenter.presentRegion(x0, y0, x1 - 1, y1 - 1);
  }
}

static void energyStep() {
  if (screenRenderer == nullptr || !projectLoader.isLoaded() || displayIsOff || touchIsDown || dragActive ||
      dragAnimating || signalModeActive || settingsOpen || pendingScreenRender || canvasPresenter.transitionActive())
    return;
  const unsigned long now = millis();
  if (now - energyLastStepMs < ENERGY_STEP_MS) return;
  const double dt = (energyLastMotionMs ? now - energyLastMotionMs : ENERGY_STEP_MS) / 1000.0;
  energyLastMotionMs = now;
  energyLastStepMs += ENERGY_STEP_MS;
  if (now - energyLastStepMs >= 2 * ENERGY_STEP_MS) energyLastStepMs = now;

  const int screen = activeScreen();
  const uint32_t t0 = micros();
  EnergyDirty dirty;
  uint16_t *canvasBuf = canvasPresenter.canvas().getBuffer();
  const int16_t W = SCREEN_SIZE, H = SCREEN_SIZE;
  // Not the renderer's count of diagrams drawn: the neighbours drawn into
  // the spare canvases count too, and leave this one as it was.
  const bool recompute = canvasPresenter.presentCount() != energySeenPresents || screen != energySeenScreen;
  if (recompute) {
    // Someone else drew: the canvas has no dots (they were lifted), and is
    // the still picture from now on.
    energyDotBoxes.clear();
    energyAnims = screenRenderer->energyAnimations(screen);
    energySeenPresents = canvasPresenter.presentCount();
    energySeenScreen = screen;
    if (energyAnims.empty()) return;
    if (energyStill == nullptr)
      energyStill = (uint16_t *)heap_caps_malloc((size_t)W * H * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (energyStill == nullptr) {
      // No room for the still copy: the diagram stands, as drawn.
      energyAnims.clear();
      return;
    }
    // Only the diagrams' rows: the whole screen is 259 KB, about 12 ms.
    int16_t rowLo = 0, rowHi = H - 1;
    const ProjectConfig &project = projectLoader.getProject();
    if (screen >= 0 && screen < (int)project.screens.size()) {
      int16_t lo = INT16_MAX, hi = -1;
      bool nested = false;
      for (const auto &obj : project.screens[screen].objects) {
        if (obj.type == "energy-diagram") {
          lo = std::min<int16_t>(lo, obj.y);
          hi = std::max<int16_t>(hi, obj.y + obj.height - 1);
        } else if (!obj.children.empty()) {
          nested = true;  // a diagram in a panel stands where its parent puts it
        }
      }
      if (!nested && hi >= lo) {
        rowLo = std::max<int16_t>(0, lo);
        rowHi = std::min<int16_t>(H - 1, hi);
      }
    }
    memcpy(energyStill + (size_t)rowLo * W, canvasBuf + (size_t)rowLo * W, (size_t)(rowHi - rowLo + 1) * W * sizeof(uint16_t));
  } else {
    energyRestoreDots(dirty);
  }
  if (energyAnims.empty() || energyStill == nullptr) return;

  // The dots: on by their pace, drawn over the still picture.
  energyDotCount = 0;
  for (const auto &a : energyAnims) {
    for (const auto &l : a.lines) {
      double &phase = energyDotPhase(std::string(a.id.c_str()) + "/" + l.id);
      phase = energydiagram::advanceDots(phase, dt, l.watts);
      // A storage's dots run on into its track, lighter on the bar, fading.
      std::vector<energydiagram::PathDot> path;
      if (l.storage)
        path = energydiagram::storageDots(l.line, l.node, phase, l.gives, l.watts);
      else
        for (const energydiagram::Point &p : energydiagram::dotsOnLine(l.line, phase, l.gives, l.watts)) path.push_back({p.x, p.y, 1, false, true});
      for (const energydiagram::PathDot &d : path) {
        const uint16_t ink = d.onBar ? energydiagram::mix565(l.colour, 0xFFFF, (int)energydiagram::jsRound(energydiagram::BAR_DOT_LIGHT * 256)) : l.colour;
        const int strength = (int)energydiagram::jsRound(d.alpha * 256);
        ColorScreenRenderer::energyDotPixels(d.x, d.y, [&](int16_t x, int16_t y, uint8_t c) {
          if (x < 0 || y < 0 || x >= W || y >= H) return;
          canvasBuf[(size_t)y * W + x] = energydiagram::mix565(energyStill[(size_t)y * W + x], ink, c * strength / 16);
        });
        const EnergyDotBox box{(int16_t)(lroundf(d.x) - ENERGY_DOT_BOX / 2), (int16_t)(lroundf(d.y) - ENERGY_DOT_BOX / 2)};
        dirty.add(box.x, box.y, box.x + ENERGY_DOT_BOX - 1, box.y + ENERGY_DOT_BOX - 1);
        energyDotBoxes.push_back(box);
        energyDotCount++;
      }
    }
  }
  const uint32_t t1 = micros();

  // The wave: a row of colours per band - a column's colour is by its x
  // alone -, each run of the band's whole pixels copied from it into the
  // canvas and the still copy.
  energyWave = energydiagram::advanceWave(energyWave, dt);
  static std::vector<uint16_t> row;
  row.resize(W);
  for (const auto &a : energyAnims) {
    if (!a.sankey) continue;
    for (uint8_t band = 0; band < a.bandRgb.size(); band++) {
      int16_t lo = INT16_MAX, hi = -1;
      for (const auto &r : a.runs)
        if (r.band == band) {
          lo = std::min(lo, r.x0);
          hi = std::max(hi, r.x1);
        }
      if (hi < lo) continue;
      for (int16_t x = lo; x <= hi; x++) row[x] = ColorScreenRenderer::energyWaveColour(a, band, x, energyWave);
      for (const auto &r : a.runs) {
        if (r.band != band) continue;
        const size_t at = (size_t)r.y * W + r.x0, n = (size_t)(r.x1 - r.x0 + 1) * sizeof(uint16_t);
        memcpy(canvasBuf + at, row.data() + r.x0, n);
        memcpy(energyStill + at, row.data() + r.x0, n);
        dirty.add(r.x0, r.y, r.x1, r.y);
      }
    }
  }
  const uint32_t tf = micros();
  canvasPresenter.presentRegion(dirty.x0, dirty.y0, dirty.x1, dirty.y1);
  energyFlushUs += micros() - tf;
  uint32_t &worst = recompute ? energyWorstRecomputeUs : energyWorstStepUs;
  worst = std::max<uint32_t>(worst, micros() - t0);
  energyDotsUs += t1 - t0;
  energyWaveUs += tf - t1;
  energySteps++;
  energyWindowSteps++;
  if (now - energyWindowMs >= 2000) {
    energyStepsPerSecond = energyWindowSteps * 1000.0f / (now - energyWindowMs);
    energyWindowSteps = 0;
    energyWindowMs = now;
  }
}

static String energyReport() {
  if (energyAnims.empty()) return "still (no diagram with Motion on this screen)";
  const float n = energySteps ? (float)energySteps : 1.0f;
  return String((unsigned)energyAnims.size()) + " diagram(s), " + String((unsigned)energyDotCount) + " dots, " +
         String(energyStepsPerSecond, 1) + " steps/s, per step: dots " + String(energyDotsUs / n / 1000.0f, 2) + " ms, wave " +
         String(energyWaveUs / n / 1000.0f, 2) + " ms, invalidate " + String(energyFlushUs / n / 1000.0f, 2) + " ms; worst step " +
         String(energyWorstStepUs / 1000.0f, 1) + " ms, worst after a redraw " + String(energyWorstRecomputeUs / 1000.0f, 1) + " ms";
}

// The Camera on what is shown: the feed runs while one is visible. Each new
// picture is drawn by redrawing its rectangle, which puts what lies above it
// back on top, and handed to LVGL like any other region.
static const uint32_t CAMERA_STALE_MS = 1000;
static bool cameraMissingShown = false;

static void cameraStep() {
  const ScreenObject *camera = nullptr;
  if (screenRenderer != nullptr && projectLoader.isLoaded() && !displayIsOff && !settingsOpen && !signalModeActive) {
    const ProjectConfig &project = projectLoader.getProject();
    const int index = activeScreen();
    if (index >= 0 && index < (int)project.screens.size())
      for (const ScreenObject &o : project.screens[index].objects)
        if (o.properties.camera) {
          camera = &o;
          break;
        }
  }
  if (camera == nullptr) {
    if (cameraFeed.active()) cameraFeed.stop();
    return;
  }
  if (!cameraFeed.active() || cameraFeed.objectId() != camera->id) {
    cameraFeed.start(camera->id, camera->properties.camera->url, camera->properties.camera->username,
                     camera->properties.camera->password, camera->width, camera->height);
    cameraMissingShown = false;
  }
  // While a finger moves the page the pictures wait; the feed goes on.
  if (touchIsDown || dragActive || dragAnimating || pendingScreenRender || canvasPresenter.transitionActive()) return;
  int16_t w = 0, h = 0;
  if (cameraFeed.takeNewest() != nullptr) {
    cameraMissingShown = false;
    w = cameraFeed.width();
    h = cameraFeed.height();
  } else if (!cameraMissingShown && cameraFeed.pictureAgeMs() > CAMERA_STALE_MS) {
    cameraFeed.forgetShown();
    cameraMissingShown = true;
    w = camera->width;
    h = camera->height;
  }
  if (w <= 0 || h <= 0) return;
  if (screenRenderer->renderScreenRegion(activeScreen(), camera->x, camera->y, w, h))
    canvasPresenter.presentRegion(camera->x, camera->y, camera->x + w - 1, camera->y + h - 1);
}

// One frame of the styled needles' swing, every 16 ms at most, as on the
// 4.3B (boards/rgbpanel/main.cpp): the faces that moved drawn again and
// handed to LVGL. Only the screen on the glass; a screen change or a new
// project starts every needle at rest.
static void instrumentStep() {
  static unsigned long lastFrameMs = 0;
  static int framedScreen = -1;
  static const void* framedProject = nullptr;
  // A dark panel swings nothing: every needle stands on its value, so the
  // glass shows the right one the moment it wakes.
  // Nor behind the device settings: values wait there, as with the keyboard.
  if (displayIsOff || settingsOpen) instrumentMotion.reset();
  if (!screenRenderer || !projectLoader.isLoaded() || displayIsOff || settingsOpen) return;
  const ProjectConfig& project = projectLoader.getProject();
  const int screen = activeScreen();
  if (screen != framedScreen || framedProject != (const void*)&project.screens) {
    instrumentMotion.reset();
    framedScreen = screen;
    framedProject = (const void*)&project.screens;
  }
  const unsigned long now = millis();
  if (now - lastFrameMs < 16) return;
  lastFrameMs = now;
  const Screen* shown = screenOrPopupAt(project, screen);
  if (!shown) return;
  static std::vector<InstrumentMotion::Box> boxes;
  // A swing that ended on the last frame is counted whole, then the next.
  instrumentMotion.settleCheck();
  instrumentMotion.update(shown->objects, (uint32_t)now, [](const ScreenObject& o) { return screenRenderer->instrumentAt(o); }, boxes);
  for (const InstrumentMotion::Box& b : boxes) {
    const uint32_t f0 = micros();
    if (screenRenderer->renderScreenRegion(screen, b.x, b.y, b.w, b.h))
      canvasPresenter.presentRegion(b.x, b.y, b.x + b.w - 1, b.y + b.h - 1);
    const uint32_t took = micros() - f0;
    instrumentFrames++;
    instrumentMotion.frameDrawn((uint32_t)millis());
    if (took > instrumentWorstFrameUs) instrumentWorstFrameUs = took;
  }
}

void loop() {
  if (pendingHostnameAtMs && (long)(millis() - pendingHostnameAtMs) >= 0) {
    pendingHostnameAtMs = 0;
    wifi.setHostname(pendingHostname);
  }
  const uint32_t cameraLoopNowUs = micros();
  if (cameraLoopLastUs != 0 && cameraLoopNowUs - cameraLoopLastUs > cameraLoopMaxGapUs)
    cameraLoopMaxGapUs = cameraLoopNowUs - cameraLoopLastUs;
  cameraLoopLastUs = cameraLoopNowUs;
#if INPUT_DEBUG
  const uint32_t loopStart = millis();
#endif
  // LV_TICK_CUSTOM (LVGL calling Arduino's millis() from a .c translation
  // unit) never worked in this build - lv_tick_get() stayed at 0 even after a
  // full clean rebuild, so no periodic timer ever ran past the first paint.
  // Driving the tick manually sidesteps it entirely.
  // Before lv_timer_handler(), so LVGL and the gesture detector both work
  // from the same single reading of a register that clears when read.
  PHASE("sampleTouch", sampleTouch());

  if (restartAtMs != 0 && (long)(millis() - restartAtMs) >= 0) ESP.restart();
  pinPad.tick(millis());

  // The charts' history: what the shown screen reads, subscribed when the
  // screen, its range or the day changed; drawn again when it arrived.
  if (projectLoader.isLoaded()) {
    const ProjectConfig &project = projectLoader.getProject();
    const int popup = openPopup >= 0 ? openPopup - (int)project.screens.size() : -1;
    if (chartFeed.due() || currentScreenIndex != chartFeedScreen || popup != chartFeedPopup) {
      chartFeedScreen = currentScreenIndex;
      chartFeedPopup = popup;
      chartFeed.update(project, currentScreenIndex, popup, mqttClient);
    }
    if (chartFeed.takeRedraw() && !settingsOpen && currentScreenIndex < (int)project.screens.size() &&
        (ChartFeed::hasChart(project.screens[currentScreenIndex].objects) || popup >= 0)) {
      canvasPresenter.invalidateSlots();
      renderScreenIndex(currentScreenIndex);
    }
  }

  // What this display wrote to its local topics, taken in as arrivals.
  if (!localWrites.empty()) {
    std::vector<std::pair<String, String>> writes;
    writes.swap(localWrites);
    for (const auto &w : writes) applyTopicValue(w.first, w.second);
  }

  // Ein losgelassener Balken, dessen Endwert nie beantwortet wurde: dann gilt
  // doch das letzte Wort der Anlage (Entscheidung 6c) - nur spaeter.
  if (!levelAwaitValue.isEmpty() && (long)(millis() - levelAwaitUntilMs) >= 0) {
    levelAwaitValue = "";
    if (screenRenderer != nullptr && !levelAskedTopic.isEmpty()) {
      screenRenderer->clearAskedValue();
      levelAskedTopic = "";
      canvasPresenter.invalidateSlots();
      renderScreenIndex(currentScreenIndex);
    }
  }

  lv_tick_inc(5);
  PHASE("lvgl", pumpLvgl());

  PHASE("http", testInterface.handleClient());
  // Vor dem MQTT-Abschnitt: ohne WLAN bricht mqttClient.loop() ohnehin sofort
  // ab, und eine gerade wiederhergestellte Verbindung soll im selben
  // Durchlauf genutzt werden koennen.
  // Not while a picked network is tried: wifiPollTry() has yet to save it.
  if (wifi.tick() && settingsOpen && settingsAuto && projectLoader.isLoaded() && !wifiTrying) {
    // Opened by the device for a missing WiFi: closed again now it is back.
    settingsClose("wifi up");
    renderScreenIndex(currentScreenIndex);
  }
  // Nach superviseWiFi(), damit ein gerade wiederhergestelltes WLAN im
  // selben Durchlauf schon einen Pegel liefert statt "kein WLAN".
  PHASE("signal", updateSignalMode());
  PHASE("mqtt", mqttClient.loop());
  PHASE("subscribe", subscribeToAllTopics());

  // The device settings take the touch while open; the gestures wait.
  if (settingsOpen) PHASE("settings", settingsLoop());
  else PHASE("touch", pollTouchGesturesRecorded());
  PHASE("drag", updateDragAnimation());
  updateDisplayBlanking();
  if (!settingsOpen) PHASE("prerender", prerenderNeighbours());
  watchForOffCentre();
  PHASE("encoder", pollEncoder());
  pollKey();

  // The rate limit's trailing edge - see navigateToScreen. Placed after this
  // pass's input polling so a detent that just arrived is already included
  // in the frame it triggers, and so the screen a turn ends on is always
  // painted even when the last detent fell inside a closed window.
  if (pendingScreenRender && (millis() - lastNavRenderMs) >= navFrameMs) {
    renderPendingScreen();
  }

  // No serial reporting here on purpose - the recorder is read over
  // GET /api/debug, so nothing needs a COM port open (see the recorder's
  // own comment for why that matters on this board).

  // Run here, after mqttClient.loop() has returned and PubSubClient's own
  // call stack has unwound - see onMqttMessage() for why this cannot happen
  // inside the callback.
  if (pendingDeploy) {
    pendingDeploy = false;
    String payload = pendingDeployPayload;
    pendingDeployPayload = "";
    deployManager.handleDeployMessage(payload);
  }
  firmwareUpdater.service();
  deviceRequests.service();
  clockSync.service();
  // A Clock on the screen shown (designer docs/2026-12-06-clock.md): drawn
  // again each second with seconds, each minute without, at once when the
  // time arrives. The knob's screen is drawn whole.
  if (screenRenderer && projectLoader.isLoaded() && !settingsOpen) {
    const Screen *shown = screenOrPopupAt(projectLoader.getProject(), activeScreen());
    if (shown && clockSync.due(shown->objects, [](int16_t, int16_t, int16_t, int16_t) {})) {
      canvasPresenter.invalidateSlots();
      renderScreenIndex(currentScreenIndex);
    }
  }
  testInterfaceSwitch.service();
  // Guarded controls' covers: open, wait, drop, the arrows bob (docs/2026-11-15-guard.md).
  guards.tick(millis());
  if (!keyboardOpen && !pickerOpen) PHASE("energy", energyStep());
  // A released wheel settling onto its value, a frame per pass.
  if (pickerOpen && !touchDown) {
    const uint32_t now = millis();
    const bool moved = timepicker::animate(pickerState.hour, now) | timepicker::animate(pickerState.minute, now);
    if (moved) presentPicker();
  }
  PHASE("pull tabs", pullTabStep());
  PHASE("chart pulse", chartPulseStep());
  PHASE("camera", cameraStep());
  PHASE("instrument", instrumentStep());

  delay(5);
#if INPUT_DEBUG
  const uint32_t loopMs = millis() - loopStart;
  if (loopMs > worstLoopMs) {
    worstLoopMs = loopMs;
    worstLoopAtMs = millis();
  }
#endif
}
