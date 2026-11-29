#!/usr/bin/env python3
"""the US release's English voices, for the PC and 3DS games: reads the US
disc's .cue and its tracks, and writes, under OUT, SONICADV/EVENT_ADX_US.AFS
as the disc holds it and SONICADV/VOICE_US.MAP, which takes each voice of the
Japanese disc's EVENT_ADX.AFS to its place in the US archive

the US build numbers its voices apart from the Japanese 1.007 build: its
EVENT_ADX.AFS holds 2044 Japanese voices where 1.007's holds 2088, and its
EVENT_ADX_US.AFS holds the English voice of each at the same place. a 1.007
voice whose bytes the US Japanese archive holds goes to that place; where
several places hold them, to the one its neighbours' places point at. a
run of voices the US archive lacks byte for byte takes the US places between
its matched neighbours' that nothing took, in order, where they number as
many as the run. the rest, lines the US build lacks, keep their Japanese
voice

VOICE_US.MAP: "SAVMAP1\\0", a u32 count, then a u16 per 1.007 voice, its US
place, or 0xffff for none, all little-endian

usage: usdisc.py US.cue JAPANESE_EVENT_ADX.AFS OUT"""
import hashlib
import os
import re
import struct
import sys

SECTOR = 2352
DATA = 16  # a mode 1 sector's data, past its sync and header
HIGH = 45000  # the first sector of a GD-ROM's high-density area
NONE = 0xFFFF


class Track:
    """a raw track of 2352-byte sectors from its first sector, as a .cue's
    data track of a GD-ROM's high-density area lies"""

    def __init__(self, path, first):
        self.file = open(path, "rb")
        self.first = first

    def sector(self, n):
        self.file.seek((n - self.first) * SECTOR + DATA)
        return self.file.read(2048)


def high_track(cue):
    """the .cue's track that begins the high-density area: the first data
    track after the audio track that a GD-ROM's .cue sets between the two
    areas. a .cue gives no sectors, so it lies at HIGH"""
    folder = os.path.dirname(cue)
    current, tracks = None, []
    for line in open(cue, encoding="latin1"):
        m = re.match(r'\s*FILE\s+"(.*)"', line)
        if m:
            current = os.path.join(folder, m.group(1))
        m = re.match(r"\s*TRACK\s+(\d+)\s+(\S+)", line)
        if m:
            tracks.append((int(m.group(1)), m.group(2), current))
    audio = [n for n, kind, _ in tracks if kind == "AUDIO"]
    for n, kind, path in tracks:
        if kind.startswith("MODE1") and audio and n > audio[0]:
            return Track(path, HIGH)
    sys.exit(f"{cue}: no data track past an audio track, as a GD-ROM's .cue has")


