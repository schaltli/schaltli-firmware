#pragma once
#include <Arduino.h>
#include "WiFiStation.h"
#include <WiFi.h>
#include <esp_netif.h>

// Keeps a board's station link up after boot, so the boot's own wait for
// WiFi is a wait and never a verdict.
//
// Written 2026-09-14 for the 4.3B and the PaperS3, whose boot gave WiFi ten
// seconds and, when the connection took longer, returned before the test
// interface and MQTT were set up. The core connected by itself a moment
// later, leaving a board that answered ping and refused port 80 until the
// next restart - found at the end of a conformance run, which restarts the
// board after every install. hil/late-wifi.js reproduces it.
//
// The knob has had its own version of this since 2026-08 (superviseWiFi() in
// src/main.cpp), including the lesson this copies: the core gives up for
// good on some disconnect reasons, so after a grace period this calls
// WiFi.begin() itself, again every retry interval, never blocking - begin()
// returns at once and the association runs in the background. It also puts
// the radio's power save back off after every reconnect, which costs nothing
// and makes "does the core forget it" a question nobody has to answer.
class WiFiSupervisor {
public:
  static const uint32_t GRACE_MS = 12000;
  static const uint32_t RETRY_INTERVAL_MS = 15000;

  // beginAfterMs > 0 holds the first WiFi.begin() back that long - the
  // ?set=latewifi test hook, nothing else.
  void begin(const String &ssid, const String &password, uint32_t beginAfterMs = 0)
  {
    dropScan();
    ssid_ = ssid;
    password_ = password;
    active_ = true;
    // The name DHCP carries (designer docs/2026-12-02-device-name-and-
    // commands.md, #87): before the station starts, so its first request
    // already has it.
    if (!hostname_.isEmpty()) WiFi.setHostname(hostname_.c_str());
    wifiStation();
    applyHostname();
    // A board still trying the network before this one: ESP-IDF takes no new
    // one while it is connecting, and the core reports that nowhere.
    letGo();
    WiFi.setSleep(false);
    if (beginAfterMs > 0)
    {
      beginAtMs_ = millis() + beginAfterMs;
      if (beginAtMs_ == 0) beginAtMs_ = 1;
    }
    else
    {
      WiFi.begin(ssid_.c_str(), password_.c_str());
    }
  }

  // Every loop turn. True on the turn the link comes up - first time or back.
  bool tick()
  {
    const uint32_t now = millis();
    scanStep(now);
    if (!active_) return false;
    // Held while a search has the radio: nothing to join until it is over.
    if (paused_) return false;

    if (beginAtMs_ && (int32_t)(now - beginAtMs_) >= 0)
    {
      beginAtMs_ = 0;
      WiFi.begin(ssid_.c_str(), password_.c_str());
      Serial.println("[wifi] held-back WiFi.begin() now");
    }

    if (WiFi.status() == WL_CONNECTED)
    {
      downSinceMs_ = 0;
      if (!up_)
      {
        up_ = true;
        ups_++;
        WiFi.setSleep(false);
        Serial.printf("[wifi] up, ip %s, rssi %d dBm (%u times so far, %u own retries)\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI(), (unsigned)ups_,
                      (unsigned)retries_);
        return true;
      }
      return false;
    }

    up_ = false;
    if (beginAtMs_) return false;
    if (downSinceMs_ == 0)
    {
      downSinceMs_ = now;
      lastRetryMs_ = now;
      return false;
    }
    if (now - downSinceMs_ < GRACE_MS || now - lastRetryMs_ < RETRY_INTERVAL_MS) return false;

    lastRetryMs_ = now;
    retries_++;
    WiFi.begin(ssid_.c_str(), password_.c_str());
    Serial.printf("[wifi] retry %u, %us without a link\n", (unsigned)retries_,
                  (unsigned)((now - downSinceMs_) / 1000));
    return false;
  }

