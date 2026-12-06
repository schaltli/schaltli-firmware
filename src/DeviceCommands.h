#pragma once
// The device commands and the names of the other devices (designer
// docs/2026-12-02-device-name-and-commands.md, #88 and #87): the parts with
// no Arduino in them, so test/test_device_commands runs them on the PC.

#include <map>
#include <string>

namespace devicecommands {

enum class Kind { Unknown, Empty, Restart, DisplayOn, DisplayOff, Dim, Idle };

struct Command {
  Kind kind = Kind::Unknown;
  int level = 0;  // Dim: 0 to 100
};

// A payload of schaltli/cmnd/device/<name> or .../all: plain text, lower
// case, surrounding whitespace trimmed. "" is Empty (the clearing of a
// retained message, does nothing); anything else that is not a command is
// Unknown, to be logged and ignored.
Command parse(const std::string& payload);

// What a display reports on schaltli/state/device/<name>/display.
// `level` is what dim set (100 when never); a device that cannot dim
// reports `on` at any level. `idle`: the night screen is shown (designer
// docs/2026-12-06-night-screen.md), reported whatever its brightness.
std::string displayState(bool lit, int level, bool canDim, bool idle = false);

// The other devices on the broker: per client id the name its hello gave
// (its default when it gave none) and whether its status says online. Fed
// from schaltli/+/hello and schaltli/+/status; the device's own client id
// is never kept.
class PeerNames {
 public:
  explicit PeerNames(std::string ownClientId) : own_(std::move(ownClientId)) {}

  // `name` empty: the hello carried none (an older device) - it counts with
  // its default. An empty hello payload (a cleared retained one) forgets it.
  void hello(const std::string& clientId, const std::string& name, bool cleared = false);
  void status(const std::string& clientId, bool online);

  // Whether another device that is online carries `name`.
  bool taken(const std::string& name) const;

  size_t size() const { return peers_.size(); }

 private:
  struct Peer {
    std::string name;
    bool named = false;   // a hello was seen
    bool online = false;
  };
  std::string own_;
  std::map<std::string, Peer> peers_;
};

}  // namespace devicecommands
