#!/usr/bin/env python
"""Summarize timestamped +frametime logs without launching or controlling Wine.

Input lines start with elapsed seconds, e.g. from:
  perl -MTime::HiRes=time -ne 'BEGIN {$|=1; $t0=time} printf "%.6f %s", time-$t0, $_'

These are WineD3D present intervals, not measured display scanout. Select a
known gameplay segment after warmup; this tool cannot identify scene contents.
"""
from __future__ import division, print_function

import argparse
import io
import json
import math
import re
import sys


FRAME = re.compile(r'^([0-9]+(?:\.[0-9]+)?)\s+.*trace:frametime:'
                   r'.*Frame duration ([0-9]+)\s')


def read_frames(path):
    frames = []
    previous = None
    with io.open(path, 'r', encoding='utf-8', errors='replace') as stream:
        for number, line in enumerate(stream, 1):
            match = FRAME.match(line)
            if not match:
                continue
            end = float(match.group(1))
            duration = int(match.group(2)) / 1000000.0
            if previous is not None and end < previous:
                raise ValueError('frame timestamp moved backwards at line %d' % number)
            previous = end
            frames.append((end, duration))
    if not frames:
        raise ValueError('no timestamped +frametime records found')
    return frames


def percentile(values, fraction):
    return values[max(0, int(math.ceil(len(values) * fraction)) - 1)]


def summarize(frames, start, duration, target_fps):
    end = start + duration
    # Records outside BOTH boundaries are necessary: a process that exits or
    # hangs early must not get a good FPS score from its shorter active period.
    covered = frames[0][0] <= start and frames[-1][0] >= end
    selected = sorted(dt * 1000.0 for timestamp, dt in frames
                      if start <= timestamp < end)
    # A stall that ends beyond the window still belongs in the report. Its
    # start is estimated using the native duration and host receipt timestamp.
    overlapping = [dt * 1000.0 for timestamp, dt in frames
                   if timestamp >= start and timestamp - dt < end]
    result = {
        'from_seconds': start,
        'to_seconds': end,
        'complete_window': covered,
        'present_count': len(selected),
        'presents_per_second': len(selected) / duration if covered else None,
        'median_ms': None,
        'p99_ms': None,
        'max_ms': None,
        'max_overlapping_interval_ms': max(overlapping) if overlapping else None,
        'intervals_over_budget': sum(value > 1000.0 / target_fps for value in selected),
        'intervals_over_50ms': sum(value > 50.0 for value in selected),
        'intervals_over_100ms': sum(value > 100.0 for value in selected),
    }
    if selected:
        middle = len(selected) // 2
        result['median_ms'] = (selected[middle] if len(selected) % 2 else
                               (selected[middle - 1] + selected[middle]) / 2.0)
        result['p99_ms'] = percentile(selected, 0.99)
        result['max_ms'] = selected[-1]
    return result


def positive_number(value):
    number = float(value)
    if math.isnan(number) or math.isinf(number):
        raise argparse.ArgumentTypeError('must be finite')
    if number <= 0:
        raise argparse.ArgumentTypeError('must be greater than zero')
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('log')
    parser.add_argument('--start', type=float, required=True,
                        help='elapsed seconds at start of known gameplay, after warmup')
    parser.add_argument('--duration', type=positive_number, default=60.0)
    parser.add_argument('--windows', type=int, default=3)
    parser.add_argument('--target-fps', type=positive_number, default=60.0)
    args = parser.parse_args()
    if math.isnan(args.start) or math.isinf(args.start) or args.start < 0 or args.windows < 1:
        parser.error('start must be finite and nonnegative; windows must be positive')
    try:
        frames = read_frames(args.log)
    except (IOError, ValueError) as error:
        parser.exit(2, '%s\n' % error)
    windows = [summarize(frames, args.start + i * args.duration,
                         args.duration, args.target_fps) for i in range(args.windows)]
    print(json.dumps({
        'log': args.log,
        'measurement': 'WineD3D present intervals; timestamps are host log receipt times',
        'target_fps': args.target_fps,
        'first_frame_seconds': frames[0][0],
        'last_frame_seconds': frames[-1][0],
        'windows': windows,
    }, indent=2, sort_keys=True))
    return 0 if all(window['complete_window'] for window in windows) else 2


if __name__ == '__main__':
    sys.exit(main())
