// TapeMonitor.cpp : follows the tape position from frame to frame while capturing

#include "TapeMonitor.h"

#include <algorithm>

namespace windv {

std::optional<TapeMonitor::Gap> TapeMonitor::Frame(std::optional<long> position)
{
	++m_sinceLast;
	if (m_candidate) {
		++m_candidate->elapsed;
	}
	if (!position) {
		++m_blank;
		return std::nullopt;
	}
	m_blank = 0;

	if (!m_last) {
		Accept(*position);
		return std::nullopt;
	}
	if (*position == *m_last) { // the tape stands still
		++m_still;
		m_sinceLast = 0;
		m_candidate.reset();
		return std::nullopt;
	}

	const long expected = *m_last + m_sinceLast;
	if (*position == expected) {
		Accept(*position);
		m_moved = true;
		return std::nullopt;
	}

	if (m_candidate &&
	    (*position == m_candidate->position + m_candidate->elapsed || *position == m_candidate->position)) {
		const Gap gap{m_candidate->expected, m_candidate->position - m_candidate->expected};
		if (m_candidate->position < kRestartFrames && -gap.frames > kRestartFrames) {
			++m_restarts;
		}
		Accept(*position);
		m_moved = true;
		if (gap.frames <= 0) {
			return std::nullopt; // the position started again: another recording, not a loss
		}
		m_missing += gap.frames;
		++m_gaps;
		return gap;
	}

	m_candidate = Candidate{*position, expected, 0};
	return std::nullopt;
}

bool TapeMonitor::Ended(int seconds, int frameRate) const
{
	if (seconds <= 0 || !m_moved) {
		return false;
	}
	return m_still >= static_cast<long>(seconds) * frameRate ||
	       m_blank >= static_cast<long>((std::max)(seconds, kBlankSeconds)) * frameRate;
}

void TapeMonitor::Accept(long position)
{
	m_last = position;
	m_sinceLast = 0;
	m_still = 0;
	m_candidate.reset();
}

} // namespace windv
