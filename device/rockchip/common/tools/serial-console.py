#!/usr/bin/env python3
"""Talk to the serial console through sunxi-flashtool's shared serial socket.

usage: serial_sock.py [--sock PATH] [--baud N] [--timeout S] [--log FILE] [CMD ...]

Without CMD it only shows the port state. With CMDs it sends each one and
prints what the device answers until the console prompt comes back or the
timeout passes. With --log and no CMD it keeps following the console until
stopped (Ctrl-C), appending the text to FILE.
"""
import argparse
import json
import os
import select
import socket
import sys
import time

DEFAULT_SOCK = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/run/user/1000"),
                            "sunxi-flashtool-serial.sock")
PROMPTS = ("=> ", "/ $ ", "/ # ", "~ # ", "console:/ $ ")


def send(sock, obj):
    sock.sendall((json.dumps(obj) + "\n").encode())


def follow(sock, log, stop_after=None, timeout=None):
    """Print RX text until a prompt is seen (stop_after given) or forever."""
    buf = ""
    deadline = time.monotonic() + timeout if timeout else None
    pending = 0
    while True:
        ready, _, _ = select.select([sock], [], [], 0.5)
        if not ready:
            if stop_after is not None and pending and deadline and time.monotonic() > deadline:
                return
            continue
        data = sock.recv(65536)
        if not data:
            print("[serial] socket closed", file=sys.stderr)
            return
        buf += data.decode("utf-8", "replace")
        while "\n" in buf:
            line, buf = buf.split("\n", 1)
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            typ = msg.get("type")
            if typ == "rx":
                text = msg.get("text")
                if text is None:
                    text = bytes.fromhex(msg.get("hex", "")).decode("utf-8", "replace")
                sys.stdout.write(text)
                sys.stdout.flush()
                if log:
                    log.write(text)
                    log.flush()
                pending += 1
                if stop_after is not None and text.rstrip().endswith(PROMPTS):
                    return
            elif typ == "tx":
                sys.stderr.write("[serial] tx: %r\n" % msg.get("text", msg.get("hex")))
            elif typ == "error":
                print("\n[serial] error: %s" % msg.get("error"), file=sys.stderr)
                if stop_after is not None:
                    return
            elif typ in ("state", "hello") and stop_after is None:
                sys.stderr.write("[serial] %s\n" % json.dumps(msg, ensure_ascii=False))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sock", default=DEFAULT_SOCK)
    ap.add_argument("--baud", type=int, default=1500000)
    ap.add_argument("--timeout", type=float, default=15.0)
    ap.add_argument("--log")
    ap.add_argument("--open", action="store_true", help="open the port if it is closed")
    ap.add_argument("cmds", nargs="*")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(args.sock)
    log = open(args.log, "a") if args.log else None

    send(sock, {"cmd": "status"})
    state = None
    deadline = time.monotonic() + 3
    while state is None and time.monotonic() < deadline:
        ready, _, _ = select.select([sock], [], [], 0.5)
        if not ready:
            continue
        for line in sock.recv(65536).decode("utf-8", "replace").splitlines():
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            if msg.get("type") == "state":
                state = msg
    print("[serial] state: %s" % json.dumps(state, ensure_ascii=False), file=sys.stderr)
    if state and not state.get("open") and args.open:
        send(sock, {"cmd": "open", "port": "/dev/ttyUSB0", "baud": args.baud})
    elif state and state.get("open") and state.get("baud") != args.baud:
        send(sock, {"cmd": "close"})
        time.sleep(0.5)
        send(sock, {"cmd": "open", "port": "/dev/ttyUSB0", "baud": args.baud})

    if not args.cmds:
        follow(sock, log, None)
        return
    for cmd in args.cmds:
        send(sock, {"cmd": "send", "text": cmd + "\n"})
        follow(sock, log, True, args.timeout)


if __name__ == "__main__":
    main()
