#include <doctest.h>

#include "TapeMonitor.h"

using namespace windv;

namespace {

// Feeds count frames at positions first, first + 1, ... and expects no gap.
void Play(TapeMonitor& tape, long first, long count)
{
	for (long i = 0; i < count; ++i) {
		CHECK_FALSE(tape.Frame(first + i).has_value());
	}
}

void Repeat(TapeMonitor& tape, std::optional<long> position, long count)
{
	for (long i = 0; i < count; ++i) {
		CHECK_FALSE(tape.Frame(position).has_value());
	}
}

} // namespace

TEST_CASE("A tape that plays without losses has no gaps")
{
	TapeMonitor tape;
	Play(tape, 1000, 500);
	CHECK(tape.MissingFrames() == 0);
	CHECK(tape.GapCount() == 0);
	CHECK_FALSE(tape.Ended(10, 25));
}

TEST_CASE("Missing frames are found one frame later")
{
	TapeMonitor tape;
	Play(tape, 0, 100); // up to 99
	CHECK_FALSE(tape.Frame(107).has_value());
	const auto gap = tape.Frame(108);
	REQUIRE(gap.has_value());
	CHECK(gap->position == 100);
	CHECK(gap->frames == 7);
	Play(tape, 109, 50);
	CHECK(tape.MissingFrames() == 7);
	CHECK(tape.GapCount() == 1);
}

TEST_CASE("Gaps add up")
{
	TapeMonitor tape;
	Play(tape, 0, 10);
	tape.Frame(11);
	CHECK(tape.Frame(12).has_value());
	tape.Frame(15);
	CHECK(tape.Frame(16).has_value());
	CHECK(tape.MissingFrames() == 3);
	CHECK(tape.GapCount() == 2);
}

TEST_CASE("A misread position is not a gap")
{
	TapeMonitor tape;
	Play(tape, 0, 100);
	CHECK_FALSE(tape.Frame(5000).has_value()); // instead of 100
	Play(tape, 101, 50);
	CHECK(tape.GapCount() == 0);
}

TEST_CASE("Frames without a position are not a gap")
{
	TapeMonitor tape;
	Play(tape, 0, 100);
	Repeat(tape, std::nullopt, 5); // 100 to 104
	Play(tape, 105, 50);
	CHECK(tape.GapCount() == 0);
}

TEST_CASE("A gap is still found after frames without a position")
{
	TapeMonitor tape;
	Play(tape, 0, 100);
	Repeat(tape, std::nullopt, 5); // 100 to 104
	CHECK_FALSE(tape.Frame(108).has_value());
	const auto gap = tape.Frame(109);
	REQUIRE(gap.has_value());
	CHECK(gap->position == 105);
	CHECK(gap->frames == 3);
}

TEST_CASE("A position that starts again is another recording, not a gap")
{
	TapeMonitor tape;
	Play(tape, 5000, 100);
	Play(tape, 0, 100);
	CHECK(tape.GapCount() == 0);
	tape.Frame(102);
	CHECK(tape.Frame(103).has_value()); // gaps in it are found
	CHECK(tape.Restarts() == 1);
}

TEST_CASE("Winding back a bit is not a restart")
{
	TapeMonitor tape;
	Play(tape, 5000, 100);
	CHECK(tape.IsSettled());
	CHECK_FALSE(tape.Frame(4000).has_value());
	CHECK_FALSE(tape.IsSettled());
	Play(tape, 4001, 100);
	CHECK(tape.IsSettled());
	CHECK(tape.Restarts() == 0);
}

TEST_CASE("The tape has ended once it stands still after moving")
{
	TapeMonitor tape;
	Repeat(tape, 42, 1000); // not started yet
	CHECK_FALSE(tape.Ended(10, 25));

	Play(tape, 43, 100); // up to 142
	Repeat(tape, 142, 249);
	CHECK_FALSE(tape.Ended(10, 25));
	Repeat(tape, 142, 1);
	CHECK(tape.Ended(10, 25));
	CHECK_FALSE(tape.Ended(0, 25)); // turned off
}

TEST_CASE("A pause shorter than the timeout is not the end")
{
	TapeMonitor tape;
	Play(tape, 0, 100);
	Repeat(tape, 99, 200);
	Play(tape, 100, 10);
	Repeat(tape, 109, 200);
	CHECK_FALSE(tape.Ended(10, 25));
	CHECK(tape.GapCount() == 0);
}

TEST_CASE("Blank tape ends the capture only after a long time")
{
	TapeMonitor tape;
	Repeat(tape, std::nullopt, 10000); // blank from the start: nothing has played yet
	CHECK_FALSE(tape.Ended(10, 25));

	Play(tape, 0, 100);
	Repeat(tape, std::nullopt, TapeMonitor::kBlankSeconds * 25L - 1);
	CHECK_FALSE(tape.Ended(10, 25));
	Repeat(tape, std::nullopt, 1);
	CHECK(tape.Ended(10, 25));
}
