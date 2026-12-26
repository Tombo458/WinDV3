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
	int cued = 0; // frames of tape moved with a picture, other than playing
	bool obeys = true;
	bool winds = true;
	bool stopsAtStart = false; // and gives no picture then, like most decks

	void Request(DeckRequest request)
	{
		++requests;
		const bool stopped = mode == DeckRequest::Stop;
		const bool wind = request == DeckRequest::WindForward || request == DeckRequest::WindReverse;
		if (wind && !stopped) { // like a real one: a tape that plays is cued
			request = request == DeckRequest::WindForward ? DeckRequest::CueForward : DeckRequest::CueReverse;
		}
		if (obeys && (winds || !wind)) {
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
			cued += 12;
			break;
		case DeckRequest::CueReverse:
			position -= 12;
			cued += 12;
			break;
		case DeckRequest::WindForward:
			position += 25;
			break;
		case DeckRequest::WindReverse:
			position -= 25;
			break;
		default:
			break;
		}
		if (stopsAtStart && position <= 0 && mode != DeckRequest::Play) {
			position = 0;
			mode = DeckRequest::Stop;
			return std::nullopt;
		}
		const bool wound = mode == DeckRequest::WindForward || mode == DeckRequest::WindReverse;
		if (wound && (position <= 0 || position >= tapeEnd)) {
			mode = DeckRequest::Stop; // at an end of the tape
		}
		position = std::clamp(position, 0L, tapeEnd);
		if (wound || position < firstRecorded || position > lastRecorded) {
			return std::nullopt;
		}
		return position;
	}

	DeckMode Mode() const
	{
		switch (mode) {
		case DeckRequest::Play:
			return DeckMode::Playing;
		case DeckRequest::CueForward:
			return DeckMode::CueForward;
		case DeckRequest::CueReverse:
			return DeckMode::CueReverse;
		case DeckRequest::WindForward:
			return DeckMode::FastForward;
		case DeckRequest::WindReverse:
			return DeckMode::Rewind;
		default:
			return DeckMode::Stopped;
		}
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
		const auto step = repair.Frame(position, deck.Mode(), now);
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

TEST_CASE("The tape is rewound to the start first, without a picture")
{
	auto repair = Make({{10000, 50}, {80000, 7}});
	auto deck = DeckAt(90000, 90000); // an hour
	deck.mode = DeckRequest::Play;    // it may still be playing when the capture ends
	CHECK(repair.CurrentStretch() == 0);

	long lowest = deck.position;
	long atFirstKept = -1;
	auto now = TapeRepair::Clock::time_point{} + 1h;
	const auto start = now;
	while (!repair.Done() && now - start < 1h) {
		now += 40ms;
		const auto position = deck.Advance();
		lowest = (std::min)(lowest, deck.position);
		const auto step = repair.Frame(position, deck.Mode(), now);
		if (step.keep && atFirstKept < 0) {
			atFirstKept = *position;
			CHECK(lowest == 0);
			CHECK(repair.CurrentStretch() == 1);
		}
		if (step.request != DeckRequest::None) {
			deck.Request(step.request);
		}
	}
	REQUIRE(repair.Done());
	CHECK_FALSE(repair.Failed());
	CHECK(repair.MissingFrames() == 0);
	CHECK(atFirstKept == 10000 - 25);
	CHECK(deck.cued < 10000); // a few minutes of tape at most; the rest is wound
	CHECK(now - start < 10min);
}

TEST_CASE("A deck that doesn't wind is cued instead")
{
	auto repair = Make({{10000, 50}, {40000, 7}});
	auto deck = DeckAt(55000, 60000);
	deck.winds = false;
	const Run run = Repair(repair, deck, kEverything);
	CHECK_FALSE(repair.Failed());
	CHECK(repair.MissingFrames() == 0);
	CHECK(run.files == 2);
}

TEST_CASE("Blank tape at the start is passed")
{
	auto repair = Make({{30000, 5}});
	auto deck = DeckAt(40000, 40000);
	deck.firstRecorded = 1000; // 40 seconds
	Repair(repair, deck, kEverything);
	CHECK_FALSE(repair.Failed());
	CHECK(repair.MissingFrames() == 0);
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
		CHECK(deck.requests < 25);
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
		repair.Frame(noise, DeckMode::Playing, now);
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
