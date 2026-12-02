// The device name's rules (settings/DeviceName.h), on the PC:
//
//   pio test -e native -f test_device_name
//
// Designer docs/2026-12-02-device-name-and-commands.md, #87. The table of
// cases is the same in the designer (lib/device-name.ts, its e2e) and the
// app (DeviceNameTest.kt): change one, change all three.

#include <unity.h>

#include <string>

#include "settings/DeviceName.h"

using namespace devicename;

void setUp() {}
void tearDown() {}

struct Case {
  const char* name;
  Problem problem;
};

static const Case CASES[] = {
    {"", Problem::None},
    {"kueche", Problem::None},
    {"bad-oben-2", Problem::None},
    {"a", Problem::None},
    {"0", Problem::None},
    {"schaltli-e4b0c2a8f1d0", Problem::None},
    {"waveshare-touch-lcd-4v3b-e4b0c2a8f1d0", Problem::TooLong},
    {"Kueche", Problem::BadCharacter},
    {"k\xC3\xBC" "che", Problem::BadCharacter},
    {"bad oben", Problem::BadCharacter},
    {"bad_oben", Problem::BadCharacter},
    {"bad.oben", Problem::BadCharacter},
    {"-kueche", Problem::Hyphen},
    {"kueche-", Problem::Hyphen},
    {"-", Problem::Hyphen},
    {"all", Problem::Reserved},
    {"all-lights", Problem::None},
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", Problem::None},     // 31
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", Problem::TooLong},  // 32
};

static void test_cases() {
  for (const Case& c : CASES) {
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)c.problem, (int)check(c.name), c.name);
  }
}

static void test_reasons() {
  TEST_ASSERT_EQUAL_STRING("Only a-z, 0-9 and -", reason(Problem::BadCharacter));
  TEST_ASSERT_EQUAL_STRING("At most 31 characters", reason(Problem::TooLong));
  TEST_ASSERT_EQUAL_STRING("Not at the start or end: -", reason(Problem::Hyphen));
  TEST_ASSERT_EQUAL_STRING("\"all\" is reserved", reason(Problem::Reserved));
  TEST_ASSERT_EQUAL_STRING("Another device is named the same", reason(Problem::Taken));
  TEST_ASSERT_EQUAL_STRING("", reason(Problem::None));
}

static void test_default_is_schaltli_and_the_mac() {
  TEST_ASSERT_EQUAL_STRING("schaltli-e4b0c2a8f1d0", defaultFor("waveshare-touch-lcd-4v3b-E4B0C2A8F1D0").c_str());
  // The client id's hex drops leading zeros: 9 digits on the bench's 4".
  TEST_ASSERT_EQUAL_STRING("schaltli-a45ef775d", defaultFor("waveshare-touch-lcd-4-A45EF775D").c_str());
  TEST_ASSERT_EQUAL_STRING("android-1a2b3c4d", defaultFor("android-1a2b3c4d").c_str());
}

static void test_default_of_a_client_id_that_breaks_the_rules() {
  TEST_ASSERT_EQUAL_STRING("schaltli-e4b0c2a8f1d0", defaultFor("Board_X:E4B0C2A8F1D0").c_str());
  TEST_ASSERT_EQUAL_STRING("schaltli", defaultFor("").c_str());
  TEST_ASSERT_EQUAL_INT((int)Problem::None, (int)check(defaultFor("-x-")));
}

static void test_effective() {
  TEST_ASSERT_EQUAL_STRING("kueche", effective("kueche", "waveshare-knob-1v8-ABC").c_str());
  TEST_ASSERT_EQUAL_STRING("schaltli-abc", effective("", "waveshare-knob-1v8-ABC").c_str());
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_cases);
  RUN_TEST(test_reasons);
  RUN_TEST(test_default_is_schaltli_and_the_mac);
  RUN_TEST(test_default_of_a_client_id_that_breaks_the_rules);
  RUN_TEST(test_effective);
  return UNITY_END();
}