class Disc:
    """the ISO 9660 files of the high-density area"""

    def __init__(self, track):
        self.track = track
        self.files = {}
        pvd = track.sector(HIGH + 16)
        if pvd[1:6] != b"CD001":
            sys.exit("the US disc's track holds no ISO 9660 volume where a GD-ROM's lies")
        root = pvd[156:190]
        self.walk(struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0], "")

    def walk(self, lba, size, prefix):
        data = b"".join(self.track.sector(lba + i) for i in range((size + 2047) // 2048))
        at = 0
        while at < len(data):
            length = data[at]
            if length == 0:
                at = (at // 2048 + 1) * 2048
                continue
            rec = data[at:at + length]
            at += length
            name = rec[33:33 + rec[32]]
            if name in (b"\0", b"\1"):
                continue
            name = name.decode("latin1").split(";")[0]
            extent, extent_size = struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0]
            if rec[25] & 2:
                self.walk(extent, extent_size, prefix + name + "/")
            else:
                self.files[prefix + name] = (extent, extent_size)

    def read(self, name, offset, size):
        lba = self.files[name][0]
        out = bytearray()
        while size > 0:
            index, within = divmod(offset, 2048)
            chunk = self.track.sector(lba + index)[within:within + size]
            out += chunk
            offset += len(chunk)
            size -= len(chunk)
        return bytes(out)

    def copy(self, name, path):
        size = self.files[name][1]
        with open(path + ".tmp", "wb") as out:
            for at in range(0, size, 1 << 20):
                out.write(self.read(name, at, min(1 << 20, size - at)))
        os.replace(path + ".tmp", path)


def afs_entries(read):
    head = read(0, 8)
    if head[:3] != b"AFS":
        sys.exit("an archive of voices that isn't an AFS")
    count = struct.unpack_from("<I", head, 4)[0]
    table = read(8, count * 8)
    return [struct.unpack_from("<II", table, i * 8) for i in range(count)]


def voices(read):
    """each voice's hash and its samples, from its ADX header"""
    out = []
    for offset, size in afs_entries(read):
        data = read(offset, size)
        samples = struct.unpack_from(">I", data, 12)[0] if size >= 16 and data[0] == 0x80 else 0
        out.append((hashlib.sha1(data).digest(), samples))
    return out


def build_map(japanese, us):
    places = {}
    for j, (digest, _) in enumerate(us):
        places.setdefault(digest, []).append(j)
    found = [NONE] * len(japanese)
    # first the voices whose bytes one place holds, which anchor the rest
    for i, (digest, _) in enumerate(japanese):
        if len(places.get(digest, ())) == 1:
            found[i] = places[digest][0]

    def implied(i):
        """the place the nearest matched neighbours point at, where both
        sides agree, or the one side there is"""
        guesses = []
        for step in (-1, 1):
            k = i + step
            while 0 <= k < len(found) and found[k] == NONE:
                k += step
            if 0 <= k < len(found):
                guesses.append(found[k] + (i - k))
        if len(guesses) == 2 and guesses[0] != guesses[1]:
            return guesses
        return guesses[:1]

    # then the voices several places hold, by their neighbours
    for i, (digest, _) in enumerate(japanese):
        candidates = places.get(digest, ())
        if found[i] == NONE and len(candidates) > 1:
            guesses = implied(i)
            found[i] = min(candidates, key=lambda j: min(abs(j - g) for g in guesses) if guesses else j)
    # then each run of voices the US archive lacks byte for byte: where the
    # US places between the run's matched neighbours that nothing took number
    # as many as the run, they go in order. a voice re-recorded for the US
    # release, in English as long as it takes, lies there. elsewhere the US
    # build has no such line, and the voice keeps its Japanese
    taken = set(j for j in found if j != NONE)
    i = 0
    while i < len(found):
        if found[i] != NONE:
            i += 1
            continue
        end = i
        while end < len(found) and found[end] == NONE:
            end += 1
        if i > 0 and end < len(found) and found[end] > found[i - 1]:
            free = [j for j in range(found[i - 1] + 1, found[end]) if j not in taken]
            if len(free) == end - i:
                found[i:end] = free
                taken.update(free)
        i = end
    return found


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    cue, japanese_afs, out = sys.argv[1:]
    disc = Disc(high_track(cue))
    for name in ("SONICADV/EVENT_ADX.AFS", "SONICADV/EVENT_ADX_US.AFS"):
        if name not in disc.files:
            sys.exit(f"{cue}: no {name}, which the US release holds")
    with open(japanese_afs, "rb") as f:
        def read_japanese(offset, size):
            f.seek(offset)
            return f.read(size)
        japanese = voices(read_japanese)
    us = voices(lambda offset, size: disc.read("SONICADV/EVENT_ADX.AFS", offset, size))
    english = afs_entries(lambda offset, size: disc.read("SONICADV/EVENT_ADX_US.AFS", offset, size))
    if len(english) != len(us):
        sys.exit(f"{cue}: its English voices number {len(english)} and its Japanese {len(us)}")
    found = build_map(japanese, us)
    os.makedirs(os.path.join(out, "SONICADV"), exist_ok=True)
    disc.copy("SONICADV/EVENT_ADX_US.AFS", os.path.join(out, "SONICADV", "EVENT_ADX_US.AFS"))
    path = os.path.join(out, "SONICADV", "VOICE_US.MAP")
    with open(path + ".tmp", "wb") as f:
        f.write(b"SAVMAP1\0" + struct.pack("<I", len(found)) + struct.pack(f"<{len(found)}H", *found))
    os.replace(path + ".tmp", path)
    exact = sum(1 for i, j in enumerate(found) if j != NONE and japanese[i][0] == us[j][0])
    near = sum(1 for j in found if j != NONE) - exact
    print(f"usdisc: {len(found)} voices, {exact} matched byte for byte, {near} by their neighbours, "
          f"{found.count(NONE)} kept in Japanese")


if __name__ == "__main__":
    main()
