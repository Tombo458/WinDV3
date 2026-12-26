// CaptureResume.cpp : gets a capture going again after the video stopped

#include "CaptureResume.h"

namespace windv {

namespace {

// A deck may start again a bit before the place where it stopped.
constexpr int kOverlapSeconds = 10;
constexpr int kMaxRepeatedSeconds = 20;
constexpr int kMaxBlankSeconds = 2;
// This many frames in a row, so a misread position doesn't end the capture.
constexpr int kFarBackFrames = 12;

} // namespace

void CaptureResume::Moving(Clock::time_point now)
{
	m_started = true;
	m_next = now + kFirst;
	m_interrupted = false;
	m_restarted = false;
	m_deviceMissing = false;
	m_plays = 0;
	m_reconnects = 0;
	m_gaveUp = false;
}

CaptureResume::Action CaptureResume::Update(DeckMode mode, bool signal, Clock::time_point now)
{
	if (signal && mode == DeckMode::Playing) {
		m_next = now + kRetry;
		return Action::None; // a blank piece of tape
	}
	if (!m_interrupted) {
		m_interrupted = true;
		if (++m_interruptions > kMaxInterruptions) {
			return GiveUp();
		}
	}
	m_next = now + kRetry;

	switch (mode) {
	case DeckMode::Rewind:
	case DeckMode::FastForward:
	case DeckMode::CueReverse:
	case DeckMode::CueForward:
		return GiveUp(); // someone, or the deck itself, is winding the tape
	default:
		break;
	}

	if (signal) {
		// The connection works: playing on is all there is to try.
		if (m_plays >= kPlayTries) {
			return GiveUp();
		}
		++m_plays;
		return Action::Play;
	}

	if (!m_deviceMissing) {
		if (m_plays == 0 || (mode == DeckMode::Stopped && m_plays < kPlayTries)) {
			++m_plays;
			return Action::Play;
		}
		if (mode == DeckMode::Stopped) {
			return GiveUp(); // the deck answers, but won't play: the end of the tape
		}
		if (!m_restarted) {
			m_restarted = true;
			return Action::Restart;
		}
	}
	if (m_reconnects >= (m_deviceMissing ? kMissingDeviceTries : kReconnectTries)) {
		return GiveUp();
	}
	++m_reconnects;
	return Action::Reconnect;
}

CaptureResume::Action CaptureResume::GiveUp()
{
	m_gaveUp = true;
	return Action::None;
}

ResumeCheck::Verdict ResumeCheck::Frame(std::optional<long> position, std::time_t recordedAt)
{
	if (!m_position) {
		return Verdict::Accept; // nothing to compare with
	}
	if (!position) {
		return ++m_blank > kMaxBlankSeconds * m_frameRate ? Verdict::Accept : Verdict::Skip;
	}
	if (*position > *m_position) {
		return Verdict::Accept;
	}
	if (*m_position - *position <= static_cast<long>(kOverlapSeconds) * m_frameRate) {
		m_farBack = 0;
		return ++m_repeated > kMaxRepeatedSeconds * m_frameRate ? Verdict::Accept : Verdict::Skip;
	}
	// The timecode may also have started again, for a later recording.
	if (recordedAt > 0 && m_recordedAt > 0 && recordedAt > m_recordedAt) {
		return Verdict::Accept;
	}
	return ++m_farBack >= kFarBackFrames ? Verdict::Rewound : Verdict::Skip;
}

} // namespace windv
