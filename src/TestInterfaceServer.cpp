#include "TestInterfaceServer.h"
#include <Update.h>
#include "FirmwareImage.h"
#include "DeviceInfo.h"
#include "DeviceSettingsEndpoint.h"
#include "DeviceSettings.h"
#include "DeviceSettingsHTML.h"
#include "project/ProjectInstaller.h"
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <lwip/sockets.h>

bool TestInterfaceServer::begin(ClippedCanvas16& canvas, uint16_t port) {
  if (serverRunning_) return true;
  // Off from the factory (DeviceSettings.h): nothing listens until someone
  // switched it on at the device, with a password (contract §6, #70).
  if (!DeviceSettings::testInterfaceOn()) {
    Serial.println("[TestInterface] off - switch it on over USB (hil-on <password>)");
    return false;
  }
  password_ = DeviceSettings::testInterfacePassword();

  canvas_ = &canvas;
  webServer_ = new WebServer(port);
  // WebServer keeps only the request headers it is told to.
  const char* headers[] = {"Authorization"};
  webServer_->collectHeaders(headers, 1);
  guarded("/snapshot.bmp", HTTP_GET, [this]() { this->handleSnapshot(); });
  guarded("/panel.bmp", HTTP_GET, [this]() { this->handlePanel(); });
  guarded("/api/screen", HTTP_POST, [this]() { this->handleScreenSwitch(); });
  guarded("/api/mqtt", HTTP_POST, [this]() { this->handleMqttConfigure(); });
  guarded("/api/forget-wifi", HTTP_POST, [this]() { this->handleForgetWiFi(); });
  guarded("/api/wifi", HTTP_POST, [this]() { this->handleWiFiConfigure(); });
  guarded("/api/scan", HTTP_GET, [this]() { this->handleWiFiScan(); });
  guarded("/api/topic-values", HTTP_GET, [this]() { this->handleGetTopicValues(); });
  guarded("/api/input", HTTP_POST, [this]() { this->handleInput(); });
  guarded("/api/touch", HTTP_POST, [this]() { this->handleTouch(); });
  guarded("/api/battery", HTTP_POST, [this]() {
    if (!batteryHandler_) return sendJSONResponse(false, "This device does not measure a battery");
    const bool measured = webServer_->arg("measured") == "1";
    if (!measured && !webServer_->hasArg("volts")) return sendJSONResponse(false, "Missing 'volts' or 'measured=1'");
    batteryHandler_(measured, webServer_->arg("volts"), webServer_->arg("charging") == "1" || webServer_->arg("charging") == "true");
    sendJSONResponse(true, measured ? "Battery: measured again" : "Battery: made up");
  });
  guarded("/api/picker", HTTP_GET, [this]() {
    webServer_->send(200, "application/json", pickerHandler_ ? pickerHandler_() : String("{\"open\":false}"));
  });
  guarded("/api/keyboard", HTTP_GET, [this]() {
    webServer_->send(200, "application/json", keyboardHandler_ ? keyboardHandler_() : String("{\"open\":false}"));
  });
  // What the filesystem is holding, and why the last install refused. A
  // project install writes the upload to LittleFS before unpacking it, so a
  // filesystem with no room refuses installs while the device otherwise
  // behaves perfectly - it renders, answers, reports healthy. Without this
  // the only way to see that was a serial monitor, whose attach resets the
  // board.
  guarded("/api/fs", HTTP_GET, [this]() { this->handleFilesystemInfo(); });
  // Device settings, served in normal operation rather than only from the
  // setup AP, as before the AP went (2026-11-28; the device's own settings
  // screen has them too). Needing to put a device into setup mode to change
  // how long its screen stays lit would have meant taking it off the network
  // to adjust a display preference.
  guarded("/settings", HTTP_GET, [this]() { this->handleSettingsPage(); });
  guarded("/api/device-settings", HTTP_GET, [this]() { this->handleSettingsGet(); });
  guarded("/api/device-settings", HTTP_POST, [this]() { this->handleSettingsSave(); });
  // Signalmodus an/aus. Absichtlich auch per GET: umgeschaltet wird das vom
  // Handy im selben Netz, waehrend man das Panel in der Hand haelt - und
  // dort tippt man eine URL in den Browser, keinen POST.
  guarded("/api/signal", HTTP_GET, [this]() { this->handleSignalMode(); });
  guarded("/api/signal", HTTP_POST, [this]() { this->handleSignalMode(); });
  guarded("/api/debug", HTTP_GET, [this]() {
    webServer_->send(200, "application/json",
                     debugHandler_ ? debugHandler_(webServer_->arg("set")) : String("{}"));
  });
  guarded(
      "/api/project", HTTP_POST, [this]() { this->handleProjectUploadComplete(); },
      [this]() { this->handleProjectUploadChunk(); });
  guarded(
      "/api/firmware", HTTP_POST, [this]() { this->handleFirmwareUploadComplete(); },
      [this]() { this->handleFirmwareUploadChunk(); });
  webServer_->begin();
  serverRunning_ = true;

  Serial.printf("[TestInterface] listening on port %u, with a password: /snapshot.bmp, /api/screen, /api/project, /api/firmware\n", port);
  return true;
}

