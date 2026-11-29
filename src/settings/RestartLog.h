#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <esp_core_dump.h>
#include <esp_system.h>
#include <string>

// How often the board has started from power, from a crash and from a
// brownout, and where the last crash was - one line on the device settings'
// main page (DeviceUi.h's Status::restarts).
//
// Why (#86, 2026-11-29): a 4.3B in the field woke to the panel's colour self
// test until power went off and on. On the bench neither a panic, a watchdog
// nor a hung loop looked like that, and the reset reason /api/debug shows is
// gone after the power cycle that cured it, and needs the test interface's
// password besides. Counted in NVS, the line survives both, and a photo of
// the main page says whether the board ever crashed or browned out.
//
// The crash's address and the first eight characters of its build's ELF
// SHA come from the core dump in flash, which stays until the next crash:
// xtensa-esp32s3-elf-addr2line against that build's firmware.elf names the
// place. Software restarts (every deploy) and the reset button are not
// counted.
namespace RestartLog
{
struct Counts
{
  uint32_t powerOn = 0, crashes = 0, brownouts = 0;
};

inline Counts &counts()
{
  static Counts c;
  return c;
}

inline std::string &lastCrash()
{
  static std::string s;
  return s;
}

// Once, early in setup().
inline void record()
{
  Preferences p;
  if (p.begin("restarts", false))
  {
    const char *key = nullptr;
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON: key = "pwr"; break;
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: key = "crash"; break;
    case ESP_RST_BROWNOUT: key = "brown"; break;
    default: break;
    }
    if (key) p.putUInt(key, p.getUInt(key, 0) + 1);
    counts().powerOn = p.getUInt("pwr", 0);
    counts().crashes = p.getUInt("crash", 0);
    counts().brownouts = p.getUInt("brown", 0);
    p.end();
  }
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
  esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof(esp_core_dump_summary_t));
  if (s && esp_core_dump_get_summary(s) == ESP_OK)
  {
    char sha[9] = {0};
    for (int i = 0; i < 8 && s->app_elf_sha256[i]; i++) sha[i] = (char)s->app_elf_sha256[i];
    // The first address in the firmware's own code (flash, 0x42…): the
    // program counter of an abort() or a watchdog is the system's panic
    // routine, the same for every crash, and says nothing about where.
    uint32_t pc = s->exc_pc;
    const auto inApp = [](uint32_t a) { return a >= 0x42000000 && a < 0x44000000; };
    for (uint32_t i = 0; !inApp(pc) && i < s->exc_bt_info.depth && i < 16; i++)
      if (inApp(s->exc_bt_info.bt[i])) pc = s->exc_bt_info.bt[i];
    char buf[48];
    snprintf(buf, sizeof buf, "last crash 0x%08lx, elf %s", (unsigned long)pc, sha);
    lastCrash() = buf;
  }
  free(s);
#endif
}

inline std::string line()
{
  const Counts &c = counts();
  char buf[96];
  snprintf(buf, sizeof buf, "Starts: %lu power-on, %lu crash%s, %lu brownout%s", (unsigned long)c.powerOn,
           (unsigned long)c.crashes, c.crashes == 1 ? "" : "es", (unsigned long)c.brownouts,
           c.brownouts == 1 ? "" : "s");
  std::string out = buf;
  if (!lastCrash().empty()) out += " - " + lastCrash();
  return out;
}
} // namespace RestartLog
