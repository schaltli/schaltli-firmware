#pragma once
#include <stdint.h>

// When a percentage is worth a deploy-status message: the first one, 100, and
// in between at most twice a second, when it has changed (designer #95).
//
// Two sides to it. An install has to keep talking - people took a silent
// dialog for a crash and restarted the board in the middle of it - and a
// burst of publishes is what once silenced deploy-status altogether
// (DeployManager.cpp). Takes the clock as an argument, for test_progress.
class ProgressThrottle
{
public:
  bool due(int percent, uint32_t nowMs)
  {
    if (percent == last_) return false;
    if (last_ >= 0 && percent < 100 && nowMs - lastMs_ < INTERVAL_MS) return false;
    last_ = percent;
    lastMs_ = nowMs;
    return true;
  }

private:
  static const uint32_t INTERVAL_MS = 500;
  int last_ = -1;
  uint32_t lastMs_ = 0;
};
