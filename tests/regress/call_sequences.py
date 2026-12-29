#!/usr/bin/env python3
"""Compares call_sequences on Linux and in the guest, seed by seed.

  call_sequences.py [options] WORLD FIRST-SEED SEEDS

Both programs are given as command lines: --native runs on this kernel and
--guest in the emulator. For each kind of difference the first seed that shows
it is made as short as it gets, by leaving out calls while the same difference
stays, and printed as a C program with the results of both. The call that
differed is then left out and the rest of the sequence compared, so one
difference does not hide the next.

  call_sequences.py --guest CMD --expected FILE

runs the seeds listed in FILE in the emulator alone and compares what they print
with the sum noted there, which is of what Linux printed. --record FILE writes
such a list of the seeds in which both kernels agreed.
"""
import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

LINE = re.compile(r'(\d+) ([A-E]) (.*) = ((?:-1 E|ok|sleeps|ends|stops|-?\d|SIG|0x|not mapped|pid\[|group|other|unknown| ).*|)$')


class Lane:
    """One of the two kernels, with a private place for each worker."""

    def __init__(self, command, workers):
        self.commands = [shlex.split(command.replace('{}', str(i))) for i in range(workers)]

    def run(self, worker, arguments, limit):
        command = self.commands[worker] + [str(a) for a in arguments]
        with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, start_new_session=True) as process:
            try:
                out, err = process.communicate(timeout=limit)
                code = process.returncode
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, 9)
                out, err = process.communicate()
                code = 'timeout'
        return out.decode(errors='replace'), err.decode(errors='replace')[-3000:], code


def split(out):
    """The lines of each seed, and whether it came to its end."""
    seeds, lines = {}, None
    for line in out.splitlines():
        if line.startswith('== end'):
            lines.append('== end')
            lines = None
        elif line.startswith('== '):
            lines = seeds.setdefault(int(line.split()[2]), [])
        elif lines is not None:
            lines.append(line)
    return seeds


def sum_of(lines):
    return hashlib.md5('\n'.join(lines).encode()).hexdigest()[:12]


def check_expected(guest, name, calls):
    """Runs the seeds of the list, all of one world together."""
    worlds, failed, count = {}, 0, 0
    with open(name) as file:
        for line in file:
            if line.strip() and not line.startswith('#'):
                world, seed, total = line.split()
                worlds.setdefault(world, {})[int(seed)] = total
    lane = Lane(guest, 1)
    for world, seeds in worlds.items():
        name, *option = world.split('/')
        out, err, code = lane.run(0, ['-n', calls, *(['-t'] if option else []), name, ','.join(map(str, seeds))], 60 + len(seeds) * 5)
        found = split(out)
        for seed, total in seeds.items():
            lines = found.get(seed, [])
            count += 1
            if sum_of(lines) != total:
                failed += 1
                print(f'FAIL {world} {seed} ({code}): not what Linux printed. The emulator:', *lines, err, sep='\n')
    print(f'call_sequences: {count - failed} of {count} sequences as on Linux')
    return 1 if failed else 0


def difference(native, guest):
    """The first line in which the two differ: (index, native's, guest's)."""
    for i in range(max(len(native), len(guest))):
        one = native[i] if i < len(native) else '(nothing)'
        two = guest[i] if i < len(guest) else '(nothing)'
        if one != two:
            return i, one, two
    return None


def parts(line):
    found = LINE.match(line)
    if not found:
        return None, re.sub(r'\d+', 'N', line)
    text = re.sub(r'^(?:(?:fd|id)\[\d+\] = |close\(fd\[\d+\]\), |\(char \*\) )*', '', found[3])
    name = re.match(r'\W*(?:syscall\(SYS_)?(\w+)', text)
    result = found[4]
    kind = re.match(r'-1 \w+|ok|sleeps|ends|stops|not mapped|SIG\w+ code \d+', result)
    return name[1] if name else text, kind[0] if kind else re.sub(r'0x[0-9a-f]+|\d+', 'N', result.split(' ')[0])


def signature(diff):
    """What is the same about two occurrences of one difference."""
    _, one, two = diff
    if 'HANGS' in two and 'HANGS' not in one:
        return 'hangs: ' + str(parts(one)[0])
    if two == '(nothing)':
        return 'ends early: ' + str(parts(one)[0])
    (name, first), (_, second) = parts(one), parts(two)
    if first == second:
        second = 'other data'
    return f'{name}: {first} / {second}'


def number_of(line):
    found = re.match(r'(\d+) ', line)
    return int(found[1]) if found else None


