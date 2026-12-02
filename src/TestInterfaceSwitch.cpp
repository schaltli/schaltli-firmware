#include "TestInterfaceSwitch.h"
#include "WiFiSupervisor.h"
#include "DeviceSettings.h"
#include <WiFi.h>
#include <esp_heap_caps.h>

void TestInterfaceSwitch::service()
{
  serviceTouch();
  while (Serial.available() > 0)
  {
    const char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n')
    {
      String line = line_;
      line_ = "";
      line.trim();
      if (line.startsWith("hil")) run(line);
      continue;
    }
    // A line is short; anything longer is not one of these.
    if (line_.length() < 96) line_ += c;
  }
}

void TestInterfaceSwitch::serviceTouch()
{
  if (fingers_ == 0 || !touch_) return;
  const unsigned long now = millis();
  if (liftAt_ != 0 && (long)(now - liftAt_) >= 0)
  {
    up();
    return;
  }
  if ((long)(now - refreshAt_) >= 0)
  {
    touch_(xs_, ys_, fingers_, true);
    refreshAt_ = now + TOUCH_REFRESH_MS;
  }
}

void TestInterfaceSwitch::down(uint8_t n, unsigned long liftAt)
{
  fingers_ = n;
  liftAt_ = liftAt;
  refreshAt_ = millis() + TOUCH_REFRESH_MS;
  touch_(xs_, ys_, n, true);
}

void TestInterfaceSwitch::up()
{
  fingers_ = 0;
  liftAt_ = 0;
  touch_(xs_, ys_, 0, false);
}

// The numbers after a touch line's word, at most `max`; how many there were.
static int numbersOf(const String &rest, long *out, int max)
{
  int n = 0, i = 0;
  const int len = rest.length();
  while (i < len && n < max)
  {
    while (i < len && rest[i] == ' ') i++;
    if (i >= len) break;
    const int start = i;
    while (i < len && rest[i] != ' ') i++;
    out[n++] = rest.substring(start, i).toInt();
  }
  return n;
}

void TestInterfaceSwitch::run(const String &line)
{
  if (line.startsWith("hil-tap ") || line.startsWith("hil-hold ") || line.startsWith("hil-touch ") || line == "hil-release")
  {
    if (!touch_)
    {
      Serial.println("[hil] refused: this board takes no touch over USB");
      return;
    }
    if (line == "hil-release")
    {
      up();
      Serial.println("[hil] released");
      return;
    }
    long v[2 * MAX_FINGERS + 1];
    const int space = line.indexOf(' ');
    const String rest = line.substring(space + 1);
    if (line.startsWith("hil-touch "))
    {
      const int n = numbersOf(rest, v, 2 * MAX_FINGERS);
      if (n < 2 || n % 2 != 0)
      {
        Serial.println("[hil] refused: hil-touch x1 y1 [x2 y2 ...], up to five fingers");
        return;
      }
      for (int f = 0; f < n / 2; f++) xs_[f] = (int16_t)v[2 * f], ys_[f] = (int16_t)v[2 * f + 1];
      down((uint8_t)(n / 2), 0);
      Serial.printf("[hil] touch %d finger(s), first at %d,%d\n", n / 2, xs_[0], ys_[0]);
      return;
    }
    const bool hold = line.startsWith("hil-hold ");
    const int n = numbersOf(rest, v, hold ? 3 : 2);
    if (n != (hold ? 3 : 2) || (hold && v[2] <= 0))
    {
      Serial.println(hold ? "[hil] refused: hil-hold x y ms" : "[hil] refused: hil-tap x y");
      return;
    }
    xs_[0] = (int16_t)v[0];
    ys_[0] = (int16_t)v[1];
    const unsigned long ms = hold ? (unsigned long)v[2] : 100;
    down(1, millis() + (ms == 0 ? 1 : ms));
    Serial.printf("[hil] %s %d,%d for %lu ms\n", hold ? "hold" : "tap", xs_[0], ys_[0], ms);
    return;
  }
  if (line.startsWith("hil-turn ") || line == "hil-press")
  {
    const bool press = line == "hil-press";
    if (press ? !press_ : !turn_)
    {
      Serial.println(press ? "[hil] refused: this board has no key" : "[hil] refused: this board has no ring");
      return;
    }
    if (press)
    {
      press_();
      Serial.println("[hil] press");
      return;
    }
    long v[1];
    if (numbersOf(line.substring(9), v, 1) != 1 || v[0] == 0)
    {
      Serial.println("[hil] refused: hil-turn n, n detents (negative: left)");
      return;
    }
    turn_((int)v[0]);
    Serial.printf("[hil] turn %ld\n", v[0]);
    return;
  }
  if (line == "hil?")
  {
    Serial.printf("[hil] test interface %s\n", DeviceSettings::testInterfaceOn() ? "on" : "off");
    return;
  }
  if (line == "hil-ui")
  {
    const String ui = ui_ ? ui_() : String();
    if (!ui.length())
    {
      Serial.println("[hil] ui none");
      return;
    }
    // In pieces, each flushed: a long line written at once loses bytes on
    // the S3's own USB when its buffer fills.
    Serial.print("[hil] ui ");
    for (unsigned i = 0; i < ui.length(); i += 64)
    {
      Serial.print(ui.substring(i, i + 64));
      Serial.flush();
    }
    Serial.println();
    return;
  }
  if (line == "hil-diag")
  {
    Serial.printf("[hil] diag uptime %lu ms, wifi status %d rssi %d ip %s, internal free %u largest %u min %u, psram free %u, tasks %u, hostname %s%s%s\n",
                  (unsigned long)millis(), (int)WiFi.status(), (int)WiFi.RSSI(), WiFi.localIP().toString().c_str(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)uxTaskGetNumberOfTasks(),
                  // What DHCP is sent (designer docs/2026-12-02-device-name-and-commands.md).
                  WiFiSupervisor::currentHostname().c_str(),
                  diag_ ? ", " : "", diag_ ? diag_().c_str() : "");
    return;
  }
  if (line == "hil-off")
  {
    DeviceSettings::setTestInterface(false, "");
    Serial.println("[hil] test interface off - restarting");
    Serial.flush();
    delay(200);
    ESP.restart();
  }
  if (line.startsWith("hil-on "))
  {
    const String password = line.substring(7);
    if (!DeviceSettings::setTestInterface(true, password))
    {
      Serial.printf("[hil] refused: a password of %u to %u characters\n", (unsigned)DeviceSettings::MIN_TEST_PASSWORD_LENGTH,
                    (unsigned)DeviceSettings::MAX_TEST_PASSWORD_LENGTH);
      return;
    }
    Serial.println("[hil] test interface on - restarting");
    Serial.flush();
    delay(200);
    ESP.restart();
  }
}