// Every request carries the password: `Authorization: Bearer <password>`,
// or `?pw=<password>` for what a person types into a browser (the signal
// mode, /settings). Anything else is refused, and an upload's bytes are
// dropped before they reach the filesystem.
bool TestInterfaceServer::authorized() {
  if (password_.isEmpty()) return false;
  if (webServer_->header("Authorization") == "Bearer " + password_) return true;
  return webServer_->hasArg("pw") && webServer_->arg("pw") == password_;
}

void TestInterfaceServer::guarded(const char* uri, HTTPMethod method, std::function<void()> handler) {
  webServer_->on(uri, method, [this, handler]() {
    if (!authorized()) {
      webServer_->send(401, "text/plain", "The test interface needs its password");
      return;
    }
    handler();
  });
}

void TestInterfaceServer::guarded(const char* uri, HTTPMethod method, std::function<void()> complete, std::function<void()> chunk) {
  webServer_->on(
      uri, method,
      [this, complete]() {
        if (!authorized()) {
          webServer_->send(401, "text/plain", "The test interface needs its password");
          return;
        }
        complete();
      },
      [this, chunk]() {
        if (authorized()) chunk();
      });
}

void TestInterfaceServer::sendJSONResponse(bool success, const String& message) {
  JsonDocument doc;
  doc["success"] = success;
  doc["message"] = message;
  String output;
  serializeJson(doc, output);
  webServer_->send(success ? 200 : 400, "application/json", output);
}

void TestInterfaceServer::handleSignalMode() {
  if (!signalModeHandler_) {
    sendJSONResponse(false, "Signal mode is not available on this device");
    return;
  }

  // Ohne Parameter umschalten - das ist der Aufruf, den man vom Handy aus
  // macht, und zweimal dieselbe URL soll an und wieder aus bedeuten.
  int wunsch = -1;
  if (webServer_->hasArg("on")) {
    const String v = webServer_->arg("on");
    wunsch = (v == "1" || v == "true" || v == "on") ? 1 : 0;
  }

  const bool aktiv = signalModeHandler_(wunsch);

  JsonDocument doc;
  doc["success"] = true;
  doc["signalMode"] = aktiv;
  String output;
  serializeJson(doc, output);
  webServer_->send(200, "application/json", output);
}

void TestInterfaceServer::handleScreenSwitch() {
  if (!webServer_->hasArg("index")) {
    sendJSONResponse(false, "Missing 'index' parameter");
    return;
  }
  if (!screenSwitchHandler_) {
    sendJSONResponse(false, "Screen switching is not available on this device");
    return;
  }

  int index = webServer_->arg("index").toInt();
  if (!screenSwitchHandler_(index)) {
    sendJSONResponse(false, "Invalid screen index or render failed: " + String(index));
    return;
  }

  JsonDocument doc;
  doc["success"] = true;
  doc["screenIndex"] = index;
  String output;
  serializeJson(doc, output);
  webServer_->send(200, "application/json", output);
}

// Writes the same NVS namespace this board's own setup UI uses, so a HIL
// orchestrator can point the device at a test broker without a human
// touching the screen. Applied on the next boot, matching how the settings
// are read (setupMqtt() in main.cpp reads them once at startup).
void TestInterfaceServer::handleMqttConfigure() {
  if (!webServer_->hasArg("host") || !webServer_->hasArg("port")) {
    sendJSONResponse(false, "Missing MQTT host or port");
    return;
  }
  int port = webServer_->arg("port").toInt();
  if (port <= 0 || port > 65535) {
    sendJSONResponse(false, "Invalid port number");
    return;
  }

  Preferences prefs;
  prefs.begin("mqtt", false);
  prefs.putString("protocol", webServer_->hasArg("protocol") ? webServer_->arg("protocol") : String("mqtt"));
  prefs.putString("host", webServer_->arg("host"));
  prefs.putString("port", String(port));
  prefs.putString("user", webServer_->arg("username"));
  prefs.putString("pass", webServer_->arg("password"));
  prefs.end();

  sendJSONResponse(true, "MQTT configuration saved - reboot to apply");
}

