// CaptureReport.cpp : the text report saved next to the captured files

#include "CaptureReport.h"

#include "TimeFormat.h"

#include <cwchar>
#include <utility>

namespace windv {

namespace {

constexpr std::size_t kMaxGapsListed = 500;

std::wstring DateTime(std::time_t time)
{
	return FormatTime(L"%Y-%m-%d %H:%M:%S", time);
}

} // namespace

std::wstring FormatFrames(long frames, int frameRate)
{
	const long seconds = frameRate > 0 ? frames / frameRate : 0;
	wchar_t text[32];
	swprintf_s(text, L"%ld:%02ld:%02ld", seconds / 3600, seconds / 60 % 60, seconds % 60);
	return text;
}

void CaptureReport::AddGap(const TapeMonitor::Gap& gap, int frameRate, std::time_t recordedAt, bool inLastFile)
{
	m_missing += gap.frames;
	const std::size_t file = inLastFile && !m_files.empty() ? m_files.size() - 1 : m_files.size();
	m_gaps.push_back({gap, frameRate, recordedAt, file});
}

void CaptureReport::AddFile(std::wstring_view filename)
{
	m_files.emplace_back(filename);
}

void CaptureReport::AddProblem(std::wstring_view problem)
{
	m_problems.emplace_back(problem);
}

void CaptureReport::AddInterruption(std::time_t when, std::wstring_view what)
{
	m_interruptions.push_back(DateTime(when) + L"  " + std::wstring(what));
}

void CaptureReport::SetTotals(long captured, long dropped, int frameRate)
{
	m_captured = captured;
	m_dropped = dropped;
	m_frameRate = frameRate;
}

void CaptureReport::Finish(std::time_t finished, std::wstring_view reason)
{
	m_finished = finished;
	m_reason = reason;
}

void CaptureReport::AddRepairFile(std::wstring_view filename)
{
	m_repairFiles.emplace_back(filename);
}

void CaptureReport::FinishRepair(long found, std::vector<TapeMonitor::Gap> stillMissing, std::wstring_view reason)
{
	m_repaired += found;
	m_stillMissing = std::move(stillMissing);
	m_repairReason = reason;
}

std::wstring CaptureReport::Text() const
{
	std::wstring text = L"WinDV 3 capture report\n\n";
	if (m_finished == 0) {
		text += L"Result:    STILL CAPTURING (or WinDV was closed unexpectedly)\n";
	} else if (IsComplete() && m_repaired > 0) {
		text += L"Result:    OK, all missing frames are in the repair files\n";
	} else if (IsComplete()) {
		text += L"Result:    OK, no missing frames found\n";
	} else {
		text += L"Result:    CHECK THIS CAPTURE, see below\n";
	}
	text += L"Started:   " + DateTime(m_started) + L"\n";
	if (m_finished != 0) {
		text += L"Finished:  " + DateTime(m_finished) + L" (" + m_reason + L")\n";
	}
	text += L"Captured:  " + std::to_wstring(m_captured) + L" frames, " + FormatFrames(m_captured, m_frameRate) +
	        L", in " + std::to_wstring(m_files.size()) + L" files\n";
	text += L"Missing:   " + std::to_wstring(m_missing) + L" frames in " + std::to_wstring(m_gaps.size()) +
	        L" places, going by the tape's own timecode\n";
	text += L"Dropped:   " + std::to_wstring(m_dropped) + L" frames, going by the capture driver\n";

	if (!m_repairReason.empty()) {
		text += L"Repaired:  " + std::to_wstring(m_repaired) + L" frames, captured again into " +
		        std::to_wstring(m_repairFiles.size()) + L" files (" + m_repairReason + L")\n";
	}

	if (!m_problems.empty()) {
		text += L"\nProblems\n";
		for (const std::wstring& problem : m_problems) {
			text += L"  " + problem + L"\n";
		}
	}

	if (!m_interruptions.empty()) {
		text += L"\nInterruptions, after which the capture went on by itself\n";
		for (const std::wstring& interruption : m_interruptions) {
			text += L"  " + interruption + L"\n";
		}
	}

	if (!m_gaps.empty()) {
		text += L"\nMissing frames (tape position, number of frames, recorded at, file)\n";
		std::size_t listed = 0;
		for (const Entry& entry : m_gaps) {
			if (listed++ == kMaxGapsListed) {
				text += L"  and " + std::to_wstring(m_gaps.size() - kMaxGapsListed) + L" more places\n";
				break;
			}
			text += L"  " + FormatFrames(entry.gap.position, entry.frameRate) + L"  " +
			        std::to_wstring(entry.gap.frames) + L"  " +
			        (entry.recordedAt > 0 ? DateTime(entry.recordedAt) : std::wstring(L"unknown date")) + L"  " +
			        (entry.file < m_files.size() ? m_files[entry.file] : std::wstring(L"(file being written)")) + L"\n";
		}
	}

	if (!m_repairReason.empty() && !m_stillMissing.empty()) {
		text += L"\nStill missing after the repair (tape position, number of frames)\n";
		for (const TapeMonitor::Gap& gap : m_stillMissing) {
			text += L"  " + FormatFrames(gap.position, m_frameRate) + L"  " + std::to_wstring(gap.frames) + L"\n";
		}
	}

	if (!m_repairFiles.empty()) {
		text += L"\nRepair files\n";
		for (const std::wstring& file : m_repairFiles) {
			text += L"  " + file + L"\n";
		}
	}

	if (!m_files.empty()) {
		text += L"\nFiles\n";
		for (const std::wstring& file : m_files) {
			text += L"  " + file + L"\n";
		}
	}
	return text;
}

} // namespace windv
