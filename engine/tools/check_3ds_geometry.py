#!/usr/bin/env python3
"""Check the Emerald Coast face reproducer for corner-buffer truncation."""

import argparse
import re
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path, help="the test profile's sdmc/sa3ds directory")
    parser.add_argument("--expect-overflow", action="store_true",
                        help="positive control: require the known 16K resident failure")
    args = parser.parse_args()
    try:
        log = (args.data / "game.log").read_text(encoding="utf-8", errors="replace")
        snap = args.data / "shots" / "000660.txt"
        fields = dict(line.split(maxsplit=1) for line in snap.read_text().splitlines())
        dropped, vertices, vsync = (int(fields[key]) for key in
                                    ("geometry_dropped_batches", "vertices", "vsync"))
        # Bind the counter to this 600-vsync window, not to a later report.
        first_window = re.search(r"at ten seconds after 600 vsyncs: .*game_mode 4, "
                                 r"stage 1 act 0, character 0[^\n]*\n"
                                 r"(?:(?!sa1: at ten seconds)[\s\S])*?"
                                 r"geometry overflow: (\d+) pictures, (\d+) batches skipped, "
                                 r"(\d+) corner limit", log)
        view = [float(value) for value in fields["view"].split()]
        # The key script turns Sonic around here. Reject a capture from a
        # visibly different camera rather than treating it as a pass.
        if (vsync != 660 or len(view) != 12 or
                not abs(view[0] + .374786317) < .005 or
                not abs(view[2] + .927111089) < .005 or
                not snap.with_suffix(".bmp").is_file() or not first_window):
            raise ValueError("missing matching Emerald Coast capture or overflow report")
        frames, batches, limit = map(int, first_window.groups())
        if min(dropped, vertices, frames, batches, limit) < 0 or not limit or not vertices:
            raise ValueError("invalid geometry counters")
    except (OSError, KeyError, ValueError) as error:
        parser.exit(2, f"invalid regression run: {error}\n")

    print(f"Emerald Coast vsync {vsync}: {vertices} scene vertices, {limit} corner limit, "
          f"{dropped} batches skipped in the captured scene; "
          f"{batches} skipped in {frames} pictures in the first 600-vsync window")
    if args.expect_overflow:
        return 0 if dropped > 0 and frames > 0 and batches > 0 else 1
    return 0 if dropped == frames == batches == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
