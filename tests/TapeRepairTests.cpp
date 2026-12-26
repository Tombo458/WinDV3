#include <doctest.h>

#include "TapeRepair.h"

#include <functional>
#include <set>

using namespace windv;
using namespace std::chrono_literals;

namespace {

constexpr int kRate = 25;

// A deck with a tape: does what it is asked after a moment, and hands out one
// position per 40 ms, like a camcorder.
struct FakeDeck {
	long position;
	long firstRecorded = 0;
	long lastRecorded;
	long tapeEnd; // blank from lastRecorded to here
	DeckRequest mode = DeckRequest::Stop;
	DeckRequest next = DeckRequest::Stop;
	int delay = 0;
	int requests = 0;
	bool obeys = true;
	bool stopsAtStart = false; // and gives no picture then, like most decks

	void Request(DeckRequest request)
	{
		++requests;
		if (obeys) {
			next = request;
			delay = 2 * kRate; // two seconds to change mode
		}
	}

	std::optional<long> Advance()
	{
		if (delay > 0 && --delay == 0) {
			mode = next;
		}
		switch (mode) {
		case DeckRequest::Play:
			position += 1;
			break;
		case DeckRequest::CueForward:
			position += 12;
			break;
		case DeckRequest::CueReverse:
			position -= 12;
			break;
		case DeckRequest::WindReverse:
			position -= 100;
			break;
		default:
			break;
		}
		if (stopsAtStart && position <= 0 && mode != DeckRequest::Play) {
			position = 0;
			mode = DeckRequest::Stop;
			return std::nullopt;
		}
		position = std::clamp(position, 0L, tapeEnd);
		if (mode == DeckRequest::WindReverse || position < firstRecorded || position > lastRecorded) {
			return std::nullopt;
		}
		return position;
	}
};

struct Run {
	std::set<long> kept;
	int files = 0;
	std::chrono::seconds took{0};
};

// arrives(position, pass) says whether a frame gets through; pass counts files.
Run Repair(TapeRepair& repair, FakeDeck& deck, const std::function<bool(long, int)>& arrives)
{
	Run run;
	const auto start = TapeRepair::Clock::time_point{} + 1h;
	auto now = start;
	bool open = false;
	while (!repair.Done() && now - start < 24h) {
		now += 40ms;
		const auto position = deck.Advance();
		if (position && deck.mode == DeckRequest::Play && !arrives(*position, run.files)) {
			continue;
		}
		const auto step = repair.Frame(position, now);
		if (step.keep) {
			REQUIRE(position.has_value());
			run.kept.insert(*position);
			open = true;
		}
		if (step.close && open) {
			++run.files;
			open = false;
		}
		if (step.request != DeckRequest::None) {
			deck.Request(step.request);
		}
	}
	REQUIRE(repair.Done());
	CHECK_FALSE(open);
	run.took = std::chrono::duration_cast<std::chrono::seconds>(now - start);
	return run;
}

const auto kEverything = [](long, int) { return true; };

TapeRepair Make(const std::vector<TapeMonitor::Gap>& gaps)
{
	return TapeRepair(gaps, kRate, TapeRepair::Clock::time_point{} + 1h);
}

FakeDeck DeckAt(long position, long lastRecorded)
{
	return FakeDeck{.position = position, .lastRecorded = lastRecorded, .tapeEnd = lastRecorded + 20000};
}

} // namespace

TEST_CASE("Without gaps there is nothing to repair")
{
	auto repair = Make({});
	CHECK(repair.Done());
	CHECK_FALSE(repair.Failed());
	CHECK(repair.StretchCount() == 0);
}

TEST_CASE("Missing frames are captured again, with a margin")
{
	auto repair = Make({{10000, 50}, {40000, 7}});
	CHECK(repair.StretchCount() == 2);
	CHECK(repair.MissingFrames() == 57);
	auto deck = DeckAt(60000, 60000);
	const Run run = Repair(repair, deck, kEverything);
	CHECK_FALSE(repair.Failed());
	CHECK(repair.MissingFrames() == 0);
	CHECK(repair.GapCount() == 0);
	CHECK(run.files == 2);
	CHECK(run.kept.size() == 57 + 4 * 25);
	CHECK(run.kept.count(9975) == 1);
	CHECK(run.kept.count(10074) == 1);
	CHECK(deck.next == DeckRequest::Stop);
	CHECK(run.took < 10min);
}

