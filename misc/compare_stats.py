#!/usr/bin/env python3
"""Compare Ninja -d stats from two local revisions on a configured build.

Example: python3 misc/compare_stats.py HEAD^ HEAD /path/to/chromium/src/out/Release chrome

Both revisions are built in temporary checkouts with CMake. Use trusted
revisions and a disposable build directory: Ninja runs real build commands.
Each binary gets a warm-up run, so an up-to-date tree measures no-op builds.
For rebuilds, pass --prepare /absolute/path/to/script to restore the same
work before each run, e.g. by touching a source file. It runs in the build
directory. The table shows per-column medians for counts, average microseconds and total milliseconds.
A dash means the metric was absent from at least one run on that side.
"""

import argparse
from pathlib import Path
from statistics import median
import shutil
import subprocess
import sys
import tempfile


def build(revision, directory):
    repo = Path(__file__).resolve().parents[1]
    commit = subprocess.check_output(
        ['git', 'rev-parse', '--verify', '--end-of-options', revision + '^{commit}'],
        cwd=repo, text=True).strip()
    print(f'Building {revision} ({commit})', flush=True)
    subprocess.check_call(['git', 'clone', '-q', '--shared', '--no-checkout',
                           repo, directory])
    subprocess.check_call(['git', 'checkout', '-q', '--detach', commit],
                          cwd=directory)
    out = directory / 'build'
    subprocess.check_call(['cmake', '-S', directory, '-B', out,
                           '-DBUILD_TESTING=OFF', '-DCMAKE_BUILD_TYPE=Release',
                           f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={out}'])
    subprocess.check_call(['cmake', '--build', out, '--config', 'Release',
                           '--target', 'ninja'])
    return out / ('ninja.exe' if sys.platform == 'win32' else 'ninja')


def parse_stats(lines):
    stats = {}
    in_table = False
    for line in lines:
        if line.split() == ['metric', 'count', 'avg', '(us)', 'total', '(ms)']:
            in_table = True
            stats.clear()
        elif in_table and not line.strip():
            in_table = False
        elif in_table:
            name, count, avg, total = line.rsplit(None, 3)
            stats[name] = (int(count), float(avg), float(total))
    if not stats:
        raise ValueError('No Ninja metrics found')
    return stats


def sample(binary, directory, targets, prepare):
    if prepare:
        subprocess.check_call([prepare], cwd=directory)
    cmd = [binary, '-d', 'stats'] + targets
    # Keep large build logs out of memory, but show them on failure.
    with tempfile.TemporaryFile(mode='w+', errors='replace') as output:
        result = subprocess.run(cmd, cwd=directory, stdout=output)
        output.seek(0)
        if result.returncode:
            shutil.copyfileobj(output, sys.stderr)
            result.check_returncode()
        return parse_stats(output)


def measure(binaries, directory, targets, repeat, prepare):
    runs = [[], []]
    for binary in binaries:
        sample(binary, directory, targets, prepare)
    for i in range(repeat):
        for j in ((0, 1) if i % 2 == 0 else (1, 0)):
            runs[j].append(sample(binaries[j], directory, targets, prepare))
    return runs


def summarize(runs, name):
    if any(name not in run for run in runs):
        return None, None, None
    return tuple(median(column) for column in zip(*(run[name] for run in runs)))


def report(before, after):
    names = sorted(set().union(*before, *after))
    width = max(6, max(map(len, names)))
    fmt = '{:<%d}' % width + ' {:>10}' * 7
    yield fmt.format('metric', 'old count', 'new count', 'old us', 'new us',
                     'old ms', 'new ms', 'delta ms')
    for name in names:
        old = summarize(before, name)
        new = summarize(after, name)
        delta = '-'
        if old[2] is not None and new[2] is not None:
            delta = f'{new[2] - old[2]:+.1f}'
        fields = []
        for spec, pair in zip(('', '.1f', '.1f'), zip(old, new)):
            fields.extend('-' if x is None else format(x, spec) for x in pair)
        yield fmt.format(name, *fields, delta)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('before')
    parser.add_argument('after')
    parser.add_argument('directory', type=Path)
    parser.add_argument('targets', nargs='*')
    parser.add_argument('--repeat', type=int, default=5)
    parser.add_argument('--prepare')
    args = parser.parse_args()
    if args.repeat < 1 or not (args.directory / 'build.ninja').is_file():
        parser.error('need a positive repeat count and a configured Ninja build')
    with tempfile.TemporaryDirectory() as tmp:
        binaries = [build(rev, Path(tmp).resolve() / side)
                    for side, rev in [('old', args.before), ('new', args.after)]]
        runs = measure(binaries, args.directory, args.targets, args.repeat, args.prepare)
        for line in report(*runs):
            print(line)


if __name__ == '__main__':
    main()