// POST /api/input  id=swipe-up | button-0 | button-1 | ...
//
// Runs whatever action the current screen binds to that input, exactly as
// the real gesture or knob would. Deliberately does NOT simulate the gesture
// itself - swipe decoding and quadrature decoding still need a human's hands
// to verify - but everything downstream of "an input fired" becomes testable
// without one, which is the part that changes most often.
// A page, not only an endpoint: these are the settings a person changes by
// hand, and "curl the device" is no answer for someone who wants their
// screen to stay lit a little longer.
void TestInterfaceServer::handleSettingsPage() {
  // What was the Device tab of the setup portal's config page, in a
  // standalone shell; the portal went with the access point (2026-11-28).
  // See DeviceSettingsHTML.h.
  //
  // The styling repeats the config page's class names rather than its own
  // former dark theme, from the days the form was met in both places.
  String page = F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
                  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<title>Schaltli Device Settings</title><style>"
                  "*{margin:0;padding:0;box-sizing:border-box}"
                  "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Arial,sans-serif;"
                  "background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);min-height:100vh;padding:20px}"
                  ".container{max-width:600px;margin:0 auto;background:white;border-radius:16px;"
                  "box-shadow:0 20px 60px rgba(0,0,0,0.3);overflow:hidden}"
                  ".header{background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);color:white;"
                  "padding:30px;text-align:center}"
                  ".header h1{font-size:28px;margin-bottom:5px}"
                  ".header p{opacity:0.9;font-size:14px}"
                  ".body{padding:30px}"
                  ".form-group{margin-bottom:20px}"
                  "label{display:block;margin-bottom:8px;font-weight:600;color:#333}"
                  "input,select{width:100%;padding:12px;border:2px solid #e0e0e0;border-radius:8px;"
                  "font-size:15px;transition:border-color 0.3s}"
                  "input:focus,select:focus{outline:none;border-color:#667eea}"
                  ".hint{opacity:.65;font-size:13px;margin-top:6px;line-height:1.45}"
                  ".btn{width:100%;padding:15px;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);"
                  "color:white;border:none;border-radius:8px;font-size:16px;font-weight:600;cursor:pointer}"
                  ".message{padding:15px;border-radius:8px;margin-bottom:20px;display:none}"
                  ".message.show{display:block}"
                  ".message.success{background:#e8f5e9;color:#2e7d32;border-left:4px solid #4caf50}"
                  ".message.error{background:#ffebee;color:#c62828;border-left:4px solid #f44336}"
                  "</style></head><body><div class=\"container\">"
                  "<div class=\"header\"><h1>Device Settings</h1><p>");
  page += DEVICE_ID;
  page += F("</p></div><div class=\"body\">");
  page += DEVICE_SETTINGS_TAB_HTML;
  page += F("</div></div><script>");
  page += DEVICE_SETTINGS_JS;
  page += F("</script></body></html>");
  webServer_->send(200, "text/html", page);
}

void TestInterfaceServer::handleSettingsGet() {
  const String screens = screenListHandler_ ? screenListHandler_() : String("[]");
  webServer_->send(200, "application/json", DeviceSettingsEndpoint::currentJson(screens));
}

void TestInterfaceServer::handleSettingsSave() {
  String message;
  if (!DeviceSettingsEndpoint::save(*webServer_, message)) {
    sendJSONResponse(false, message);
    return;
  }
  // Applied live rather than at the next boot - see setSettingsChangedHandler.
  if (settingsChangedHandler_) settingsChangedHandler_();
  sendJSONResponse(true, message);
}

