#include <doctest.h>

#include "CaptureResume.h"

#include <vector>

using namespace windv;
using namespace std::chrono_literals;

namespace {

using Action = CaptureResume::Action;
using Verdict = ResumeCheck::Verdict;

const auto kStart = CaptureResume::Clock::time_point{} + 1h;

struct Run {
	std::vector<Action> actions;
	std::chrono::seconds took{0};
};

// The video stops at kStart and doesn't come back.
Run Stall(CaptureResume& resume, DeckMode mode, bool signal, bool deviceFound = true)
{
	Run run;
	resume.Moving(kStart);
	auto now = kStart;
	while (!resume.GaveUp()) {
		now += 250ms;
		REQUIRE(now - kStart < 1h);
		if (!resume.Due(now)) {
			continue;
		}
		const Action action = resume.Update(mode, signal, now);
		if (action != Action::None) {
			run.actions.push_back(action);
		}
		if (action == Action::Reconnect) {
			resume.Reconnected(deviceFound);
		}
	}
	run.took = std::chrono::duration_cast<std::chrono::seconds>(now - kStart);
	return run;
}

} // namespace

TEST_CASE("Nothing is resumed before the tape has moved")
{
	CaptureResume resume;
	CHECK_FALSE(resume.Due(kStart + 1h));
	CHECK(resume.GaveUp());
}

TEST_CASE("Nothing is done while the video keeps coming")
{
	CaptureResume resume;
	for (int i = 0; i < 1000; ++i) {
		resume.Moving(kStart + i * 1s);
		CHECK_FALSE(resume.Due(kStart + i * 1s + 4s));
	}
	CHECK_FALSE(resume.GaveUp());
}

TEST_CASE("At the end of the tape it gives up soon")
{
	CaptureResume resume;
	const Run run = Stall(resume, DeckMode::Stopped, false);
	CHECK(run.actions == std::vector<Action>{Action::Play, Action::Play});
	CHECK(run.took <= 30s);
	CHECK_FALSE(resume.DeviceLost());
}

TEST_CASE("A tape that is being wound is left alone")
{
	CaptureResume resume;
	CHECK(Stall(resume, DeckMode::Rewind, false).actions.empty());
}

TEST_CASE("Without video from a playing deck, the connection is made again")
{
	CaptureResume resume;
	const Run run = Stall(resume, DeckMode::Playing, false);
	CHECK(run.actions == std::vector<Action>{Action::Play, Action::Restart, Action::Reconnect, Action::Reconnect,
	                                         Action::Reconnect});
	CHECK(run.took < 90s);
}

TEST_CASE("A device that has gone gets a few minutes to come back")
{
	CaptureResume resume;
	const Run run = Stall(resume, DeckMode::Unknown, false, false);
	CHECK(run.took > 2min);
	CHECK(run.took < 5min);
	CHECK(resume.DeviceLost());
}

TEST_CASE("A still picture only gets Play")
{
	CaptureResume resume;
	CHECK(Stall(resume, DeckMode::Paused, true).actions == std::vector<Action>{Action::Play, Action::Play});
}

TEST_CASE("Blank pieces of a playing tape are not interruptions")
{
	CaptureResume resume;
	auto now = kStart;
	for (int i = 0; i < 2 * CaptureResume::kMaxInterruptions; ++i) {
		resume.Moving(now);
		now += 6s;
		CHECK(resume.Update(DeckMode::Playing, true, now) == Action::None);
	}
	CHECK_FALSE(resume.GaveUp());
}

TEST_CASE("After too many interruptions it stops trying")
{
	CaptureResume resume;
	auto now = kStart;
	for (int i = 0; i < CaptureResume::kMaxInterruptions; ++i) {
		resume.Moving(now);
		now += 6s;
		REQUIRE(resume.Due(now));
		CHECK(resume.Update(DeckMode::Playing, false, now) == Action::Play);
	}
	resume.Moving(now);
	now += 6s;
	CHECK(resume.Update(DeckMode::Playing, false, now) == Action::None);
	CHECK(resume.GaveUp());
}

TEST_CASE("Resumed video is captured from where it is new")
{
	ResumeCheck check(5000, 1000, 25);
	for (long position = 4900; position <= 5000; ++position) {
		CHECK(check.Frame(position, 990) == Verdict::Skip);
	}
	CHECK(check.Frame(5001, 1000) == Verdict::Accept);
}

TEST_CASE("A tape that was rewound is not captured again")
{
	ResumeCheck check(5000, 1000, 25);
	Verdict verdict = Verdict::Skip;
	long position = 0;
	while (verdict == Verdict::Skip && position < 100) {
		verdict = check.Frame(position++, 500);
	}
	CHECK(verdict == Verdict::Rewound);
}

TEST_CASE("One misread position is not a rewound tape")
{
	ResumeCheck check(5000, 1000, 25);
	CHECK(check.Frame(12, 0) == Verdict::Skip);
	CHECK(check.Frame(5010, 1000) == Verdict::Accept);
}

TEST_CASE("A timecode that started again in a later recording is captured")
{
	ResumeCheck check(5000, 1000, 25);
	CHECK(check.Frame(3, 2000) == Verdict::Accept);
}

TEST_CASE("Video without a position is captured in the end")
{
	ResumeCheck check(5000, 1000, 25);
	int skipped = 0;
	while (check.Frame(std::nullopt, 0) == Verdict::Skip) {
		REQUIRE(++skipped < 200);
	}
	CHECK(ResumeCheck(std::nullopt, 0, 25).Frame(std::nullopt, 0) == Verdict::Accept);
}
