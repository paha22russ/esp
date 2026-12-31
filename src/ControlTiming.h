#pragma once
#include <stdint.h>

// Durations in the boiler controls are much shorter than 2^31 ms.
// A sample taken just before an action started must not look like 49 days.
constexpr uint32_t controlElapsed(uint32_t now, uint32_t started) {
  return uint32_t(now - started) < 0x80000000u ? uint32_t(now - started) : 0u;
}
