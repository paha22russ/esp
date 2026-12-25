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
}
