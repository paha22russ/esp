#include "../src/TemperatureFilter.h"
#include <cassert>
#include <cmath>

int main() {
  TemperatureFilter supply, other;
  assert(!supply.accept(800, 85));
  assert(!supply.fresh(800) && supply.pending85);
  assert(!other.accept(850, 85));
  assert(supply.accept(1600, 51.625f));
  assert(supply.fresh(1600) && supply.last == 51.625f);
  assert(!supply.accept(2400, 85));
  assert(!supply.accept(3200, -127));
  assert(!supply.accept(4000, 85));
  assert(supply.accept(4800, 85));
  assert(supply.accept(5600, 85));
  assert(supply.accept(6400, 84.9375f));
  assert(supply.accept(7200, 85));
  assert(!supply.fresh(22201));
  assert(!supply.accept(23000, 85));
  supply = TemperatureFilter{};
  assert(!supply.accept(24000, 85));
  assert(supply.accept(24800, 95));
  assert(!supply.accept(25000, NAN));
  assert(supply.accept(26000, 0));
  assert(supply.accept(27000, -40));
  assert(!supply.accept(0xffffff00U, 85));
  assert(supply.accept(600, 85));
  assert(!other.accept(30000, 85));
  assert(other.accept(30800, 41));
  TemperatureFilter reset;
  assert(reset.accept(1000, 68, 77));
  reset.powerChanged();
  assert(reset.held(4000) && !reset.fresh(4000));
  reset.powerChanged();
  assert(reset.accept(4800, 74, 77) && reset.recheck);
  assert(reset.held(4800) && reset.displayed == 68 && reset.last == 74);
  assert(reset.accept(5600, 69, 77) && !reset.held(5600));
  reset.powerChanged();
  assert(reset.accept(9000, 82.25f, 77) && !reset.held(9000));
  assert(reset.displayed == 82.25f);
  reset.powerChanged();
  assert(!reset.accept(10000, 85, 77) && reset.pending85);
  assert(reset.accept(10800, 85, 77) && reset.displayed == 85);
  reset.powerChanged();
  assert(!reset.held(25801));
  assert(!reset.accept(26000, -127) && !reset.held(26000));
  assert(reset.accept(27000, 62) && reset.recheck);
  assert(reset.accept(27800, 63) && !reset.recheck);
  assert(reset.accept(0xffffff00U, 55));
  reset.powerChanged();
  assert(reset.held(500) && !reset.held(16000));
}
