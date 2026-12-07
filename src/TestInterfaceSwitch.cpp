#include "TestInterfaceSwitch.h"
#include "WiFiSupervisor.h"
#include "DeviceSettings.h"
#include "BootReport.h"
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <mbedtls/base64.h>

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
  if (line == "hil-snap")
  {
    snap(-1, -1);
    return;
  }
  if (line.startsWith("hil-snap-rows "))
  {
    long v[2];
    if (numbersOf(line.substring(14), v, 2) != 2 || v[0] < 0 || v[1] < v[0])
    {
      Serial.println("[hil] refused: hil-snap-rows from to");
      return;
    }
    snap((int)v[0], (int)v[1]);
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
    // The last reset's reason too: a board that restarted with no network
    // says why only here (2026-12-07, a restart in the middle of a first
    // setup that counted as no crash).
    // The channels the radio searches (WiFiStation.h): 1-13, or 0-0 with
    // the radio off. A board on 1-11 does not see a router on 12 or 13.
    wifi_country_t country = {};
    int firstChannel = 0, lastChannel = 0;
    if (esp_wifi_get_country(&country) == ESP_OK && country.nchan > 0)
    {
      firstChannel = country.schan;
      lastChannel = country.schan + country.nchan - 1;
    }
    Serial.printf("[hil] diag uptime %lu ms, last reset %s, wifi status %d rssi %d ip %s channels %d-%d, internal free %u largest %u min %u, psram free %u, tasks %u, hostname %s%s%s\n",
                  (unsigned long)millis(), BootReport::resetReason(), (int)WiFi.status(), (int)WiFi.RSSI(), WiFi.localIP().toString().c_str(), firstChannel, lastChannel,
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

// zlib's CRC-32 (reflected, 0xEDB88320), bit by bit: hil-snap's per-row
// check, which the reader computes with zlib. A ROM routine would do, but
// whose start and final XOR match zlib's is one more thing to get wrong; a
// 480 x 480 frame takes some 20 ms this way.
static uint32_t crc32Of(const uint8_t *data, size_t len)
{
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++)
  {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

// Writes all of it, but only as much at a time as the USB's send buffer has
// room for: written past that, the S3's own USB drops bytes - a row at once
// broke every row, pieces of 256 bytes most of them (2026-12-07). False when
// no room comes for a second: nobody is reading.
static bool writeAsRoomComes(const uint8_t *data, size_t len)
{
  unsigned long waitingSince = millis();
  while (len > 0)
  {
    const int room = Serial.availableForWrite();
    if (room <= 0)
    {
      if (millis() - waitingSince > 1000) return false;
      delay(1);
      continue;
    }
    const size_t n = len < (size_t)room ? len : (size_t)room;
    Serial.write(data, n);
    data += n;
    len -= n;
    waitingSince = millis();
  }
  return true;
}

// hil-snap and hil-snap-rows (TestInterfaceSwitch.h for the lines they
// answer). hil-snap copies the canvas first, where there is PSRAM for it,
// and sends from the copy; hil-snap-rows sends rows of that same copy again.
// Without the copy a row the reader asks for again is drawn anew - and a
// blinking cursor made every second pass differ, so a frame with a row lost
// was asked for whole, four times, past «Idle after» (2026-12-07).
void TestInterfaceSwitch::snap(int from, int to)
{
  const bool fresh = from < 0;
  const ClippedCanvas16 *canvas = frame_ ? frame_() : nullptr;
  ClippedCanvas16 *c = const_cast<ClippedCanvas16 *>(canvas);
  const uint16_t *pixels = c ? c->getBuffer() : nullptr;
  const int w = c ? c->width() : 0, h = c ? c->height() : 0;
  if (!pixels || w <= 0 || h <= 0)
  {
    Serial.println("[hil] snap none");
    return;
  }
  const size_t frameBytes = (size_t)w * h * 2;
  if (fresh)
  {
    if (frozen_ && (frozenW_ != w || frozenH_ != h))
    {
      heap_caps_free(frozen_);
      frozen_ = nullptr;
    }
    if (!frozen_) frozen_ = (uint16_t *)heap_caps_malloc(frameBytes, MALLOC_CAP_SPIRAM);
    if (frozen_)
    {
      memcpy(frozen_, pixels, frameBytes);
      frozenW_ = w;
      frozenH_ = h;
    }
    from = 0;
    to = h - 1;
  }
  // The rows again come from the copy if there is one of this size, else
  // from the canvas as it is now - which the answer says.
  const bool fromCopy = frozen_ && frozenW_ == w && frozenH_ == h;
  const uint16_t *source = fromCopy ? frozen_ : pixels;
  if (from < 0) from = 0;
  if (to > h - 1) to = h - 1;
  const size_t rowBytes = (size_t)w * 2;
  const size_t textCap = ((rowBytes + 2) / 3) * 4 + 2;
  uint8_t *row = (uint8_t *)malloc(rowBytes);
  unsigned char *text = (unsigned char *)malloc(textCap);
  if (!row || !text)
  {
    free(row);
    free(text);
    Serial.println("[hil] snap none: out of memory");
    return;
  }
  char line[56];
  int len = fresh ? snprintf(line, sizeof line, "[hil] snap %d %d %s\n", w, h, fromCopy ? "copy" : "live")
                  : snprintf(line, sizeof line, "[hil] snap rows %d %d %s\n", from, to, fromCopy ? "copy" : "live");
  bool reading = writeAsRoomComes((const uint8_t *)line, len);
  for (int y = from; reading && y <= to; y++)
  {
    const uint16_t *src = source + (size_t)y * w;
    for (int x = 0; x < w; x++)
    {
      row[2 * x] = (uint8_t)(src[x] & 0xFF);
      row[2 * x + 1] = (uint8_t)(src[x] >> 8);
    }
    size_t n = 0;
    mbedtls_base64_encode(text, textCap, &n, row, rowBytes);
    text[n] = '\n';
    // What still arrives broken, the row's check catches and the reader
    // asks again.
    len = snprintf(line, sizeof line, "[hil] px %d %08lx ", y, (unsigned long)crc32Of(row, rowBytes));
    reading = writeAsRoomComes((const uint8_t *)line, len) && writeAsRoomComes(text, n + 1);
  }
  free(row);
  free(text);
  if (reading) Serial.println("[hil] snap end");
}
