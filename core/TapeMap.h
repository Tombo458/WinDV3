// TapeMap.h : unique positions on a tape whose timecode starts again somewhere
#pragma once

#include <ctime>
#include <map>
#include <optional>
#include <vector>

namespace windv {

// A camcorder starts the timecode from zero again after a blank piece of tape,
// so one tape position can occur more than once. The map numbers the parts
// through, and tells them apart by the date and time of the recording. It is
// filled while capturing and used to find the way back.
class TapeMap {
public:
	// Adds a captured frame. restarts: TapeMonitor::Restarts(). recordedAt: the
	// camcorder's date and time, 0 if the frame has none.
	void Add(int restarts, long position, std::time_t recordedAt);

	// The unique position for a tape position in the part added to last.
	long Unique(long position) const { return m_parts.empty() ? position : m_parts.back().offset + position; }

	// The unique position of a frame read back from the tape, or nullopt if it
	// can't be told which part it is from.
	std::optional<long> Locate(std::optional<long> position, std::time_t recordedAt) const;

	// The position as the tape has it, for showing.
	long ToTape(long unique) const;

private:
	struct Part {
		long offset = 0;
		long first = 0, last = 0;
		std::map<long, std::time_t> dates; // by position / kDateStep
	};

	static std::optional<std::time_t> DateError(const Part& part, long position, std::time_t recordedAt);

	std::vector<Part> m_parts;
};

} // namespace windv
