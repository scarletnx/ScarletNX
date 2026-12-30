#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Judge of the perf gate: parses runtime frame_log files and checks frame pacing.

Reads each run's frame_log, computes frame intervals, and enforces the fps and worst-case frame limits of the selected column.
"""

import argparse
import json
import sys


def parse(path):
    header = None
    recs = []
    counts = []
    n = 0
    with open(path, 'r', encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if line.startswith('# fifo='):
                parts = line.split()
                hdr = {}
                for part in parts[1:]:
                    key, _, val = part.partition('=')
                    hdr[key] = val
                header = hdr
            elif line.startswith('# dropped='):
                parts = line.split()
                cnt = {}
                for part in parts[1:]:
                    key, _, val = part.partition('=')
                    cnt[key] = val
                counts.append((n, int(cnt['dropped']), int(cnt['unwatched'])))
            else:
                t_s, e_s = line.split()
                recs.append((int(t_s), int(e_s)))
                n += 1
    return {'header': header, 'recs': recs, 'counts': counts}


def judge(paths, column, warmup_s=120, frames=12500):
    limits = {'unlocked': (90.0, 121.0, 2),
              '60': (59.4, None, 2),
              '30': (29.7, None, 5)}
    lo, hi, klimit = limits[column]

    runs = []
    pool_k = []
    pool_kept = 0
    pool_span = 0.0
    pool_inexact = 0
    pool_giveups = 0
    pool_extra = 0
    pool_frames = 0
    pool_over = 0
    worst_all = []
    result_reasons = []
    pool_reasons = []
    any_refused = False
    any_fail = False

    for path in paths:
        data = parse(path)
        hdr = data['header']
        recs = data['recs']
        counts = data['counts']
        reasons = []

        if hdr is None:
            reasons.append('no header')
        if not recs:
            reasons.append('no frames')

        if reasons:
            runs.append({'file': str(path), 'verdict': 'REFUSED', 'reasons': reasons,
                         'frames': 0, 'mean_fps': None, 'p99_k': None,
                         'p999_k': None, 'over': 0, 'inexact': 0,
                         'give_ups': 0, 'extra': 0})
            any_refused = True
            for r in reasons:
                result_reasons.append('%s: %s' % (path, r))
            continue

        refresh_ns = int(hdr.get('refresh_ns', '0'))
        if hdr.get('resolution') != '1':
            reasons.append('resolution=' + hdr.get('resolution', ''))
        if not (8100000 <= refresh_ns <= 8600000):
            reasons.append('refresh_ns=' + str(refresh_ns))
        if hdr.get('fifo') != '1':
            reasons.append('not FIFO')

        if reasons:
            runs.append({'file': str(path), 'verdict': 'REFUSED', 'reasons': reasons,
                         'frames': 0, 'mean_fps': None, 'p99_k': None,
                         'p999_k': None, 'over': 0, 'inexact': 0,
                         'give_ups': 0, 'extra': 0})
            any_refused = True
            for r in reasons:
                result_reasons.append('%s: %s' % (path, r))
            continue

        t0 = recs[0][0]
        kept = [(t, e) for t, e in recs if t - t0 >= warmup_s * 1e9]
        if len(kept) < frames:
            reasons.append('%d frames after the warmup, %d needed' % (len(kept), frames))
            runs.append({'file': str(path), 'verdict': 'REFUSED', 'reasons': reasons,
                         'frames': 0, 'mean_fps': None, 'p99_k': None,
                         'p999_k': None, 'over': 0, 'inexact': 0,
                         'give_ups': 0, 'extra': 0})
            any_refused = True
            for r in reasons:
                result_reasons.append('%s: %s' % (path, r))
            continue

        R = refresh_ns
        ks = []
        prev_t = kept[0][0]
        for t, e in kept[1:]:
            k = (t - prev_t + R // 2) // R
            ks.append(k)
            prev_t = t

        give_ups = sum(1 for t, e in kept if e == 2)
        inexact = sum(1 for t, e in kept if e == 0)

        first_idx = recs.index(kept[0])
        first_count = None
        for cnt in counts:
            if cnt[0] >= first_idx:
                first_count = cnt
                break
        if first_count is not None:
            extra = (counts[-1][1] - first_count[1]) + (counts[-1][2] - first_count[2])
        else:
            extra = 0

        t_first = kept[0][0]
        t_last = kept[-1][0]
        span = (t_last - t_first) / 1e9
        mean_fps = (len(kept) - 1) / span

        all_k = ks + [99] * extra
        sorted_k = sorted(all_k)
        p99_k = sorted_k[len(sorted_k) - 1 - len(sorted_k) // 100]
        p999_k = sorted_k[len(sorted_k) - 1 - len(sorted_k) // 1000]
        over = sum(1 for k in all_k if k > klimit)

        if mean_fps < lo:
            reasons.append('mean_fps={} < {}'.format(mean_fps, lo))
        if hi is not None and mean_fps > hi:
            reasons.append('mean_fps={} > {}'.format(mean_fps, hi))
        if p99_k > klimit:
            reasons.append('p99_k={} > {}'.format(p99_k, klimit))
        if p999_k > klimit:
            reasons.append('p999_k={} > {}'.format(p999_k, klimit))
        if give_ups > 0:
            reasons.append('give_ups={} > 0'.format(give_ups))

        verdict = 'FAIL' if reasons else 'PASS'
        if reasons:
            any_fail = True
            for r in reasons:
                result_reasons.append('%s: %s' % (path, r))

        runs.append({'file': str(path), 'verdict': verdict, 'reasons': reasons,
                     'frames': len(kept), 'mean_fps': mean_fps,
                     'p99_k': p99_k, 'p999_k': p999_k, 'over': over,
                     'inexact': inexact, 'give_ups': give_ups, 'extra': extra})

        pool_k.extend(all_k)
        pool_kept += len(kept) - 1
        pool_span += span
        pool_inexact += inexact
        pool_giveups += give_ups
        pool_extra += extra
        pool_frames += len(kept)
        pool_over += over

        for k, t_pair in zip(ks, kept[1:]):
            worst_all.append((k, path, (t_pair[0] - t0) / 1e9))
        for _ in range(extra):
            worst_all.append((99, path, (t_last - t0) / 1e9))

    pool_mean = pool_kept / pool_span if pool_span > 0 else 0.0
    pool_sorted = sorted(pool_k)
    if pool_sorted:
        pool_p99 = pool_sorted[len(pool_sorted) - 1 - len(pool_sorted) // 100]
        pool_p999 = pool_sorted[len(pool_sorted) - 1 - len(pool_sorted) // 1000]
    else:
        pool_p99 = 0
        pool_p999 = 0

    if pool_mean < lo:
        pool_reasons.append('pool mean_fps={} < {}'.format(pool_mean, lo))
    if hi is not None and pool_mean > hi:
        pool_reasons.append('pool mean_fps={} > {}'.format(pool_mean, hi))
    if pool_p99 > klimit:
        pool_reasons.append('pool p99_k={} > {}'.format(pool_p99, klimit))
    if pool_p999 > klimit:
        pool_reasons.append('pool p999_k={} > {}'.format(pool_p999, klimit))
    if pool_giveups > 0:
        pool_reasons.append('pool give_ups={} > 0'.format(pool_giveups))
    if pool_reasons:
        any_fail = True
        result_reasons.extend(pool_reasons)

    if any_refused:
        verdict = 'REFUSED'
    elif any_fail:
        verdict = 'FAIL'
    else:
        verdict = 'PASS'

    worst = [{'k': k, 'file': str(file), 's': s}
             for k, file, s in sorted(worst_all, key=lambda x: x[0], reverse=True)[:10]]

    return {'column': column, 'verdict': verdict, 'reasons': result_reasons,
            'frames': pool_frames, 'mean_fps': pool_mean, 'p99_k': pool_p99,
            'p999_k': pool_p999, 'over': pool_over, 'inexact': pool_inexact,
            'give_ups': pool_giveups, 'extra': pool_extra, 'runs': runs,
            'worst': worst}


def main(argv):
    parser = argparse.ArgumentParser(description='Judge of the perf gate.')
    parser.add_argument('--column', required=True, choices=['unlocked', '60', '30'])
    parser.add_argument('--warmup-s', type=int, default=120)
    parser.add_argument('--frames', type=int, default=12500)
    parser.add_argument('--json', default=None)
    parser.add_argument('files', nargs='+')
    args = parser.parse_args(argv)

    result = judge(args.files, args.column, warmup_s=args.warmup_s, frames=args.frames)

    if args.json:
        with open(args.json, 'w', encoding='utf-8') as f:
            json.dump(result, f, indent=1)

    verdict = result['verdict']
    reasons = result['reasons']
    if reasons:
        print('frame_gate: {}: {}'.format(verdict, '; '.join(reasons)))
    else:
        print('frame_gate: {}'.format(verdict))

    if verdict == 'PASS':
        return 0
    if verdict == 'FAIL':
        return 1
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