void TestInterfaceServer::handleTouch() {
  if (!touchHandler_) {
    sendJSONResponse(false, "Touch injection is not available on this device");
    return;
  }
  if (!webServer_->hasArg("x") || !webServer_->hasArg("y")) {
    sendJSONResponse(false, "Missing 'x'/'y' parameter");
    return;
  }
  const int16_t x = (int16_t)webServer_->arg("x").toInt();
  const int16_t y = (int16_t)webServer_->arg("y").toInt();
  // Absent means down: a drag is mostly down-samples, and the lift is the
  // one call that has to say so.
  const bool down = webServer_->arg("down") != "0";
  if (webServer_->hasArg("x2") || webServer_->hasArg("y2")) {
    if (!twoFingerTouchHandler_) {
      sendJSONResponse(false, "Two fingers are not available on this device");
      return;
    }
    const int16_t x2 = (int16_t)webServer_->arg("x2").toInt();
    const int16_t y2 = (int16_t)webServer_->arg("y2").toInt();
    twoFingerTouchHandler_(x, y, x2, y2, down);
    sendJSONResponse(true, String("Touch ") + (down ? "down" : "up") + " at " + x + "," + y + " and " + x2 + "," + y2);
    return;
  }
  touchHandler_(x, y, down);
  sendJSONResponse(true, String("Touch ") + (down ? "down" : "up") + " at " + x + "," + y);
}

void TestInterfaceServer::handleInput() {
  if (!webServer_->hasArg("id")) {
    sendJSONResponse(false, "Missing 'id' parameter");
    return;
  }
  if (!inputHandler_) {
    sendJSONResponse(false, "Input dispatch is not available on this device");
    return;
  }
  String id = webServer_->arg("id");
  // defer=1 reproduces a physical burst: the frame may be withheld by the
  // navigation rate limit instead of being forced out before the ack.
  const bool deferRender = webServer_->arg("defer") == "1";
  const int count = webServer_->hasArg("count") ? max(1, (int)webServer_->arg("count").toInt()) : 1;
  inputHandler_(id, deferRender, count);
  sendJSONResponse(true, "Dispatched " + id);
}

// GET /api/topic-values?topics=a,b,c -> {"a": "...", "b": "...", ...}
//
// Exists so an orchestrator can wait for a published MQTT value to actually
// land before snapshotting, rather than sleeping and hoping. A snapshot
// taken a few milliseconds early captures the previous value and looks
// exactly like a rendering bug, which is an expensive thing to chase.
void TestInterfaceServer::handleGetTopicValues() {
  if (!topicValueHandler_) {
    sendJSONResponse(false, "Topic value lookup is not available on this device");
    return;
  }

  String topicsParam = webServer_->arg("topics");
  JsonDocument doc;
  int start = 0;
  while (start <= (int)topicsParam.length()) {
    int comma = topicsParam.indexOf(',', start);
    String topic = (comma == -1) ? topicsParam.substring(start) : topicsParam.substring(start, comma);
    topic.trim();
    if (!topic.isEmpty()) doc[topic] = topicValueHandler_(topic);
    if (comma == -1) break;
    start = comma + 1;
  }

  String output;
  serializeJson(doc, output);
  webServer_->send(200, "application/json", output);
}

// Clears the stored network and reboots, which lands the device in its
// device settings (the AP setup portal until 2026-11-28). Deliberately leaves the MQTT namespace and the installed
// project alone - this is "put me back in setup", not a factory wipe, and
// re-entering broker settings after every WiFi change would be needless.
//
// The M5 Dial gets here with a long button press. This board has no button,
// so without an endpoint there was no route back into setup short of a
// reflash - and no way to exercise a first setup in a test at all.
void TestInterfaceServer::handleForgetWiFi() {
  Preferences prefs;
  if (prefs.begin("wifi", false)) {
    prefs.clear();
    prefs.end();
  }
  sendJSONResponse(true, "WiFi credentials cleared - rebooting into the device settings");
  // Let the response actually reach the caller before the reset.
  delay(500);
  ESP.restart();
}

// Moves the device to another network without the setup portal: stores the
// new SSID and password and reboots onto them. The broker is left as it is -
// POST /api/mqtt first when the new network has its own. Used by the
// designer's hil/boards-network.js to take every board from the home network
// to the camper's and back. A wrong password strands the device the same way
// the portal would, so the script checks /api/scan sees the network first.
void TestInterfaceServer::handleWiFiConfigure() {
  String ssid = webServer_->arg("ssid");
  if (ssid.isEmpty() || !webServer_->hasArg("password")) {
    sendJSONResponse(false, "Missing SSID or password");
    return;
  }
  Preferences prefs;
  if (!prefs.begin("wifi", false)) {
    sendJSONResponse(false, "Failed to save WiFi credentials");
    return;
  }
  prefs.putString("ssid", ssid);
  prefs.putString("pass", webServer_->arg("password"));
  prefs.end();
  sendJSONResponse(true, "WiFi credentials saved - rebooting to join " + ssid);
  delay(500);
  ESP.restart();
}

