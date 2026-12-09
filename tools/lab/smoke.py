#!/usr/bin/env python3
"""Two lab nodes on this machine: a reaches b directly and echoes over the link. The lab's first check that the node
and its driver work, before any namespace (`smoke.py <pp-mesh-lab-node> <this machine's LAN IPv4>`)."""

import sys

from labnode import LabNode


def main():
    binary, ip = sys.argv[1], sys.argv[2]
    a = LabNode(binary, "a", ["--port", "41001"], log_path="lab-smoke-a.log")
    b = LabNode(binary, "b", ["--port", "41002"], log_path="lab-smoke-b.log")
    failures = []
    try:
        if not a.register(b, b.multiaddr(ip)).get("ok"):
            failures.append("register")
        reached = a.reach(b, 20000)
        print("reach", reached)
        if not reached.get("ok") or reached.get("kind") != "direct":
            failures.append(f"reach: expected direct, got {reached}")
        echoed = a.echo(b, 20)
        print("echo", echoed)
        if echoed.get("received") != 20:
            failures.append(f"echo: {echoed}")
    finally:
        codes = [a.quit(), b.quit()]
    if any(code != 0 for code in codes):
        failures.append(f"exit codes {codes}")
    if failures:
        print("FAILED:", *failures, sep="\n  ")
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
