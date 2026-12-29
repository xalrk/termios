#!/usr/bin/env python3
"""Runs random_calls or races in the emulator and reports how the emulator itself ends.

  random_calls.py --guest CMD [--workers N] [--minutes M] FIRST-SEED

A limit on the size of files (ulimit -f) keeps the host's disk from filling up.

CMD is the command line of either in the emulator, with {} for the number
of the worker. A seed with which the emulator ends by a signal, or does not end,
is made short by leaving out calls, and printed once for each place it fails in.
"""
import argparse
import os
import re
import shlex
import subprocess
import sys
import threading
import time


class Runner:
    def __init__(self, options):
        self.options = options
        self.deadline = time.time() + options.minutes * 60
        self.next = options.first
        self.lock = threading.Lock()
        self.known = {}
        self.seeds = self.calls = 0

    def run(self, worker, arguments, limit):
        # The calls are root's, and what they did to the file system stays.
        if self.options.before:
            subprocess.run(['sh', '-c', self.options.before.replace('{}', str(worker))], stdin=subprocess.DEVNULL, check=False)
        command = shlex.split(self.options.guest.replace('{}', str(worker))) + ['-g'] + [str(a) for a in arguments]
        with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True, restore_signals=False) as process:
            try:
                return self.watch(process, limit)
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, 9)

    def watch(self, process, limit):
        """Waits for its end, and looks at what does not end while it is there."""
        said, stacks, much = {process.stdout: b'', process.stderr: b''}, None, False

        def keep(pipe):
            for line in pipe:
                said[pipe] += line

        readers = [threading.Thread(target=keep, args=(pipe,)) for pipe in said]
        for reader in readers:
            reader.start()
        end = time.time() + limit
        while process.poll() is None and stacks is None:
            time.sleep(0.01)
            if self.memory(process.pid) > 1500 << 20:
                # Stopped first: it would be gone before the debugger is there.
                os.killpg(process.pid, 19)
                stacks = b'\n=== MUCH MEMORY ===\n' + self.stacks(process.pid)
                os.killpg(process.pid, 9)
                much = True
                break
            if b'LEFT' in said[process.stdout] or time.time() > end:
                time.sleep(1)
                stacks = self.stacks(process.pid) + self.stacks(process.pid)
                os.killpg(process.pid, 9)
        code = process.wait() if stacks is None else 'much memory' if much else 'hangs'
        for reader in readers:
            reader.join()
        out, err = said[process.stdout], said[process.stderr] + (stacks or b'')
        return out.decode(errors='replace'), err.decode(errors='replace'), code

    @staticmethod
    def memory(pid):
        try:
            with open(f'/proc/{pid}/statm') as counts:
                return int(counts.read().split()[1]) * os.sysconf('SC_PAGESIZE')
        except (OSError, IndexError):
            return 0

    def stacks(self, pid):
        """Where the threads of an emulator that hangs are."""
        if not self.options.debugger:
            return b''
        try:
            return b'\n=== HANGS ===\n' + subprocess.run(
                ['gdb', '-p', str(pid), '-batch', '-ex', 'thread apply all bt 12'], stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=60).stdout
        except (OSError, subprocess.TimeoutExpired):
            return b''

    def place(self, err, code):
        """The functions the emulator was in, as far as its own report says."""
        found = re.findall(r'^\S*?([^/\s(]+)\((?:\w*)\+(0x[0-9a-f]+)\)\[', err, re.M)
        program = next(w for w in shlex.split(self.options.guest) if '/out/ish' in w)
        addresses = [address for name, address in found if name == os.path.basename(program)]
        names = []
        if addresses:
            text = subprocess.run(['addr2line', '-fse', program, *addresses], stdout=subprocess.PIPE, text=True).stdout.splitlines()
            names = [f'{text[i]} ({text[i + 1]})' for i in range(0, len(text) - 1, 2)]
        said = re.search(r'^SUMMARY: .*$', err, re.M) or re.search(r'^.*(?:[Aa]ssert|ERROR|panic|die).*$', err, re.M)
        return code, names, said[0] if said else ''

    @staticmethod
    def bad(out, code, seeds):
        if code != 0 or 'LEFT' in out:
            return True
        return out.count('done ') < seeds

    def kind(self, out, err, code):
        code, names, said = self.place(err, code)
        left = re.search(r'^LEFT \d+: (.*)$', out, re.M)
        if left:
            return left[1]
        # The first is the handler that prints them.
        return f'{code}: ' + (re.sub(r'0x[0-9a-f]+|(?<==)\d+|\bpid \d+', 'N', said)[:160] or ' < '.join(re.sub(r' .*', '', n) for n in names[1:4]) or 'nothing said')

    def base(self):
        return ['-n', self.options.calls, *(['-t'] if self.options.threads else [])]

    def one(self, worker, seed):
        base = self.base()
        out, err, code = self.run(worker, [*base, seed], 90)
        if not self.bad(out, code, 1):
            return False
        kind = self.kind(out, err, code)
        with self.lock:
            fresh = kind not in self.known
            self.known.setdefault(kind, []).append(seed)
        if not fresh:
            return True
        keep = [n + first for first in ([0, 10000, 20000] if self.options.threads else [0]) for n in range(1, self.options.calls + 1)]
        size, until = 0 if self.options.whole else len(keep) // 2, time.time() + 150
        while size and time.time() < until:
            at = 0
            while at < len(keep) and time.time() < until:
                fewer = keep[:at] + keep[at + size:]
                result = self.run(worker, [*base, '-k', ','.join(map(str, fewer)), seed], 30) if fewer else None
                if result and self.bad(result[0], result[2], 1) and self.kind(*result) == kind:
                    keep = fewer
                else:
                    at += size
            size //= 2
        keys = ','.join(map(str, keep))
        if self.options.whole:
            keys = 'all'
        else:
            out, err, code = self.run(worker, [*base, '-d', '-k', keys, seed], 60)
        names = self.place(err, code)[1]
        with self.lock:
            print(f'######## {kind}\nseed {seed}, calls {keys}: {code}\n{out[-300:]}\n{err[-6000:]}\n' + '\n'.join(names), flush=True)
        return True

    def work(self, worker):
        while time.time() < self.deadline:
            with self.lock:
                first = self.next
                self.next += self.options.batch
            out, err, code = self.run(worker, [*self.base(), *(['-d'] if self.options.whole else []), first, self.options.batch], 60 + self.options.batch * 10)
            done = [int(s) for s in re.findall(r'^done (\d+)', out, re.M)]
            with self.lock:
                self.seeds += len(done)
                # What UBSan reports does not end the emulator.
                for place in set(re.findall(r'^(\S+:\d+:\d+: runtime error: .*)$', err, re.M)):
                    place = re.sub(r'(?<!:)\b(?:0x[0-9a-f]+|-?\d{3,})\b', 'N', place)
                    if place not in self.known:
                        print(f'######## {place}\nseeds from {first}', flush=True)
                    self.known.setdefault(place, []).append(first)
                self.calls += sum(int(n) for n in re.findall(r'^done \d+ at (\d+)', out, re.M))
            if not self.bad(out, code, self.options.batch):
                continue
            left = [int(s) for s in re.findall(r'^LEFT (\d+)', out, re.M)]
            suspect = left[0] if left else max(done, default=first - 1) + 1
            if self.options.whole or not self.one(worker, suspect):
                kind = 'only after others: ' + self.kind(out, err, code)
                with self.lock:
                    fresh = kind not in self.known
                    self.known.setdefault(kind, []).append(suspect)
                    if fresh:
                        print(f'######## {kind}\nseeds from {first} to {suspect}: {code}\n{out[-1500:]}\n{err[-60000:]}\n' +
                              '\n'.join(self.place(err, code)[1]), flush=True)
            with self.lock:
                self.next = max(self.next, suspect + 1)

    def main(self):
        threads = [threading.Thread(target=self.work, args=(i,)) for i in range(self.options.workers)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        print(f'==== random calls: {self.seeds} seeds, {self.calls} calls, {len(self.known)} ways to fail')
        for kind, seeds in sorted(self.known.items(), key=lambda item: -len(item[1])):
            print(f'{len(seeds):5} {kind}   seeds {seeds[:6]}')
        return 1 if self.known else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--guest', required=True)
    parser.add_argument('--workers', type=int, default=1)
    parser.add_argument('--before', help='shell command to run before each start of the emulator')
    parser.add_argument('--batch', type=int, default=20)
    parser.add_argument('--calls', type=int, default=200)
    parser.add_argument('--minutes', type=float, default=1)
    parser.add_argument('--debugger', action='store_true', help='show with gdb where an emulator hangs')
    parser.add_argument('--whole', action='store_true', help='leave out no calls (for races)')
    parser.add_argument('--threads', action='store_true', help='three threads make calls at once')
    parser.add_argument('first', type=int)
    sys.exit(Runner(parser.parse_args()).main())


if __name__ == '__main__':
    main()