// The networks this device can hear from where it stands, as the setup
// portal's scan reports them: {"networks":[{"ssid","rssi","encryption"}]}.
// Blocks the loop for the two or three seconds a scan takes.
void TestInterfaceServer::handleWiFiScan() {
  int n = WiFi.scanNetworks();
  JsonDocument doc;
  JsonArray networks = doc["networks"].to<JsonArray>();
  for (int i = 0; i < n; i++) {
    JsonObject network = networks.add<JsonObject>();
    network["ssid"] = WiFi.SSID(i);
    network["rssi"] = WiFi.RSSI(i);
    network["encryption"] = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "open" : "encrypted";
  }
  WiFi.scanDelete();
  String output;
  serializeJson(doc, output);
  webServer_->send(200, "application/json", output);
}

void TestInterfaceServer::handleProjectUploadChunk() {
  HTTPUpload& upload = webServer_->upload();

  if (upload.status == UPLOAD_FILE_START) {
    // A previous interrupted attempt may have left this open - LittleFS
    // refuses to remove/reopen an already-open path, so close first.
    if (uploadFile_) uploadFile_.close();
    if (LittleFS.exists("/temp_upload.zip")) LittleFS.remove("/temp_upload.zip");
    uploadFile_ = LittleFS.open("/temp_upload.zip", FILE_WRITE);
    if (!uploadFile_) Serial.println("[TestInterface] temp_upload.zip open failed");
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (uploadFile_) uploadFile_.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    installed_ = false;
    if (!uploadFile_) return;
    uploadFile_.close();

    if (!LittleFS.exists("/temp_upload.zip")) return;
    File checkFile = LittleFS.open("/temp_upload.zip", "r");
    if (!checkFile) return;
    size_t fileSize = checkFile.size();
    checkFile.close();
    if (fileSize < 100) {
      // Almost always a short *write*, not a short upload: LittleFS fails
      // the write when it is full and what lands on disk is a stub. Say so
      // with the numbers - a bare "zip too small" sent two perfectly good
      // uploads chasing the wrong problem.
      lastInstallError_ = "upload landed as only " + String(fileSize) +
                          " bytes - filesystem has " +
                          String(LittleFS.totalBytes() - LittleFS.usedBytes()) +
                          " of " + String(LittleFS.totalBytes()) + " bytes free";
      Serial.printf("[TestInterface] %s\n", lastInstallError_.c_str());
      LittleFS.remove("/temp_upload.zip");
      return;
    }

    bool ok = validateAndInstallZip();
    LittleFS.remove("/temp_upload.zip");

    if (ok) {
      lastInstallError_ = "";
      // Rebooted once the answer is out (handleProjectUploadComplete), to
      // pick the newly-installed /PROJECT/project.json up fresh rather than
      // rebuild live render state mid-request. Rebooting here, before it,
      // left every caller without an answer: curl waited out its 25 s on
      // each of 28 installs of a test:all (2026-10-12).
      installed_ = true;
    } else {
      Serial.println("[TestInterface] install failed");
    }
  }
}

void TestInterfaceServer::handleProjectUploadComplete() {
  if (!installed_) {
    sendJSONResponse(false, lastInstallError_.isEmpty() ? String("install failed") : lastInstallError_);
    return;
  }
  installed_ = false;
  sendJSONResponse(true, "Installed - rebooting");
  // A second for the answer to reach the caller before the reset.
  delay(1000);
  ESP.restart();
}

// Writes the incoming image into the app slot that is NOT running.
//
// Update refuses an image whose header is not for this chip, and refuses to
// finish one whose length does not match what the header declares, so a
// truncated upload or a file for another board fails at end() rather than
// leaving half an image marked bootable. The running slot is untouched
// either way: the worst case of a failed update is a device that is still
// on the firmware it had.
//
// No authentication, deliberately consistent with the rest of this server -
// anyone who can reach it can already install a project, clear the WiFi and
// read the screen. The trust boundary is the network, and saying so is
// better than a password that would make it look otherwise.
//
// And refuses an image built for another board, which Update cannot see: the
// knob's firmware has a perfectly valid ESP32-S3 header. The stream has to
// have carried this board's marker by the end, or the upload is aborted
// before end() - see FirmwareImage.h.
static FirmwareImage::IdentityScanner s_uploadIdentity;

