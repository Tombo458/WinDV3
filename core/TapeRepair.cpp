// TapeRepair.cpp : drives the deck back to missing frames to capture them again

#include "TapeRepair.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace windv {

namespace {

using namespace std::chrono_literals;

// Kept on both sides of a missing part, so it can be fitted in exactly.
constexpr long kMarginFrames = 25;
// The deck needs a few seconds before the picture is stable.
constexpr int kPrerollSeconds = 10;
constexpr int kMinPrerollSeconds = 3;
// Missing parts closer together than this are played in one go.
constexpr int kJoinSeconds = 20;
// Closer than this, playing is quicker than cueing forward.
constexpr int kPlayOnSeconds = 60;
// Further than this, winding is quicker than cueing: the deck needs some ten
// seconds to stop, wind, and play again.
constexpr int kWindSeconds = 180;
// Camcorders wind at 20 to 40 times normal speed. Winding too far costs more than
// not far enough, so start with a high guess, and don't aim for the whole distance.
constexpr int kFirstWindSpeed = 40;
constexpr int kMinWindSpeed = 10;
constexpr int kMaxWindSpeed = 60;
constexpr double kWindAim = 0.85;
// A deck that got no further than this did not wind.
constexpr int kMinWoundSeconds = 10;
// How long a deck gets to start winding, or to stop if it doesn't say what it is
// doing. Winding for less than this makes no sense.
constexpr auto kModeTime = 3s;
// The tape runs steadily after this many consecutive frames.
constexpr int kSteadyFrames = 12;
// While cueing, two positions in a row further apart than this are misread.
constexpr int kCueJumpSeconds = 60;
constexpr auto kPatience = 12s;
constexpr int kMaxMoves = 8;
constexpr int kMaxStalls = 4;
// Cueing over a whole tape takes minutes; a pass takes as long as the stretch.
constexpr auto kMaxCueTime = 20min;
constexpr auto kPassSlack = 2min;

} // namespace

TapeRepair::TapeRepair(const std::vector<TapeMonitor::Gap>& gaps, int frameRate, Clock::time_point now)
    : m_frameRate(frameRate), m_started(now), m_entered(now), m_progress(now), m_windSpeed(kFirstWindSpeed)
{
	for (const TapeMonitor::Gap& gap : gaps) {
		if (gap.frames > 0 && gap.frames <= Seconds(kMaxGapSeconds)) {
			m_missing.push_back({gap.position, gap.position + gap.frames - 1});
		}
	}
	std::sort(m_missing.begin(), m_missing.end(),
	          [](const Interval& a, const Interval& b) { return a.first < b.first; });

	m_wanted = m_missing;

	for (long join = Seconds(kJoinSeconds);; join *= 2) {
		m_stretches.clear();
		for (const Interval& gap : m_missing) {
			if (!m_stretches.empty() && gap.first - m_stretches.back().last <= join) {
				m_stretches.back().last = (std::max)(m_stretches.back().last, gap.last);
			} else {
				m_stretches.push_back(gap);
			}
		}
		if (m_stretches.size() <= kMaxStretches) {
			break;
		}
	}
	if (m_stretches.empty()) {
		m_phase = Phase::Done;
	}
}

TapeRepair::Step TapeRepair::Frame(std::optional<long> position, std::optional<DeckMode> mode, Clock::time_point now)
{
	if (m_phase != Phase::Done && now - m_started >= kMaxDuration) {
		return GiveUp();
	}
	switch (m_phase) {
	case Phase::Done:
		return {};
	case Phase::Start:
	case Phase::Rewind:
		return RewindToStart(mode, now);
	case Phase::Stopping:
		if (mode == DeckMode::Stopped || (mode == DeckMode::Unknown && now - m_entered >= kModeTime)) {
			return Enter(Phase::Wind, m_windForward ? DeckRequest::WindForward : DeckRequest::WindReverse, now);
		}
		return now - m_entered < kPatience ? Step{} : Stalled(now);
	case Phase::Wind:
		return Wind(mode, now);
	default:
		break;
	}

	if (!position) {
		return now - m_progress < kPatience ? Step{} : Stalled(now);
	}

	switch (m_phase) {
	case Phase::Approach:
		m_steady = m_last && *position == *m_last + 1 ? m_steady + 1 : 0;
		m_last = position;
		if (m_steady >= kSteadyFrames) {
			LearnWindSpeed(*position);
			return Steer(*position, now);
		}
		return now - m_progress < kPatience ? Step{} : Stalled(now);
	case Phase::Reverse:
	case Phase::Forward:
		return Cue(*position, now);
	default:
		return PlayThrough(*position, now);
	}
}

