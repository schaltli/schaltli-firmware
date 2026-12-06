#include "ClockTime.h"

#include <cstring>

namespace clocktime {

namespace {

int64_t floorDiv(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
  return q;
}

bool isLeap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

int64_t daysFromCivil(int64_t y, int64_t m, int64_t d) {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = floorDiv(y, 400);
  const int64_t yoe = y - era * 400;
  const int64_t doy = floorDiv(153 * (m + (m > 2 ? -3 : 9)) + 2, 5) + d - 1;
  const int64_t doe = yoe * 365 + floorDiv(yoe, 4) - floorDiv(yoe, 100) + doy;
  return era * 146097 + doe - 719468;
}

bool digits(const char* s, int n, int& out) {
  out = 0;
  for (int i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    out = out * 10 + (s[i] - '0');
  }
  return true;
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string two(int n) {
  char b[4];
  b[0] = (char)('0' + (n / 10) % 10);
  b[1] = (char)('0' + n % 10);
  b[2] = 0;
  return b;
}

}  // namespace

bool parse(const char* payload, Parsed& out) {
  if (!payload) return false;
  const char* s = payload;
  while (isSpace(*s)) s++;
  size_t len = std::strlen(s);
  while (len > 0 && isSpace(s[len - 1])) len--;
  // YYYY-MM-DDTHH:MM:SS = 19 characters, then [.fraction], then Z or ±HH:MM.
  if (len < 20) return false;
  int y, mo, d, h, mi, sec;
  if (!digits(s, 4, y) || s[4] != '-' || !digits(s + 5, 2, mo) || s[7] != '-' || !digits(s + 8, 2, d)) return false;
  if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') return false;
  if (!digits(s + 11, 2, h) || s[13] != ':' || !digits(s + 14, 2, mi) || s[16] != ':' || !digits(s + 17, 2, sec)) return false;
  size_t i = 19;
  if (i < len && s[i] == '.') {
    i++;
    const size_t start = i;
    while (i < len && s[i] >= '0' && s[i] <= '9') i++;
    if (i == start) return false;
  }
  int32_t offset = 0;
  if (i < len && (s[i] == 'Z' || s[i] == 'z') && i + 1 == len) {
    offset = 0;
  } else if (i < len && (s[i] == '+' || s[i] == '-') && i + 6 == len) {
    int oh, om;
    if (!digits(s + i + 1, 2, oh) || s[i + 3] != ':' || !digits(s + i + 4, 2, om)) return false;
    if (oh > 23 || om > 59) return false;
    offset = (s[i] == '-' ? -1 : 1) * (oh * 3600 + om * 60);
  } else {
    return false;
  }
  static const int DAYS[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (mo < 1 || mo > 12 || h > 23 || mi > 59 || sec > 60) return false;
  const int dim = (mo == 2 && isLeap(y)) ? 29 : DAYS[mo - 1];
  if (d < 1 || d > dim) return false;
  const int64_t local = daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + (sec > 59 ? 59 : sec);
  out.utc = local - offset;
  out.offset = offset;
  return true;
}

Fields fields(int64_t local) {
  const int64_t days = floorDiv(local, 86400);
  const int64_t secs = local - days * 86400;
  const int64_t z = days + 719468;
  const int64_t era = floorDiv(z, 146097);
  const int64_t doe = z - era * 146097;
  const int64_t yoe = floorDiv(doe - floorDiv(doe, 1460) + floorDiv(doe, 36524) - floorDiv(doe, 146096), 365);
  const int64_t doy = doe - (365 * yoe + floorDiv(yoe, 4) - floorDiv(yoe, 100));
  const int64_t mp = floorDiv(5 * doy + 2, 153);
  Fields f;
  f.day = (int)(doy - floorDiv(153 * mp + 2, 5) + 1);
  f.month = (int)(mp < 10 ? mp + 3 : mp - 9);
  f.year = (int)(yoe + era * 400 + (f.month <= 2 ? 1 : 0));
  f.weekday = (int)(((days % 7) + 11) % 7);
  f.hour = (int)(secs / 3600);
  f.minute = (int)((secs % 3600) / 60);
  f.second = (int)(secs % 60);
  return f;
}

static const std::string& pick(const std::vector<std::string>& v, int i) {
  static const std::string empty;
  return (i >= 0 && (size_t)i < v.size()) ? v[i] : empty;
}

std::string format(const std::string& pattern, const Fields& f, const Names& n) {
  std::string out;
  size_t i = 0;
  while (i < pattern.size()) {
    if (pattern[i] == '{') {
      const size_t close = pattern.find('}', i + 1);
      if (close != std::string::npos) {
        const std::string t = pattern.substr(i + 1, close - i - 1);
        bool letters = !t.empty();
        for (char c : t)
          if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) letters = false;
        if (letters) {
          bool known = true;
          if (t == "HH") out += two(f.hour);
          else if (t == "mm") out += two(f.minute);
          else if (t == "ss") out += two(f.second);
          else if (t == "d") out += std::to_string(f.day);
          else if (t == "dd") out += two(f.day);
          else if (t == "MM") out += two(f.month);
          else if (t == "yyyy") out += std::to_string(f.year);
          else if (t == "wd") out += pick(n.dayShort, f.weekday);
          else if (t == "WD") out += pick(n.dayLong, f.weekday);
          else if (t == "wdU") out += pick(n.dayShortUpper, f.weekday);
          else if (t == "mon") out += pick(n.monthShort, f.month - 1);
          else if (t == "MON") out += pick(n.monthLong, f.month - 1);
          else if (t == "monU") out += pick(n.monthShortUpper, f.month - 1);
          else if (t == "short") out += format(n.shortPattern, f, n);
          else if (t == "medium") out += format(n.mediumPattern, f, n);
          else if (t == "long") out += format(n.longPattern, f, n);
          else known = false;
          if (known) {
            i = close + 1;
            continue;
          }
        }
      }
    }
    out += pattern[i++];
  }
  return out;
}

Angles angles(const Fields& f, bool withSeconds) {
  const int s = withSeconds ? f.second : 0;
  Angles a;
  a.hour = (double)(((f.hour % 12) * 3600 + f.minute * 60 + s) * 360) / 43200.0;
  a.minute = (double)((f.minute * 60 + s) * 360) / 3600.0;
  a.second = s * 6.0;
  return a;
}

void Clock::set(const Parsed& p, int64_t monoMs) {
  localMs_ = (p.utc + p.offset) * 1000;
  atMs_ = monoMs;
  has_ = true;
}

bool Clock::now(int64_t monoMs, int64_t& local) const {
  if (!has_) return false;
  local = floorDiv(localMs_ + (monoMs - atMs_), 1000);
  return true;
}

std::string latin1(const std::string& utf8) {
  std::string out;
  out.reserve(utf8.size());
  for (size_t i = 0; i < utf8.size();) {
    const unsigned char c = (unsigned char)utf8[i];
    uint32_t cp = c;
    size_t len = 1;
    if (c >= 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else if (c >= 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if (c >= 0xC0) {
      len = 2;
      cp = c & 0x1F;
    }
    if (len > 1) {
      if (i + len > utf8.size()) break;
      for (size_t k = 1; k < len; k++) cp = (cp << 6) | ((unsigned char)utf8[i + k] & 0x3F);
    }
    out += cp < 256 ? (char)cp : '?';
    i += len;
  }
  return out;
}

}  // namespace clocktime