void TestInterfaceServer::handleFirmwareUploadChunk() {
  HTTPUpload& upload = webServer_->upload();

  if (upload.status == UPLOAD_FILE_START) {
    firmwareError_ = "";
    s_uploadIdentity.reset();
    Serial.printf("[TestInterface] firmware upload: %s\n", upload.filename.c_str());
    // UPDATE_SIZE_UNKNOWN: a multipart upload does not announce its length,
    // and the image header carries it anyway.
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      firmwareError_ = String("could not start: ") + Update.errorString();
      Serial.printf("[TestInterface] %s\n", firmwareError_.c_str());
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (!firmwareError_.isEmpty()) return;
    s_uploadIdentity.feed(upload.buf, upload.currentSize);
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      firmwareError_ = String("write failed: ") + Update.errorString();
      Serial.printf("[TestInterface] %s\n", firmwareError_.c_str());
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (!firmwareError_.isEmpty()) {
      Update.abort();
      return;
    }
    if (!s_uploadIdentity.found()) {
      firmwareError_ = String("not a firmware image for ") + DEVICE_ID + " - refused, nothing installed";
      Serial.printf("[TestInterface] %s\n", firmwareError_.c_str());
      Update.abort();
      return;
    }
    if (!Update.end(true)) {
      firmwareError_ = String("could not finish: ") + Update.errorString();
      Serial.printf("[TestInterface] %s\n", firmwareError_.c_str());
      return;
    }
    Serial.printf("[TestInterface] firmware installed, %u bytes\n", (unsigned)upload.totalSize);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    firmwareError_ = "upload aborted";
    Update.abort();
  }
}

void TestInterfaceServer::handleFirmwareUploadComplete() {
  if (!firmwareError_.isEmpty()) {
    sendJSONResponse(false, firmwareError_);
    firmwareError_ = "";
    return;
  }
  sendJSONResponse(true, "Firmware installed - rebooting");
  // Let the response reach the caller before the reset, the same way
  // forgetting the WiFi does.
  delay(500);
  ESP.restart();
}

// Walks one directory recursively, appending {"name","size"} objects.
static void appendDirJson(const char* path, String& out, bool& first) {
  File dir = LittleFS.open(path);
  if (!dir || !dir.isDirectory()) return;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String full = String(path);
    if (!full.endsWith("/")) full += "/";
    full += f.name();
    if (f.isDirectory()) {
      appendDirJson(full.c_str(), out, first);
    } else {
      if (!first) out += ",";
      first = false;
      out += "{\"name\":\"" + full + "\",\"size\":" + String(f.size()) + "}";
    }
  }
}

void TestInterfaceServer::handleFilesystemInfo() {
  String json = "{";
  json += "\"totalBytes\":" + String(LittleFS.totalBytes());
  json += ",\"usedBytes\":" + String(LittleFS.usedBytes());
  json += ",\"freeBytes\":" + String(LittleFS.totalBytes() - LittleFS.usedBytes());
  json += ",\"lastInstallError\":\"" + lastInstallError_ + "\"";
  json += ",\"files\":[";
  bool first = true;
  appendDirJson("/", json, first);
  json += "]}";
  webServer_->send(200, "application/json", json);
}


