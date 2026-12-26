"""Puts the frames that WinDV 3 captured again in their place, without loss.

    python merge-repairs.py <name>.report.<date>.txt <output folder>

The report says which files belong to the capture, in tape order. Every file
that frames are missing from is written to the output folder as raw DV (.dv,
picture and sound), complete with the frames from the repair files. The other
files need no change and are not copied; nothing is ever changed or deleted.
Needs only Python 3.10 or later.
"""
import mmap
import os
import struct
import sys

MAX_DATE_ERROR = 3600  # seconds; a timecode can occur twice on one tape
FRAME_SIZES = {144000: 25, 120000: 30}


def bcd(value, tens_mask):
    tens, units = (value >> 4) & tens_mask, value & 15
    return -1 if tens > 9 or units > 9 else tens * 10 + units


def read_subcode(data, start, size):
    """The tape position and the recording time (seconds, only for comparing) of a frame."""
    rate = FRAME_SIZES[size]
    position = date = clock = None
    for sequence in range(size // 12000):
        for block in (1, 2):
            for packet in range(6):
                p = start + sequence * 12000 + block * 80 + 6 + packet * 8
                kind = data[p]
                if kind == 0x13 and position is None:
                    f, s = bcd(data[p + 1], 3), bcd(data[p + 2], 7)
                    m, h = bcd(data[p + 3], 7), bcd(data[p + 4], 3)
                    if 0 <= f < rate and 0 <= s < 60 and 0 <= m < 60 and 0 <= h < 24:
                        position = ((h * 60 + m) * 60 + s) * rate + f
                        if rate == 30 and data[p + 1] & 0x40:  # drop-frame
                            minutes = h * 60 + m
                            position -= 2 * (minutes - minutes // 10)
                elif kind == 0x62 and date is None:
                    d, m, y = bcd(data[p + 2], 3), bcd(data[p + 3], 1), bcd(data[p + 4], 15)
                    if 1 <= d <= 31 and 1 <= m <= 12 and y >= 0:
                        date = ((y if y >= 50 else y + 100) * 12 + m) * 31 + d
                elif kind == 0x63 and clock is None:
                    s, m, h = bcd(data[p + 2], 7), bcd(data[p + 3], 7), bcd(data[p + 4], 3)
                    if 0 <= s < 60 and 0 <= m < 60 and 0 <= h < 24:
                        clock = (h * 60 + m) * 60 + s
        if position is not None and date is not None and clock is not None:
            break
    return position, None if date is None or clock is None else date * 86400 + clock


class DVFile:
    """The DV frames in an AVI file: (offset, size, position, recorded)."""

    def __init__(self, path):
        self.path = path
        self.frames = []
        with open(path, "rb") as file:
            self.data = mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)
        at, end = 0, len(self.data)
        while at + 12 <= end:
            kind, length = self.data[at:at + 4], struct.unpack("<I", self.data[at + 4:at + 8])[0]
            if kind == b"RIFF" or kind == b"LIST" and self.data[at + 8:at + 12] in (b"movi", b"rec "):
                at += 12
                continue
            if kind[2:] in (b"dc", b"db", b"__") and length in FRAME_SIZES and at + 8 + length <= end:
                self.frames.append((at + 8, length, *read_subcode(self.data, at + 8, length)))
            at += 8 + length + (length & 1)

    def bytes(self, frame):
        return self.data[frame[0]:frame[0] + frame[1]]


def read_report(path):
    """The captured files and the repair files, in the order they were written."""
    sections, current = {}, None
    with open(path, encoding="utf-8-sig") as file:
        for line in file.read().splitlines():
            if line.startswith("  ") and current is not None:
                current.append(line[2:])
            else:
                current = sections.setdefault(line, [])
    folder = os.path.dirname(os.path.abspath(path))
    return [[os.path.join(folder, name) for name in sections.get(title, [])] for title in ("Files", "Repair files")]


class Repairs:
    def __init__(self, paths):
        self.found = {}  # position -> [(recorded, file, frame)]
        for path in paths:
            file = DVFile(path)
            for frame in file.frames:
                if frame[2] is not None:
                    self.found.setdefault(frame[2], []).append((frame[3], file, frame))

    def get(self, position, near):
        """The frame for this position, recorded around one of the times in near."""
        best = None
        for recorded, file, frame in self.found.get(position, []):
            errors = [abs(recorded - other) for other in near if other is not None and recorded is not None]
            error = min(errors, default=0)
            if error <= MAX_DATE_ERROR and (best is None or error < best[0]):
                best = error, recorded, file, frame
        return best and best[1:]


def is_confirmed(frames, number):
    """Whether the next frame that has a position carries on from this one: if not, it was misread."""
    for ahead, frame in enumerate(frames[number + 1:number + 6], 1):
        if frame[2] is not None:
            return frame[2] == frames[number][2] + ahead
    return True


def merge(files, repairs):
    """For every file, the frames to write: (file, frame, repaired). Also returns what is still missing."""
    outputs = [[] for _ in files]
    missing = 0
    last = None  # the last frame with a position: (file index, position, recorded, frames since)
    for index, file in enumerate(files):
        for number, frame in enumerate(file.frames):
            position, recorded = frame[2], frame[3]
            if last is not None and position is None:
                last[3] += 1
            elif position is not None:
                if last is not None:
                    expected = last[1] + last[3] + 1
                    lost = position - expected
                    if lost and not is_confirmed(file.frames, number):
                        last[3] += 1
                        outputs[index].append((file, frame, False))
                        continue
                    # A longer jump is a part that was skipped on purpose.
                    if 0 < lost <= 600 * FRAME_SIZES[frame[1]]:
                        for wanted in range(expected, position):
                            repair = repairs.get(wanted, (last[2], recorded))
                            if repair is None:
                                missing += 1
                                continue
                            when, source, found = repair
                            target = index
                            if last[0] != index and not outputs[index]:
                                # Lost between two files: it belongs to the scene that is nearest in time.
                                known = None not in (when, last[2], recorded)
                                if not known or abs(when - last[2]) <= abs(when - recorded):
                                    target = last[0]
                            outputs[target].append((source, found, True))
                last = [index, position, recorded, 0]
            outputs[index].append((file, frame, False))
    return outputs, missing


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    names, repair_names = read_report(sys.argv[1])
    if not names:
        sys.exit("The report lists no files.")
    files = [DVFile(name) for name in names]
    outputs, missing = merge(files, Repairs(repair_names))
    os.makedirs(sys.argv[2], exist_ok=True)
    for file, frames in zip(files, outputs):
        repaired = sum(1 for frame in frames if frame[2])
        if not repaired:
            continue
        target = os.path.join(sys.argv[2], os.path.splitext(os.path.basename(file.path))[0] + ".dv")
        with open(target, "xb") as output:
            for source, frame, _ in frames:
                output.write(source.bytes(frame))
        print(f"{target}: {len(frames)} frames, {repaired} repaired")
    print(f"Still missing: {missing} frames")


if __name__ == "__main__":
    main()
