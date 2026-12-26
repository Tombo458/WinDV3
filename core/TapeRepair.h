// TapeRepair.h : drives the deck back to missing frames to capture them again
#pragma once

#include "TapeMonitor.h"
#include "TapeRewind.h"
#include "TransportLogic.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <vector>

namespace windv {

// Decides, frame by frame, what the deck must do and which frames to keep. It
// rewinds the tape to the start first, and then works towards the end: wind to
// just before a missing part, play through it, and try again if frames are still
// missing.
//
// Long distances are wound with the tape stopped, which is much faster than
// cueing with a picture. A winding tape gives no positions, so it is wound for a
// time, then played for a moment to see where it is.
//
// It never goes on for ever: a stretch is played at most kAttempts times, every
// wind, cue and pass has a time limit, a deck that doesn't respond ends the
// repair after a few tries, and so does kMaxDuration, whatever happens.
//
// All positions are the unique ones that TapeMap makes.
class TapeRepair {
public:
	using Clock = std::chrono::steady_clock;

	static constexpr int kAttempts = 3;
	// More places than this are joined into longer stretches: playing on is
	// quicker, and easier on the tape, than winding back and forth.
	static constexpr std::size_t kMaxStretches = 30;
	// A longer gap is not a loss but a part that was skipped on purpose.
	static constexpr int kMaxGapSeconds = 600;
	static constexpr std::chrono::minutes kMaxDuration{120};

	struct Step {
		DeckRequest request = DeckRequest::None;
		bool keep = false;    // write this frame to the repair file
		bool close = false;   // finish the repair file
		bool restart = false; // no picture although the tape should play: start the stream again
	};

	TapeRepair(const std::vector<TapeMonitor::Gap>& gaps, int frameRate, Clock::time_point now);

	// Call for every frame from the deck, or with nullopt when none has arrived
	// for a moment. After a request, the deck needs time: just keep calling.
	// mode: what the deck is doing, a few times per second while WantsMode().
	Step Frame(std::optional<long> position, std::optional<DeckMode> mode, Clock::time_point now);
	bool WantsMode() const
	{
		return m_phase == Phase::Start || m_phase == Phase::Rewind || m_phase == Phase::Stopping ||
		       m_phase == Phase::Wind;
	}

	bool Done() const { return m_phase == Phase::Done; }
	// Done, but it gave up: the deck didn't follow, or it took too long.
	bool Failed() const { return m_failed; }

	// What is still missing.
	std::vector<TapeMonitor::Gap> Missing() const;
	long MissingFrames() const;
	long GapCount() const { return static_cast<long>(m_missing.size()); }
	int StretchCount() const { return static_cast<int>(m_stretches.size()); }
	// The stretch being repaired, from 1; 0 while rewinding to the start.
	int CurrentStretch() const
	{
		const bool rewinding = m_phase == Phase::Start || m_phase == Phase::Rewind;
		return rewinding ? 0 : (std::min)(static_cast<int>(m_current) + 1, StretchCount());
	}

private:
	enum class Phase {
		Start,    // nothing asked of the deck yet
		Rewind,   // winding back to the start of the tape
		Approach, // asked to play; waiting until the tape runs steadily
		Reverse,  // cueing back
		Forward,  // cueing forward
		Stopping, // a stopped tape winds, a playing one only cues
		Wind,     // winding for a while, without a picture
		Play,     // playing through a stretch
		Done,
	};

	struct Interval {
		long first, last; // inclusive
	};

	Step Enter(Phase phase, DeckRequest request, Clock::time_point now);
	Step RewindToStart(std::optional<DeckMode> mode, Clock::time_point now);
	// The tape runs at position: play on, or wind or cue to the current stretch?
	Step Steer(long position, Clock::time_point now);
	// Stops the tape, winds for this long, and plays. from: unknown without a picture.
	Step StartWind(bool forward, Clock::duration duration, std::optional<long> from, Clock::time_point now);
	// How long to wind for this many frames.
	Clock::duration WindTime(long frames) const;
	Step Wind(std::optional<DeckMode> mode, Clock::time_point now);
	// The tape runs again after winding: how fast did that go?
	void LearnWindSpeed(long position);
	Step Cue(long position, Clock::time_point now);
	Step PlayThrough(long position, Clock::time_point now);
	// The deck doesn't get anywhere: wind a bit and look again.
	Step Stalled(Clock::time_point now);
	Step GiveUp();
	// One pass over the current stretch is over, complete or not.
	void EndAttempt();
	bool IsNearMissing(long position) const;
	bool IsMissingIn(const Interval& stretch) const;
	void Found(long position);
	long Seconds(int seconds) const { return static_cast<long>(seconds) * m_frameRate; }

	const int m_frameRate;
	std::vector<Interval> m_missing;   // in tape order; shrinks as frames are found
	std::vector<Interval> m_wanted;    // what was missing at first
	std::vector<Interval> m_stretches; // in tape order
	std::size_t m_current = 0;
	int m_attempts = 0; // at the current stretch
	int m_moves = 0;    // winds and cues since the last stretch that was played
	int m_stalls = 0;   // likewise

	Phase m_phase = Phase::Start;
	const Clock::time_point m_started;
	Clock::time_point m_entered;  // when the current phase began
	Clock::time_point m_progress; // when the tape last moved the right way
	std::optional<long> m_last;
	int m_steady = 0;       // frames in a row that followed each other
	bool m_atStart = false; // of the tape: there is nothing to go back to

	std::optional<TapeRewind> m_rewind;
	bool m_canWind = true; // the deck does wind when asked
	bool m_windForward = true;
	bool m_windSeen = false;    // the deck said it was winding
	bool m_windStopped = false; // and stopped by itself, at an end of the tape
	Clock::duration m_windTime{};
	std::optional<long> m_windFrom;
	int m_windSpeed; // times normal speed
	bool m_failed = false;
};

} // namespace windv
