#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Unit tests for the perf gate judge."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('frame_gate', Path(__file__).resolve().parents[1] / 'tools/frame_gate.py')
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)
R = 8333333


def write(path, ks, e=None, header=None, counts=None, start=1000):
    if header is None:
        header = '# fifo=1 refresh_ns=8333333 resolution=1 dlss_render_size=0 fps_limit=game vsync=1'
    if e is None:
        e = [1] * (len(ks) + 1)
    if counts is None:
        counts = [(0, 0)] * ((len(ks) + 1) // 600)
    lines = [header]
    t = start
    for i in range(len(ks) + 1):
        lines.append('%d %d' % (t, e[i]))
        if (i + 1) % 600 == 0 and (i + 1) // 600 <= len(counts):
            d, u = counts[(i + 1) // 600 - 1]
            lines.append('# dropped=%d unwatched=%d' % (d, u))
        if i < len(ks):
            t += ks[i] * R
    path.write_text('\n'.join(lines) + '\n')


class FrameGate(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_run_60(self):
        p = self.root / 'run.log'
        write(p, [2] * 1999)
        res = gate.judge([p], '60', warmup_s=0, frames=2000)
        self.assertEqual(res['verdict'], 'PASS')
        self.assertEqual(res['p99_k'], 2)
        self.assertEqual(res['p999_k'], 2)

    def test_run_unlocked(self):
        p = self.root / 'run.log'
        write(p, [1] * 1999)
        res = gate.judge([p], 'unlocked', warmup_s=0, frames=2000)
        self.assertEqual(res['verdict'], 'PASS')
        self.assertAlmostEqual(res['mean_fps'], 120.0, delta=1.0)

    def test_p999_only(self):
        p = self.root / 'run.log'
        write(p, [2] * 1996 + [4] * 3)
        res = gate.judge([p], '60', warmup_s=0, frames=2000)
        self.assertEqual(res['verdict'], 'FAIL')
        self.assertEqual(res['p99_k'], 2)
        self.assertEqual(res['p999_k'], 4)
        self.assertTrue(any('p999_k' in r for r in res['reasons']))

    def test_give_up(self):
        p = self.root / 'run.log'
        e = [1] * 50
        e[25] = 2
        write(p, [2] * 49, e=e)
        res = gate.judge([p], '60', warmup_s=0, frames=50)
        self.assertEqual(res['verdict'], 'FAIL')
        self.assertTrue(any('give_ups' in r for r in res['reasons']))

    def test_inexact_counts(self):
        p = self.root / 'run.log'
        e = [1] * 50
        e[25] = 0
        write(p, [2] * 49, e=e)
        res = gate.judge([p], '60', warmup_s=0, frames=50)
        self.assertEqual(res['verdict'], 'PASS')
        self.assertEqual(res['p99_k'], 2)
        self.assertEqual(res['inexact'], 1)

    def test_warmup_cut(self):
        p = self.root / 'run.log'
        write(p, [2] * 99)
        res = gate.judge([p], '60', warmup_s=1, frames=30)
        self.assertEqual(res['frames'], 39)

    def test_extra_samples(self):
        p = self.root / 'run.log'
        write(p, [2] * 1999, counts=[(5, 100), (5, 105), (5, 110)])
        res = gate.judge([p], '60', warmup_s=11, frames=1300)
        self.assertEqual(res['extra'], 5)

    def test_pool_no_gap(self):
        a = self.root / 'a.log'
        b = self.root / 'b.log'
        write(a, [2] * 9)
        write(b, [2] * 9, start=1000 + 60 * 10**9)
        res = gate.judge([a, b], '60', warmup_s=0, frames=10)
        self.assertEqual(res['verdict'], 'PASS')
        self.assertEqual(res['p999_k'], 2)

    def test_column_30(self):
        p4 = self.root / 'four.log'
        p6 = self.root / 'six.log'
        write(p4, [4] * 9)
        write(p6, [6] * 9)
        r4 = gate.judge([p4], '30', warmup_s=0, frames=10)
        r6 = gate.judge([p6], '30', warmup_s=0, frames=10)
        self.assertEqual(r4['verdict'], 'PASS')
        self.assertEqual(r6['verdict'], 'FAIL')

    def test_refused(self):
        paths = []
        p = self.root / 'res.log'
        write(p, [2] * 9, header='# fifo=1 refresh_ns=8333333 resolution=2 dlss_render_size=0 fps_limit=game vsync=1')
        paths.append(p)
        p = self.root / 'refresh.log'
        write(p, [2] * 9, header='# fifo=1 refresh_ns=16666667 resolution=1 dlss_render_size=0 fps_limit=game vsync=1')
        paths.append(p)
        p = self.root / 'fifo.log'
        write(p, [2] * 9, header='# fifo=0 refresh_ns=8333333 resolution=1 dlss_render_size=0 fps_limit=game vsync=1')
        paths.append(p)
        p = self.root / 'short.log'
        write(p, [2] * 4)
        paths.append(p)
        p = self.root / 'empty.log'
        p.write_text('')
        paths.append(p)
        for path in paths:
            res = gate.judge([path], '60', warmup_s=0, frames=10)
            self.assertEqual(res['verdict'], 'REFUSED')

    def test_pool_one_run_fails(self):
        good = self.root / 'good.log'
        bad = self.root / 'bad.log'
        write(good, [2] * 1499)
        write(bad, [2] * 8 + [4])
        res = gate.judge([good, bad], '60', warmup_s=0, frames=10)
        self.assertEqual(res['verdict'], 'FAIL')

    def test_main_codes_and_json(self):
        p = self.root / 'pass.log'
        write(p, [2] * 9)
        self.assertEqual(gate.main(['--column', '60', '--warmup-s', '0', '--frames', '10', str(p)]), 0)
        q = self.root / 'fail.log'
        write(q, [4] * 9)
        self.assertEqual(gate.main(['--column', '60', '--warmup-s', '0', '--frames', '10', str(q)]), 1)
        r = self.root / 'refused.log'
        r.write_text('')
        self.assertEqual(gate.main(['--column', '60', '--warmup-s', '0', '--frames', '10', str(r)]), 2)
        j = self.root / 'out.json'
        gate.main(['--column', '60', '--warmup-s', '0', '--frames', '10', '--json', str(j), str(p)])
        data = json.loads(j.read_text())
        self.assertEqual(data['verdict'], 'PASS')


if __name__ == '__main__':
    unittest.main()
