#!/usr/bin/env python3
"""Summarize complete frame blocks in one or more run directories."""
import argparse
from pathlib import Path
import re
from statistics import mean


def read_blocks(path, pattern, window, visibility=None):
    with path.open(encoding="utf-8", errors="replace") as log:
        for line in log:
            if visibility is not None:
                if line.startswith(f"wsd: window {window} not shown by macOS"):
                    visibility["hidden"] = True
                elif line.startswith(f"wsd: window {window} shown by macOS"):
                    visibility["last_hide"] = visibility["complete"]
                    visibility["hidden"] = False
            match = pattern.search(line)
            if match and int(match["window"]) == window:
                if visibility is not None:
                    visibility["complete"] += 1
                yield match


def report(path, n, window):
    shown = re.compile(
        r"wsd: window (?P<window>\d+) overlay: 120 frames shown, "
        r"present interval avg (?P<ms>[0-9.]+) min [0-9.]+ max (?P<worst>[0-9.]+) ms, "
        r"latency submit->shown (?P<latency>[0-9.]+) ms"
    )
    submitted = re.compile(
        r"neptune unixlib wsi .*?presents .*?last 60: interval avg (?P<ms>[0-9.]+) ms, "
        r"fence wait avg (?P<fence>[0-9.]+) ms, pacing wait avg (?P<pacing>[0-9.]+) ms, "
        r".*?window (?P<window>\d+)"
    )
    visibility = dict(hidden=False, complete=0, last_hide=-1)
    blocks = list(read_blocks(path / "wsd.log", shown, window, visibility))[-n:]
    if len(blocks) < n:
        raise ValueError(f"{path} has {len(blocks)} complete display blocks, need {n}")
    # Every block has 120 frames. Average intervals before converting to FPS.
    # Keep stalls, loading and occlusion in the selected range.
    ms = mean(float(b["ms"]) for b in blocks)
    worst = max(float(b["worst"]) for b in blocks)
    latency = mean(float(b["latency"]) for b in blocks)
    print(f"{path} (window {window})")
    print(f"  wsd      {120*n:6d} shown   {1000/ms:.2f} FPS  {ms:.3f} ms/frame  "
          f"max {worst:.3f} ms  submit-to-display {latency:.3f} ms")
    if visibility["complete"] - n <= visibility["last_hide"] < visibility["complete"]:
        print("  Display sample includes a period when macOS hid the window.")
    if visibility["hidden"]:
        print("  Window hidden at log end. Display and submission samples end at different times.")
    # The logs are independent. A submitted frame need not be displayed.
    if (path / "guest.log").exists():
        sends = list(read_blocks(path / "guest.log", submitted, window))[-2*n:]
        if sends:
            avg, fence, pacing = (mean(float(b[k]) for b in sends) for k in ("ms", "fence", "pacing"))
            print(f"  Neptune  {60*len(sends):6d} submits {1000/avg:.2f} FPS  {avg:.3f} ms/frame  "
                  f"fence {fence:.3f} ms  pacing {pacing:.3f} ms")
    return ms


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directories", type=Path, nargs="*", default=[Path("build/vrchat-logs")])
    parser.add_argument("--blocks", type=int, default=30, help="last N groups of 120 displayed frames")
    parser.add_argument("--window", type=int, default=1, help="wsd window ID")
    args = parser.parse_args()
    if args.blocks < 1:
        parser.error("--blocks must be positive")
    try:
        times = [report(d, args.blocks, args.window) for d in args.directories]
    except (OSError, ValueError, ZeroDivisionError) as exc:
        parser.error(str(exc))
    if len(times) == 2:
        print(f"Display FPS change {(times[0]/times[1]-1)*100:+.1f}%  "
              f"mean interval change {(times[1]/times[0]-1)*100:+.1f}%")


if __name__ == "__main__":
    main()
