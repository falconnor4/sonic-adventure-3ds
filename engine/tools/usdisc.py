#!/usr/bin/env python3
"""the US release's English voices and text, for the PC and 3DS games: reads
the US disc's .cue or .gdi and its tracks, and writes, under OUT, SONICADV/EVENT_ADX_US.AFS
as the disc holds it, SONICADV/VOICE_US.MAP, which takes each voice of the
Japanese disc's EVENT_ADX.AFS to its place in the US archive, and under
OUT/english/SONICADV/ the English message files and Chao Adventure for new VMU transfers,
OUT/UI_EN.BIN, English graphics for the 3DS, and OUT/TEXT_EN.BIN, the English line of each Japanese line the game's code
holds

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

the fields' message files, what the people and the hints of Station Square,
the Mystic Ruins and the past say: each loads whole at its field's
field_messages and points at its own words by address. the US build loads
Station Square's 8 KB lower than 1.007, so its words that point into the
file move up by the difference. the English file takes the US scripts, which
it was written for, and fits 1.007's room, up to the module area's end

the code's lines: each US module holds a line in five languages, Japanese,
English, French, Spanish and German, in tables of a group of lines per
language, back to back, or a page of lines per language, each ended by a
null. the English line in a Japanese line's place is the one the US build
shows where 1.007 shows the Japanese, which the US script, rewritten, needn't
say alike. where 1.007 changed lines the US build didn't, a run of 1.007's
lines between two it shares with the US build takes the US lines between
theirs, in order, where they number as many. a module's load address is the
one its words name its lines from most often

TEXT_EN.BIN: "SATEXT1\0", a u32 count, then a row per line, sorted by its
hash, of the u32 FNV-1a hash of its module's name, a zero and the Japanese
line, then the offsets from the file's start of those and of the English,
each ending in a zero. a line pairs within each module that holds it, by
the module's file name, and within the empty name, everywhere, where those
pair it alike. a line's leading \a or \t, which says how the game lays it
out, is in neither: the game's own stays. the English takes no byte of 0x80
or more, which the game's font reads as the first of two

usage: usdisc.py US.cue|US.gdi JAPANESE_DISC OUT"""
import collections
import hashlib
import os
import re
import struct
import sys
import unicodedata

SECTOR = 2352
DATA = 16  # a mode 1 sector's data, past its sync and header
HIGH = 45000  # the first sector of a GD-ROM's high-density area
NONE = 0xFFFF
# where 1.007's fields load their message files (config/*/symbols.txt's
# field_messages), and the module area's end, which bounds them
MESSAGES = {"SS": 0x0CB48000, "MR": 0x0CB4A000, "PAST": 0x0CB4A000}
MODULE_END = 0x0CB50000
# a file's characters, the message files' last letter: Sonic, Miles, Knuckles,
# Amy, E-102, Big, and the last story's
SPEAKERS = "SMKAEBL"
# the modules that hold the game's code and its lines
MODULES = re.compile(r"(1ST_READ\.BIN|(EV[0-9A-F]{4}|ADV\w*|STG\d\d|B_\w+|AL_\w+|SUMMARY|ADVERTISE|"
                     r"MINICART|SBOARD|SHOOTING|TIKAL_PROG)\.PRS)")
# a Shift-JIS character, and a line of text: ASCII, newlines, the game's
# layout bytes and Shift-JIS
KANJI = re.compile(rb"[\x81-\x9f\xe0-\xef][\x40-\xfc]")
KANA = re.compile(rb"[\x81-\x83][\x40-\xfc]")
# a line of any language's, and an English line
TEXT = re.compile(rb"[\x07\t\n\x20-\x7e\x80-\xfc]+")
ENGLISH = re.compile(rb"[\x07\t\n\x20-\x7e]+")
LINE = re.compile(rb"(?:[\x07\t\x20-\x7e\n]|[\x81-\x9f\xe0-\xef][\x40-\xfc])+")
LANGUAGES = 5
# the load addresses tried beside those the words point to most: 1ST_READ's,
# the stages' and fields' module area's, and the events'
BASES = (0x8C010000, 0x0C900000, 0x0CB80000)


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
    if cue.lower().endswith(".gdi"):
        with open(cue, encoding="utf-8-sig") as descriptor:
            for line in descriptor:
                m = re.fullmatch(r'\d+\s+45000\s+4\s+2352\s+("[^"]+"|\S+)\s+0', line.strip())
                if m:
                    return Track(os.path.join(folder, m[1].strip('"')), HIGH)
        sys.exit(f"{cue}: expected a raw 2352-byte data track at sector 45000 with offset 0")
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
            if not chunk:
                sys.exit(f"{name}: short disc read at byte {offset}")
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


