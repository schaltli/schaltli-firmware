// The shared clock vectors (schaltli-designer lib/clock-time/vectors.json)
// against the firmware's ClockTime, on the PC:
//
//   pio test -e native -f test_clock_time
//
// clock-time-vectors.json beside this file is a byte-for-byte copy of the
// designer's. With the designer checked out beside this repo, a copy that
// differs fails here - copy it again, never edit it.

#include <ArduinoJson.h>
#include <unity.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "project/ClockTime.h"

static const char* COPY = "test/test_clock_time/clock-time-vectors.json";
static const char* DESIGNER = "../schaltli-designer/lib/clock-time/vectors.json";

static bool readFile(const char* path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

static JsonDocument doc;

void setUp() {}
void tearDown() {}

static std::string strip(const std::string& s) {
  std::string o;
  for (char c : s)
    if (c != '\r') o += c;
  return o;
}

static void the_copy_is_the_designers() {
  std::string copy, designer;
  TEST_ASSERT_TRUE_MESSAGE(readFile(COPY, copy), "the vectors' copy is missing");
  if (!readFile(DESIGNER, designer)) {
    TEST_IGNORE_MESSAGE("schaltli-designer not checked out beside this repo: the copy is not compared");
    return;
  }
  TEST_ASSERT_TRUE_MESSAGE(strip(copy) == strip(designer), "clock-time-vectors.json differs from the designer's - copy it again");
}

static void every_payload_parses_as_the_designer_reads_it() {
  JsonArrayConst cases = doc["parse"].as<JsonArrayConst>();
  TEST_ASSERT_GREATER_OR_EQUAL(20, cases.size());
  int failures = 0;
  for (JsonObjectConst c : cases) {
    clocktime::Parsed p;
    const bool ok = clocktime::parse(c["payload"] | "", p);
    const bool want = !c["utc"].isNull();
    if (ok != want || (ok && (p.utc != c["utc"].as<int64_t>() || p.offset != c["offset"].as<int32_t>()))) {
      failures++;
      std::printf("FAIL parse %s: ok=%d utc=%lld offset=%d\n", c["name"] | "", ok, (long long)p.utc, (int)p.offset);
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "parse cases failed, see above");
}

static void every_moment_has_the_designers_fields() {
  int failures = 0;
  for (JsonObjectConst c : doc["civil"].as<JsonArrayConst>()) {
    const clocktime::Fields f = clocktime::fields(c["local"].as<int64_t>());
    JsonObjectConst e = c["fields"];
    if (f.year != e["year"].as<int>() || f.month != e["month"].as<int>() || f.day != e["day"].as<int>() ||
        f.weekday != e["weekday"].as<int>() || f.hour != e["hour"].as<int>() || f.minute != e["minute"].as<int>() ||
        f.second != e["second"].as<int>()) {
      failures++;
      std::printf("FAIL civil %s: %d-%d-%d wd%d %d:%d:%d\n", c["name"] | "", f.year, f.month, f.day, f.weekday, f.hour, f.minute, f.second);
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "civil cases failed, see above");
}

static clocktime::Names namesOf(const char* lang) {
  JsonObjectConst n = doc["names"][lang];
  clocktime::Names out;
  auto list = [](JsonArrayConst a, std::vector<std::string>& v) {
    for (JsonVariantConst s : a) v.push_back(s.as<std::string>());
  };
  list(n["dayShort"], out.dayShort);
  list(n["dayShortUpper"], out.dayShortUpper);
  list(n["dayLong"], out.dayLong);
  list(n["monthShort"], out.monthShort);
  list(n["monthShortUpper"], out.monthShortUpper);
  list(n["monthLong"], out.monthLong);
  out.shortPattern = n["short"] | "";
  out.mediumPattern = n["medium"] | "";
  out.longPattern = n["long"] | "";
  return out;
}

static void every_pattern_formats_as_the_designer_writes_it() {
  int failures = 0;
  for (JsonObjectConst c : doc["format"].as<JsonArrayConst>()) {
    const std::string text = clocktime::format(c["pattern"] | "", clocktime::fields(c["local"].as<int64_t>()), namesOf(c["lang"] | "de"));
    if (text != (c["text"] | "")) {
      failures++;
      std::printf("FAIL format %s: \"%s\"\n", c["name"] | "", text.c_str());
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "format cases failed, see above");
}

static void the_clock_runs_on_as_the_designers() {
  int failures = 0;
  for (JsonObjectConst c : doc["runOn"].as<JsonArrayConst>()) {
    clocktime::Parsed p;
    TEST_ASSERT_TRUE(clocktime::parse(c["payload"] | "", p));
    clocktime::Clock clock;
    clock.set(p, c["setAt"].as<int64_t>());
    int64_t local = 0;
    if (!clock.now(c["readAt"].as<int64_t>(), local) || local != c["local"].as<int64_t>()) {
      failures++;
      std::printf("FAIL runOn %s: %lld\n", c["name"] | "", (long long)local);
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "run-on cases failed, see above");
  clocktime::Clock none;
  int64_t local = 0;
  TEST_ASSERT_FALSE_MESSAGE(none.now(1234, local), "a clock never set has no time");
}

static void the_hands_stand_where_the_designer_draws_them() {
  int failures = 0;
  for (JsonObjectConst c : doc["angles"].as<JsonArrayConst>()) {
    const clocktime::Angles a = clocktime::angles(clocktime::fields(c["local"].as<int64_t>()), c["seconds"] | false);
    if (std::fabs(a.hour - c["hour"].as<double>()) > 1e-9 || std::fabs(a.minute - c["minute"].as<double>()) > 1e-9 ||
        std::fabs(a.second - c["second"].as<double>()) > 1e-9) {
      failures++;
      std::printf("FAIL angles %s: %f %f %f\n", c["name"] | "", a.hour, a.minute, a.second);
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "angle cases failed, see above");
}

static void test_latin1() {
  TEST_ASSERT_EQUAL_STRING("f\xE9vr. ao\xFBt M\xE4rz", clocktime::latin1("f\xC3\xA9vr. ao\xC3\xBBt M\xC3\xA4rz").c_str());
  TEST_ASSERT_EQUAL_STRING("a?b", clocktime::latin1("a\xE2\x82\xAC" "b").c_str());
}

int main(int, char**) {
  std::string json;
  if (!readFile(COPY, json)) {
    std::printf("missing %s\n", COPY);
    return 1;
  }
  deserializeJson(doc, json);
  UNITY_BEGIN();
  RUN_TEST(the_copy_is_the_designers);
  RUN_TEST(every_payload_parses_as_the_designer_reads_it);
  RUN_TEST(every_moment_has_the_designers_fields);
  RUN_TEST(every_pattern_formats_as_the_designer_writes_it);
  RUN_TEST(the_clock_runs_on_as_the_designers);
  RUN_TEST(the_hands_stand_where_the_designer_draws_them);
  RUN_TEST(test_latin1);
  return UNITY_END();
}
