// The night screen's state machine (designer docs/2026-12-06-night-screen.md,
// «Data model»): awake, night, saver, dark; where a wake lands; when the
// wake mode applies.
#include <unity.h>
#include "settings/IdleState.h"

using namespace idlestate;

static const uint32_t S = 1000;
static const uint32_t DAY = 24UL * 3600UL * 1000UL;

static Config config(uint32_t idleS, int night, int wake, bool amoled = false) {
  Config c;
  c.idleAfterMs = idleS * S;
  c.nightIndex = night;
  c.wakeIndex = wake;
  c.amoled = amoled;
  return c;
}

void setUp() {}
void tearDown() {}

// Boot: «On wake» if chosen, else the project's start.
void test_boot_screen() {
  TEST_ASSERT_EQUAL(3, bootScreen(config(15, -1, 3), 0));
  TEST_ASSERT_EQUAL(2, bootScreen(config(15, -1, -1), 2));
}

// «Then: Display off»: dark after the idle time, as before.
void test_idle_to_dark() {
  IdleState m(config(15, -1, -1));
  m.start(0);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(14 * S, 4).kind);
  const Step s = m.tick(15 * S, 4);
  TEST_ASSERT_EQUAL((int)Kind::GoDark, (int)s.kind);
  TEST_ASSERT_TRUE(m.state() == State::Dark);
  // The touch wakes only, from dark: the wake mode applies; «Last screen».
  const Step w = m.touch(20 * S, 4);
  TEST_ASSERT_EQUAL((int)Kind::Wake, (int)w.kind);
  TEST_ASSERT_TRUE(w.swallow);
  TEST_ASSERT_TRUE(w.fromDark);
  TEST_ASSERT_EQUAL(4, w.screen);
  TEST_ASSERT_TRUE(m.state() == State::Awake);
}

// «Then: a screen»: the night screen lit, the touch goes back to the screen
// before, no wake mode.
void test_night_screen_and_last_screen() {
  IdleState m(config(60, 5, -1));
  m.start(0);
  m.touch(30 * S, 2);  // activity while awake: nothing swallowed
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(80 * S, 2).kind);
  const Step s = m.tick(90 * S, 2);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)s.kind);
  TEST_ASSERT_EQUAL(5, s.screen);
  TEST_ASSERT_TRUE(m.state() == State::Night);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(10000 * S, 5).kind);  // stays lit
  const Step w = m.touch(10001 * S, 5);
  TEST_ASSERT_EQUAL((int)Kind::Wake, (int)w.kind);
  TEST_ASSERT_TRUE(w.swallow);
  TEST_ASSERT_FALSE(w.fromDark);
  TEST_ASSERT_EQUAL(2, w.screen);
}

// «On wake» a screen: wherever it was, it wakes there.
void test_wake_screen() {
  IdleState m(config(15, 5, 1));
  m.start(0);
  m.tick(15 * S, 3);
  TEST_ASSERT_EQUAL(1, m.touch(16 * S, 5).screen);
}

void test_touch_while_awake_is_not_swallowed() {
  IdleState m(config(15, 5, -1));
  m.start(0);
  const Step s = m.touch(5 * S, 0);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)s.kind);
  TEST_ASSERT_FALSE(s.swallow);
  // and counts: no idle 15 s after the start, only 15 s after the touch
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(16 * S, 0).kind);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)m.tick(20 * S, 0).kind);
}

// «Never»: no idling at all.
void test_never() {
  IdleState m(config(0, 5, -1));
  m.start(0);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(DAY - 1, 0).kind);
}

// The command `idle`: «Then» at once; again on the night screen, nothing.
void test_idle_command() {
  IdleState m(config(3600, 5, -1));
  m.start(0);
  Step s = m.idleNow(1 * S, 2);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)s.kind);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.idleNow(2 * S, 5).kind);
  TEST_ASSERT_EQUAL(2, m.touch(3 * S, 5).screen);
  IdleState d(config(3600, -1, -1));
  d.start(0);
  TEST_ASSERT_EQUAL((int)Kind::GoDark, (int)d.idleNow(1 * S, 2).kind);
}

// `display-off` darkens from anywhere, the night screen too; `display-on`
// wakes as a touch does, but nothing to swallow.
void test_display_off_and_on() {
  IdleState m(config(15, 5, -1));
  m.start(0);
  m.tick(15 * S, 2);
  TEST_ASSERT_EQUAL((int)Kind::GoDark, (int)m.displayOff(20 * S).kind);
  TEST_ASSERT_TRUE(m.state() == State::Dark);
  const Step w = m.displayOn(30 * S, 5);
  TEST_ASSERT_EQUAL((int)Kind::Wake, (int)w.kind);
  TEST_ASSERT_TRUE(w.fromDark);
  TEST_ASSERT_EQUAL(2, w.screen);  // the screen before the night screen
  // `display-on` while awake: nothing.
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.displayOn(31 * S, 2).kind);
  // `display-off` while awake: dark, and it remembers this screen.
  m.displayOff(32 * S);
  TEST_ASSERT_EQUAL(2, m.touch(33 * S, 2).screen);
}

