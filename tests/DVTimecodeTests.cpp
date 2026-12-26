#include <doctest.h>

#include "DVTimecode.h"

#include <vector>

using namespace windv;

namespace {

// Offset of SSYB pack `packet` in subcode block `block` (1 or 2) of DIF sequence `seq`.
std::size_t PackOffset(std::size_t seq, std::size_t block, std::size_t packet)
{
	return seq * 150 * 80 + block * 80 + 3 + packet * 8 + 3;
}

void PutPack(std::vector<std::uint8_t>& frame, std::size_t offset, std::uint8_t id, std::uint8_t b2, std::uint8_t b3,
             std::uint8_t b4)
{
	frame[offset] = id;
	frame[offset + 1] = 0xff;
	frame[offset + 2] = b2;
	frame[offset + 3] = b3;
	frame[offset + 4] = b4;
}

// A frame (filled with 0xff like unused DV subcode) holding 2004-07-15 13:45:30.
std::vector<std::uint8_t> MakeFrame(std::size_t size, std::size_t seq = 0)
{
	std::vector<std::uint8_t> frame(size, 0xff);
	PutPack(frame, PackOffset(seq, 1, 2), 0x62, 0x15, 0x07, 0x04); // day, month, year (BCD)
	PutPack(frame, PackOffset(seq, 2, 4), 0x63, 0x30, 0x45, 0x13); // sec, min, hour (BCD)
	return frame;
}

// A frame holding only a tape position; the arguments are the pack's BCD bytes.
std::vector<std::uint8_t> MakePositionFrame(std::size_t size, std::uint8_t hour, std::uint8_t min, std::uint8_t sec,
                                            std::uint8_t frames, std::size_t seq = 0)
{
	std::vector<std::uint8_t> frame(size, 0xff);
	const std::size_t offset = PackOffset(seq, 1, 0);
	PutPack(frame, offset, 0x13, sec, min, hour);
	frame[offset + 1] = frames;
	return frame;
}

std::tm ToLocal(std::time_t t)
{
	std::tm tm{};
	REQUIRE(localtime_s(&tm, &t) == 0);
	return tm;
}

} // namespace

TEST_CASE("DV recording time is decoded from PAL and NTSC frames")
{
	for (std::size_t size : {kDVFrameSizePAL, kDVFrameSizeNTSC}) {
		CAPTURE(size);
		const auto frame = MakeFrame(size);
		const auto t = GetDVRecordingTime(frame);
		REQUIRE(t.has_value());
		const std::tm tm = ToLocal(*t);
		CHECK(tm.tm_year == 104);
		CHECK(tm.tm_mon == 6);
		CHECK(tm.tm_mday == 15);
		CHECK(tm.tm_hour == 13);
		CHECK(tm.tm_min == 45);
		CHECK(tm.tm_sec == 30);
	}
}

TEST_CASE("DV packs are found in later DIF sequences")
{
	const auto frame = MakeFrame(kDVFrameSizePAL, 11);
	CHECK(GetDVRecordingTime(frame).has_value());
}

TEST_CASE("Flag bits above the BCD digits are ignored")
{
	auto frame = MakeFrame(kDVFrameSizePAL);
	frame[PackOffset(0, 1, 2) + 2] |= 0xc0; // day: upper two bits are flags
	frame[PackOffset(0, 1, 2) + 3] |= 0xe0; // month: upper three bits are the weekday
	const auto t = GetDVRecordingTime(frame);
	REQUIRE(t.has_value());
	CHECK(ToLocal(*t).tm_mday == 15);
	CHECK(ToLocal(*t).tm_mon == 6);
}

TEST_CASE("Two-digit years pivot at 50")
{
	auto frame = MakeFrame(kDVFrameSizePAL);
	frame[PackOffset(0, 1, 2) + 4] = 0x99;
	const auto t = GetDVRecordingTime(frame);
	REQUIRE(t.has_value());
	CHECK(ToLocal(*t).tm_year == 99);
}

TEST_CASE("Frames without usable timestamps are rejected")
{
	SUBCASE("wrong size")
	{
		auto frame = MakeFrame(kDVFrameSizePAL);
		frame.resize(kDVFrameSizePAL - 1);
		CHECK_FALSE(GetDVRecordingTime(frame).has_value());
		CHECK_FALSE(GetDVRecordingTime({}).has_value());
	}
	SUBCASE("no packs")
	{
		const std::vector<std::uint8_t> frame(kDVFrameSizePAL, 0xff);
		CHECK_FALSE(GetDVRecordingTime(frame).has_value());
	}
	SUBCASE("date pack only")
	{
		auto frame = MakeFrame(kDVFrameSizePAL);
		frame[PackOffset(0, 2, 4)] = 0xff;
		CHECK_FALSE(GetDVRecordingTime(frame).has_value());
	}
	SUBCASE("non-BCD digits")
	{
		auto frame = MakeFrame(kDVFrameSizePAL);
		frame[PackOffset(0, 2, 4) + 3] = 0x4a; // minutes "4A"
		CHECK_FALSE(GetDVRecordingTime(frame).has_value());
	}
	SUBCASE("out-of-range month")
	{
		auto frame = MakeFrame(kDVFrameSizePAL);
		frame[PackOffset(0, 1, 2) + 3] = 0x00;
		CHECK_FALSE(GetDVRecordingTime(frame).has_value());
	}
}

TEST_CASE("The tape position is counted in frames")
{
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizePAL, 0x00, 0x00, 0x00, 0x00)) == 0);
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizePAL, 0x01, 0x02, 0x03, 0x24)) == 3723 * 25 + 24);
	// The upper bits of each byte are flags.
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizePAL, 0xc1, 0x82, 0x83, 0xe4)) == 3723 * 25 + 24);
	// Non-drop-frame NTSC.
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizeNTSC, 0x00, 0x01, 0x00, 0x00)) == 1800);
}

TEST_CASE("Drop-frame timecode still goes up by one per frame")
{
	// 0:00:59;29 is followed by 0:01:00;02, and 0:09:59;29 by 0:10:00;00.
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizeNTSC, 0x00, 0x00, 0x59, 0x69)) == 1799);
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizeNTSC, 0x00, 0x01, 0x00, 0x42)) == 1800);
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizeNTSC, 0x00, 0x09, 0x59, 0x69)) == 17981);
	CHECK(GetDVTapePosition(MakePositionFrame(kDVFrameSizeNTSC, 0x00, 0x10, 0x00, 0x40)) == 17982);
}

TEST_CASE("A damaged copy of the tape position is skipped")
{
	auto frame = MakePositionFrame(kDVFrameSizePAL, 0x00, 0x00, 0x10, 0x05, 3);
	PutPack(frame, PackOffset(0, 1, 0), 0x13, 0xff, 0xff, 0xff);
	CHECK(GetDVTapePosition(frame) == 255);
}

TEST_CASE("Frames without a usable tape position are rejected")
{
	CHECK_FALSE(GetDVTapePosition(std::vector<std::uint8_t>(kDVFrameSizePAL, 0xff)).has_value());
	CHECK_FALSE(GetDVTapePosition(MakeFrame(kDVFrameSizePAL)).has_value()); // only a date
	CHECK_FALSE(GetDVTapePosition(MakePositionFrame(kDVFrameSizePAL, 0x00, 0x00, 0x00, 0x25)).has_value());
	CHECK_FALSE(GetDVTapePosition(MakePositionFrame(kDVFrameSizePAL, 0x00, 0x60, 0x00, 0x00)).has_value());
	CHECK_FALSE(GetDVTapePosition({}).has_value());
}
