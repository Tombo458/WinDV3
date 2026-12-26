// TapeRewind.cpp : winds the tape back to the start before a capture

#include "TapeRewind.h"

namespace windv {

namespace {

using namespace std::chrono_literals;

// How long the deck gets to do what it was asked.
constexpr auto kPatience = 10s;
// Long enough to load the tape and move it a few seconds.
constexpr auto kNudgeTime = 10s;

} // namespace

DeckRequest TapeRewind::Update(DeckMode mode, Clock::time_point now)
{
	const auto elapsed = now - m_entered;
	switch (m_phase) {
	case Phase::Begin:
		return Enter(Phase::Stopping, DeckRequest::Stop, now);

	case Phase::Stopping:
		if (mode == DeckMode::Stopped) {
			return Enter(Phase::Starting, DeckRequest::WindReverse, now);
		}
		return elapsed < kPatience ? DeckRequest::None : Enter(Phase::Failed, DeckRequest::Stop, now);

	case Phase::Starting:
		if (mode == DeckMode::Rewind) {
			return Enter(Phase::Winding, DeckRequest::None, now);
		}
		if (elapsed < kPatience) {
			return DeckRequest::None;
		}
		if (m_nudged) {
			return Enter(Phase::Failed, DeckRequest::Stop, now);
		}
		m_nudged = true;
		return Enter(Phase::Nudging, DeckRequest::Play, now);

	case Phase::Winding:
		if (mode == DeckMode::Stopped) {
			return Enter(Phase::AtStart, DeckRequest::None, now);
		}
		// Someone pressed another button on the camcorder, or it takes too long.
		if ((mode != DeckMode::Rewind && mode != DeckMode::Unknown) || elapsed >= kMaxWindTime) {
			return Enter(Phase::Failed, DeckRequest::Stop, now);
		}
		return DeckRequest::None;

	case Phase::Nudging:
		return elapsed < kNudgeTime ? DeckRequest::None : Enter(Phase::Stopping, DeckRequest::Stop, now);

	case Phase::AtStart:
	case Phase::Failed:
		break;
	}
	return DeckRequest::None;
}

DeckRequest TapeRewind::Enter(Phase phase, DeckRequest request, Clock::time_point now)
{
	m_phase = phase;
	m_entered = now;
	return request;
}

} // namespace windv
