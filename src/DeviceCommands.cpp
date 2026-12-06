#include "DeviceCommands.h"

#include <cstdlib>

#include "settings/DeviceName.h"

namespace devicecommands {

static std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
  return s.substr(a, b - a);
}

Command parse(const std::string& payload) {
  const std::string p = trim(payload);
  Command c;
  if (p.empty()) {
    c.kind = Kind::Empty;
  } else if (p == "restart") {
    c.kind = Kind::Restart;
  } else if (p == "display-on") {
    c.kind = Kind::DisplayOn;
  } else if (p == "display-off") {
    c.kind = Kind::DisplayOff;
  } else if (p == "idle") {
    c.kind = Kind::Idle;
  } else if (p.rfind("dim ", 0) == 0) {
    const std::string n = trim(p.substr(4));
    if (n.empty() || n.size() > 3) return c;
    for (char ch : n)
      if (ch < '0' || ch > '9') return c;
    const int level = std::atoi(n.c_str());
    if (level > 100) return c;
    c.kind = Kind::Dim;
    c.level = level;
  }
  return c;
}

std::string displayState(bool lit, int level, bool canDim, bool idle) {
  if (!lit) return "off";
  if (idle) return "idle";
  if (!canDim || level >= 100) return "on";
  return "dim " + std::to_string(level);
}

void PeerNames::hello(const std::string& clientId, const std::string& name, bool cleared) {
  if (clientId == own_) return;
  if (cleared) {
    peers_.erase(clientId);
    return;
  }
  Peer& p = peers_[clientId];
  p.name = name.empty() ? devicename::defaultFor(clientId) : name;
  p.named = true;
}

void PeerNames::status(const std::string& clientId, bool online) {
  if (clientId == own_) return;
  Peer& p = peers_[clientId];
  p.online = online;
  if (!p.named) p.name = devicename::defaultFor(clientId);
}

bool PeerNames::taken(const std::string& name) const {
  if (name.empty()) return false;
  for (const auto& kv : peers_)
    if (kv.second.online && kv.second.named && kv.second.name == name) return true;
  return false;
}

}  // namespace devicecommands
