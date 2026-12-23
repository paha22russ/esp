// Compile with the ESP toolchain using -std=c++14 -c. All assertions execute
// at compile time against the production header; no board or emulator needed.
#include "../src/SupplyGuard.h"

constexpr bool timeoutBoundary() {
  SupplyGuard g;
  g.sample(1000, 50, true);
  g.tick(301000);
  if (g.fault) return false;
  g.tick(301001);
  return g.fault;
}
constexpr bool restoreAfterStableMinute() {
  SupplyGuard g;
  g.sample(1000, 50, true);
  g.tick(301001);
  for (uint32_t t = 302000; t < 362000; t += 3000) {
    g.sample(t, 51, true);
    if (!g.fault) return false;
  }
  g.sample(362000, 51, true);
  return !g.fault;
}
constexpr bool invalidSampleRestartsStability() {
  SupplyGuard g;
  g.tick(300001);
  for (uint32_t t = 301000; t < 358000; t += 3000) g.sample(t, 50, true);
  g.sample(358000, -127, false);
  g.sample(361000, 50, true);
  return g.fault && g.stableSince == 361000;
}
constexpr bool gapRestartsStability() {
  SupplyGuard g;
  g.tick(300001);
  g.sample(301000, 50, true);
  g.sample(361000, 50, true);
  return g.fault && g.stableSince == 361000;
}
constexpr bool unstableRangeRestartsStability() {
  SupplyGuard g;
  g.tick(300001);
  g.sample(301000, 50, true);
  g.sample(304000, 51, true);
  g.sample(307000, 52.1f, true);
  return g.fault && g.stableSince == 307000;
}
constexpr bool lateSampleDoesNotBypassFault() {
  SupplyGuard g;
  g.sample(1, 50, true);
  g.sample(400000, 50, true);
  return g.fault && g.stabilizing;
}
constexpr bool wrapsMillis() {
  SupplyGuard g;
  g.sample(0xffff0000U, 50, true);
  // First ever sample after five minutes intentionally needs stabilization.
  g.fault = false;
  g.tick(uint32_t(0xffff0000U + 299999U));
  if (g.fault) return false;
  g.tick(uint32_t(0xffff0000U + 300001U));
  return g.fault;
}
static_assert(timeoutBoundary(), "No fault until more than five minutes");
static_assert(restoreAfterStableMinute(), "Stable minute restores sensor");
static_assert(invalidSampleRestartsStability(), "Missing sample resets recovery");
static_assert(gapRestartsStability(), "Two samples a minute apart are not stable");
static_assert(unstableRangeRestartsStability(), "Temperature range must stay within 2 C");
static_assert(lateSampleDoesNotBypassFault(), "Late sample cannot bypass recovery");
static_assert(wrapsMillis(), "Timer handles counter wrap");
static_assert(SupplyGuard::validReading(0), "Zero is a real temperature");
static_assert(SupplyGuard::validReading(85), "85 C must reach overheat protection");
static_assert(SupplyGuard::validReading(95), "High temperature must reach protection");
static_assert(!SupplyGuard::validReading(-127), "Disconnected sentinel rejected");
static_assert(!SupplyGuard::validReading(126), "Outside sensor range rejected");
