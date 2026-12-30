#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
'''Tests the performance gate and the warm cache it primes.'''
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('perf_gate', Path(__file__).resolve().parents[1] / 'tools/perf_gate.py')
gate = importlib.util.module_from_spec(spec); spec.loader.exec_module(gate)


class PerfGateTest(unittest.TestCase):
    def fixture(self, abi=None, failure='', replay=''):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        source = root / 'source' / '.scarletnx'
        game = source / 'recompiled' / '0100000000000000'
        game.mkdir(parents=True)
        module = game / '0100000000000000_0100000000000800v65536_code.so'
        module.write_bytes(b'compiled update module')
        abi_file = game / '0100000000000000.abi'
        if abi is None:
            cpu_h = Path(__file__).resolve().parents[1] / 'src/common/cpu/aarch64/cpu.h'
            for line in cpu_h.read_text().splitlines():
                if line.startswith('#define SNX_ABI '):
                    abi = line.split()[-1]
                    break
        abi_file.write_text(f'{abi}\n')
        runtime = root / 'fake-runtime'
        runtime.write_text(f'''#!{sys.executable}
import pathlib
import sys
args = dict(a[2:].split('=', 1) for a in sys.argv[1:] if a.startswith('--') and '=' in a)
module = pathlib.Path(args['game'])
app = next(p for p in module.parents if p.name == '.scarletnx')
frame_log = pathlib.Path(args['frame-log'])
primed = app / 'cache' / 'primed'
warm = primed.exists()
with open({str(root / 'ran')!r}, 'a') as marker:
    marker.write(('warm' if warm else 'cold') + ' ' + frame_log.parent.name + '\\n')
if not warm:
    primed.parent.mkdir(parents=True, exist_ok=True)
    primed.write_text('primed\\n')
if frame_log.parent.name in ('run1', 'run2') and not warm:
    sys.exit(3)
for arg in sys.argv[1:]:
    assert not arg.startswith('--script')
    if arg.startswith('--swkbd_text='):
        assert arg == '--swkbd_text=Tester'
assert '--vsync=1' in sys.argv[1:]
assert '--frame-pacing=1' in sys.argv[1:]
if '--input-replay=9' in sys.argv:
    replay_file = module.parent / 'tas' / (module.name[:-8] + '.9.snxtas')
    assert replay_file.exists()
    assert replay_file.read_text() == {replay!r}
if {failure!r} == 'crash':
    sys.exit(1)
t = 1000
with open(frame_log, 'w') as log:
    log.write('# fifo=1 refresh_ns=8333333 resolution=1 dlss_render_size=0 fps_limit=game vsync=1\\n')
    for i in range(200):
        log.write(f'{{t}} 1\\n')
        if {failure!r} == 'slow' and 100 <= i <= 102:
            t += 10 * 8333333
        else:
            t += 2 * 8333333
''')
        runtime.chmod(0o755)
        self.root = root
        self.source = source
        self.module = module
        self.runtime = runtime

    def invoke(self, runtime, out, abi_root, extra=()):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return gate.main(['--game', str(self.module), '--runtime', str(runtime),
                              '--out', str(out), '--column', '60', '--runs', '2',
                              '--warmup-s', '0', '--frames', '100', '--seconds', '5',
                              '--timeout', '30', '--user-data', str(self.source)] + list(extra))

    def test_pass(self):
        self.fixture()
        out = self.root / 'out'
        self.assertEqual(0, self.invoke(self.runtime, out, self.source))
        report = json.loads((out / 'results.json').read_text())
        self.assertEqual('PASS', report['verdict']['verdict'])
        self.assertEqual(['prime', 'run1', 'run2'], [run['name'] for run in report['runs']])
        self.assertTrue((out / 'run2' / '.scarletnx' / 'cache' / 'primed').exists())

    def test_slow(self):
        self.fixture(failure='slow')
        out = self.root / 'out'
        self.assertEqual(1, self.invoke(self.runtime, out, self.source))
        report = json.loads((out / 'results.json').read_text())
        self.assertEqual('FAIL', report['verdict']['verdict'])

    def test_crash(self):
        self.fixture(failure='crash')
        out = self.root / 'out'
        self.assertEqual(2, self.invoke(self.runtime, out, self.source))
        report = json.loads((out / 'results.json').read_text())
        self.assertTrue(report['reason'].startswith('prime failed'))

    def test_wrong_abi(self):
        self.fixture(abi='0')
        out = self.root / 'out'
        self.assertEqual(2, self.invoke(self.runtime, out, self.source))
        self.assertFalse((self.root / 'ran').exists())

    def test_replay(self):
        replay_text = '10:1:0,0,0,0\n20:0:0,0,0,0\n'
        self.fixture(replay=replay_text)
        replay = self.root / 'route.snxtas'
        replay.write_text(replay_text)
        out = self.root / 'out'
        self.assertEqual(0, self.invoke(self.runtime, out, self.source,
                                        extra=('--replay', str(replay))))
        report = json.loads((out / 'results.json').read_text())
        self.assertEqual(str(replay), report['replay'])

    def test_replay_and_script(self):
        replay_text = '10:1:0,0,0,0\n20:0:0,0,0,0\n'
        self.fixture(replay=replay_text)
        replay = self.root / 'route.snxtas'
        replay.write_text(replay_text)
        out = self.root / 'out'
        self.assertEqual(2, self.invoke(self.runtime, out, self.source,
                                        extra=('--replay', str(replay), '--script', '1000:1')))

    def test_setting(self):
        self.fixture()
        out = self.root / 'out'
        self.assertEqual(0, self.invoke(self.runtime, out, self.source,
                                        extra=('--setting', 'swkbd_text=Tester')))
        report = json.loads((out / 'results.json').read_text())
        self.assertEqual(['swkbd_text=Tester'], report['settings'])

    def test_bad_setting(self):
        self.fixture()
        out = self.root / 'out'
        self.assertEqual(2, self.invoke(self.runtime, out, self.source,
                                        extra=('--setting', 'swkbd_text')))


if __name__ == '__main__':
    unittest.main()
