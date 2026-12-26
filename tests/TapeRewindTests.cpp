#include <doctest.h>

#include "TapeRewind.h"

#include <algorithm>

using namespace windv;
using namespace std::chrono_literals;

namespace {

// Positions are in seconds; the deck needs a second to change mode, and stops
// by itself at the start of the tape. There, it ignores a request to wind back.
struct FakeDeck {
	double position;
	DeckMode mode = DeckMode::Stopped;
	double windSpeed = 30;
	bool obeys = true;
	DeckMode next = DeckMode::Stopped;
	int delay = 0;
	int requests = 0;

	void Request(DeckRequest request)
	{
		++requests;
		if (!obeys || (request == DeckRequest::WindReverse && position <= 0)) {
			return;
		}
		next = request == DeckRequest::Play          ? DeckMode::Playing
		       : request == DeckRequest::WindReverse ? DeckMode::Rewind
		                                             : DeckMode::Stopped;
		delay = 4;
	}

	void Advance(double seconds)
	{
		if (delay > 0 && --delay == 0) {
			mode = next;
		}
		if (mode == DeckMode::Playing) {
			position += seconds;
		} else if (mode == DeckMode::Rewind) {
			position = (std::max)(position - windSpeed * seconds, 0.0);
			if (position <= 0) {
				mode = DeckMode::Stopped;
			}
		}
	}
};

std::chrono::seconds Run(TapeRewind& rewind, FakeDeck& deck)
{
	const auto start = TapeRewind::Clock::time_point{} + 1h;
	auto now = start;
	while (!rewind.Done()) {
		now += 250ms;
		REQUIRE(now - start < 15min);
		deck.Advance(0.25);
		const DeckRequest request = rewind.Update(deck.mode, now);
		if (request != DeckRequest::None) {
			deck.Request(request);
		}
	}
	return std::chrono::duration_cast<std::chrono::seconds>(now - start);
}

TapeRewind Make()
{
	return TapeRewind(TapeRewind::Clock::time_point{} + 1h);
}

} // namespace

TEST_CASE("The tape is wound back to the start")
{
	auto rewind = Make();
	FakeDeck deck{.position = 3600};
	SUBCASE("when stopped")
	{}
	SUBCASE("when playing")
	{
		deck.mode = DeckMode::Playing;
	}
	const auto took = Run(rewind, deck);
	CHECK_FALSE(rewind.Failed());
	CHECK(deck.position == 0);
	CHECK(took < 3min);
}

TEST_CASE("A tape that is at the start already is recognised")
{
	auto rewind = Make();
	FakeDeck deck{.position = 0};
	const auto took = Run(rewind, deck);
	CHECK_FALSE(rewind.Failed());
	CHECK(deck.position == 0);
	CHECK(took < 1min);
}

TEST_CASE("Rewinding is given up when the deck doesn't follow")
{
	auto rewind = Make();
	FakeDeck deck{.position = 1000};
	SUBCASE("it stays stopped")
	{
		deck.obeys = false;
		CHECK(Run(rewind, deck) < 1min);
	}
	SUBCASE("it plays on")
	{
		deck.obeys = false;
		deck.mode = DeckMode::Playing;
		CHECK(Run(rewind, deck) < 1min);
	}
	SUBCASE("it doesn't say what it is doing")
	{
		deck.obeys = false;
		deck.mode = DeckMode::Unknown;
		CHECK(Run(rewind, deck) < 1min);
	}
	SUBCASE("it never gets there")
	{
		deck.windSpeed = 0;
		CHECK(Run(rewind, deck) < TapeRewind::kMaxWindTime + 1min);
	}
	CHECK(rewind.Failed());
	CHECK(deck.requests < 10);
}
