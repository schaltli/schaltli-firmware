#pragma once
// The device's name and the commands addressed to it (designer
// docs/2026-12-02-device-name-and-commands.md, #87 and #88; contract §4,
// «Device name and device commands»), once for every board. The boards keep
// what is theirs - lighting the panel, its brightness, restarting, drawing
// the settings - and hand it in as hooks.
//
// What lives here:
// - the name: read from NVS, refused when it breaks the rules or another
//   device that is online carries it, stored and applied without a restart;
// - name/set and name/result;
// - the other devices' names, from every hello and status;
// - schaltli/cmnd/device/<name> and .../all, and the retained display state;
// - the clearing of retained commands before every subscribe, since
//   PubSubClient cannot say that a message was retained.

#include <Arduino.h>
#include <ArduinoJson.h>

#include <functional>

#include "DeviceCommands.h"
#include "DeviceProtocol.h"
#include "DeviceSettings.h"
#include "MqttClient.h"
#include "settings/DeviceName.h"

class DeviceNameService {
 public:
  struct Hooks {
    std::function<void()> publishHello;            // the board's hello, with its project
    std::function<void(const String &)> renamed;   // the new name: hostname, settings redrawn
    std::function<void()> restart;
    std::function<void()> displayOn;               // as a touch wakes it
    std::function<void()> displayOff;              // as the timeout does
    std::function<void(int)> applyLevel;           // 1-100, the panel lit at it now (canDim only)
    std::function<void()> idle;                    // «Then» at once (the night screen, or dark)
  };

  // hasLight: the panel lights and goes dark (not the PaperS3).
  // canDim: it lights at levels between (DDF feature `dimming`).
  DeviceNameService(MqttClient &client, DeviceProtocol &protocol, bool hasLight, bool canDim)
      : client_(client), protocol_(protocol), hasLight_(hasLight), canDim_(canDim),
        peers_(client.getClientId().c_str()) {}

  // Before mqttClient.connect(): reads the name and queues the subscriptions,
  // which MqttClient replays on every connect.
  void begin(const Hooks &hooks)
  {
    hooks_ = hooks;
    name_ = DeviceSettings::effectiveDeviceName(client_.getClientId());
    client_.setBeforeSubscribeCallback([this]() { protocol_.clearRetainedCommands(name_); });
    client_.subscribe(protocol_.deviceTopic("name/set"));
    client_.subscribe(DeviceProtocol::commandTopic(name_));
    client_.subscribe(DeviceProtocol::allCommandsTopic());
    client_.subscribe(DeviceProtocol::everyHelloTopic());
    client_.subscribe(DeviceProtocol::everyStatusTopic());
    Serial.printf("[name] \"%s\"\n", name_.c_str());
  }

  const String &name() const { return name_; }
  // Another device that is online carries this one's name.
  bool duplicate() const { return peers_.taken(name_.c_str()); }
  // The level dim set, 100 until one did: a wake lights at it.
  int level() const { return level_; }
  bool canDim() const { return canDim_; }

  // Whether `name` could be saved now: the rules, then the others.
  devicename::Problem check(const String &name) const
  {
    const devicename::Problem p = devicename::check(name.c_str());
    if (p != devicename::Problem::None) return p;
    const String effective = name.isEmpty() ? defaultName() : name;
    if (effective != name_ && peers_.taken(effective.c_str())) return devicename::Problem::Taken;
    return devicename::Problem::None;
  }

  // Saves and applies a name (typed on the device, or from name/set); "" is
  // the default. Problem::None when it took.
  devicename::Problem rename(const String &requested)
  {
    const devicename::Problem p = check(requested);
    if (p != devicename::Problem::None) return p;
    const String next = requested.isEmpty() ? defaultName() : requested;
    if (!DeviceSettings::setDeviceName(next, client_.getClientId())) return devicename::Problem::BadCharacter;
    if (next == name_) return devicename::Problem::None;
    const String old = name_;
    name_ = next;
    client_.unsubscribe(DeviceProtocol::commandTopic(old));
    client_.subscribe(DeviceProtocol::commandTopic(name_));
    {
      // Emptied now and once more on the next connect: the new hostname
      // takes the link down right after this, and what was still on its
      // way can be lost with it (the knob, test:all 2026-12-03).
      staleState_ = old;
      if (client_.isConnected())
      {
        protocol_.publishDisplayState(old, "");
        publishState();
      }
    }
    Serial.printf("[name] \"%s\" -> \"%s\"\n", old.c_str(), name_.c_str());
    if (client_.isConnected() && hooks_.publishHello) hooks_.publishHello();
    if (hooks_.renamed) hooks_.renamed(name_);
    return devicename::Problem::None;
  }

