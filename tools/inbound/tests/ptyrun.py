#!/usr/bin/env python3
"""Run a command on a new pseudo-terminal for the inbound access tests.

Usage: ptyrun.py INPUT_FIFO LOG -- COMMAND [ARG...]

Bytes written to INPUT_FIFO are typed into the terminal; everything the
terminal prints is appended to LOG. The window is 120x40. The exit status is
the command's. Standard library only.
"""
import fcntl
import os
import pty
import select
import struct
import sys
import termios


def main(argv):
    if len(argv) < 5 or argv[3] != '--':
        sys.stderr.write(__doc__)
        return 2
    fifo, log, cmd = argv[1], argv[2], argv[4:]
    pid, master = pty.fork()
    if pid == 0:
        try:
            os.execvp(cmd[0], cmd)
        finally:
            os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
    # Opened read-write so the reader never sees end-of-file between writers.
    inp = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    out = open(log, 'ab', buffering=0)
    status = None
    while status is None:
        ready, _, _ = select.select([master, inp], [], [], 0.5)
        if master in ready:
            try:
                data = os.read(master, 65536)
            except OSError:
                data = b''
            if data:
                out.write(data)
        if inp in ready:
            try:
                data = os.read(inp, 65536)
            except BlockingIOError:
                data = b''
            while data:
                written = os.write(master, data)
                data = data[written:]
        done, raw = os.waitpid(pid, os.WNOHANG)
        if done:
            status = os.waitstatus_to_exitcode(raw)
    # Drain what the command printed before it exited.
    while True:
        ready, _, _ = select.select([master], [], [], 0.2)
        if not ready:
            break
        try:
            data = os.read(master, 65536)
        except OSError:
            break
        if not data:
            break
        out.write(data)
    return status if status >= 0 else 128 - status


if __name__ == '__main__':
    sys.exit(main(sys.argv))
