#!/usr/bin/env python3
"""The mesh's lab (tools/lab/README.md): reach, punch and relay on real network shapes. Runs inside the labs'
privileged container on pp-cpp-amp's lab machinery (netlab.py, labnode.py — run.sh mounts them); exits non-zero when a
scenario fails."""

import sys

from labnode import LabNode
from netlab import run


class MeshNode(LabNode):
    """pp-mesh-lab-node's commands (LabNode.cpp)."""

    def register(self, peer, multiaddr):
        return self.command("register", 10, cmd="register", peer=peer.peer_id, multiaddr=multiaddr)

    def reach(self, peer, timeout_ms=30000):
        return self.command("reach", timeout_ms / 1000 + 10, cmd="reach", peer=peer.peer_id, timeout_ms=timeout_ms)

    def echo(self, peer, count=20, timeout_ms=10000):
        return self.command(
            "echo", 2 * timeout_ms / 1000 + 10, cmd="echo", peer=peer.peer_id, count=count, timeout_ms=timeout_ms
        )

    def warm(self, peer):
        return self.command("warm", 10, cmd="warm", peer=peer.peer_id)

    def park(self, timeout_ms=15000):
        return self.command("park", timeout_ms / 1000 + 10, cmd="park", timeout_ms=timeout_ms)

    def snapshot(self):
        return self.command("snapshot", 10, cmd="snapshot")


def same_lan(s):
    """L1 — two peers on one LAN behind a router; a relay seed outside. Expect a direct link (the same-LAN dial)."""
    n = s.net
    n.bridge("inet0")
    n.bridge("lan1")
    n.host("relay", "inet0", "11.0.0.10/24")
    n.router("r1", "inet0", "11.0.0.11/24", "lan1", "10.1.0.1/24", "cone")
    n.host("a", "lan1", "10.1.0.2/24", "10.1.0.1")
    n.host("b", "lan1", "10.1.0.3/24", "10.1.0.1")
    relay = s.node("relay", "relay", "--relay")
    seed = s.addr(relay, "11.0.0.10")
    a = s.node("a", "a", "--seed", seed)
    b = s.node("b", "b", "--seed", seed)
    a.register(b, s.addr(b, "10.1.0.3"))
    reached = a.reach(b, 30000)
    s.expect("reach", reached.get("ok") and reached.get("kind") == "direct", reached)
    echoed = a.echo(b, 20)
    s.expect("echo", echoed.get("received") == 20 and not echoed.get("relayed"), echoed)


def punched(s):
    """L2 — each peer behind its own cone NAT, two core routers between them, 20 ms per access link; an introducer
    (no relay) in the middle. Expect a punched link."""
    n = s.net
    n.routed_internet()
    n.bridge("lana")
    n.bridge("lanb")
    n.host("intro", "mid", "11.0.0.10/24")
    n.service_routes("intro")
    n.router("ra", "edgea", "11.0.1.2/24", "lana", "10.1.0.1/24", "cone", wan_gateway="11.0.1.1")
    n.router("rb", "edgeb", "11.0.2.2/24", "lanb", "10.2.0.1/24", "cone", wan_gateway="11.0.2.1")
    n.host("a", "lana", "10.1.0.2/24", "10.1.0.1")
    n.host("b", "lanb", "10.2.0.2/24", "10.2.0.1")
    for router in ("ra", "rb"):  # an access link's latency: a punch is a race that real distance shapes
        n.netem(router, "wan", "delay 20ms")
    intro = s.node("intro", "intro")
    introducer = s.addr(intro, "11.0.0.10")
    a = s.node("a", "a", "--introducer", introducer)
    b = s.node("b", "b", "--introducer", introducer)
    for peer in (a, b):  # each holds a warm link to the introducer, as a product holds its rendezvous
        peer.register(intro, introducer)
        s.expect(f"{peer.name} reaches the introducer", peer.reach(intro, 20000).get("ok"), "")
        peer.warm(intro)
    a.register(b, s.addr(b, "10.2.0.2"))  # what b advertises: its private address
    reached = a.reach(b, 45000)
    s.expect("reach", reached.get("ok") and reached.get("kind") == "punched", reached)
    if reached.get("ok"):
        echoed = a.echo(b, 20)
        s.expect("echo", echoed.get("received") == 20 and not echoed.get("relayed"), echoed)


def relayed(s):
    """L3 — each peer behind its own symmetric NAT (no punch can work); a relay seed outside. Expect a relayed link."""
    n = s.net
    n.bridge("inet0")
    n.bridge("lana")
    n.bridge("lanb")
    n.host("relay", "inet0", "11.0.0.10/24")
    n.router("ra", "inet0", "11.0.0.11/24", "lana", "10.1.0.1/24", "symmetric")
    n.router("rb", "inet0", "11.0.0.12/24", "lanb", "10.2.0.1/24", "symmetric")
    n.host("a", "lana", "10.1.0.2/24", "10.1.0.1")
    n.host("b", "lanb", "10.2.0.2/24", "10.2.0.1")
    relay = s.node("relay", "relay", "--relay")
    seed = s.addr(relay, "11.0.0.10")
    a = s.node("a", "a", "--seed", seed)
    b = s.node("b", "b", "--seed", seed)
    s.expect("b parks on the relay", b.park(20000).get("ok"), "")
    a.register(b, s.addr(b, "10.2.0.2"))
    reached = a.reach(b, 45000)
    s.expect("reach", reached.get("ok") and reached.get("kind") == "relayed", reached)
    if reached.get("ok"):
        echoed = a.echo(b, 20)
        s.expect("echo", echoed.get("received") == 20 and echoed.get("relayed"), echoed)




SCENARIOS = {"L1": same_lan, "L2": punched, "L3": relayed}

if __name__ == "__main__":
    sys.exit(run(SCENARIOS, MeshNode))
