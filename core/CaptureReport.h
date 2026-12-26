// CaptureReport.h : the text report saved next to the captured files
#pragma once

#include "TapeMonitor.h"

#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace windv {

// "1:02:50" for a position or length in frames.
std::wstring FormatFrames(long frames, int frameRate);

// What happened during one capture (from REC to stop).
class CaptureReport {
public:
	explicit CaptureReport(std::time_t started) : m_started(started) {}

	// A gap found while the next file to be added was being written. recordedAt is
	// the camcorder's date and time just after the gap, 0 if unknown.
	void AddGap(const TapeMonitor::Gap& gap, int frameRate, std::time_t recordedAt);
	void AddFile(std::wstring_view filename);
	void AddProblem(std::wstring_view problem);
	// Dropped: frames the capture driver says it could not deliver.
	void SetTotals(long captured, long dropped, int frameRate);
	void Finish(std::time_t finished, std::wstring_view reason);

	const std::vector<std::wstring>& Problems() const { return m_problems; }
	// Nothing missing, dropped or wrong so far.
	bool IsComplete() const { return m_missing == 0 && m_dropped <= 0 && m_problems.empty(); }

	// The report, with '\n' line ends.
	std::wstring Text() const;

private:
	struct Entry {
		TapeMonitor::Gap gap;
		int frameRate;
		std::time_t recordedAt;
		std::size_t file; // index in m_files
	};

	std::time_t m_started;
	std::time_t m_finished = 0;
	std::wstring m_reason;
	long m_captured = 0;
	long m_dropped = 0;
	long m_missing = 0;
	int m_frameRate = 25;
	std::vector<Entry> m_gaps;
	std::vector<std::wstring> m_files;
	std::vector<std::wstring> m_problems;
};

} // namespace windv
