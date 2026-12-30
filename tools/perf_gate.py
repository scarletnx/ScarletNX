#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
'''Runs one game route N times with a window and the display clock, after a first
run that fills the shader cache, and judges the frame_log files with frame_gate.
'''
import argparse
import math
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_nvn_game as bench
import frame_gate


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--game', required=True, type=Path)
    parser.add_argument('--runtime', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--column', required=True, choices=('unlocked', '60', '30'))
    parser.add_argument('--fps-limit', default='game')
    parser.add_argument('--step', default='')
    parser.add_argument('--script', default='')
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--setting', action='append', default=[], metavar='KEY=VALUE')
    parser.add_argument('--runs', type=int, default=8)
    parser.add_argument('--warmup-s', type=int, default=120)
    parser.add_argument('--frames', type=int, default=12500)
    parser.add_argument('--seconds', type=int)
    parser.add_argument('--timeout', type=int)
    parser.add_argument('--user-data', type=Path)
    parser.add_argument('--keys', type=Path)
    parser.add_argument('--title-keys', type=Path)
    args = parser.parse_args(argv)
    output = args.out.resolve()
    report = {}
    try:
        runtime = args.runtime.resolve(strict=True)
        if not runtime.is_file() or not os.access(runtime, os.X_OK):
            raise ValueError('--runtime must be an executable file')
        min_fps = {'unlocked': 90, '60': 59.4, '30': 29.7}[args.column]
        seconds = args.seconds if args.seconds is not None else (
            args.warmup_s + math.ceil(args.frames / min_fps) + 10)
        timeout = args.timeout if args.timeout is not None else 2 * seconds + 300

        module = bench.find_game(args.game)
        abi_file = module.parent / (module.parent.name + '.abi')
        game_abi = None
        if abi_file.is_file():
            lines = abi_file.read_text().splitlines()
            if lines:
                game_abi = lines[0].strip()
        cpu_h = Path(__file__).resolve().parent.parent / 'src/common/cpu/aarch64/cpu.h'
        runtime_abi = None
        if cpu_h.is_file():
            for line in cpu_h.read_text().splitlines():
                if line.strip().startswith('#define SNX_ABI '):
                    runtime_abi = line.strip().split()[-1]
                    break
        if not abi_file.is_file() or game_abi != runtime_abi:
            print(f'perf_gate: the game\'s code is ABI {game_abi} and the runtime is ABI '
                  f'{runtime_abi}: recompile the game', file=sys.stderr)
            return 2

        user_data = (args.user_data or bench.user_data_default()).resolve()
        bench.validate_destination(module, output, user_data)
        output.mkdir(parents=True, exist_ok=False)
        output.chmod(0o700)
        seed, relative, evidence = bench.snapshot(module, output, user_data,
                                                  {'prod.keys': args.keys, 'title.keys': args.title_keys})
        relative = Path(module.parent.name) / relative

        replay = args.replay.read_text() if args.replay else ''
        if args.replay and args.script:
            raise ValueError('--replay and --script cannot be used together')
        for value in args.setting:
            if '=' not in value or value.startswith('='):
                raise ValueError(f'--setting needs KEY=VALUE, not {value}')
        runs = []
        report['runs'] = runs
        for name in ['prime'] + [f'run{i}' for i in range(1, args.runs + 1)]:
            run = output / name
            run.mkdir()
            private_module, config = bench.prepare_run(seed, relative, run, replay)
            if name != 'prime':
                shutil.copytree(output / 'prime' / '.scarletnx' / 'cache',
                                run / '.scarletnx' / 'cache', dirs_exist_ok=True)
                shutil.copytree(output / 'prime' / 'driver-cache',
                                run / 'driver-cache', dirs_exist_ok=True)
            command = [str(runtime), f'--game={private_module}', f'--seconds={seconds}',
                       '--input-record=0',
                       '--resolution=1', '--dlss-render-size=0', '--vsync=1',
                       '--frame-pacing=1', f'--fps-limit={args.fps_limit}',
                       f'--frame-log={run / "frames.txt"}']
            if args.replay:
                command.append('--input-replay=9')
            for value in args.setting:
                command.append(f'--{value}')
            if args.script:
                command.append(f'--script={args.script}')
            if sys.platform == 'darwin':
                command.append('--vulkan-driver=moltenvk')
            prod_keys = run / '.scarletnx' / 'prod.keys'
            if prod_keys.is_file():
                command.append(f'--keys={prod_keys}')
            title_keys = run / '.scarletnx' / 'title.keys'
            if title_keys.is_file():
                command.append(f'--title-keys={title_keys}')
            code, elapsed = bench.run_process(command, run, timeout)
            if code != 0 or not (run / 'frames.txt').is_file():
                runs.append({'name': name, 'command': command, 'returncode': code,
                             'elapsed_ns': elapsed})
                report['reason'] = f'{name} failed: returncode={code}, frames missing'
                bench.save_json(output / 'results.json', report)
                return 2
            row = {'name': name, 'command': command, 'returncode': code, 'elapsed_ns': elapsed,
                   'module_sha256': bench.sha256(private_module),
                   'settings_sha256': bench.hashes_under(config)}
            runs.append(row)
            print(f'perf_gate: {name}: {elapsed / 1e9:.1f} s')

        result = frame_gate.judge([output / f'run{i}' / 'frames.txt'
                                   for i in range(1, args.runs + 1)],
                                  args.column, warmup_s=args.warmup_s, frames=args.frames)
        prime_result = frame_gate.judge([output / 'prime' / 'frames.txt'], args.column,
                                        warmup_s=0, frames=2)
        prime = {'p999_k': prime_result['p999_k'], 'mean_fps': prime_result['mean_fps']}
        report = {'runtime': str(runtime), 'runtime_sha256': bench.sha256(runtime),
                  'game': str(args.game), 'step': args.step, 'column': args.column,
                  'fps_limit': args.fps_limit, 'script': args.script, 'replay': str(args.replay) if args.replay else None,
                  'settings': args.setting,
                  'seconds': seconds,
                  'warmup_s': args.warmup_s, 'frames': args.frames, 'runs': runs,
                  'snapshot': evidence, 'prime': prime, 'verdict': result}
        bench.save_json(output / 'results.json', report)
        print(f'perf_gate: {result["verdict"]}')
        for reason in result.get('reasons', []):
            print(reason)
        return {'PASS': 0, 'FAIL': 1, 'REFUSED': 2}.get(result['verdict'], 2)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'perf_gate: rejected: {error}', file=sys.stderr)
        if output.exists():
            report['rejected'] = str(error)
            bench.save_json(output / 'results.json', report)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