  // Stops trying: the settings tried a network that did not connect and there
  // is no old one to go back to.
  void stop()
  {
    dropScan();
    active_ = false;
    up_ = false;
    beginAtMs_ = 0;
    WiFi.disconnect(false);
  }

  // The device's name as its DHCP hostname. Set before begin() it goes out
  // with the first request; changed later (a rename), it is put on the
  // running station and the link is made again, so the next DHCP request
  // carries it - the router learns it only that way.
  void setHostname(const String &name)
  {
    const bool changed = name != hostname_;
    hostname_ = name;
    WiFi.setHostname(hostname_.c_str());
    if (!changed || !active_) return;
    applyHostname();
    if (paused_) return;  // the search's end joins again, with the new name
    Serial.printf("[wifi] hostname now \"%s\", reconnecting\n", hostname_.c_str());
    WiFi.disconnect(false);
    WiFi.begin(ssid_.c_str(), password_.c_str());
  }

  // --- The settings' search for networks
  //
  // ESP-IDF refuses a scan while the station is connecting, and a board whose
  // network is not there is connecting all the time: the core starts again on
  // every «no AP found», tick() every RETRY_INTERVAL_MS. A device taken along
  // to another place said «No network found» at once and could not be put on
  // the network there (designer #96). So without a link the joining is held
  // while the search runs and goes on after it. With a link the search runs
  // beside it, as it always has.
  //
  // It runs from tick(), not from the page that shows it: a page left halfway
  // must not leave the board holding still.
  enum class Scan : uint8_t { None, Running, Done, Failed };

  void startScan()
  {
    if (scan_ == Scan::Running) return;
    // With no credentials the radio was never started.
    if (WiFi.getMode() == WIFI_OFF) wifiStation();
    WiFi.scanDelete();
    scan_ = Scan::Running;
    scanOnAir_ = false;
    scanSinceMs_ = millis();
    scanTriedMs_ = scanSinceMs_ - SCAN_AGAIN_MS;
    scanStep(scanSinceMs_);
  }

  // Done: the networks are in WiFi.scanComplete() / WiFi.SSID(i) until
  // WiFi.scanDelete(). Failed: the radio never took the search - which is
  // not the same as no network in the air.
  Scan scan() const { return scan_; }

  // What the station's interface itself says it is called - for the test
  // interface, so HIL checks what DHCP is sent, not what was asked.
  static String currentHostname()
  {
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    const char *name = nullptr;
    if (!nif || esp_netif_get_hostname(nif, &name) != ESP_OK || !name) return String();
    return String(name);
  }

  bool up() const { return up_; }
  // Whether begin() was called, the network it tries, how often it came up.
  bool active() const { return active_; }
  const String &ssid() const { return ssid_; }
  uint32_t ups() const { return ups_; }
  // How often it called WiFi.begin() itself, and how long the link has been
  // down (0 while up) - the knob's /api/debug has said both since 2026-08.
  uint32_t retries() const { return retries_; }
  uint32_t downMs() const { return up_ || downSinceMs_ == 0 ? 0 : millis() - downSinceMs_; }

  String report() const
  {
    String out = String("wifi ") + (up_ ? "up" : "down") + ", came up " + String(ups_) + " time(s), " +
                 String(retries_) + " own retr" + (retries_ == 1 ? "y" : "ies") + "\n";
    // Which access point, not just which network: a board that lands on a
    // far mesh node after a restart looks exactly like a board with a slow
    // radio from everywhere except here.
    if (up_)
      out += "  ap " + WiFi.BSSIDstr() + ", channel " + String(WiFi.channel()) + ", rssi " +
             String(WiFi.RSSI()) + " dBm\n";
    return out;
  }

