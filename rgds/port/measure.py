"""Summarize RGDS_PROFILE traces from a single uninterrupted gameplay segment."""

import argparse
import math
from pathlib import Path
from statistics import mean


def summarize(path, warmup, detail=0):
    rows = [tuple(map(int, line.split())) for line in path.read_text().splitlines()]
    if len(rows) < 2 or any(len(row) != 8 for row in rows):
        raise ValueError("Expected at least two complete frame records")
    start = rows[0][0] + warmup * 1_000_000
    active = [row for row in rows if row[0] >= start]
    if len(active) < 2:
        raise ValueError("No complete frame intervals after warmup")
    intervals = [(b[0] - a[0], b) for a, b in zip(active, active[1:])]
    times = sorted(elapsed / 1000 for elapsed, _ in intervals)
    if times[0] <= 0:
        raise ValueError("Non-monotonic frame clock")
    slowest = times[-math.ceil(len(times) / 100):]
    print(f"{path.name}  {len(times)} frames  {sum(times)/1000:.2f} s")
    print(f"FPS {1000/mean(times):.2f}  1% low {1000/mean(slowest):.2f}")
    print(f"p50 {times[len(times)//2]:.2f} ms  p95 {times[math.ceil(len(times)*.95)-1]:.2f} ms"
          f"  p99 {times[math.ceil(len(times)*.99)-1]:.2f} ms  max {times[-1]:.2f} ms")
    print(f"Frames over 33.33 ms {sum(t > 1000/30 for t in times)} / {len(times)}")
    print(f"Frames over 35 ms {sum(t > 35 for t in times)} / {len(times)}")
    phases = ("logic", "animation", "encode", "submit", "wait", "readback", "pace+present")
    for name, samples in zip(phases, list(zip(*active[1:]))[1:]):
        print(f"{name:13} {mean(samples)/1000:6.2f} ms")
    if detail:
        print("\nSlowest intervals (seconds from first gameplay frame, durations in ms)")
        print(f"{'time':>8} {'frame':>8}" + "".join(f"{name:>14}" for name in phases))
        for elapsed, row in sorted(intervals, reverse=True)[:detail]:
            seconds = (row[0] - rows[0][0]) / 1_000_000
            durations = "".join(f"{value/1000:14.2f}" for value in row[1:])
            print(f"{seconds:8.3f} {elapsed/1000:8.2f}{durations}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("trace", type=Path)
    parser.add_argument("--warmup", type=float, default=5, help="Seconds to skip after entering gameplay")
    parser.add_argument("--slowest", type=int, default=0, help="Show phase timings for the N longest intervals")
    args = parser.parse_args()
    if args.slowest < 0:
        parser.error("--slowest must be nonnegative")
    summarize(args.trace, args.warmup, args.slowest)
