#!/usr/bin/env python3
"""Send commands to a running shadPS4 (fork branch re-api) through its RE API and print the JSON replies.

purpose: inspect the emulator while it runs a game (status, modules, threads, memory, HLE call counts, screenshots, pad)
         and compare it with the recompiled game (psrecomp's tools/control.py)
usage:   python -I re_api/re_api.py [--port 7790] [--wait S] <command> [<command> ...]
         e.g. re_api.py status modules "hle top 20" "screenshot C:/tmp/a.bmp" "pad cross tap 150"
         (each argument is one command line: a command with arguments must be ONE quoted argument; unquoted,
         `screenshot` and the path go as two commands and both are refused)
         (the emulator runs with SHADPS4_RE_API_PORT=7790; SHADPS4_RE_HLE=1 for the hle commands)
used:    2026-12-02, first RE API run on Bloodborne
status:  active
"""
import argparse
import json
import socket
import sys
import time


def connect(port, wait):
    end = time.time() + wait
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=30)
        except OSError:
            if time.time() >= end:
                raise
            time.sleep(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7790)
    ap.add_argument("--wait", type=float, default=0)
    ap.add_argument("--raw", action="store_true", help="one reply per line, unformatted")
    ap.add_argument("commands", nargs="+")
    a = ap.parse_args()
    s = connect(a.port, a.wait)
    f = s.makefile("rwb")
    for cmd in a.commands:
        f.write((cmd + "\n").encode())
        f.flush()
        line = f.readline()
        if not line:
            print("connection closed", file=sys.stderr)
            return 1
        print("> " + cmd)
        print(line.decode().rstrip() if a.raw else json.dumps(json.loads(line), indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