  // Every access point broadcasting this board's network, strongest first.
  // Blocks for the scan - a few seconds, during which the link is off
  // channel - so only on request (?set=wifiscan=1).
  String scanReport() const
  {
    const int n = WiFi.scanNetworks(false, true);
    String out = "  scan: " + String(n < 0 ? 0 : n) + " network(s) visible, of them \"" + ssid_ + "\":\n";
    for (int i = 0; i < n; i++)
    {
      if (WiFi.SSID(i) != ssid_) continue;
      out += "    " + WiFi.BSSIDstr(i) + "  channel " + String(WiFi.channel(i)) + "  rssi " +
             String(WiFi.RSSI(i)) + " dBm" + (WiFi.BSSIDstr(i) == WiFi.BSSIDstr() ? "  <- connected" : "") + "\n";
    }
    WiFi.scanDelete();
    return out;
  }

private:
  static const uint32_t SCAN_AGAIN_MS = 250;      // between two tries to start it
  static const uint32_t SCAN_GIVE_UP_MS = 10000;  // for starting it, all tries together
  static const uint32_t SCAN_ON_AIR_MS = 20000;   // for one search; 13 channels take about 4 s

  void scanStep(uint32_t now)
  {
    if (scan_ != Scan::Running) return;
    if (scanOnAir_)
    {
      const int n = WiFi.scanComplete();
      if (n == WIFI_SCAN_RUNNING)
      {
        if (now - scanTriedMs_ < SCAN_ON_AIR_MS) return;
        esp_wifi_scan_stop();
        endScan(Scan::Failed);
        return;
      }
      // Nothing found because the link went down in the middle and the core
      // took the radio to join again: not an answer, so once more.
      const bool cutShort = n == 0 && active_ && !paused_ && WiFi.status() != WL_CONNECTED;
      if (n >= 0 && !cutShort)
      {
        endScan(Scan::Done);
        return;
      }
      scanOnAir_ = false;
    }
    if (now - scanSinceMs_ >= SCAN_GIVE_UP_MS)
    {
      endScan(Scan::Failed);
      return;
    }
    if (now - scanTriedMs_ < SCAN_AGAIN_MS) return;
    scanTriedMs_ = now;
    if (active_ && !paused_ && WiFi.status() != WL_CONNECTED)
    {
      paused_ = true;
      WiFi.setAutoReconnect(false);
      letGo();
      return;  // the radio lets go in its own task; the search on the next try
    }
    scanOnAir_ = WiFi.scanNetworks(true, false) == WIFI_SCAN_RUNNING;
    // The core joins once more by itself after the first failure since boot,
    // whatever setAutoReconnect says.
    if (!scanOnAir_ && paused_) letGo();
  }

  // Ends a join under way. Not WiFi.disconnect(): without a link the core
  // takes that for «already disconnected» and leaves the radio connecting.
  static void letGo()
  {
    if (WiFi.status() != WL_CONNECTED) esp_wifi_disconnect();
  }

  void endScan(Scan how)
  {
    scan_ = how;
    if (!paused_) return;
    paused_ = false;
    WiFi.setAutoReconnect(true);
    if (!active_ || beginAtMs_) return;
    lastRetryMs_ = millis();
    retries_++;
    WiFi.begin(ssid_.c_str(), password_.c_str());
  }

  // Another network is joined, or none: whoever does that starts the radio.
  void dropScan()
  {
    if (scan_ != Scan::Running) return;
    if (scanOnAir_) esp_wifi_scan_stop();
    scan_ = Scan::Failed;
    if (paused_) WiFi.setAutoReconnect(true);
    paused_ = false;
  }

  Scan scan_ = Scan::None;
  bool scanOnAir_ = false;  // started, its answer not in yet
  bool paused_ = false;     // the joining held for it
  uint32_t scanSinceMs_ = 0;
  uint32_t scanTriedMs_ = 0;

  String hostname_;

  void applyHostname()
  {
    if (hostname_.isEmpty()) return;
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (nif) esp_netif_set_hostname(nif, hostname_.c_str());
  }

  String ssid_;
  String password_;
  bool active_ = false;
  bool up_ = false;
  uint32_t beginAtMs_ = 0;
  uint32_t downSinceMs_ = 0;
  uint32_t lastRetryMs_ = 0;
  uint32_t ups_ = 0;
  uint32_t retries_ = 0;
};