def rebased(data, start, to):
    """data, a message file built to load at start, as it loads at to: each
    aligned word that points into it moves by the difference"""
    out = bytearray(data)
    for at in range(0, len(out) - 3, 4):
        word = struct.unpack_from("<I", out, at)[0]
        if start <= word < start + len(out):
            struct.pack_into("<I", out, at, word - start + to)
    return bytes(out)


def messages(disc, out):
    """writes the English message files under out by 1.007's names, and
    returns how many"""
    folder = os.path.join(out, "english", "SONICADV")
    os.makedirs(folder, exist_ok=True)
    written = 0
    for field, to in MESSAGES.items():
        for speaker in SPEAKERS:
            name = f"SONICADV/{field}_MES_{speaker}_E.BIN"
            if name not in disc.files:
                continue
            data = disc.read(name, 0, disc.files[name][1])
            # the table the header points at lies in the file's first 4 KB
            start = struct.unpack_from("<I", data, 4)[0] & ~0xFFF
            # the loader reads whole sectors
            if -(-len(data) // 2048) * 2048 > MODULE_END - to:
                sys.exit(f"{name}: {len(data)} bytes, more than 1.007's room at {to:#x} holds")
            path = os.path.join(folder, f"{field}_MES_{speaker}.BIN")
            with open(path + ".tmp", "wb") as f:
                f.write(rebased(data, start, to))
            os.replace(path + ".tmp", path)
            written += 1
    return written


def prs(data):
    """data's PRS stream, decoded"""
    out = bytearray()
    at = bits = left = 0

    def bit():
        nonlocal at, bits, left
        if left == 0:
            bits, at, left = data[at], at + 1, 8
        b = bits & 1
        bits >>= 1
        left -= 1
        return b

    while True:
        if bit():
            out.append(data[at])
            at += 1
            continue
        if bit():
            word = data[at] | data[at + 1] << 8
            at += 2
            if word == 0:
                return bytes(out)
            offset, size = (word >> 3) - 0x2000, word & 7
            if size == 0:
                size, at = data[at] + 1, at + 1
            else:
                size += 2
        else:
            size = (bit() << 1 | bit()) + 2
            offset, at = data[at] - 0x100, at + 1
        start = len(out) + offset
        for k in range(size):
            out.append(out[start + k])


def chao_adventure(disc, out):
    """The US disc uses the unsuffixed program for English. The garden
    writes blocks 24 and 25 into the image, so check the layout first.
    Leave installed VMU games alone, including any saved Chao."""
    name = "SONICADV/SAMP_LCD.PRS"
    if name not in disc.files:
        return False
    program = prs(disc.read(name, 0, disc.files[name][1]))
    if (len(program) != 128 * 512 or program[0x1e0:0x1ec] != b"CHAO ACCEPT\0"
            or struct.unpack_from("<H", program, 0x1ec)[0] != 24 * 512):
        sys.exit(f"{name}: incompatible VMU layout")
    path = os.path.join(out, "english", name)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    disc.copy(name, path)
    return True


def bare(line):
    """line without its layout byte"""
    return line[1:] if line[:1] in (b"\x07", b"\t") else line


def strings(data):
    """{offset: bytes} of each zero-ended run of data, past any 0xff fill"""
    found = {}
    for m in re.finditer(rb"[^\x00]{1,1024}\x00", data):
        text, at = m.group()[:-1], m.start()
        while text[:1] == b"\xff":
            text, at = text[1:], at + 1
        if text:
            found[at] = text
    return found


def japanese(text):
    """whether text is a Japanese line: text with kana or the full-width
    signs, which accented Latin-1 never reads as"""
    return LINE.fullmatch(text) is not None and KANA.search(text) is not None


def module_lines(data):
    """[Japanese line] of data's Japanese lines, by offset"""
    return [bare(t) for _, t in sorted(strings(data).items()) if japanese(t)]


def tables(data, words, texty, base):
    """[(offset, Japanese, English)] of the tables of lines a US module holds
    when it loads at base"""
    slot = {at: w - base for at, w in words.items() if w - base in texty}
    kana = lambda at: japanese(texty[slot[at]])
    pairs = []
    # a table steps by its entry, a pointer or a page of one and its words
    for step in range(4, 36, 4):
        for first in sorted(slot):
            if first - step in slot:
                continue
            run = [first]
            while run[-1] + step in slot:
                run.append(run[-1] + step)
            # the run's tables in turn, each a group of Japanese lines and as
            # many of each other language's, back to back. a run that doesn't
            # part into such tables gives none
            found, k = [], 0
            while k < len(run):
                n = 0
                while k + n < len(run) and kana(run[k + n]):
                    n += 1
                # the other languages' groups, to the next Japanese line or
                # the run's end: four or, where German has none, three
                end = k + n
                while end < len(run) and not kana(run[end]):
                    end += 1
                if n == 0 or (end - k) not in (LANGUAGES * n, (LANGUAGES - 1) * n):
                    found = None
                    break
                found.append((run[k:k + n], run[k + n:k + 2 * n]))
                k = end
            if found is None:
                # or a group each ended by a null entry: a page's lines
                found = []
                groups, at = [], first
                while len(groups) < LANGUAGES:
                    group = []
                    while at in slot:
                        group.append(at)
                        at += step
                    if not group or words.get(at, 1) != 0:
                        break
                    groups.append(group)
                    at += step
                if len(groups) == LANGUAGES and all(len(g) == len(groups[0]) for g in groups) and \
                        all(kana(a) for a in groups[0]) and \
                        not any(kana(a) for g in groups[1:] for a in g):
                    found = [(groups[0], groups[1])]
            for jp, en in found or ():
                english = [texty[slot[at]] for at in en]
                if all(ENGLISH.fullmatch(t) for t in english):
                    pairs += [(slot[j], bare(texty[slot[j]]), bare(t)) for j, t in zip(jp, english)]
    return pairs


def module_pairs(data):
    """[(offset, Japanese, English)] of a US module's lines, by offset"""
    texty = {at: t for at, t in strings(data).items() if TEXT.fullmatch(t)}
    words = {at: struct.unpack_from("<I", data, at)[0] for at in range(0, len(data) - 3, 4)}
    # the load address that the most words name a Japanese line's start by,
    # on 64 KB
    by_low = collections.defaultdict(list)
    for at, text in texty.items():
        if len(text) >= 4 and japanese(text):
            by_low[at & 0xFFFF].append(at)
    votes = collections.Counter(w - at for w in words.values() if w >> 24 in (0x0C, 0x8C)
                                for at in by_low.get(w & 0xFFFF, ()) if w >= at)
    best = []
    for base in [b for b, _ in votes.most_common(3)] + list(BASES):
        pairs = tables(data, words, texty, base)
        if len(pairs) > len(best):
            best = pairs
    return sorted(set(best))


def ascii(text):
    """text, Latin-1, as ASCII: each accented letter as its letter, and
    anything else of 0x80 or more dropped"""
    plain = unicodedata.normalize("NFKD", text.decode("latin-1"))
    return plain.encode("ascii", "ignore")


def code_text(disc, japanese_disc, out):
    """writes TEXT_EN.BIN under out, and returns how many lines it pairs, and
    how many of them by their neighbours. a line pairs within its module,
    and also everywhere where every module that holds it pairs it alike"""
    rows = {}
    everywhere = collections.defaultdict(set)
    placed = 0
    folders = {}
    for name in sorted(disc.files):
        file = name.split("/")[-1].upper()
        if not MODULES.fullmatch(file):
            continue
        raw = disc.read(name, 0, disc.files[name][1])
        pairs = module_pairs(prs(raw) if file.endswith(".PRS") else raw)
        module = file.encode()
        for _, jp, en in pairs:
            rows.setdefault((module, jp), ascii(en))
        # 1.007's own module, whose changed lines take the US lines by
        # their places between the lines both share
        folder = os.path.dirname(name)
        if folder not in folders:
            path = os.path.join(japanese_disc, folder)
            folders[folder] = {f.upper(): os.path.join(path, f) for f in os.listdir(path)} \
                if os.path.isdir(path) else {}
        path = folders[folder].get(file)
        if path is not None and pairs:
            with open(path, "rb") as f:
                data = f.read()
            ours = module_lines(prs(data) if file.endswith(".PRS") else data)
            theirs = [(jp, en) for _, jp, en in pairs]
            where = {}
            for j, (jp, _) in enumerate(theirs):
                where.setdefault(jp, j)
            anchors = [(-1, -1)]
            for i, t in enumerate(ours):
                if t in where and where[t] > anchors[-1][1]:
                    anchors.append((i, where[t]))
            anchors.append((len(ours), len(theirs)))
            for (i0, j0), (i1, j1) in zip(anchors, anchors[1:]):
                run, slots = ours[i0 + 1:i1], theirs[j0 + 1:j1]
                if run and len(run) == len(slots):
                    for t, (_, en) in zip(run, slots):
                        if (module, t) not in rows:
                            rows[(module, t)] = ascii(en)
                            placed += 1
    for (module, jp), en in rows.items():
        everywhere[jp].add(en)
    for jp, ens in everywhere.items():
        if len(ens) == 1:
            rows[(b"", jp)] = next(iter(ens))
    table = sorted((fnv(module + b"\0" + jp), module, jp, en) for (module, jp), en in rows.items())
    blob = bytearray()
    head = bytearray(b"SATEXT1\0" + struct.pack("<I", len(table)))
    first = len(head) + 12 * len(table)
    for h, module, jp, en in table:
        head += struct.pack("<III", h, first + len(blob), first + len(blob) + len(module) + len(jp) + 2)
        blob += module + b"\0" + jp + b"\0" + en + b"\0"
    path = os.path.join(out, "TEXT_EN.BIN")
    with open(path + ".tmp", "wb") as f:
        f.write(head + blob)
    os.replace(path + ".tmp", path)
    return len(everywhere), placed


def fnv(text):
    """text's 32-bit FNV-1a hash"""
    h = 0x811C9DC5
    for c in text:
        h = (h ^ c) * 0x01000193 & 0xFFFFFFFF
    return h


# Keep Japanese texture identifiers and layout. The US archives have extra
# entries (including options the Japanese game does not implement).
def mission_art(name):
    stem = name[8:-4]
    if stem.startswith("S_") and "MIN" in stem:
        stem = "S_BOX" + stem[2:].replace("MINH", "5MIN")
    elif stem in ("A_ATWI", "A_AFIN", "A_AHOT"):
        stem = {"A_ATWI": "A_TWIN", "A_AFIN": "A_FIN", "A_AHOT": "A_HOT"}[stem]
    elif re.fullmatch("G_[AB](FIN|EME|RED|HOT|WIN)", stem):
        stage = stem[3:]
        if stem[2] == "B":
            stage = {"FIN": "SONICD", "EME": "FROG", "RED": "104",
                     "HOT": "105", "WIN": "103"}[stage] + "RING"
        stem = "G_" + stage
    return "MISSION_" + stem + "_E.PVR"


def ui_archive(raw):
    """PVMs with names and global indices. Skip unrecognised archive layouts."""
    if raw[:4] != b"PVMH":
        return []
    length, flags, count = struct.unpack_from("<IHH", raw, 4)
    if flags != 0x109 or length + 8 < 12 + count * 34:
        return []
    at = 8 + length
    textures = []
    for i in range(count):
        name, gbix = struct.unpack_from("<28sI", raw, 14 + 34 * i)
        if raw[at:at+4] != b"PVRT":
            return []
        end = at + 8 + struct.unpack_from("<I", raw, at+4)[0]
        textures.append((name.split(b"\0")[0].lower(), gbix, raw[at:end]))
        at = end
    return textures


def ui_gpu(src, dst):
    """Linear 16-bit PVR to the same 8x8 tile layout as texels_make16.
    Keep small type sharp and preserve the Japanese sprite's UV bounds."""
    fmt, layout, width, height = struct.unpack_from("<BBxxHH", src, 8)
    w, h = struct.unpack_from("<HH", dst, 12)
    if layout != 9 or fmt > 2 or w < 8 or h < 8 or w % 8 or h % 8:
        return None
    pixels = struct.unpack_from(f"<{width*height}H", src, 16)
    # Alpha is the high bit/nibble on Dreamcast, low on PICA.
    shift = (1, 0, 4)[fmt]
    if shift:
        pixels = [(p << shift & 65535) | (p >> (16-shift)) for p in pixels]
    # Wider canvases often just contain extra transparent margins.
    left, right, start = 0, width, 0
    if width != w and shift:
        used = [i % width for i, v in enumerate(pixels) if v & ((1 << shift)-1)]
        if used:
            left, right = min(used), max(used)+1
            if left > 5:
                start = max(0, (w - (right-left)) // 2)
    span = min(w, right-left)
    cols = [left + x*(right-left)//span for x in range(span)]
    tiled = [0] * (w*h)
    morton = [((i & 1) | ((i & 2) << 1) | ((i & 4) << 2)) for i in range(8)]
    offsets = [64*(x//8) + morton[x%8] for x in range(start, start+span)]
    for y in range(h):
        row = (y*height//h)*width
        gy = h-1-y
        base = (gy//8)*8*w + 2*morton[gy%8]
        for offset, col in zip(offsets, cols):
            tiled[base+offset] = pixels[row+col]
    return struct.pack(f"<HHI{w*h}H", w, h, (2, 3, 4)[fmt], *tiled)


def english_ui(disc, japanese_disc, out):
    """Optional 3DS UI pack: (Japanese file id, GBIX, offset, size) and
    ready-to-upload English graphics. Never overwrite the disc or its index."""
    folder = os.path.join(japanese_disc, "SONICADV")
    entries = {}
    cards = 0

    def add(name, gbix, original, replacement):
        if original == replacement or not gbix:
            return
        gpu = ui_gpu(replacement, original)
        if gpu:
            entries[fnv(("SONICADV/" + name).encode("ascii")), gbix] = gpu

    for name in sorted(os.listdir(folder)):
        if name.endswith(".PVR"):
            mission = name.startswith("MISSION_")
            source = mission_art(name) if mission else name[:-4] + "_E.PVR"
        elif name.endswith(".PRS") and name.startswith((
                "AVA_", "SCORE_", "TUTOMSG_", "TUTO_CMN", "B_CHNAM", "TX_CHNAM",
                "CHAO_HYOUJI", "CON_REGULAR", "GAMEOVER")):
            source = name[:-4] + "_E.PRS"
        else:
            continue
        path = "SONICADV/" + source
        if path not in disc.files:
            continue
        us = disc.read(path, 0, disc.files[path][1])
        with open(os.path.join(folder, name), "rb") as inp:
            jp = inp.read()
        if name.endswith(".PVR"):
            if jp[:4] == b"GBIX" and jp[16:20] == us[16:20] == b"PVRT":
                before = len(entries)
                add(name, struct.unpack_from("<I", jp, 8)[0], jp[16:], us[16:])
                cards += int(mission and len(entries)>before)
            continue
        english = {n: p for n, _, p in ui_archive(prs(us))}
        aliases = {b"b_kaisi": b"b_kaishi_e", b"b_fs_del": b"b_fs_del_e2",
                   b"st_modoru_tx": b"st_modoru_e"}
        for n, gbix, original in ui_archive(prs(jp)):
            replacement = english.get(aliases.get(n, n+b"_e"), english.get(n))
            if replacement:
                add(name, gbix, original, replacement)
    path = os.path.join(out, "UI_EN.BIN")
    offset = 8 + 16*len(entries)
    with open(path+".tmp", "wb") as f:
        f.write(struct.pack("<4sI", b"SAE1", len(entries)))
        for (file_id, gbix), data in entries.items():
            f.write(struct.pack("<IIII", file_id, gbix, offset, len(data)))
            offset += len(data)
        for data in entries.values():
            f.write(data)
    os.replace(path+".tmp", path)
    print(f"usdisc: {cards} English mission cards, {len(entries)-cards} other UI textures")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    cue, japanese_disc, out = sys.argv[1:]
    japanese_afs = os.path.join(japanese_disc, "SONICADV", "EVENT_ADX.AFS")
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
    if chao_adventure(disc, out):
        print("usdisc: English Chao Adventure for new VMU transfers")
    english_ui(disc, japanese_disc, out)
    written = messages(disc, out)
    print(f"usdisc: {written} message files in English")
    lines, placed = code_text(disc, japanese_disc, out)
    print(f"usdisc: {lines} lines of the code in English, {placed} of them by their neighbours")
    print(f"usdisc: {len(found)} voices, {exact} matched byte for byte, {near} by their neighbours, "
          f"{found.count(NONE)} kept in Japanese")


if __name__ == "__main__":
    main()