class Comparison:
    def __init__(self, options):
        self.options = options
        self.native = Lane(options.native, options.workers)
        self.guest = Lane(options.guest, options.workers)
        self.known = {}
        self.unstable = 0
        self.compared = 0
        self.agree = {}
        self.deadline = time.time() + options.minutes * 60

    def arguments(self, keep=None, seeds=1, first=0, more=()):
        result = ['-n', self.options.calls, *more]
        if self.options.tmpfs:
            result.append('-t')
        if keep is not None:
            result += ['-k', ','.join(map(str, keep)) or '0']
        return result + [self.options.world, first, seeds]

    def both(self, worker, seed, keep):
        arguments = self.arguments(keep, 1, seed)
        native = self.native.run(worker, arguments, 60)
        guest = self.guest.run(worker, arguments, 60)
        self.stderr = guest[1]
        return split(native[0]).get(seed, []), split(guest[0]).get(seed, [])

    def confirmed(self, worker, seed, keep, wanted=None):
        """The difference, if both kernels stay with their answers."""
        native, guest = self.both(worker, seed, keep)
        diff = difference(native, guest)
        if diff is None or (wanted is not None and signature(diff) != wanted):
            return None
        return diff

    def shorten(self, worker, seed, keep, wanted):
        size = max(1, len(keep) // 2)
        while True:
            at, changed = 0, False
            while at < len(keep) and time.time() < self.deadline + 90:
                fewer = keep[:at] + keep[at + size:]
                if fewer and self.confirmed(worker, seed, fewer, wanted):
                    keep, changed = fewer, True
                else:
                    at += size
            if (size == 1 and not changed) or time.time() > self.deadline + 90:
                return keep
            size = max(1, size // 2)

    def one_seed(self, worker, seed, diff):
        keep = list(range(1, self.options.calls + 1))
        for _ in range(12):
            if time.time() > self.deadline:
                return
            again = self.confirmed(worker, seed, keep)
            if again is None and diff is None:
                return
            if again is None or (diff is not None and signature(diff) != signature(again)):
                self.unstable += 1
                print(f'unstable: {self.options.world} {seed}: {diff[1:] if diff else ""} then {again and again[1:]}', flush=True)
                if again is None:
                    return
            diff, kind = None, signature(again)
            if kind not in self.known:
                self.known[kind] = [seed]
                self.report(worker, seed, keep, kind)
            else:
                self.known[kind].append(seed)
            number = number_of(again[1]) or number_of(again[2])
            if number is None:
                # A line about a signal or an end: the call before it.
                native, _ = self.both(worker, seed, keep)
                number = next((number_of(l) for l in reversed(native[:again[0]]) if number_of(l)), None)
            if number is None or number not in keep:
                return
            keep = [k for k in keep if k != number]

    def report(self, worker, seed, keep, kind):
        keep = self.shorten(worker, seed, keep, kind)
        native, guest = self.both(worker, seed, keep)
        stderr = self.stderr
        arguments = self.arguments(keep, 1, seed, ['-c'])
        text = [f'######## {self.options.world}{" on tmpfs" if self.options.tmpfs else ""}: {kind}',
                f'seed {seed}, calls {",".join(map(str, keep))}', '--- Linux', *native, '--- guest', *guest]
        if stderr.strip():
            text += ['--- guest stderr', stderr]
        out = '\n'.join(line[:1500] for line in text)
        print(out, flush=True)
        if self.options.output:
            os.makedirs(self.options.output, exist_ok=True)
            name = re.sub(r'\W+', '_', kind)[:80]
            with open(f'{self.options.output}/{name}.c', 'w') as file:
                file.write(self.native.run(worker, arguments, 60)[0])

    def batch(self, job):
        first, count = job
        if time.time() > self.deadline:
            return
        worker = self.free.pop()
        try:
            arguments = self.arguments(None, count, first)
            native = split(self.native.run(worker, arguments, 30 + count * 15)[0])
            out, err, code = self.guest.run(worker, arguments, 60 + count * 15)
            guest = split(out)
            for seed in range(first, first + count):
                if native.get(seed, [])[-1:] != ['== end']:
                    print(f'no whole run of seed {seed} on Linux: {native.get(seed, [])[-2:]}', flush=True)
                    continue
                self.compared += 1
                diff = difference(native.get(seed, []), guest.get(seed, []))
                if diff is None:
                    self.agree[seed] = sum_of(native[seed])
                    continue
                if guest.get(seed, [])[-1:] != ['== end']:
                    print(f'guest left at seed {seed}: {code}\n{err}', flush=True)
                if self.options.quick:
                    self.known.setdefault(signature(diff), []).append(seed)
                    print(f'FAIL {self.options.world} {seed}: {diff[1]}\n     guest: {diff[2]}', flush=True)
                else:
                    self.one_seed(worker, seed, diff)
        finally:
            self.free.append(worker)

    def run(self):
        self.free = list(range(self.options.workers))
        first, count, size = self.options.first, self.options.seeds, self.options.batch
        jobs = [(at, min(size, first + count - at)) for at in range(first, first + count, size)]
        with ThreadPoolExecutor(self.options.workers) as pool:
            for result in pool.map(self.batch, jobs):
                pass
        print(f'==== {self.options.world}{" on tmpfs" if self.options.tmpfs else ""}: {self.compared} seeds, '
              f'{len(self.known)} kinds of difference, {self.unstable} unstable')
        if self.options.record:
            with open(self.options.record, 'w') as file:
                for seed in sorted(self.agree)[:400]:
                    print(self.options.world + ('/tmpfs' if self.options.tmpfs else ''), seed, self.agree[seed], file=file)
        for kind, seeds in sorted(self.known.items(), key=lambda item: -len(item[1])):
            print(f'{len(seeds):5} {kind}   seeds {seeds[:6]}')
        return 1 if self.known else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--native', help='command line; {} is the number of the worker')
    parser.add_argument('--guest', required=True)
    parser.add_argument('--calls', type=int, default=60)
    parser.add_argument('--tmpfs', action='store_true')
    parser.add_argument('--workers', type=int, default=1)
    parser.add_argument('--batch', type=int, default=10)
    parser.add_argument('--minutes', type=float, default=1e6)
    parser.add_argument('--quick', action='store_true', help='only name the seeds that differ')
    parser.add_argument('--output', help='folder for the C programs')
    parser.add_argument('--record', help='write the seeds that agree, with a sum of what they print')
    parser.add_argument('--expected', help='only compare the emulator with this list')
    parser.add_argument('world', nargs='?')
    parser.add_argument('first', type=int, nargs='?', default=1)
    parser.add_argument('seeds', type=int, nargs='?', default=1)
    options = parser.parse_args()
    if options.expected:
        sys.exit(check_expected(options.guest, options.expected, options.calls))
    if not options.native or not options.world:
        parser.error('needs --native and a world')
    sys.exit(Comparison(options).run())


if __name__ == '__main__':
    main()
