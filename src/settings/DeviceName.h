#pragma once
// The device's own name (designer docs/2026-12-02-device-name-and-commands.md,
// #87): its DHCP hostname and the address of its commands
// (schaltli/cmnd/device/<name>, #88). It belongs to the device, not the
// project - one project runs on the kitchen's display and the bathroom's.
//
// The rules are the designer's lib/device-name.ts and the app's
// DeviceName.kt, word for word, each tested against the same table of
// cases: 1 to 63 characters of a-z, 0-9 and '-', no '-' at either end, not
// "all" (reserved for schaltli/cmnd/device/all). A name that breaks them is
// refused with its reason, never rewritten: «Küche» does not quietly become
// «kche».
//
// Pure C++, no Arduino types, so test/test_device_name runs it on the PC.

#include <string>

namespace devicename {

constexpr size_t MAX_LENGTH = 63;

enum class Problem { None, TooLong, BadCharacter, Hyphen, Reserved, Taken };

// What is wrong with `name`, or None. An empty name is None: it means the
// default (defaultFor), and storing it stores nothing.
Problem check(const std::string& name);

// The line a refusal shows, on the device and in name/result.
const char* reason(Problem problem);

// The name of a device that was given none: its MQTT client id in lower
// case. Should a client id ever break the rules, "schaltli-" and its last
// 12 usable characters.
std::string defaultFor(const std::string& clientId);

// The name in force: the stored one, or the default when none is stored.
std::string effective(const std::string& stored, const std::string& clientId);

}  // namespace devicename