TapeRepair::Step TapeRepair::Enter(Phase phase, DeckRequest request, Clock::time_point now)
{
	m_phase = phase;
	m_entered = now;
	m_progress = now;
	m_last.reset();
	m_steady = 0;
	return {request, false, false};
}

TapeRepair::Step TapeRepair::RewindToStart(std::optional<DeckMode> mode, Clock::time_point now)
{
	if (m_phase == Phase::Start) {
		m_phase = Phase::Rewind;
		m_rewind.emplace(now);
	}
	if (!mode) {
		return {};
	}
	const DeckRequest request = m_rewind->Update(*mode, now);
	if (!m_rewind->Done()) {
		return {request};
	}
	// If the deck didn't follow, go on from here: cueing may still work.
	m_atStart = !m_rewind->Failed();
	m_canWind = m_atStart;
	m_rewind.reset();
	return Enter(Phase::Approach, DeckRequest::Play, now);
}

TapeRepair::Step TapeRepair::StartWind(bool forward, Clock::duration duration, std::optional<long> from,
                                       Clock::time_point now)
{
	m_windForward = forward;
	m_windTime = duration;
	m_windFrom = from;
	m_windSeen = false;
	m_windStopped = false;
	return Enter(Phase::Stopping, DeckRequest::Stop, now);
}

TapeRepair::Clock::duration TapeRepair::WindTime(long frames) const
{
	const std::chrono::duration<double> time(kWindAim * frames / m_frameRate / m_windSpeed);
	return std::clamp<Clock::duration>(std::chrono::duration_cast<Clock::duration>(time), kModeTime,
	                                   TapeRewind::kMaxWindTime);
}

TapeRepair::Step TapeRepair::Wind(std::optional<DeckMode> mode, Clock::time_point now)
{
	const auto elapsed = now - m_entered;
	if (mode == (m_windForward ? DeckMode::FastForward : DeckMode::Rewind)) {
		m_windSeen = true;
	} else if (mode == DeckMode::Stopped && (m_windSeen || elapsed >= kModeTime)) {
		m_windStopped = m_windSeen;
		m_atStart = m_windStopped && !m_windForward;
		return Enter(Phase::Approach, DeckRequest::Play, now);
	}
	return elapsed >= m_windTime ? Enter(Phase::Approach, DeckRequest::Play, now) : Step{};
}

void TapeRepair::LearnWindSpeed(long position)
{
	const std::optional<long> from = std::exchange(m_windFrom, std::nullopt);
	if (!from || m_windStopped) {
		return; // it didn't wind for the whole time
	}
	const long wound = m_windForward ? position - *from : *from - position;
	if (wound < Seconds(kMinWoundSeconds)) {
		m_canWind = false; // cue instead
		return;
	}
	const double seconds = std::chrono::duration<double>(m_windTime).count();
	m_windSpeed = std::clamp(static_cast<int>(wound / m_frameRate / seconds), kMinWindSpeed, kMaxWindSpeed);
}

TapeRepair::Step TapeRepair::Steer(long position, Clock::time_point now)
{
	if (m_current >= m_stretches.size()) {
		m_phase = Phase::Done;
		return {DeckRequest::Stop, false, false};
	}
	const long start = m_stretches[m_current].first - kMarginFrames;
	const long target = start - Seconds(kPrerollSeconds);
	if (m_moves < kMaxMoves) {
		// This close to the start of the tape there is nothing to go back to: the
		// deck would stop there, without a picture.
		if (!m_atStart && position > start - Seconds(kMinPrerollSeconds) && position > Seconds(kMinPrerollSeconds)) {
			++m_moves;
			if (m_canWind && position - target > Seconds(kWindSeconds)) {
				return StartWind(false, WindTime(position - target), position, now);
			}
			return Enter(Phase::Reverse, DeckRequest::CueReverse, now);
		}
		if (position < target - Seconds(kPlayOnSeconds)) {
			++m_moves;
			m_atStart = false;
			if (m_canWind && target - position > Seconds(kWindSeconds)) {
				return StartWind(true, WindTime(target - position), position, now);
			}
			return Enter(Phase::Forward, DeckRequest::CueForward, now);
		}
	}
	m_phase = Phase::Play;
	m_entered = now;
	m_progress = now;
	m_last = position;
	return {};
}

