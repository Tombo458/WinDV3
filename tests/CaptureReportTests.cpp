#include <doctest.h>

#include "CaptureReport.h"

using namespace windv;

namespace {

constexpr std::time_t kStarted = 1100000000;

bool Contains(const std::wstring& text, std::wstring_view part)
{
	return text.find(part) != std::wstring::npos;
}

} // namespace

TEST_CASE("Frame counts are shown as a time")
{
	CHECK(FormatFrames(0, 25) == L"0:00:00");
	CHECK(FormatFrames(3723 * 25 + 24, 25) == L"1:02:03");
	CHECK(FormatFrames(100, 0) == L"0:00:00");
}

TEST_CASE("A capture without losses is reported as OK")
{
	CaptureReport report(kStarted);
	report.SetTotals(1500, 0, 25);
	CHECK(Contains(report.Text(), L"STILL CAPTURING"));

	report.AddFile(L"tape.00.avi");
	report.Finish(kStarted + 60, L"stopped by hand");
	CHECK(report.IsComplete());
	const std::wstring text = report.Text();
	CHECK(Contains(text, L"Result:    OK"));
	CHECK(Contains(text, L"(stopped by hand)"));
	CHECK(Contains(text, L"1500 frames, 0:01:00, in 1 files"));
	CHECK(Contains(text, L"\nFiles\n  tape.00.avi\n"));
	CHECK_FALSE(Contains(text, L"Missing frames"));
	CHECK_FALSE(Contains(text, L"Problems"));
}

TEST_CASE("Gaps are listed with the file they are in")
{
	CaptureReport report(kStarted);
	report.AddFile(L"tape.00.avi");
	report.AddGap({250, 7}, 25, 0);
	CHECK(Contains(report.Text(), L"  0:00:10  7  unknown date  (file being written)\n"));

	report.AddFile(L"tape.01.avi");
	report.AddGap({500, 3}, 25, kStarted);
	report.AddFile(L"tape.02.avi");
	report.Finish(kStarted + 60, L"stopped by hand");
	CHECK_FALSE(report.IsComplete());
	const std::wstring text = report.Text();
	CHECK(Contains(text, L"CHECK THIS CAPTURE"));
	CHECK(Contains(text, L"10 frames in 2 places"));
	CHECK(Contains(text, L"  0:00:10  7  unknown date  tape.01.avi\n"));
	CHECK(Contains(text, L"  tape.02.avi\n"));
}

TEST_CASE("A gap can belong to the file that was just closed")
{
	CaptureReport report(kStarted);
	report.AddGap({250, 7}, 25, 0, true); // no file yet
	report.AddFile(L"tape.00.avi");
	report.AddGap({500, 3}, 25, 0, true);
	report.AddFile(L"tape.01.avi");
	CHECK(Contains(report.Text(), L"  0:00:10  7  unknown date  tape.00.avi\n"));
	CHECK(Contains(report.Text(), L"  0:00:20  3  unknown date  tape.00.avi\n"));
}

TEST_CASE("Dropped frames and problems make a capture incomplete")
{
	CaptureReport dropped(kStarted);
	dropped.SetTotals(100, 2, 25);
	CHECK_FALSE(dropped.IsComplete());

	CaptureReport problem(kStarted);
	problem.AddProblem(L"tape.00.avi: it broke");
	CHECK_FALSE(problem.IsComplete());
	CHECK(Contains(problem.Text(), L"\nProblems\n  tape.00.avi: it broke\n"));
}

TEST_CASE("A very long list of gaps is cut off")
{
	CaptureReport report(kStarted);
	for (long i = 0; i < 510; ++i) {
		report.AddGap({i * 100, 1}, 25, 0);
	}
	CHECK(Contains(report.Text(), L"and 10 more places"));
}

TEST_CASE("A repair is added to the report")
{
	CaptureReport report(kStarted);
	report.SetTotals(1000, 10, 25);
	report.AddGap({250, 7}, 25, 0);
	report.AddGap({500, 3}, 25, 0);
	report.AddFile(L"tape.00.avi");
	report.Finish(kStarted + 60, L"stopped by hand");

	report.AddRepairFile(L"tape.repair.00.avi");
	report.FinishRepair(7, {{500, 3}}, L"finished");
	CHECK_FALSE(report.IsComplete());
	CHECK(Contains(report.Text(), L"Repaired:  7 frames, captured again into 1 files (finished)"));
	CHECK(Contains(report.Text(), L"number of frames)\n  0:00:20  3\n"));
	CHECK(Contains(report.Text(), L"\nRepair files\n  tape.repair.00.avi\n"));

	report.FinishRepair(3, {}, L"finished");
	CHECK(report.IsComplete());
	CHECK(Contains(report.Text(), L"OK, all missing frames are in the repair files"));
	CHECK_FALSE(Contains(report.Text(), L"Still missing"));
}

TEST_CASE("Interruptions are listed, but are not a problem in themselves")
{
	CaptureReport report(kStarted);
	report.SetTotals(1000, 0, 25);
	report.AddInterruption(kStarted + 30, L"no video for 12 seconds");
	report.Finish(kStarted + 60, L"stopped by hand");
	CHECK(report.IsComplete());
	CHECK(Contains(report.Text(), L"\nInterruptions, after which the capture went on by itself\n"));
	CHECK(Contains(report.Text(), L"  no video for 12 seconds\n"));
}