TEST_CASE("A tape that ended in blank tape is wound back first")
{
	auto repair = Make({{30000, 5}});
	auto deck = DeckAt(63000, 60000); // two minutes into the blank part
	Repair(repair, deck, kEverything);
	CHECK_FALSE(repair.Failed());
	CHECK(repair.MissingFrames() == 0);
}

TEST_CASE("A gap at the very start of the tape is repaired")
{
	auto repair = Make({{60, 5}});
	auto deck = DeckAt(20000, 20000);
	SUBCASE("on a deck that keeps showing a picture there")
	{}
	SUBCASE("on a deck that stops there")
	{
		deck.stopsAtStart = true;
	}
	const Run run = Repair(repair, deck, kEverything);
	CHECK_FALSE(repair.Failed());
	CHECK(run.took < 15min);
	CHECK(repair.MissingFrames() == 0);
}

TEST_CASE("Frames missed again are tried again")
{
	auto repair = Make({{10000, 50}});
	auto deck = DeckAt(20000, 20000);
	const Run run =
	    Repair(repair, deck, [](long position, int pass) { return pass > 0 || position < 10010 || position > 10020; });
	CHECK(repair.MissingFrames() == 0);
	CHECK(run.files == 2);
}

TEST_CASE("A stretch that can't be read is given up after a few attempts")
{
	auto repair = Make({{10000, 50}, {15000, 5}});
	auto deck = DeckAt(20000, 20000);
	const Run run = Repair(repair, deck, [](long position, int) { return position != 10025; });
	CHECK_FALSE(repair.Failed()); // the rest was repaired
	CHECK(repair.MissingFrames() == 1);
	CHECK(repair.GapCount() == 1);
	CHECK(run.files == TapeRepair::kAttempts + 1);
	CHECK(run.took < 15min);
}

TEST_CASE("A deck that doesn't respond ends the repair soon")
{
	SUBCASE("standing still with a picture")
	{
		auto repair = Make({{10000, 50}});
		auto deck = DeckAt(20000, 20000);
		deck.obeys = false;
		const Run run = Repair(repair, deck, kEverything);
		CHECK(repair.Failed());
		CHECK(run.took < 3min);
		CHECK(deck.requests < 15);
	}
	SUBCASE("without a picture")
	{
		auto repair = Make({{10000, 50}});
		auto deck = DeckAt(30000, 20000);
		deck.obeys = false;
		const Run run = Repair(repair, deck, kEverything);
		CHECK(repair.Failed());
		CHECK(run.took < 3min);
	}
	SUBCASE("playing on, whatever it is asked")
	{
		auto repair = Make({{10000, 50}});
		auto deck = DeckAt(20000, 900000);
		deck.mode = DeckRequest::Play;
		deck.obeys = false;
		const Run run = Repair(repair, deck, kEverything);
		CHECK(repair.Failed());
		CHECK(repair.MissingFrames() == 50);
		CHECK(run.kept.empty());
		CHECK(run.took < 5min);
		CHECK(deck.requests < 20);
	}
}

TEST_CASE("The repair always ends, even if every frame is misread")
{
	auto repair = Make({{10000, 50}, {40000, 7}});
	const auto start = TapeRepair::Clock::time_point{} + 1h;
	auto now = start;
	long noise = 1;
	while (!repair.Done()) {
		now += 40ms;
		noise = noise * 7919 % 99991;
		repair.Frame(noise, now);
		REQUIRE(now - start <= TapeRepair::kMaxDuration + 1s);
	}
	CHECK(repair.Failed());
}

TEST_CASE("Many gaps are joined into a limited number of stretches")
{
	std::vector<TapeMonitor::Gap> gaps;
	for (long i = 0; i < 200; ++i) {
		gaps.push_back({1000 + i * 700, 3});
	}
	auto repair = Make(gaps);
	CHECK(repair.StretchCount() <= static_cast<int>(TapeRepair::kMaxStretches));
	CHECK(repair.GapCount() == 200);
	auto deck = DeckAt(150000, 150000);
	Repair(repair, deck, kEverything);
	CHECK(repair.MissingFrames() == 0);
}

TEST_CASE("A part that was skipped on purpose is not repaired")
{
	auto repair = Make({{1000, TapeRepair::kMaxGapSeconds * kRate + 1}});
	CHECK(repair.Done());
}