TapeRepair::Step TapeRepair::Cue(long position, Clock::time_point now)
{
	const bool back = m_phase == Phase::Reverse;
	const long target = m_stretches[m_current].first - kMarginFrames - Seconds(kPrerollSeconds);
	const std::optional<long> last = std::exchange(m_last, position);
	if (last && std::abs(position - *last) <= Seconds(kCueJumpSeconds)) {
		if (back ? position < *last : position > *last) {
			m_progress = now;
		}
		// Forward, stop early: overshooting would mean going back again.
		if (back ? position <= target : position >= target - Seconds(kPrerollSeconds)) {
			return Enter(Phase::Approach, DeckRequest::Play, now);
		}
	}
	if (now - m_entered >= kMaxCueTime) {
		return Stalled(now);
	}
	if (now - m_progress < kPatience) {
		return {};
	}
	if (m_progress == m_entered) {
		return Stalled(now); // the deck ignored the request
	}
	// No further back than this: play from here.
	m_atStart = back;
	return Enter(Phase::Approach, DeckRequest::Play, now);
}

TapeRepair::Step TapeRepair::PlayThrough(long position, Clock::time_point now)
{
	const Interval stretch = m_stretches[m_current];
	const auto limit = std::chrono::seconds((stretch.last - stretch.first) / m_frameRate) + kPassSlack;
	if (now - m_entered >= limit) {
		return Stalled(now);
	}
	const long advance = position - *m_last;
	if (advance <= 0 || advance > Seconds(kCueJumpSeconds)) {
		// Misread, or the tape stands still.
		return now - m_progress < kPatience ? Step{} : Stalled(now);
	}
	m_last = position;
	m_progress = now;

	if (position <= stretch.last + kMarginFrames) {
		const bool keep = IsNearMissing(position);
		if (keep) {
			Found(position);
		}
		return {DeckRequest::None, keep, false};
	}

	EndAttempt();
	Step step = Steer(position, now);
	step.close = true;
	return step;
}

TapeRepair::Step TapeRepair::Stalled(Clock::time_point now)
{
	if (m_phase == Phase::Play) {
		EndAttempt();
		if (m_current >= m_stretches.size()) {
			m_phase = Phase::Done;
			return {DeckRequest::Stop, false, true};
		}
	}
	if (++m_stalls > kMaxStalls) {
		return GiveUp();
	}
	const bool noPicture = m_phase == Phase::Approach && !m_last;
	// Blank at the start of the tape: look further on. Elsewhere, look back, and
	// further back each time.
	const bool forward = std::exchange(m_atStart, false);
	Step step = StartWind(forward, 3s * m_stalls, std::nullopt, now);
	step.close = true;
	step.restart = noPicture;
	return step;
}

TapeRepair::Step TapeRepair::GiveUp()
{
	m_failed = true;
	m_phase = Phase::Done;
	return {DeckRequest::Stop, false, true};
}

void TapeRepair::EndAttempt()
{
	m_moves = 0;
	m_stalls = 0;
	m_atStart = false;
	if (++m_attempts >= kAttempts || !IsMissingIn(m_stretches[m_current])) {
		++m_current;
		m_attempts = 0;
	}
}

std::vector<TapeMonitor::Gap> TapeRepair::Missing() const
{
	std::vector<TapeMonitor::Gap> gaps;
	for (const Interval& gap : m_missing) {
		gaps.push_back({gap.first, gap.last - gap.first + 1});
	}
	return gaps;
}

long TapeRepair::MissingFrames() const
{
	long frames = 0;
	for (const Interval& gap : m_missing) {
		frames += gap.last - gap.first + 1;
	}
	return frames;
}

// Judged by what was missing when the stretch was planned, not by what still
// is: the frames next to a repaired one are needed to fit it in.
bool TapeRepair::IsNearMissing(long position) const
{
	return std::any_of(m_wanted.begin(), m_wanted.end(), [&](const Interval& gap) {
		return position >= gap.first - kMarginFrames && position <= gap.last + kMarginFrames;
	});
}

bool TapeRepair::IsMissingIn(const Interval& stretch) const
{
	return std::any_of(m_missing.begin(), m_missing.end(),
	                   [&](const Interval& gap) { return gap.first <= stretch.last && gap.last >= stretch.first; });
}

void TapeRepair::Found(long position)
{
	std::vector<Interval> left;
	for (const Interval& gap : m_missing) {
		if (position < gap.first || position > gap.last) {
			left.push_back(gap);
			continue;
		}
		if (gap.first < position) {
			left.push_back({gap.first, position - 1});
		}
		if (position < gap.last) {
			left.push_back({position + 1, gap.last});
		}
	}
	m_missing = std::move(left);
}

} // namespace windv