bool TestInterfaceServer::validateAndInstallZip() {
  // Generation first, before anything else in the file is trusted - a shape
  // this firmware cannot parse says nothing reliable about its own
  // deviceId either. Absent reads as generation 1, the implicit value every
  // artifact written before the field existed carries, so older exports
  // still install. Only *major* gates: a newer minor is additive by
  // definition and is handled by the renderer's existing "unknown type ->
  // skip and log" and "missing field -> default" conventions.
  long uploadedMajor = ProjectInstaller::peekProjectSystemGenerationMajor("/temp_upload.zip");
  if (uploadedMajor > SYSTEM_GENERATION_MAJOR) {
    lastInstallError_ = "project is system generation " + String(uploadedMajor) +
                        ".x, this firmware understands " + String(SYSTEM_GENERATION_MAJOR) +
                        "." + String(SYSTEM_GENERATION_MINOR);
    Serial.printf("[TestInterface] %s - refusing\n", lastInstallError_.c_str());
    return false;
  }

  // Unreadable is refused (ProjectInstaller.h, readProjectDeviceId). Empty
  // means the zip's project.json has no deviceId at all (older export) - not
  // proof it is wrong, so it is not rejected on that basis alone.
  String uploadedDeviceId;
  if (!ProjectInstaller::readProjectDeviceId("/temp_upload.zip", uploadedDeviceId)) {
    lastInstallError_ = "could not read the project's deviceId - refusing rather than installing it unchecked";
    Serial.printf("[TestInterface] %s\n", lastInstallError_.c_str());
    return false;
  }
  if (!uploadedDeviceId.isEmpty() && uploadedDeviceId != DEVICE_ID) {
    lastInstallError_ = "deviceId mismatch: zip says \"" + uploadedDeviceId +
                        "\", this is \"" + String(DEVICE_ID) + "\"";
    Serial.printf("[TestInterface] %s\n", lastInstallError_.c_str());
    return false;
  }

  String error;
  if (!ProjectInstaller::installProjectZipFromFile("/temp_upload.zip", error)) {
    lastInstallError_ = error;
    Serial.print("[TestInterface] install error: ");
    Serial.println(error);
    return false;
  }
  return true;
}

void TestInterfaceServer::stop() {
  if (!serverRunning_) return;
  webServer_->stop();
  serverRunning_ = false;
}

void TestInterfaceServer::handleClient() {
  if (serverRunning_) {
    webServer_->handleClient();
  }
}

void TestInterfaceServer::handleSnapshot() {
  sendBMP(canvas_->getBuffer());
}

void TestInterfaceServer::handlePanel() {
  const uint16_t* shadow = panelShadowHandler_ ? panelShadowHandler_() : nullptr;
  if (shadow == nullptr) {
    sendJSONResponse(false, "No panel shadow on this build");
    return;
  }
  sendBMP(shadow);
}

// RGB565 -> 8-bit-per-channel uses bit replication (top bits repeated into
// the low bits, e.g. r8 = (r5<<3)|(r5>>2)) rather than naive left-shift-only
// scaling, so 0x1F (max 5-bit) maps to 0xFF (max 8-bit) instead of 0xF8 -
// the standard, more accurate expansion. Getting this wrong would put a
// constant few-LSB bias into every HIL pixel comparison.
void TestInterfaceServer::generateBMPHeader(uint8_t* header, int width, int height, int dataSize) {
  int fileSize = 54 + dataSize;

  header[0] = 'B';
  header[1] = 'M';
  header[2] = fileSize & 0xFF;
  header[3] = (fileSize >> 8) & 0xFF;
  header[4] = (fileSize >> 16) & 0xFF;
  header[5] = (fileSize >> 24) & 0xFF;
  header[6] = 0;
  header[7] = 0;
  header[8] = 0;
  header[9] = 0;
  header[10] = 54; // Offset to pixel data (14 + 40, no palette)
  header[11] = 0;
  header[12] = 0;
  header[13] = 0;

  header[14] = 40; // DIB header size
  header[15] = 0;
  header[16] = 0;
  header[17] = 0;
  header[18] = width & 0xFF;
  header[19] = (width >> 8) & 0xFF;
  header[20] = (width >> 16) & 0xFF;
  header[21] = (width >> 24) & 0xFF;
  header[22] = height & 0xFF;
  header[23] = (height >> 8) & 0xFF;
  header[24] = (height >> 16) & 0xFF;
  header[25] = (height >> 24) & 0xFF;
  header[26] = 1; // Planes
  header[27] = 0;
  header[28] = 24; // Bits per pixel
  header[29] = 0;
  header[30] = 0; // Compression (none)
  header[31] = 0;
  header[32] = 0;
  header[33] = 0;
  header[34] = dataSize & 0xFF;
  header[35] = (dataSize >> 8) & 0xFF;
  header[36] = (dataSize >> 16) & 0xFF;
  header[37] = (dataSize >> 24) & 0xFF;
  header[38] = 0x13; // X pixels per meter (72 DPI)
  header[39] = 0x0B;
  header[40] = 0;
  header[41] = 0;
  header[42] = 0x13; // Y pixels per meter
  header[43] = 0x0B;
  header[44] = 0;
  header[45] = 0;
  header[46] = 0; // Colors used (n/a, no palette)
  header[47] = 0;
  header[48] = 0;
  header[49] = 0;
  header[50] = 0; // Important colors
  header[51] = 0;
  header[52] = 0;
  header[53] = 0;
}

