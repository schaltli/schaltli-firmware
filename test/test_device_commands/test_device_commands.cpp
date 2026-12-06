// The device commands' parser, the display state and the other devices'
// names (DeviceCommands.h), on the PC:
//
//   pio test -e native -f test_device_commands
//
// Designer docs/2026-12-02-device-name-and-commands.md, #87 and #88.

#include <unity.h>

#include "DeviceCommands.h"

using namespace devicecommands;

void setUp() {}
void tearDown() {}

static void test_commands() {
  TEST_ASSERT_EQUAL_INT((int)Kind::Restart, (int)parse("restart").kind);
  TEST_ASSERT_EQUAL_INT((int)Kind::DisplayOn, (int)parse("display-on").kind);
  TEST_ASSERT_EQUAL_INT((int)Kind::DisplayOff, (int)parse(" display-off\n").kind);
  TEST_ASSERT_EQUAL_INT((int)Kind::Empty, (int)parse("").kind);
  TEST_ASSERT_EQUAL_INT((int)Kind::Empty, (int)parse("  ").kind);
  Command d = parse("dim 30");
  TEST_ASSERT_EQUAL_INT((int)Kind::Dim, (int)d.kind);
  TEST_ASSERT_EQUAL_INT(30, d.level);
  TEST_ASSERT_EQUAL_INT(0, parse("dim 0").level);
  TEST_ASSERT_EQUAL_INT(100, parse("dim 100").level);
  // The night screen (designer docs/2026-12-06-night-screen.md, decision 11).
  TEST_ASSERT_EQUAL_INT((int)Kind::Idle, (int)parse("idle").kind);
  TEST_ASSERT_EQUAL_INT((int)Kind::Unknown, (int)parse("Idle").kind);
}

static void test_not_commands() {
  const char* bad[] = {"Restart", "RESTART", "reboot", "display on", "dim", "dim ", "dim 101", "dim -1",
                       "dim 3.5", "dim 30%", "dim 0030", "{\"cmd\":\"restart\"}", "on", "off"};
  for (const char* b : bad) TEST_ASSERT_EQUAL_INT_MESSAGE((int)Kind::Unknown, (int)parse(b).kind, b);
}

static void test_display_state() {
  TEST_ASSERT_EQUAL_STRING("off", displayState(false, 30, true).c_str());
  TEST_ASSERT_EQUAL_STRING("on", displayState(true, 100, true).c_str());
  TEST_ASSERT_EQUAL_STRING("dim 30", displayState(true, 30, true).c_str());
  TEST_ASSERT_EQUAL_STRING("on", displayState(true, 30, false).c_str());
  // The night screen: `idle` whatever its brightness; dark is still off.
  TEST_ASSERT_EQUAL_STRING("idle", displayState(true, 30, true, true).c_str());
  TEST_ASSERT_EQUAL_STRING("idle", displayState(true, 100, false, true).c_str());
  TEST_ASSERT_EQUAL_STRING("off", displayState(false, 100, true, true).c_str());
}

static void test_peers() {
  PeerNames peers("waveshare-touch-lcd-4v3b-AAA");
  TEST_ASSERT_FALSE(peers.taken("kueche"));
  peers.hello("waveshare-touch-lcd-4-BBB", "kueche");
  TEST_ASSERT_FALSE(peers.taken("kueche"));  // no status yet: not known online
  peers.status("waveshare-touch-lcd-4-BBB", true);
  TEST_ASSERT_TRUE(peers.taken("kueche"));
  peers.status("waveshare-touch-lcd-4-BBB", false);
  TEST_ASSERT_FALSE(peers.taken("kueche"));  // offline: its name may be taken over
  peers.status("waveshare-touch-lcd-4-BBB", true);
  peers.hello("waveshare-touch-lcd-4-BBB", "bad");
  TEST_ASSERT_FALSE(peers.taken("kueche"));  // renamed
  TEST_ASSERT_TRUE(peers.taken("bad"));
  peers.hello("waveshare-touch-lcd-4-BBB", "", true);
  TEST_ASSERT_FALSE(peers.taken("bad"));     // its hello cleared
}

static void test_peer_without_a_name_counts_with_its_default() {
  PeerNames peers("own");
  peers.status("Waveshare-Knob-1v8-CCC", true);
  peers.hello("Waveshare-Knob-1v8-CCC", "");
  TEST_ASSERT_TRUE(peers.taken("schaltli-ccc"));
}

static void test_own_client_id_is_never_a_peer() {
  PeerNames peers("own-1");
  peers.hello("own-1", "kueche");
  peers.status("own-1", true);
  TEST_ASSERT_FALSE(peers.taken("kueche"));
  TEST_ASSERT_EQUAL_UINT(0, peers.size());
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_commands);
  RUN_TEST(test_not_commands);
  RUN_TEST(test_display_state);
  RUN_TEST(test_peers);
  RUN_TEST(test_peer_without_a_name_counts_with_its_default);
  RUN_TEST(test_own_client_id_is_never_a_peer);
  return UNITY_END();
}
