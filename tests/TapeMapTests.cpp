#include <doctest.h>

#include "TapeMap.h"

using namespace windv;

namespace {

constexpr std::time_t kDay = 24 * 60 * 60;
constexpr std::time_t kFirst = 1100000000;

// A tape with 10 minutes, and then 5 minutes that start from zero again.
TapeMap MakeMap()
{
	TapeMap map;
	for (long i = 0; i < 15000; ++i) {
		map.Add(0, i, kFirst + i / 25);
	}
	for (long i = 0; i < 7500; ++i) {
		map.Add(1, i, kFirst + kDay + i / 25);
	}
	return map;
}

} // namespace

TEST_CASE("Positions stay the same on a tape without restarts")
{
	TapeMap map;
	CHECK(map.Unique(42) == 42);
	map.Add(0, 100, 0);
	map.Add(0, 101, 0);
	CHECK(map.Unique(101) == 101);
	CHECK(map.Locate(5000, 0) == 5000);
	CHECK(map.ToTape(5000) == 5000);
	CHECK_FALSE(map.Locate(std::nullopt, kFirst).has_value());
}

TEST_CASE("Parts of a tape are told apart by date")
{
	const TapeMap map = MakeMap();
	CHECK(map.Unique(100) == 15100);
	CHECK(map.Locate(100, kFirst + 4) == 100);
	CHECK(map.Locate(100, kFirst + kDay + 4) == 15100);
	CHECK(map.ToTape(100) == 100);
	CHECK(map.ToTape(15100) == 100);
}

TEST_CASE("A position that fits only one part needs no date")
{
	const TapeMap map = MakeMap();
	CHECK(map.Locate(12000, 0) == 12000);
	CHECK_FALSE(map.Locate(100, 0).has_value());                  // could be either
	CHECK_FALSE(map.Locate(100, kFirst + 10 * kDay).has_value()); // neither
	CHECK_FALSE(map.Locate(80000, kFirst).has_value());
}
