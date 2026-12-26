// TapeMap.cpp : unique positions on a tape whose timecode starts again somewhere

#include "TapeMap.h"

#include <algorithm>
#include <iterator>

namespace windv {

namespace {

// Dates are kept for every two seconds or so.
constexpr long kDateStep = 50;
// A frame belongs to a part if its date fits this well.
constexpr std::time_t kMaxDateError = 60 * 60;
// Positions this far outside a part may still be its own: frames were missing.
constexpr long kPartMargin = 750;

} // namespace

void TapeMap::Add(int restarts, long position, std::time_t recordedAt)
{
	if (m_parts.empty() || static_cast<int>(m_parts.size()) <= restarts) {
		Part part;
		if (!m_parts.empty()) {
			part.offset = m_parts.back().offset + m_parts.back().last + 1;
		}
		part.first = part.last = position;
		m_parts.push_back(part);
	}
	Part& part = m_parts.back();
	part.first = (std::min)(part.first, position);
	part.last = (std::max)(part.last, position);
	if (recordedAt > 0) {
		part.dates.try_emplace(position / kDateStep, recordedAt);
	}
}

std::optional<long> TapeMap::Locate(std::optional<long> position, std::time_t recordedAt) const
{
	if (!position) {
		return std::nullopt;
	}
	if (m_parts.size() <= 1) {
		return position;
	}

	std::optional<long> best;
	std::time_t bestError = kMaxDateError;
	int candidates = 0;
	for (const Part& part : m_parts) {
		if (*position < part.first - kPartMargin || *position > part.last + kPartMargin) {
			continue;
		}
		++candidates;
		const auto error = DateError(part, *position, recordedAt);
		if (error && *error <= bestError) {
			best = part.offset + *position;
			bestError = *error;
		}
	}
	if (!best && candidates == 1) {
		for (const Part& part : m_parts) {
			if (*position >= part.first && *position <= part.last) {
				return part.offset + *position;
			}
		}
	}
	return best;
}

long TapeMap::ToTape(long unique) const
{
	for (auto part = m_parts.rbegin(); part != m_parts.rend(); ++part) {
		if (unique >= part->offset) {
			return unique - part->offset;
		}
	}
	return unique;
}

// How far the date is from what was captured around this position.
std::optional<std::time_t> TapeMap::DateError(const Part& part, long position, std::time_t recordedAt)
{
	if (recordedAt <= 0) {
		return std::nullopt;
	}
	std::optional<std::time_t> error;
	const auto consider = [&](std::time_t date) {
		const std::time_t difference = date > recordedAt ? date - recordedAt : recordedAt - date;
		error = error ? (std::min)(*error, difference) : difference;
	};
	// The nearest ones on both sides: a new scene may start in between.
	const auto next = part.dates.upper_bound(position / kDateStep);
	if (next != part.dates.end()) {
		consider(next->second);
	}
	if (next != part.dates.begin()) {
		consider(std::prev(next)->second);
	}
	return error;
}

} // namespace windv
