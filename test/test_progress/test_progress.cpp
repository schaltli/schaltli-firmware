#include <unity.h>
#include "ProgressThrottle.h"

void setUp() {}
void tearDown() {}

// The first percentage goes out whatever it is: until #95 nothing below 10 did.
void test_first_is_due()
{
  ProgressThrottle a, b;
  TEST_ASSERT_TRUE(a.due(0, 0));
  TEST_ASSERT_TRUE(b.due(7, 0));
}

void test_at_most_twice_a_second_and_only_changes()
{
  ProgressThrottle t;
  t.due(0, 1000);
  TEST_ASSERT_FALSE(t.due(1, 1499));
  TEST_ASSERT_TRUE(t.due(2, 1500));
  TEST_ASSERT_FALSE(t.due(2, 9000));
}

void test_the_end_is_not_held_back()
{
  ProgressThrottle t;
  t.due(98, 1000);
  TEST_ASSERT_TRUE(t.due(100, 1001));
  TEST_ASSERT_FALSE(t.due(100, 5000));
}

int main(int, char **)
{
  UNITY_BEGIN();
  RUN_TEST(test_first_is_due);
  RUN_TEST(test_at_most_twice_a_second_and_only_changes);
  RUN_TEST(test_the_end_is_not_held_back);
  return UNITY_END();
}
