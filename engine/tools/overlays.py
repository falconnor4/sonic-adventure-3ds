#!/usr/bin/env python3
"""The 3DS image's linker script, with the loader's programs overlaid.

overlays.py TEMPLATE OUT RAM PROGRAM... writes OUT from TEMPLATE, the 3DS's
script (engine/3ds/sa3ds.ld.in), with @RAM@ as RAM, the game's RAM, and the
programs' sections in place of the line @PROGRAMS@. Each PROGRAM's data and
bss come from DIR/program-PROGRAM.o, where DIR is OUT's directory, by the
environment's SIZE, or else size.

The PC links every program at once, its data in memory from the start. The
3DS can't hold that: the programs' data is some 60 MB. On the Dreamcast a
program loads at its image's origin over the last one there, and two images at
one origin are never live together, as the memory contract's colive says (the
script fails where it finds two that are). So the 3DS gives each origin a
region, as long as the largest of its programs' data and bss, and links each
program's data and bss at its region's start. A program's data is placed for
the file alone, past the image's segments, in a segment the .3dsx leaves out:
3ds.mk copies each program's data into the image's RomFS, and engine/3ds's
loads.c reads it back into the region as the game's loader reads the
program's file.
"""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import images  # noqa: E402
import memory  # noqa: E402

# a region's and a bss's alignment: a cache line of the ARM11's
ALIGN = 32
# where the programs' data lies in the ELF file, an address no segment of the
# image reaches
FILE_BASE = 0x40000000


def up(n, to=ALIGN):
    return (n + to - 1) & ~(to - 1)


def reads_its_head(program):
    """whether the shim writes a head over the start of program's image as
    it decodes (engine/native/shim.c's prs_decompress): ADVERTISE's and
    SUMMARY's tables of entries and each event's head. the game reads those
    words in the image's place, so the program's data lies elsewhere"""
    return program in ('advertise', 'summary') or program.startswith('ev')


def sections(path):
    """the sizes of path's sections, by name"""
    out = subprocess.run([os.environ.get('SIZE', 'size'), '-A', str(path)], capture_output=True, text=True,
                         check=True).stdout
    found = {}
    for line in out.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[1].isdigit():
            found[fields[0]] = int(fields[1])
    return found


def main():
    if len(sys.argv) < 4:
        sys.exit('usage: overlays.py TEMPLATE OUT RAM PROGRAM...')
    template, out, ram, *programs = sys.argv[1:]
    where = Path(out).parent
    contract = memory.contract(images.images())
    groups = {}
    for p in programs:
        groups.setdefault(contract.origins[p] & 0x1fffffff, []).append(p)
    for members in groups.values():
        for a in members:
            for b in members:
                if a < b and b in contract.colive[a]:
                    sys.exit(f'{a} and {b} load at one origin and are live together: no region holds both')
    sizes = {}
    for p in programs:
        s = sections(where / f'program-{p}.o')
        sizes[p] = (s.get(f'sa1_data_{p}', 0), s.get(f'sa1_bss_{p}', 0))
    # a program whose data and bss fit the interval the contract gives its
    # image lies at its own origin in the game's RAM, as the console's does:
    # no image live with it reaches there. the RAM's base is the Dreamcast's
    # 0x0c000000 moved to ram. the rest keep a region past the image's bss
    in_ram = {p for p in programs if not reads_its_head(p) and
              up(sizes[p][0]) + up(sizes[p][1]) <= contract.lengths.get(p, 0)}
    base = int(ram, 0)
    lines = ['\t/* the programs\' regions, one for each origin of the Dreamcast\'s that',
             '\t   holds a program the game\'s RAM can\'t, which the loader\'s reads fill',
             '\t   as on the console */',
             f'\t. = ALIGN({ALIGN});', '\t__sa1_programs = .;']
    placed = []
    at = 0
    for origin, members in sorted(groups.items()):
        kept = [p for p in members if p not in in_ram]
        if kept:
            room = max(up(sizes[p][0]) + up(sizes[p][1]) for p in kept)
            placed.append((origin, f'__sa1_programs + {at:#x}', room, kept))
            at += up(room)
        if len(kept) < len(members):
            placed.append((origin, f'{base + (origin - 0x0c000000):#x}', None,
                           [p for p in members if p in in_ram]))
    lines.append(f'\t.sa1_programs (NOLOAD) : {{ . += {at:#x}; }} : data')
    lines.append('\t__sa1_programs_end = .;')
    stored = FILE_BASE
    for origin, address, room, members in placed:
        if room is None:
            lines.append(f'\t/* origin {origin:#010x} in the game\'s RAM: {len(members)} programs */')
        else:
            lines.append(f'\t/* the region of origin {origin:#010x}: {room} bytes, {len(members)} programs */')
        for p in members:
            data, bss = sizes[p]
            lines.append(f'\tsa1_data_{p} {address} : AT({stored:#x}) '
                         f'{{ KEEP(*(sa1_data_{p})) }} : programs')
            lines.append(f'\tsa1_bss_{p} ALIGN(ADDR(sa1_data_{p}) + SIZEOF(sa1_data_{p}), {ALIGN}) (NOLOAD) : '
                         f'AT({stored + up(data, 0x10):#x}) {{ *(sa1_bss_{p}) }} : programs')
            stored += up(data, 0x10)
    lines.append('\t. = __sa1_programs_end;')
    # Boot headers, the overlay library table and the original stack are
    # below 64 KiB. 1ST_READ.BIN itself is compiled into the native image,
    # not read into its old executable range. Keep every other fixed owner,
    # every RAM-resident program, and the native task heap at its address.
    base = int(ram, 0)
    low_end = memory.RAM + 0x10000
    starts = [memory.physical(area.start) for area in contract.areas.values()
              if memory.physical(area.end) > low_end]
    starts += [memory.physical(contract.origins[p]) for p in programs
               if p != '1st_read']
    high = base + max(0x10000, min(starts) - memory.RAM)
    lines += [f'\t__game_ram_low_end = {base + 0x10000:#x};',
              f'\t__game_ram_end = {base + 0x1000000:#x};',
              f'\t__game_ram_high_start = MAX(__game_ram_low_end, '
              f'MIN(heap_arena, {high:#x}) & ~0xfff);',
              '\tASSERT(__game_ram_high_start < __game_ram_end, "game RAM bounds")']
    text = Path(template).read_text().replace('@RAM@', ram)
    if '@PROGRAMS@' not in text:
        sys.exit(f'{template}: no @PROGRAMS@ line')
    Path(out).write_text(text.replace('@PROGRAMS@', '\n'.join(lines)))
    print(f'{out}: {len(programs)} programs, {len(in_ram)} at their origins in the game\'s RAM and '
          f'the rest in {sum(1 for x in placed if x[2] is not None)} regions of {at} bytes')


if __name__ == '__main__':
    main()
