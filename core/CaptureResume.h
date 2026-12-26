// CaptureResume.h : gets a capture going again after the video stopped
#pragma once

#include "TransportLogic.h"

#include <chrono>
#include <ctime>
#include <optional>

namespace windv {

// Decides what to try when the video stops during a capture: press Play, start
// the stream again, and connect to the device again. It never goes on for ever:
// every step has a fixed number of tries, and so has the capture as a whole.
class CaptureResume {
public:
	using Clock = std::chrono::steady_clock;

	enum class Action { None, Play, Restart, Reconnect };

	static constexpr int kPlayTries = 2;
	static constexpr int kReconnectTries = 3;
	// While the device isn't there at all: about three minutes.
	static constexpr int kMissingDeviceTries = 18;
	static constexpr int kMaxInterruptions = 20;

	// A frame has arrived and the tape is moving.
	void Moving(Clock::time_point now);
	// Frames arrive, but it isn't clear yet whether they are the right ones.
	void Postpone(Clock::time_point now) { m_next = now + kRetry; }

	// Time to call Update?
	bool Due(Clock::time_point now) const { return m_started && !m_gaveUp && now >= m_next; }
	// signal: frames do arrive, but the tape stands still or is blank.
	Action Update(DeckMode mode, bool signal, Clock::time_point now);
	// The result of a Reconnect.
	void Reconnected(bool deviceFound) { m_deviceMissing = !deviceFound; }

	// Nothing more to try, or nothing to resume because the tape never moved.
	bool GaveUp() const { return m_gaveUp || !m_started; }
	bool DeviceLost() const { return m_gaveUp && m_deviceMissing; }

private:
	static constexpr std::chrono::seconds kFirst{5};
	static constexpr std::chrono::seconds kRetry{10};

	Action GiveUp();

	Clock::time_point m_next;
	bool m_started = false;
	bool m_gaveUp = false;
	bool m_interrupted = false;
	bool m_restarted = false;
	bool m_deviceMissing = false;
	int m_plays = 0;
	int m_reconnects = 0;
	int m_interruptions = 0;
};

// Checks that a tape that plays again goes on where the capture was. Some decks
// rewind at the end of the tape: playing on from the start is not going on.
class ResumeCheck {
public:
	enum class Verdict {
		Skip,    // not sure yet, or captured already
		Accept,  // new video: capture it, and stop checking
		Rewound, // the tape is somewhere far back
	};

	// The last captured frame's tape position and recording time (0: unknown).
	ResumeCheck(std::optional<long> position, std::time_t recordedAt, int frameRate)
	    : m_position(position), m_recordedAt(recordedAt), m_frameRate(frameRate)
	{}

	Verdict Frame(std::optional<long> position, std::time_t recordedAt);

private:
	const std::optional<long> m_position;
	const std::time_t m_recordedAt;
	const int m_frameRate;
	int m_blank = 0;    // frames without a position
	int m_repeated = 0; // frames that were captured already
	int m_farBack = 0;  // frames in a row
};

} // namespace windv
