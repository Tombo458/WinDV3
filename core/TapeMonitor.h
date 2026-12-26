// TapeMonitor.h : follows the tape position from frame to frame while capturing
#pragma once

#include <optional>

namespace windv {

// Fed with every captured frame's tape position (GetDVTapePosition), it finds
// frames that never arrived, and notices when the tape has stopped: a camcorder
// may keep sending a still or blank picture then, so "no signal" isn't enough.
class TapeMonitor {
public:
	struct Gap {
		long position; // the first missing frame, as a tape position
		long frames;   // how many are missing
	};

	// A tape that is blank for this long counts as ended, however short the
	// timeout for a stopped tape is: short blank stretches between recordings
	// are normal.
	static constexpr int kBlankSeconds = 120;
	// Going back to a position below this is a restart; otherwise the tape was
	// just wound back a bit.
	static constexpr long kRestartFrames = 750;

	// Takes the next frame's position (nullopt if it has none). Returns a gap once
	// it is certain: a jump in the position counts only when the frame after it
	// carries on from there, so one misread position is not taken for a loss.
	std::optional<Gap> Frame(std::optional<long> position);

	// True once the tape has moved and then stood still for the given time, or
	// has been blank for kBlankSeconds. seconds <= 0 turns this off.
	bool Ended(int seconds, int frameRate) const;

	// How often the timecode started again from zero: another recording.
	int Restarts() const { return m_restarts; }
	// The last frame had a position, and it was not a doubtful one.
	bool IsSettled() const { return m_last && m_sinceLast == 0; }

	// The tape has moved at some time: not just a still picture so far.
	bool HasMoved() const { return m_moved; }
	// The last frame had a position, and not the same one as the frame before.
	bool IsMoving() const { return m_still == 0 && m_blank == 0; }

	long MissingFrames() const { return m_missing; }
	long GapCount() const { return m_gaps; }

private:
	struct Candidate {
		long position; // where the position jumped to
		long expected; // where it should have been
		long elapsed;  // frames since the jump
	};

	void Accept(long position);

	std::optional<long> m_last; // last position that made sense
	long m_sinceLast = 0;       // frames since then
	std::optional<Candidate> m_candidate;
	bool m_moved = false;
	long m_still = 0; // frames in a row with the same position
	long m_blank = 0; // frames in a row without a position
	long m_missing = 0;
	long m_gaps = 0;
	int m_restarts = 0;
};

} // namespace windv
