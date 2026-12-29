#!/usr/bin/env python3
"""Runs termios-ssh-agent on this computer, with a made-up bus on a
pseudo-terminal and made-up clients on its socket.

  agent-program.py PROGRAM

Prints "agent-program-ok" on success."""
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tty

PROGRAM = os.path.abspath(sys.argv[1])
OPEN, REPLY, CANCEL = 1, 4, 8
FAILURE = b'\0\0\0\x01\x05'
failures = 0


def check(condition, what):
    global failures
    print(('ok - ' if condition else 'not ok - ') + what, flush=True)
    failures += not condition


def eventually(condition, seconds=10):
    end = time.time() + seconds
    while time.time() < end:
        if condition():
            return True
        time.sleep(0.02)
    return False


class Bus:
    """Answers each call with one byte, or holds the answers back."""

    def __init__(self):
        self.master, self.slave = os.openpty()
        tty.setraw(self.master)
        tty.setraw(self.slave)
        self.frames = []
        self.hold = False
        threading.Thread(target=self.run, daemon=True).start()

    def read(self, count):
        data = b''
        while len(data) < count:
            data += os.read(self.master, count - len(data))
        return data

    def run(self):
        while True:
            _, kind, _, channel, _, length = struct.unpack('<BBHIII', self.read(16))
            self.read(length)
            self.frames.append((kind, channel))
            if kind == OPEN and not self.hold:
                self.answer(channel)

    def answer(self, channel):
        os.write(self.master, struct.pack('<BBHIII', 1, REPLY, 8, channel, 0, 1) + b'\x06')

    def count(self, kind):
        return sum(1 for frame in self.frames if frame[0] == kind)


def start(path, bus, *options):
    return subprocess.Popen([PROGRAM, *options, '-a', path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            env=dict(os.environ, TERMIOS_BUS=os.ttyname(bus.slave), HOME=os.path.dirname(path)))


def started(path, bus):
    agent = start(path, bus, '-D')
    if not eventually(lambda: agent.poll() is not None or answers(path)):
        raise SystemExit('the agent did not start')
    return agent


def connect(path):
    client = socket.socket(socket.AF_UNIX)
    client.settimeout(10)
    client.connect(path)
    return client


def call(client):
    client.sendall(b'\0\0\0\x01\x0b')


def answer(client):
    data = b''
    while len(data) < 5:
        more = client.recv(5 - len(data))
        if not more:
            break
        data += more
    return data


def answers(path):
    try:
        with connect(path) as client:
            call(client)
            return answer(client) == b'\0\0\0\x01\x06'
    except OSError:
        return False


def stop(agent):
    agent.terminate()
    agent.wait(10)


def test_path(folder):
    bus = Bus()
    path = folder + '/agent.sock'
    first = started(path, bus)
    second = start(path, bus, '-D')
    check(second.wait(10) == 1, 'a second agent on the path of a running one is an error')
    check(answers(path), 'and the running one keeps its socket')
    first.send_signal(signal.SIGKILL)
    first.wait(10)
    check(os.path.exists(path), 'an agent that is killed leaves a dead socket')
    third = started(path, bus)
    check(third.poll() is None and answers(path), 'which the next one replaces')

    with connect(path) as client:
        call(client)
        answer(client)
        children = subprocess.run(['ps', '-o', 'pid=', '--ppid', str(third.pid)], capture_output=True, text=True)
        for child in children.stdout.split():
            os.kill(int(child), signal.SIGTERM)
        check(client.recv(1) == b'', 'the process of one client ends')
    check(third.poll() is None and answers(path), 'and the agent keeps its socket')
    stop(third)
    check(not os.path.exists(path), 'an agent that ends removes its own socket')

    # Another agent's socket that took the name meanwhile.
    fourth = started(path, bus)
    os.unlink(path)
    fifth = started(path, bus)
    stop(fourth)
    check(answers(path), 'but not one that another agent bound there since')
    stop(fifth)

    racers = [start(path, bus, '-D') for _ in range(6)]
    check(eventually(lambda: sum(racer.poll() is None for racer in racers) == 1) and answers(path),
          'of several started together on one path, one serves')
    for racer in racers:
        if racer.poll() is None:
            stop(racer)

    file = folder + '/notes.txt'
    with open(file, 'w') as out:
        out.write('hello')
    check(start(file, bus, '-D').wait(10) == 1 and open(file).read() == 'hello', 'an ordinary file stays')
    dead = folder + '/dead.sock'
    with socket.socket(socket.AF_UNIX) as gone:
        gone.bind(dead)
    link = folder + '/link'
    os.symlink(dead, link)
    check(start(link, bus, '-D').wait(10) == 1 and os.path.islink(link) and os.path.exists(dead),
          'a link stays, and what it leads to')

    # In the background: the process that is left has to clean up.
    agent = start(path, bus)
    text = agent.stdout.read().decode()  # the rest keeps only standard error
    agent.wait(10)
    pid = int(text.split('SSH_AGENT_PID=')[1].split(';')[0])
    check(agent.returncode == 0 and answers(path), 'an agent in the background serves')
    os.kill(pid, signal.SIGTERM)
    check(eventually(lambda: not os.path.exists(path)), 'and removes its socket at its end')


def test_client_gone(folder):
    bus = Bus()
    path = folder + '/agent.sock'
    agent = started(path, bus)
    check(bus.count(CANCEL) == 0, 'answered calls are not canceled')
    bus.hold = True
    calls = bus.count(OPEN)
    client = connect(path)
    call(client)
    call(client)  # the next message is no sign that the client left
    check(eventually(lambda: bus.count(OPEN) == calls + 1), 'the question is open')
    time.sleep(0.5)
    check(bus.count(CANCEL) == 0, 'and stays open while the client waits')
    channel = bus.frames[-1][1]
    client.close()
    check(eventually(lambda: bus.frames[-1] == (CANCEL, channel), 3), 'a client that leaves cancels it')

    # A client that only stops sending still gets its answer.
    client = connect(path)
    calls = bus.count(OPEN)
    call(client)
    client.shutdown(socket.SHUT_WR)
    eventually(lambda: bus.count(OPEN) == calls + 1)
    time.sleep(0.3)
    bus.answer(bus.frames[-1][1])
    check(answer(client) == b'\0\0\0\x01\x06', 'a client that only stopped sending is answered')
    client.close()

    # The answer and the end of the client at the same moment.
    for _ in range(30):
        calls = bus.count(OPEN)
        client = connect(path)
        call(client)
        eventually(lambda: bus.count(OPEN) == calls + 1)
        channel = next(chan for kind, chan in reversed(bus.frames) if kind == OPEN)
        closing = threading.Thread(target=client.close)
        closing.start()
        bus.answer(channel)
        closing.join()
    # Each client has its own connection on a phone; the made-up bus is one
    # for all, so late answers are read by whoever comes next.
    time.sleep(0.3)
    bus.hold = False
    check(agent.poll() is None and answers(path), 'an answer that crosses the end of its client does no harm')
    stop(agent)


with tempfile.TemporaryDirectory() as directory:
    for test in (test_path, test_client_gone):
        os.mkdir(directory + '/' + test.__name__)
        test(directory + '/' + test.__name__)
if failures:
    raise SystemExit(f'{failures} failure(s)')
print('agent-program-ok')
