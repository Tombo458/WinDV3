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
	// the camcorder's date and time just after the gap, 0 if unknown. inLastFile:
	// it is in the file that was added last instead.
	void AddGap(const TapeMonitor::Gap& gap, int frameRate, std::time_t recordedAt, bool inLastFile = false);
	void AddFile(std::wstring_view filename);
	void AddProblem(std::wstring_view problem);
	// Something that interrupted the capture, which then went on.
	void AddInterruption(std::time_t when, std::wstring_view what);
	// Dropped: frames the capture driver says it could not deliver.
	void SetTotals(long captured, long dropped, int frameRate);
	void Finish(std::time_t finished, std::wstring_view reason);

	// A file with missing parts that were captured again.
	void AddRepairFile(std::wstring_view filename);
	// The repair is over: this many frames were found, these are still missing.
	void FinishRepair(long found, std::vector<TapeMonitor::Gap> stillMissing, std::wstring_view reason);

	const std::vector<std::wstring>& Problems() const { return m_problems; }
	// Nothing missing, dropped or wrong so far, or everything was repaired.
	bool IsComplete() const
	{
		return m_problems.empty() && m_missing <= m_repaired && (m_dropped <= 0 || m_repaired > 0);
	}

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
	long m_repaired = 0;
	int m_frameRate = 25;
	std::vector<Entry> m_gaps;
	std::vector<std::wstring> m_files;
	std::vector<std::wstring> m_problems;
	std::vector<std::wstring> m_interruptions;
	std::vector<std::wstring> m_repairFiles;
	std::vector<TapeMonitor::Gap> m_stillMissing;
	std::wstring m_repairReason; // empty: no repair was done
};

} // namespace windv
