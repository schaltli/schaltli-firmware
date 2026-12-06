#pragma once
// The time a Clock shows - designer lib/clock-time.ts, case for case
// (schaltli-designer docs/2026-12-06-clock.md, device contract «The
// clock»): the `schaltli/clock` payload parsed (RFC 3339 with offset), a
// clock set from it and run on from a monotonic moment, the fields and
// texts the clock's primitives read, the hands' angles. Arduino-free, so the
// PC test runs it too (test/test_clock_time, over the designer's
// lib/clock-time/vectors.json).

#include <stdint.h>

#include <string>
#include <vector>

namespace clocktime {

struct Parsed {
  int64_t utc = 0;     // unix seconds
  int32_t offset = 0;  // seconds east of UTC
};

// A `schaltli/clock` payload; false when it is not one (no offset, out of
// range, anything else). Fractions are dropped, a leap second reads as :59.
bool parse(const char* payload, Parsed& out);

struct Fields {
  int year = 1970, month = 1, day = 1;
  int weekday = 4;  // 0 = Sunday
  int hour = 0, minute = 0, second = 0;
};

// The fields of local seconds since 1970.
Fields fields(int64_t local);

// A language's names and date patterns, as the device project carries
// them (`dateNames`). Days Sunday first.
struct Names {
  std::vector<std::string> dayShort, dayShortUpper, dayLong;
  std::vector<std::string> monthShort, monthShortUpper, monthLong;
  std::string shortPattern, mediumPattern, longPattern;
};

// `pattern` with its tokens replaced: {HH} {mm} {ss} {d} {dd} {MM} {yyyy}
// {wd} {WD} {wdU} {mon} {MON} {monU} {short} {medium} {long}; anything else
// stays as written.
std::string format(const std::string& pattern, const Fields& f, const Names& n);

struct Angles {
  double hour = 0, minute = 0, second = 0;  // degrees clockwise from 12
};

// With seconds the hour and minute hands move every second; without, the
// minute hand moves once a minute and the seconds hand stands at 0.
Angles angles(const Fields& f, bool withSeconds);

// UTF-8 as Latin-1, one byte a character: what a glyph strip's chars are
// matched against byte by byte (readout::draw). Every name of de, en, fr
// and it is Latin-1; a character beyond it becomes '?'.
std::string latin1(const std::string& utf8);

// A device's clock: set from a message at a monotonic moment (ms), run on
// from it. Never set = no time.
class Clock {
 public:
  void set(const Parsed& p, int64_t monoMs);
  void clear() { has_ = false; }
  bool has() const { return has_; }
  // Local seconds now; false without a time.
  bool now(int64_t monoMs, int64_t& local) const;

 private:
  bool has_ = false;
  int64_t localMs_ = 0;
  int64_t atMs_ = 0;
};

}  // namespace clocktime
