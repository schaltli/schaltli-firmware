#pragma once
#include <Arduino.h>
#include <esp_chip_info.h>
#include <string>

// The device settings' «what is this board made of» line (DeviceUi.h's
// Status::hardware): the chip and its revision, flash and PSRAM. A board
// whose driver can read its touch controller adds that after it.
//
// Why (#86, 2026-11-29): a 4.3B in the field woke to the panel's colour self
// test and the bench's never did, under every fault the bench could make.
// Nothing electronic says which revision a board is, but chip, memory and
// touch controller differ between batches, and a photo of the main page
// carries them.
inline std::string hardwareLine()
{
  esp_chip_info_t info;
  esp_chip_info(&info);
  char buf[96];
  snprintf(buf, sizeof buf, "%s v%d.%d, %u MB flash, %u MB PSRAM", ESP.getChipModel(), info.revision / 100,
           info.revision % 100, (unsigned)(ESP.getFlashChipSize() >> 20), (unsigned)(ESP.getPsramSize() >> 20));
  return buf;
}
