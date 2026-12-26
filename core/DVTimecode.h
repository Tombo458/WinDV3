// DVTimecode.h : recording date/time from the subcode packs of a raw DV frame
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>

namespace windv {

inline constexpr std::size_t kDVFrameSizePAL = 144000;  // 12 DIF sequences
inline constexpr std::size_t kDVFrameSizeNTSC = 120000; // 10 DIF sequences

// Returns the camcorder's recording timestamp (local time) stored in the frame's
// SSYB packs 0x62 (date) and 0x63 (time), or nullopt when the frame is not a
// full DV frame, the packs are missing, or they hold invalid BCD values.
std::optional<std::time_t> GetDVRecordingTime(std::span<const std::uint8_t> frame);

// Frames per second, rounded (NTSC runs at 29.97).
constexpr int DVFrameRate(std::size_t frameSize)
{
	return frameSize == kDVFrameSizeNTSC ? 30 : 25;
}

// Returns the position on the tape (the timecode the camcorder wrote, SSYB pack
// 0x13) as a number of frames that goes up by one with every frame, or nullopt
// when the frame is not a full DV frame or holds no valid timecode.
std::optional<long> GetDVTapePosition(std::span<const std::uint8_t> frame);

} // namespace windv