// AMOLED: 24 h untouched with the panel lit, the saver; the touch wakes
// without wake mode; the state stays lit.
void test_amoled_saver() {
  IdleState m(config(60, 5, -1, true));
  m.start(0);
  m.tick(60 * S, 1);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(DAY - 1, 5).kind);
  TEST_ASSERT_EQUAL((int)Kind::ShowSaver, (int)m.tick(DAY, 5).kind);
  TEST_ASSERT_TRUE(m.state() == State::Saver);
  TEST_ASSERT_TRUE(m.lit());
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(DAY + 60 * S, 5).kind);
  const Step w = m.touch(DAY + 61 * S, 5);
  TEST_ASSERT_FALSE(w.fromDark);
  TEST_ASSERT_TRUE(w.swallow);
  TEST_ASSERT_EQUAL(1, w.screen);
}

// «Never» on an AMOLED: the saver too.
void test_amoled_saver_at_never() {
  IdleState m(config(0, -1, -1, true));
  m.start(0);
  TEST_ASSERT_EQUAL((int)Kind::ShowSaver, (int)m.tick(DAY, 3).kind);
  TEST_ASSERT_EQUAL(3, m.touch(DAY + 1, 3).screen);
}

// Not on an LCD, and never from dark.
void test_no_saver_elsewhere() {
  IdleState lcd(config(60, 5, -1, false));
  lcd.start(0);
  lcd.tick(60 * S, 1);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)lcd.tick(2 * DAY, 5).kind);
  IdleState dark(config(60, -1, -1, true));
  dark.start(0);
  dark.tick(60 * S, 1);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)dark.tick(2 * DAY, 1).kind);
  TEST_ASSERT_FALSE(dark.lit());
}

// A shortened saver time for the HIL (?set=saver=<s>).
void test_saver_time_setting() {
  Config c = config(10, 5, -1, true);
  c.saverAfterMs = 30 * S;
  IdleState m(c);
  m.start(0);
  m.tick(10 * S, 1);
  TEST_ASSERT_EQUAL((int)Kind::ShowSaver, (int)m.tick(30 * S, 5).kind);
}

// New settings while asleep: the state stays; the next idle uses them.
void test_reconfigure() {
  IdleState m(config(15, -1, -1));
  m.start(0);
  m.tick(15 * S, 0);
  m.configure(config(15, 5, -1));
  TEST_ASSERT_TRUE(m.state() == State::Dark);
  m.touch(20 * S, 0);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)m.tick(35 * S, 0).kind);
}

// Activity the board counted: the idle time runs from it, awake only.
void test_touched_at() {
  IdleState m(config(15, 5, -1));
  m.start(0);
  m.touchedAt(10 * S);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(20 * S, 0).kind);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)m.tick(25 * S, 0).kind);
  m.touchedAt(26 * S);  // asleep: nothing, only a touch wakes
  TEST_ASSERT_TRUE(m.state() == State::Night);
}

// millis() wraps after 49 days: the differences still hold.
// Dark leaves the screen as it is: one switched to while dark (a «Go to
// screen» over HTTP, the HIL) is where the wake lands, not the screen from
// before (test:quick 2026-12-06, clock-draw on every board). Only the night
// screen goes back to the screen before it.
void test_dark_keeps_a_screen_switched_to() {
  IdleState m(config(15, -1, -1));
  m.start(0);
  m.tick(15 * S, 4);
  TEST_ASSERT_TRUE(m.state() == State::Dark);
  TEST_ASSERT_EQUAL(6, m.displayOn(20 * S, 6).screen);
  // Night, then display-off, then a wake: back to the screen before the night.
  IdleState n(config(15, 2, -1));
  n.start(0);
  n.tick(15 * S, 4);
  n.displayOff(16 * S);
  TEST_ASSERT_EQUAL(4, n.touch(20 * S, 2).screen);
  // Night, a screen switched to over it: that one.
  n.start(30 * S);
  n.tick(45 * S, 4);
  TEST_ASSERT_EQUAL(5, n.touch(50 * S, 5).screen);
}

void test_wraparound() {
  IdleState m(config(15, 5, -1));
  m.start(0xFFFFFFFFUL - 5 * S);
  TEST_ASSERT_EQUAL((int)Kind::None, (int)m.tick(5 * S, 0).kind);
  TEST_ASSERT_EQUAL((int)Kind::ShowNight, (int)m.tick(10 * S, 0).kind);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_boot_screen);
  RUN_TEST(test_idle_to_dark);
  RUN_TEST(test_night_screen_and_last_screen);
  RUN_TEST(test_wake_screen);
  RUN_TEST(test_touch_while_awake_is_not_swallowed);
  RUN_TEST(test_never);
  RUN_TEST(test_idle_command);
  RUN_TEST(test_display_off_and_on);
  RUN_TEST(test_amoled_saver);
  RUN_TEST(test_amoled_saver_at_never);
  RUN_TEST(test_no_saver_elsewhere);
  RUN_TEST(test_saver_time_setting);
  RUN_TEST(test_reconfigure);
  RUN_TEST(test_touched_at);
  RUN_TEST(test_dark_keeps_a_screen_switched_to);
  RUN_TEST(test_wraparound);
  return UNITY_END();
}
