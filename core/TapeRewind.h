// TapeRewind.h : winds the tape back to the start before a capture
#pragma once

#include "TransportLogic.h"

#include <chrono>

namespace windv {

// Decides what the deck must do to get to the start of the tape. A deck stops by
// itself there. If it doesn't start winding, the tape may be at the start
// already: then it is played for a moment, after which winding back must work.
// Every phase has a time limit, so this always ends.
class TapeRewind {
public:
	using Clock = std::chrono::steady_clock;

	// A whole tape takes a few minutes.
	static constexpr std::chrono::minutes kMaxWindTime{10};

	explicit TapeRewind(Clock::time_point now) : m_entered(now) {}

	// Call a few times per second with what the deck is doing.
	DeckRequest Update(DeckMode mode, Clock::time_point now);

	bool Done() const { return m_phase == Phase::AtStart || m_phase == Phase::Failed; }
	// Done, but the deck didn't follow or took too long.
	bool Failed() const { return m_phase == Phase::Failed; }

private:
	enum class Phase {
		Begin,
		Stopping, // a stopped tape winds, a playing one only cues
		Starting, // asked to wind; not seen to do it yet
		Winding,
		Nudging, // playing for a moment, to get off the start
		AtStart,
		Failed,
	};

	DeckRequest Enter(Phase phase, DeckRequest request, Clock::time_point now);

	Phase m_phase = Phase::Begin;
	Clock::time_point m_entered; // when the current phase began
	bool m_nudged = false;
};

} // namespace windv