namespace {
// Sends a snapshot's bytes, giving the client up once it has taken less than
// STALL_MIN_BYTES in any STALL_WINDOW_MS.
//
// Not client().write(). That waits ten seconds without progress before it
// returns short - and a reader that has stopped reading still makes
// progress: TCP lets a byte through with every zero-window probe, and each
// one restarts the core's ten seconds. With a check on write()'s return
// value alone, a stalled reader held the 4.3B for 25-33s; before that check,
// for minutes (2026-09-14). A floor on throughput is the question that
// matters - is this client still taking the image - and 1 KB in 3 s is far
// below the slowest real transfer seen that day, 6 KB/s over a starved link.
struct StallGuard {
  static const uint32_t STALL_WINDOW_MS = 3000;
  static const size_t STALL_MIN_BYTES = 1024;
  uint32_t windowStartMs = millis();
  size_t windowBytes = 0;
};

bool sendOrGiveUp(NetworkClient& client, const uint8_t* buf, size_t len, StallGuard& guard) {
  const int fd = client.fd();
  if (fd < 0) return false;
  size_t sent = 0;
  while (sent < len) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval tv = {0, 200000};
    const int ready = select(fd + 1, NULL, &set, NULL, &tv);
    if (ready < 0) return false;
    if (ready > 0) {
      const int n = send(fd, buf + sent, len - sent, MSG_DONTWAIT);
      if (n > 0) {
        sent += n;
        guard.windowBytes += n;
      } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        return false;
      }
    }
    if (millis() - guard.windowStartMs >= StallGuard::STALL_WINDOW_MS) {
      if (guard.windowBytes < StallGuard::STALL_MIN_BYTES) return false;
      guard.windowStartMs = millis();
      guard.windowBytes = 0;
    }
  }
  return true;
}
}  // namespace

void TestInterfaceServer::sendBMP(const uint16_t* source) {
  int width = canvas_->width();
  int height = canvas_->height();
  int rowBytes = width * 3;
  int paddedRowBytes = ((rowBytes + 3) / 4) * 4; // 360*3 is already a multiple of 4
  int imageDataSize = paddedRowBytes * height;
  int fileSize = 54 + imageDataSize;

  uint8_t header[54];
  generateBMPHeader(header, width, height, imageDataSize);

  webServer_->setContentLength(fileSize);
  webServer_->sendHeader("Content-Type", "image/bmp");
  webServer_->sendHeader("Cache-Control", "no-cache");
  webServer_->send(200, "image/bmp", "");
  StallGuard guard;
  if (!sendOrGiveUp(webServer_->client(), header, 54, guard)) {
    Serial.println("[TestInterface] snapshot client stopped reading at the header - dropped");
    webServer_->client().stop();
    return;
  }

  const uint16_t* buffer = source;
  uint8_t* rowBuffer = (uint8_t*)malloc(paddedRowBytes);
  if (!rowBuffer) {
    Serial.println("[TestInterface] out of memory building snapshot row");
    return;
  }

  // BMP rows are stored bottom-up.
  for (int y = height - 1; y >= 0; y--) {
    memset(rowBuffer, 0, paddedRowBytes);
    for (int x = 0; x < width; x++) {
      uint16_t px = buffer[y * width + x];
      uint8_t r5 = (px >> 11) & 0x1F;
      uint8_t g6 = (px >> 5) & 0x3F;
      uint8_t b5 = px & 0x1F;
      uint8_t r8 = (r5 << 3) | (r5 >> 2);
      uint8_t g8 = (g6 << 2) | (g6 >> 4);
      uint8_t b8 = (b5 << 3) | (b5 >> 2);
      rowBuffer[x * 3 + 0] = b8;
      rowBuffer[x * 3 + 1] = g8;
      rowBuffer[x * 3 + 2] = r8;
    }
    // Carrying on past a client that stopped reading is what held a 4.3B's
    // loop for 278s, answering nothing else meanwhile (2026-09-14). See
    // sendOrGiveUp() for how "stopped" is decided; hil/stalled-snapshot.js
    // holds this in place.
    if (!sendOrGiveUp(webServer_->client(), rowBuffer, paddedRowBytes, guard)) {
      Serial.printf("[TestInterface] snapshot client stopped reading at row %d of %d - dropped\n",
                    height - 1 - y, height);
      webServer_->client().stop();
      break;
    }
  }

  free(rowBuffer);
}
