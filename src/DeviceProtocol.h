#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include "MqttClient.h"
#include "DeviceInfo.h"

// The MQTT half of the device contract: the topics under
// schaltli/<clientId>/ that every Schaltli device speaks, and the exact
// payload shapes docs/device-contract.md §4 specifies.
//
// Extracted rather than written a second time. These four functions are pure
// protocol - no board, no display, no pins - and the 4.3B port needed all of
// them verbatim. Copying them would have been the first step of the thing
// that already hurts here once: the LittleFS orphan leak, fixed in one
// firmware and still open in two others because the code existed three
// times.
//
// The knob's main.cpp still carries its own copies. Deliberately left alone:
// removing them means editing a verified firmware whose HIL cannot be run
// right now, and a silent divergence is worse than a visible duplication
// with a note on it. It should adopt this file as soon as that device is
// reachable again.
// Takes MqttClient rather than IMessagingClient because the client id is
// part of every topic here and only the concrete class exposes it. Widening
// the interface for that would have reached into three firmwares to serve
// one caller, and this class is explicitly the MQTT half of the contract
// rather than a transport-neutral thing.
class DeviceProtocol {
public:
  explicit DeviceProtocol(MqttClient &client) : client_(client) {}

  String deviceTopic(const char *leaf) const
  {
    return String(TOPIC_PREFIX) + "/" + client_.getClientId() + "/" + leaf;
  }

  // ddfHash is what makes a device appear under "Announced Devices" at all.
  // It is the identity of the description the device hands over on `ddf`
  // when asked (DeviceRequests.h), and the designer verifies one against the
  // other: on a mismatch the bytes are refused rather than cached, so an
  // announcement that lies is visible instead of quietly poisoning the
  // designer's copy.
  //
  // No `url` since 2026-10-14 (schaltli-designer#70): the description goes
  // over the broker, so the designer needs to reach no device directly.
  // `name` is the device's own name (designer
  // docs/2026-12-02-device-name-and-commands.md, #87), always sent, the
  // default included. `project` names the installed project and when it was
  // exported; left out without one.
  void publishHello(const String &name, bool hasProject, const String &projectName, const String &exportedAt)
  {
    JsonDocument doc;
    doc["deviceId"] = DEVICE_ID;
    doc["firmwareVersion"] = FIRMWARE_VERSION;
    // The build's identity (DeviceInfo.h), which the designer compares with
    // the firmware its release carries to say whether a newer one exists.
    doc["firmwareBuild"] = FIRMWARE_BUILD;
    // What this firmware can read, as one major.minor. The designer's deploy
    // dialog checks it *before* uploading, so a device on an older major
    // says so in the dialog rather than refusing the download afterwards,
    // where the only evidence is a serial log nobody is watching.
    doc["systemGeneration"] = String(SYSTEM_GENERATION_MAJOR) + "." + String(SYSTEM_GENERATION_MINOR);
    doc["ddfHash"] = DDF_HASH;
    doc["name"] = name;
    if (hasProject)
    {
      JsonObject project = doc["project"].to<JsonObject>();
      project["name"] = projectName;
      if (!exportedAt.isEmpty()) project["exportedAt"] = exportedAt;
    }
    String payload;
    serializeJson(doc, payload);
    client_.publish(deviceTopic("hello"), payload, true);
  }

  // Where this device's test interface answers, for HIL only
  // (docs/device-contract.md §6): retained while it is switched on, emptied
  // while it is off - so a device says where its door is only when someone
  // opened it on purpose. An empty baseUrl clears it.
  void publishTestInterface(const String &baseUrl)
  {
    if (baseUrl.isEmpty())
    {
      client_.publish(deviceTopic("test-interface"), "", true);
      return;
    }
    JsonDocument doc;
    doc["url"] = baseUrl;
    String payload;
    serializeJson(doc, payload);
    client_.publish(deviceTopic("test-interface"), payload, true);
  }

  void publishDeployStatus(const String &deployId, const String &state, const String &error, int percent)
  {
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
    client_.publish(deviceTopic("deploy-status"), payload, false);
  }

  // The deploy topic is retained, so the broker redelivers the last trigger
  // on every fresh subscribe - including the one after the reboot that ends
  // a successful deploy. Without clearing it, a deploy loops forever. This
  // has to be the first thing a deploy handler does, before the busy check
  // and before any download.
  void clearDeployTrigger() { client_.publish(deviceTopic("deploy"), "", true); }

  // The firmware trigger is retained, and loops the same way if it is not
  // cleared (FirmwareUpdater.h).
  void clearFirmwareTrigger() { client_.publish(deviceTopic("firmware"), "", true); }

  // --- The device name and the device commands (designer
  // docs/device-contract.md §4, «Device name and device commands»)

  static String commandTopic(const String &name) { return String(TOPIC_PREFIX) + "/cmnd/device/" + name; }
  static String allCommandsTopic() { return String(TOPIC_PREFIX) + "/cmnd/device/all"; }
  static String displayStateTopic(const String &name)
  {
    return String(TOPIC_PREFIX) + "/state/device/" + name + "/display";
  }
  // Every device's hello and status, for the names the others carry.
  static String everyHelloTopic() { return String(TOPIC_PREFIX) + "/+/hello"; }
  static String everyStatusTopic() { return String(TOPIC_PREFIX) + "/+/status"; }

  // name/result: what became of a name/set.
  void publishNameResult(const String &requestId, bool ok, const String &name, const String &error)
  {
    JsonDocument doc;
    doc["requestId"] = requestId;
    doc["ok"] = ok;
    if (ok) doc["name"] = name;
    else doc["error"] = error;
    String payload;
    serializeJson(doc, payload);
    client_.publish(deviceTopic("name/result"), payload, false);
  }

  // A retained command must never run, and the callback cannot tell one:
  // empty them before the subscriptions are replayed
  // (MqttClient::setBeforeSubscribeCallback). An empty payload does nothing.
  void clearRetainedCommands(const String &name)
  {
    client_.publish(commandTopic(name), "", true);
    client_.publish(allCommandsTopic(), "", true);
    client_.publish(deviceTopic("name/set"), "", true);
  }

  // `on`, `off` or `dim <n>`; empty removes it (the old name's, on a rename).
  void publishDisplayState(const String &name, const String &state)
  {
    client_.publish(displayStateTopic(name), state, true);
  }

private:
  MqttClient &client_;
};