  // From the MQTT callback, before anything else sees the message. True when
  // it was one of ours.
  bool onMessage(const String &topic, const String &payload)
  {
    if (topic == protocol_.deviceTopic("name/set"))
    {
      onNameSet(payload);
      return true;
    }
    if (topic == DeviceProtocol::commandTopic(name_))
    {
      onCommand(payload, false);
      return true;
    }
    if (topic == DeviceProtocol::allCommandsTopic())
    {
      onCommand(payload, true);
      return true;
    }
    // schaltli/<clientId>/hello and .../status of every device.
    const String prefix = String(TOPIC_PREFIX) + "/";
    if (!topic.startsWith(prefix)) return false;
    const int slash = topic.indexOf('/', prefix.length());
    if (slash < 0 || topic.indexOf('/', slash + 1) >= 0) return false;
    const String leaf = topic.substring(slash + 1);
    const String clientId = topic.substring(prefix.length(), slash);
    if (leaf == "hello")
    {
      if (payload.isEmpty())
      {
        peers_.hello(clientId.c_str(), "", true);
        return true;
      }
      JsonDocument doc;
      if (deserializeJson(doc, payload)) return true;
      const char *name = doc["name"] | "";
      // An older Android app put the phone's model in `name`: not a name by
      // the rules, so it counts as none (the default).
      const bool valid = devicename::check(name) == devicename::Problem::None;
      peers_.hello(clientId.c_str(), valid ? name : "");
      return true;
    }
    if (leaf == "status")
    {
      peers_.status(clientId.c_str(), payload == "online");
      return true;
    }
    return false;
  }

  // The board, whenever its panel goes dark or lights, whatever the cause.
  void displayChanged(bool lit)
  {
    lit_ = lit;
    publishState();
  }

  // The night screen shown, or no longer (designer
  // docs/2026-12-06-night-screen.md): the state says `idle` meanwhile.
  void idleChanged(bool idle)
  {
    idle_ = idle;
    publishState();
  }
  bool idle() const { return idle_; }

  // From the board's connected callback: the state, retained.
  // The old name's state emptied again after a rename (see rename()), only
  // on the first connect after it: later the name may be another device's.
  void onConnected()
  {
    if (!staleState_.isEmpty() && staleState_ != name_) protocol_.publishDisplayState(staleState_, "");
    staleState_ = "";
    publishState();
  }

 private:
  MqttClient &client_;
  DeviceProtocol &protocol_;
  const bool hasLight_;
  const bool canDim_;
  devicecommands::PeerNames peers_;
  Hooks hooks_;
  String name_;
  String staleState_;  // the name before a rename, its state to empty
  bool lit_ = true;
  bool idle_ = false;
  int level_ = 100;

  String defaultName() const { return String(devicename::defaultFor(client_.getClientId().c_str()).c_str()); }

  // A display without light (the PaperS3) says `on` or `idle`, never `off`.
  void publishState()
  {
    if (!client_.isConnected()) return;
    protocol_.publishDisplayState(name_, devicecommands::displayState(lit_ || !hasLight_, level_, canDim_, idle_).c_str());
  }

  void onNameSet(const String &payload)
  {
    if (payload.isEmpty()) return;  // the clearing of a retained one
    JsonDocument doc;
    if (deserializeJson(doc, payload) || !doc["name"].is<const char *>())
    {
      protocol_.publishNameResult(doc["requestId"] | "", false, "", "Not a name/set message");
      return;
    }
    const String requestId = doc["requestId"] | "";
    const String requested = doc["name"] | "";
    const devicename::Problem p = check(requested);
    if (p != devicename::Problem::None)
    {
      Serial.printf("[name] name/set \"%s\" refused: %s\n", requested.c_str(), devicename::reason(p));
      protocol_.publishNameResult(requestId, false, "", devicename::reason(p));
      return;
    }
    const String next = requested.isEmpty() ? defaultName() : requested;
    // Answered before the rename applies: applying it takes the link down
    // for the new hostname, and the answer must leave first.
    protocol_.publishNameResult(requestId, true, next, "");
    rename(requested);
  }

  void onCommand(const String &payload, bool toAll)
  {
    const devicecommands::Command c = devicecommands::parse(payload.c_str());
    using devicecommands::Kind;
    if (c.kind == Kind::Empty) return;
    if (c.kind == Kind::Unknown)
    {
      Serial.printf("[cmnd] unknown \"%s\" ignored\n", payload.c_str());
      return;
    }
    if (c.kind == Kind::Restart)
    {
      if (toAll)
      {
        Serial.println("[cmnd] restart to all ignored");
        return;
      }
      Serial.println("[cmnd] restart");
      if (hooks_.restart) hooks_.restart();
      return;
    }
    // `idle` and `display-on` (waking from the night screen) are for every
    // display; what needs a light is not for the PaperS3.
    if (c.kind == Kind::Idle)
    {
      Serial.println("[cmnd] idle");
      if (hooks_.idle) hooks_.idle();
      return;
    }
    if (!hasLight_ && c.kind != Kind::DisplayOn)
    {
      Serial.printf("[cmnd] \"%s\" ignored: no light\n", payload.c_str());
      return;
    }
    switch (c.kind)
    {
      case Kind::DisplayOn:
        Serial.println("[cmnd] display-on");
        if (hooks_.displayOn) hooks_.displayOn();
        break;
      case Kind::DisplayOff:
        Serial.println("[cmnd] display-off");
        if (hooks_.displayOff) hooks_.displayOff();
        break;
      case Kind::Dim:
        Serial.printf("[cmnd] dim %d\n", c.level);
        if (c.level == 0)
        {
          if (hooks_.displayOff) hooks_.displayOff();
          break;
        }
        // On the night screen only until it wakes; then the level as before.
        if (idle_)
        {
          if (lit_ && canDim_ && hooks_.applyLevel) hooks_.applyLevel(c.level);
          break;
        }
        level_ = canDim_ ? c.level : 100;
        if (lit_ && canDim_ && hooks_.applyLevel) hooks_.applyLevel(level_);
        publishState();
        break;
      default:
        break;
    }
  }
};
