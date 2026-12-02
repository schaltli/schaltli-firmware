#include "DeviceName.h"

namespace devicename {

static bool allowed(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }

Problem check(const std::string& name) {
  if (name.empty()) return Problem::None;
  for (char c : name)
    if (!allowed(c)) return Problem::BadCharacter;
  if (name.size() > MAX_LENGTH) return Problem::TooLong;
  if (name.front() == '-' || name.back() == '-') return Problem::Hyphen;
  if (name == "all") return Problem::Reserved;
  return Problem::None;
}

const char* reason(Problem problem) {
  switch (problem) {
    case Problem::TooLong: return "At most 31 characters";
    case Problem::BadCharacter: return "Only a-z, 0-9 and -";
    case Problem::Hyphen: return "Not at the start or end: -";
    case Problem::Reserved: return "\"all\" is reserved";
    case Problem::Taken: return "Another device is named the same";
    case Problem::None: break;
  }
  return "";
}

std::string defaultFor(const std::string& clientId) {
  std::string lower;
  for (char c : clientId) lower += (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
  if (lower.rfind("android-", 0) == 0 && check(lower) == Problem::None) return lower;
  const size_t dash = lower.rfind('-');
  const std::string tail = dash == std::string::npos ? lower : lower.substr(dash + 1);
  std::string usable;
  for (char c : tail)
    if (allowed(c) && c != '-') usable += c;
  if (usable.size() > 12) usable = usable.substr(usable.size() - 12);
  return usable.empty() ? "schaltli" : "schaltli-" + usable;
}

std::string effective(const std::string& stored, const std::string& clientId) {
  return stored.empty() ? defaultFor(clientId) : stored;
}

}  // namespace devicename
