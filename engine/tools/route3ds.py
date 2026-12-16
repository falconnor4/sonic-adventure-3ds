#!/usr/bin/env python3
"""Learn a route through the emulated pad, then export an uninterrupted replay.

--data is the emulator SD's sa3ds directory. Use a fresh isolated profile;
settings need route 1, keys sdmc:/sa3ds/route-seed.keys, stage/act as desired.
No desktop keyboard, mouse or game assets are used by this tool.
"""
import argparse
import json
import os
from pathlib import Path


def seed_text(path):
    text = path.read_text()
    last = -1
    end = None
    for line in text.splitlines():
        words = line.split()
        if not 2 <= len(words) <= 4:
            raise ValueError("invalid seed script line")
        tick, buttons = int(words[0]), int(words[1], 16)
        x = int(words[2]) if len(words) >= 3 else 0
        y = int(words[3]) if len(words) >= 4 else 0
        if not (last <= tick <= 0xffffffff and tick >= 0 and
                0 <= buttons <= 0xffff and -128 <= x <= 127 and -128 <= y <= 127):
            raise ValueError("invalid seed timing or controls")
        last, end = tick, (buttons, x, y)
    if end != (0, 0, 0):
        raise ValueError("seed must end with a neutral pause marker")
    return text.rstrip("\n") + "\n"


def steps(root):
    path = root / "route-commands.jsonl"
    result = [json.loads(line) for line in path.read_text().splitlines() if line]
    for number, item in enumerate(result, 1):
        if item["sequence"] != number:
            raise ValueError("recorded command sequence is incomplete")
        if number > 1:
            before = result[number - 2]
            if item["vsync"] != before["vsync"] + before["frames"]:
                raise ValueError("recorded route has a gap")
    return result


def observation(root):
    state = json.loads((root / "route-state.json").read_text())
    history = steps(root)
    last = history[-1]["sequence"] if history else 0
    state["paused"] = state["sequence"] == last
    # "shot" names the screenshot by the vsyncs as they passed; under
    # "keyclock frames" the script's clock, "vsync", runs behind it
    state["screenshot"] = str(root / "shots" / f'{state.get("shot", state["vsync"]):06d}.bmp')
    if not state["paused"]:
        state["pending_sequence"] = last
        state["pending_until"] = history[-1]["vsync"] + history[-1]["frames"]
    return state, history


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, required=True)
    commands = parser.add_subparsers(dest="command", required=True)
    init = commands.add_parser("init")
    init.add_argument("--seed", type=Path, help="resume an exported neutral-ended prefix")
    commands.add_parser("observe")
    step = commands.add_parser("step")
    step.add_argument("frames", type=int, help="original vsync ticks, 1..600")
    step.add_argument("--buttons", type=lambda word: int(word, 0), default=0)
    step.add_argument("--x", type=int, default=0)
    step.add_argument("--y", type=int, default=0)
    export = commands.add_parser("export")
    export.add_argument("output", type=Path)
    args = parser.parse_args()
    root = args.data.resolve()
    try:
        if args.command == "init":
            root.mkdir(parents=True, exist_ok=True)
            if any((root / name).exists() for name in
                   ("route-commands.jsonl", "route-seed.keys", "route-state.json")):
                raise ValueError("use a fresh recording profile; existing routes are preserved")
            seed = seed_text(args.seed) if args.seed else "0 0 0 0\n300 0 0 0\n"
            (root / "route-commands.jsonl").write_text("")
            (root / "route-seed.keys").write_text(seed)
            print("Route seed ready; launch the private emulator with route 1.")
            return
        state, history = observation(root)
        if args.command == "observe":
            print(json.dumps(state, indent=2))
            return
        if not state["paused"]:
            raise ValueError("the previous command has not reached its next pause")
        if args.command == "step":
            if not (1 <= args.frames <= 600 and 0 <= args.buttons <= 0xffff and
                    -128 <= args.x <= 127 and -128 <= args.y <= 127):
                raise ValueError("invalid duration, buttons or stick value")
            if (root / "route-command.txt").exists():
                raise ValueError("a command is already pending")
            item = dict(sequence=state["sequence"] + 1, vsync=state["vsync"],
                        frames=args.frames, buttons=args.buttons, x=args.x, y=args.y)
            item["start"] = {key: state[key] for key in
                             ("alive", "game_mode", "stage", "act", "character", "mode",
                              "flags", "position", "view") if key in state}
            with (root / "route-commands.jsonl").open("a") as out:
                out.write(json.dumps(item) + "\n")
                out.flush()
                os.fsync(out.fileno())
            temporary = root / "route-command.tmp"
            temporary.write_text(f'{item["sequence"]} {args.frames} {args.buttons:x} {args.x} {args.y}\n')
            temporary.replace(root / "route-command.txt")
            print(json.dumps(dict(queued=item["sequence"],
                                  pause_at=state["vsync"] + args.frames)))
            return
        lines = [seed_text(root / "route-seed.keys")]
        for item in history:
            lines.append(f'{item["vsync"]} {item["buttons"]:x} {item["x"]} {item["y"]}\n')
            lines.append(f'{item["vsync"] + item["frames"]} 0 0 0\n')
        with args.output.open("x") as out:
            out.writelines(lines)
        print(f"Exported {len(history)} completed commands; replay with route disabled.")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"route: {error}\n")


if __name__ == "__main__":
    main()
