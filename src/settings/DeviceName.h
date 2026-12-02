#pragma once
// The device's own name (designer docs/2026-12-02-device-name-and-commands.md,
// #87): its DHCP hostname and the address of its commands
// (schaltli/cmnd/device/<name>, #88). It belongs to the device, not the
// project - one project runs on the kitchen's display and the bathroom's.
//
// The rules are the designer's lib/device-name.ts and the app's
// DeviceName.kt, word for word, each tested against the same table of
// cases: 1 to 31 characters of a-z, 0-9 and '-', no '-' at either end, not
// "all" (reserved for schaltli/cmnd/device/all). A name that breaks them is
// refused with its reason, never rewritten: «Küche» does not quietly become
// «kche».
//
// Pure C++, no Arduino types, so test/test_device_name runs it on the PC.

#include <string>

namespace devicename {

// 31, not DNS's 63: ESP-IDF cuts a DHCP hostname at 31 characters
// (ESP_NETIF_HOSTNAME_MAX_SIZE 32), and the name, the hostname and the
// address of the commands are one and the same (the user, 2026-12-02).
constexpr size_t MAX_LENGTH = 31;

enum class Problem { None, TooLong, BadCharacter, Hyphen, Reserved, Taken };

// What is wrong with `name`, or None. An empty name is None: it means the
// default (defaultFor), and storing it stores nothing.
Problem check(const std::string& name);

// The line a refusal shows, on the device and in name/result.
const char* reason(Problem problem);

// The name of a device that was given none: "schaltli-" and what follows
// the last '-' of its client id - the MAC in hex, e.g. "schaltli-e4b0c2a8f1d0"
// (the user, 2026-12-02: the whole client id is longer than a hostname may
// be). The app's client id ("android-1a2b3c4d") is short already and is its
// own default.
std::string defaultFor(const std::string& clientId);

// The name in force: the stored one, or the default when none is stored.
std::string effective(const std::string& stored, const std::string& clientId);

}  // namespace devicename
