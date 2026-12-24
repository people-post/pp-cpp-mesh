#!/usr/bin/env python3
"""The mesh's lab (tools/lab/README.md): reach, punch and relay on real network shapes. Runs inside the labs'
privileged container on pp-cpp-amp's lab machinery (netlab.py, labnode.py — run.sh mounts them); exits non-zero when a
scenario fails."""

import os
import subprocess
import sys
import time

from labnode import LabNode
import netlab
from netlab import PORT, run, sh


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

    def port_echo(self, peer, count=20, timeout_ms=45000):
        """The mesh's port: reach + open in one, then `count` frames echoed; `kind` is the channel's link."""
        return self.command(
            "port_echo", timeout_ms / 1000 + 25, cmd="port_echo", peer=peer.peer_id, count=count, timeout_ms=timeout_ms
        )

    def port_open(self, peer, timeout_ms=45000):
        """As port_echo's open, the channel held (port_send, port_close)."""
        return self.command("port_open", timeout_ms / 1000 + 15, cmd="port_open", peer=peer.peer_id, timeout_ms=timeout_ms)

    def port_send(self, count=20, timeout_ms=10000):
        return self.command("port_send", timeout_ms / 1000 + 15, cmd="port_send", count=count, timeout_ms=timeout_ms)

    def port_close(self):
        return self.command("port_close", 15, cmd="port_close")

    def upgrade(self, peer, timeout_ms=20000):
        """Punch a relayed peer direct, the circuit's relay introducing (a relayed call's upgrade)."""
        return self.command("upgrade", timeout_ms / 1000 + 10, cmd="upgrade", peer=peer.peer_id, timeout_ms=timeout_ms)

    def warm(self, peer):
        return self.command("warm", 10, cmd="warm", peer=peer.peer_id)

    def park(self, timeout_ms=15000):
        return self.command("park", timeout_ms / 1000 + 10, cmd="park", timeout_ms=timeout_ms)

    def stall(self, peer, ms):
        return self.command("stall", 10, cmd="stall", peer=peer.peer_id, ms=ms)

    def path(self, peer):
        return self.command("path", 10, cmd="path", peer=peer.peer_id)

    def snapshot(self):
        return self.command("snapshot", 10, cmd="snapshot")

    def dht_find(self, peer, timeout_ms=20000):
        """The peer's record from the DHT: `multiaddrs`, and `from_cache` when this node held it already."""
        return self.command("dht_find", timeout_ms / 1000 + 10, cmd="dht_find", peer=peer.peer_id, timeout_ms=timeout_ms)

    def dht_status(self):
        """The DHT's operator status: routing_contacts, self_publishes, last_publish_targets, cached_records, …"""
        return self.command("dht_status", 10, cmd="dht_status")

    def reachability(self):
        """The last climb's verdict (projects/home-reach): path, reason, address, mapping, advertised."""
        return self.command("reachability", 10, cmd="reachability")

    def climbed(self, timeout_s=90):
        """The verdict once a climb has ended (a --map node climbs at start)."""
        verdict = {}
        end = time.monotonic() + timeout_s
        while time.monotonic() < end:
            verdict = self.reachability()
            if not verdict.get("probing") and verdict.get("path") not in (None, "unknown"):
                break
            time.sleep(1)
        return verdict

    def relays(self, peer, relays):
        """The relays `peer` names (HR005), as a product registers them from its row: a port's open tries them."""
        return self.command("relays", 10, cmd="relays", peer=peer.peer_id, relays=[r.peer_id for r in relays])

    def verdict_until(self, holds, timeout_s=60):
        """The verdict once `holds(verdict)` (the relayed rung follows the climb by a park), else the last one read."""
        verdict = {}
        end = time.monotonic() + timeout_s
        while time.monotonic() < end:
            verdict = self.reachability()
            if not verdict.get("probing") and holds(verdict):
                break
            time.sleep(1)
        return verdict

    # A call on the mesh's live paths (L5): one held at a time, placed or answered.
    def call(self, peer, timeout_ms=45000):
        """Place a call (control, hello, media on the answer); answers once it is ready, with its path's kind."""
        return self.command("call", timeout_ms / 1000 + 10, cmd="call", peer=peer.peer_id, timeout_ms=timeout_ms)

    def call_upgrade(self, on=True):
        """Let the live paths move the call onto a direct link as soon as one is up (auto-upgrade)."""
        return self.command("call_upgrade", 10, cmd="call_upgrade", on=on)

    def call_stream(self, interval_ms=20):
        """Send a media frame every `interval_ms` (a capture thread) until call_stream_stop."""
        return self.command("call_stream", 10, cmd="call_stream", interval_ms=interval_ms)

    def call_stream_stop(self):
        return self.command("call_stream_stop", 10, cmd="call_stream_stop")

    def call_state(self):
        return self.command("call_state", 10, cmd="call_state")

    def call_stats(self):
        """Frames received, the longest gap between two, and the path each came on."""
        return self.command("call_stats", 10, cmd="call_stats")

    def call_close(self):
        return self.command("call_close", 10, cmd="call_close")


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
    ported = a.port_echo(b, 20)
    s.expect("port echo", ported.get("received") == 20 and ported.get("kind") == "direct", ported)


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
        ported = a.port_echo(b, 20)
        s.expect("port echo", ported.get("received") == 20 and ported.get("kind") == "punched", ported)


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
        ported = a.port_echo(b, 20)
        s.expect("port echo", ported.get("received") == 20 and ported.get("kind") == "relayed", ported)


def drop_udp_from(ns, ip):
    """In `ns`, drop every UDP datagram from `ip` (undo: allow_udp)."""
    sh(f"ip netns exec {ns} nft add table inet l4drop")
    sh(f"ip netns exec {ns} nft 'add chain inet l4drop in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {ns} nft add rule inet l4drop in ip saddr {ip} meta l4proto udp drop")


def allow_udp(ns):
    sh(f"ip netns exec {ns} nft delete table inet l4drop")


def relayed_then_direct(s):
    """L4 — relayed, then a direct path opens. L2's shape (each peer behind its own cone NAT, two core routers between,
    20 ms per access link) with a relay seed in the middle, and each peer dropping UDP from the other's NAT: no punch
    can work. A channel opened through the mesh's port goes relayed; then the drops go and a direct link lands (the
    circuit's relay introduces a punch, as a relayed call upgrades). Expect: the open channel stays on its relayed link
    and still carries frames; a new open goes direct (the port opens by PeerId: Amp picks the peer's link)."""
    n = s.net
    n.routed_internet()
    n.bridge("lana")
    n.bridge("lanb")
    n.host("relay", "mid", "11.0.0.10/24")
    n.service_routes("relay")
    n.router("ra", "edgea", "11.0.1.2/24", "lana", "10.1.0.1/24", "cone", wan_gateway="11.0.1.1")
    n.router("rb", "edgeb", "11.0.2.2/24", "lanb", "10.2.0.1/24", "cone", wan_gateway="11.0.2.1")
    n.host("a", "lana", "10.1.0.2/24", "10.1.0.1")
    n.host("b", "lanb", "10.2.0.2/24", "10.2.0.1")
    for router in ("ra", "rb"):
        n.netem(router, "wan", "delay 20ms")
    drop_udp_from("a", "11.0.2.2")  # b's NAT: whatever b sends, a drops
    drop_udp_from("b", "11.0.1.2")
    relay = s.node("relay", "relay", "--relay")
    seed = s.addr(relay, "11.0.0.10")
    a = s.node("a", "a", "--seed", seed)
    b = s.node("b", "b", "--seed", seed)
    s.expect("b parks on the relay", b.park(20000).get("ok"), "")
    a.register(b, s.addr(b, "10.2.0.2"))  # what b advertises: its private address
    held = a.port_open(b, 45000)
    s.expect("held channel opens relayed", held.get("ok") and held.get("kind") == "relayed", held)
    if not held.get("ok"):
        return
    before = a.port_send(20)
    s.expect("held channel echoes (relayed)", before.get("received") == 20 and before.get("kind") == "relayed", before)

    allow_udp("a")
    allow_udp("b")
    upgraded = a.upgrade(b, 20000)
    s.expect("a direct link lands", upgraded.get("ok") and upgraded.get("direct_links", 0) >= 1, upgraded)

    after = a.port_send(20)
    s.expect("held channel stays on its link", after.get("received") == 20 and after.get("kind") == "relayed", after)
    fresh = a.port_echo(b, 20)
    s.expect("a new open goes direct", fresh.get("received") == 20 and not fresh.get("relayed"), fresh)
    a.port_close()


# The longest a receiver may wait between two frames while the call moves (frames every 20 ms; make-before-break: the
# old path carries media until the new one does, so a move should cost no gap beyond the network's own jitter).
L5_MAX_GAP_MS = 250


def live_call_upgrades(s):
    """L5 — a relayed call carrying media upgrades to direct while media flows. L4's shape (each peer behind its own cone
    NAT, two core routers between, 20 ms per access link, a relay seed in the middle, each peer dropping the other's
    NAT's UDP): a call on the mesh's live paths opens relayed and media flows both ways (a frame every 20 ms); then the
    drops go, the relay introduces a punch, and the call (auto-upgrade) migrates onto the direct link make-before-break.
    Expect: the call on the direct link at both ends, frames arriving on it, no gap past L5_MAX_GAP_MS, no frame lost
    to the move."""
    n = s.net
    n.routed_internet()
    n.bridge("lana")
    n.bridge("lanb")
    n.host("relay", "mid", "11.0.0.10/24")
    n.service_routes("relay")
    n.router("ra", "edgea", "11.0.1.2/24", "lana", "10.1.0.1/24", "cone", wan_gateway="11.0.1.1")
    n.router("rb", "edgeb", "11.0.2.2/24", "lanb", "10.2.0.1/24", "cone", wan_gateway="11.0.2.1")
    n.host("a", "lana", "10.1.0.2/24", "10.1.0.1")
    n.host("b", "lanb", "10.2.0.2/24", "10.2.0.1")
    for router in ("ra", "rb"):
        n.netem(router, "wan", "delay 20ms")
    drop_udp_from("a", "11.0.2.2")
    drop_udp_from("b", "11.0.1.2")
    relay = s.node("relay", "relay", "--relay")
    seed = s.addr(relay, "11.0.0.10")
    a = s.node("a", "a", "--seed", seed)
    b = s.node("b", "b", "--seed", seed)
    s.expect("b parks on the relay", b.park(20000).get("ok"), "")
    a.register(b, s.addr(b, "10.2.0.2"))
    called = a.call(b, 45000)
    s.expect("the call opens relayed", called.get("ok") and called.get("kind") == "relayed", called)
    if not called.get("ok"):
        return
    a.call_upgrade(True)
    a.call_stream(20)
    b.call_stream(20)
    time.sleep(2)
    relayed_b = b.call_stats()
    s.expect("media flows relayed", relayed_b.get("received", 0) >= 50 and relayed_b.get("on_direct") == 0, relayed_b)

    allow_udp("a")
    allow_udp("b")
    upgraded = a.upgrade(b, 20000)
    s.expect("a direct link lands", upgraded.get("ok") and upgraded.get("direct_links", 0) >= 1, upgraded)
    moved = {}
    end = time.monotonic() + 15
    while time.monotonic() < end:
        moved = a.call_state()
        if moved.get("kind") in ("direct", "punched") and not moved.get("retiring"):
            break
        time.sleep(0.2)
    s.expect("the call migrates to the direct link", moved.get("kind") in ("direct", "punched"), moved)
    time.sleep(2)  # media on the new path a while
    a.call_stream_stop()
    b.call_stream_stop()
    time.sleep(0.5)  # the last frames land
    for name, node in (("b", b), ("a", a)):
        stats = node.call_stats()
        s.expect(f"{name}: on the direct link, frames arriving there",
                 stats.get("kind") in ("direct", "punched") and stats.get("on_direct", 0) >= 50, stats)
        s.expect(f"{name}: no media gap past {L5_MAX_GAP_MS} ms", 0 < stats.get("max_gap_ms", -1) <= L5_MAX_GAP_MS,
                 stats)
        s.expect(f"{name}: no frame lost to the move", stats.get("missing", -1) == 0 and stats.get("lost") == 0, stats)
    a.call_close()


def home(s, mapping, outer=None, forward=False, advertise=False, seed_relays=True, address_filtered=False):
    """A home node (--map) behind router `r` (192.168.1.0/24) and a seed on the internet (11.0.0.10); returns the home
    node and another node outside (11.0.0.20). `mapping`: the router's protocols (netlab's `mapping` keywords) or None
    for a router that maps nothing. `outer`: None, or the WAN subnet ("10.9.0" private, "100.64.0" a carrier's) of a
    second NAT between `r` and the internet. `seed_relays`: the seed serves circuit relay (the home parks there).
    `address_filtered`: `r` lets in, at the home node's port, a packet from any port of an address the node has sent to
    (address-dependent filtering, RFC 4787; Linux's own conntrack filters by port too)."""
    n = s.net
    n.bridge("inet0")
    n.bridge("home")
    n.host("seedns", "inet0", "11.0.0.10/24")
    n.host("c", "inet0", "11.0.0.20/24")
    if outer:
        n.bridge("outer")
        n.router("isp", "inet0", "11.0.0.2/24", "outer", f"{outer}.1/24", "cone")
        n.router("r", "outer", f"{outer}.2/24", "home", "192.168.1.1/24", "cone", wan_gateway=f"{outer}.1")
    else:
        n.router("r", "inet0", "11.0.0.2/24", "home", "192.168.1.1/24", "cone")
    if mapping is not None:
        n.mapping("r", s.out, **mapping)
    if address_filtered:  # the host's port opens to every port of each address it sent to, for two minutes
        rules = ("table ip adf {\n"
                 "  set contacted { type ipv4_addr; flags dynamic,timeout; timeout 120s; }\n"
                 "  chain track {\n    type filter hook forward priority -10;\n"
                 f'    iifname "lan" ip saddr 192.168.1.10 udp sport {PORT} update @contacted {{ ip daddr }}\n'
                 "  }\n"
                 "  chain admit {\n    type nat hook prerouting priority -100;\n"
                 f'    iifname "wan" ip saddr @contacted udp dport {PORT} dnat to 192.168.1.10:{PORT}\n'
                 "  }\n}\n")
        subprocess.run(["ip", "netns", "exec", "r", "nft", "-f", "-"], input=rules, text=True, check=True)
    if forward:  # the owner forwarded the port by hand
        rules = ("table ip forward {\n  chain pre {\n    type nat hook prerouting priority -100;\n"
                 f'    iifname "wan" udp dport {PORT} dnat to 192.168.1.10:{PORT}\n  }}\n}}\n')
        subprocess.run(["ip", "netns", "exec", "r", "nft", "-f", "-"], input=rules, text=True, check=True)
    n.host("h", "home", "192.168.1.10/24", "192.168.1.1")
    s.seed = s.node("seed", "seedns", "--relay" if seed_relays else "--map")  # --map: serving, no relay
    extra = ["--advertise", f"/ip4/11.0.0.2/udp/{PORT}/adp/2"] if advertise else []
    h = s.node("h", "h", "--map", "--seed", s.addr(s.seed, "11.0.0.10"), *extra)
    return h, s.node("c", "c")


def mapped_rules(s):
    out = subprocess.run(["ip", "netns", "exec", "r", "nft", "list", "chain", "inet", "filter", "prerouting_miniupnpd"],
                         capture_output=True, text=True).stdout
    return [line.strip() for line in out.splitlines() if "dnat" in line]


def mapped(s, protocol="pcp", **mapping):
    """M1 — a home node behind a router that maps (PCP first). Expect the mapped path at the router's address, verified
    and advertised; another node outside reaches it there, direct; the mapping deleted when the node stops."""
    h, c = home(s, mapping)
    verdict = h.climbed()
    s.expect("mapped", verdict.get("path") == "mapped" and verdict.get("mapping") == protocol, verdict)
    address = verdict.get("address", "")
    s.expect("at the router's address", address.startswith("/ip4/11.0.0.2/udp/"), verdict)
    s.expect("advertised", address in verdict.get("advertised", []), verdict)
    if address:
        c.register(h, address)
        reached = c.reach(h, 20000)
        s.expect("reached from outside, direct", reached.get("ok") and reached.get("kind") == "direct", reached)
    s.expect("the router holds the mapping", len(mapped_rules(s)) >= 1, mapped_rules(s))
    h.quit()
    s.nodes.remove(h)  # stopped: the scenario's close has nothing left to quit
    s.expect("deleted on stop", mapped_rules(s) == [], mapped_rules(s))


def mapped_upnp(s):
    """M2 — a router that maps by UPnP-IGD only. Expect the mapped path by UPnP."""
    mapped(s, protocol="upnp", pcp=False)


def outside_advertised(verdict):
    return [a for a in verdict.get("advertised", []) if any(f"/ip4/{net}." in a for net in ("11.0.0", "10.9.0",
                                                                                              "100.64.0"))]


def unmapped(s, mapping, outer, reason, **home_options):
    """No rung above relayed holds (`reason`): the home parks on the seed, and its verdict names it (HR004, HR005)."""
    h, c = home(s, mapping, outer, **home_options)
    verdict = h.climbed()
    s.expect(f"climbed short of mapped: {reason}", verdict.get("reason") == reason and
             verdict.get("path") in ("unreachable", "relayed"), verdict)
    verdict = h.verdict_until(lambda v: v.get("path") == "relayed")
    s.expect(f"relayed on the seed, still saying {reason}", verdict.get("path") == "relayed" and
             verdict.get("reason") == reason and verdict.get("relays") == [s.seed.peer_id], verdict)
    s.expect("nothing advertised from outside", not outside_advertised(verdict), verdict)
    return h, c


def double_nat(s):
    """M3 — the mapping router sits behind another NAT (10.9.0.0/24). Expect relayed on the seed, double_nat."""
    unmapped(s, {}, "10.9.0", "double_nat")


def carrier_nat(s):
    """M4 — the mapping router's WAN is a carrier NAT's (100.64.0.0/10). Expect relayed on the seed, carrier_nat."""
    unmapped(s, {}, "100.64.0", "carrier_nat")


def no_mapping(s):
    """M5 — a router that maps nothing. The seed's dial-back comes from another socket (v14.4) and the NAT's conntrack,
    which filters by port, keeps it out: the seed did not get in. Expect relayed on the seed, no_router_protocol (before
    v14.4 the seed's own link answered the dial-back, and the verdict said forward_unverified)."""
    unmapped(s, None, None, "no_router_protocol")


def address_filtered(s):
    """M10 — a router that maps nothing and filters by address alone: the seed's dial-back comes from another socket
    (v14.4) yet the same address, and gets in. That proves nothing (HR008): a third party cannot. Expect relayed on the
    seed, forward_unverified, and the dial-back seen passing (unproven, not blocked), so the filter is what was tested;
    another node outside does not reach the home at its NAT's address."""
    h, c = unmapped(s, None, None, "forward_unverified", address_filtered=True)
    verdict = h.reachability()
    s.expect("the seed's dial-back got in, and counted for nothing", verdict.get("dial_back_unproven") is True, verdict)
    c.register(h, f"/ip4/11.0.0.2/udp/{PORT}/adp/2/p2p/{h.peer_id}")
    reached = c.reach(h, 5000)
    s.expect("not reached from outside at the NAT's address, direct", not (reached.get("ok") and
             reached.get("kind") == "direct"), reached)


def hand_forward(s):
    """M6 — the owner forwarded the port by hand; the router maps nothing (HR008's cost). Without a configured address:
    unreachable, forward_unverified, no outside address. With it: direct at that address, reached from outside."""
    h, _ = home(s, None, forward=True)
    verdict = h.climbed()
    s.expect("unconfigured: forward_unverified", verdict.get("path") in ("unreachable", "relayed") and
             verdict.get("reason") == "forward_unverified" and not outside_advertised(verdict), verdict)
    h.quit()
    s.nodes.remove(h)
    for node in list(s.nodes):
        node.quit()
        s.nodes.remove(node)
    s.net.close()
    s.net = netlab.Topology()
    h, c = home(s, None, forward=True, advertise=True)
    verdict = h.climbed()
    address = verdict.get("address", "")
    s.expect("configured: direct at it", verdict.get("path") == "direct" and address.startswith("/ip4/11.0.0.2/"),
             verdict)
    if address:
        c.register(h, address)
        reached = c.reach(h, 20000)
        s.expect("reached from outside, direct", reached.get("ok") and reached.get("kind") == "direct", reached)


def reached_by_its_relays(s, dialer, h, what):
    """`dialer` opens a port to `h` knowing no address of it, only the relays it names; frames go both ways."""
    opened = dialer.port_open(h, 45000)
    s.expect(f"{what}: opened through the relay it names", opened.get("ok") and
             opened.get("kind") in ("relayed", "punched"), opened)
    if opened.get("ok"):
        sent = dialer.port_send(20)
        s.expect(f"{what}: frames both ways", sent.get("received") == 20, sent)
        dialer.port_close()


def relayed_home(s):
    """M7 — M5's home, parked on the seed (HR004). A node outside that knows no address of it, only the relays its
    row names (HR005), reaches it through them."""
    h, c = unmapped(s, None, None, "no_router_protocol")
    c.register(s.seed, s.addr(s.seed, "11.0.0.10"))  # a relay is a reachable node: its row gives its address
    c.relays(h, [s.seed])
    reached_by_its_relays(s, c, h, "the new dialer")


def lane_stall(s):
    """M11 — M7's home, whose IO lane stalls 8 s (a phone's suspended app) just after it sent the seed a reliable frame:
    the ack waits in its socket. Expect no path limit on its link to the seed after it (the stall is no congestion:
    pp-cpp-amp v9.11), and a node outside reaching it through the relay it names (the nested handshake's pieces are not
    dropped at the uplink: pp-cpp-amp v9.11; before, the stall held the path at its floor rate and every handshake
    burst lost its tail)."""
    h, c = unmapped(s, None, None, "no_router_protocol")
    stalled = h.stall(s.seed, 8000)
    s.expect("the home's lane stalls", stalled.get("ok"), stalled)
    time.sleep(10)  # the stall, and a housekeeping turn to publish the link's figures
    path = h.path(s.seed)
    s.expect("no path limit after the stall", path.get("ok") and path.get("path_limit_bytes_per_s") == 0, path)
    c.register(s.seed, s.addr(s.seed, "11.0.0.10"))
    c.relays(h, [s.seed])
    reached_by_its_relays(s, c, h, "after the home's stall")


def no_public_node(s):
    """M8 — M5's home with a seed that relays for nobody: its park finds no node. Expect unreachable, no_public_node,
    no relays named."""
    h, _ = home(s, None, seed_relays=False)
    verdict = h.verdict_until(lambda v: v.get("reason") == "no_public_node")
    s.expect("unreachable: no_public_node", verdict.get("path") == "unreachable" and
             verdict.get("reason") == "no_public_node" and not verdict.get("relays"), verdict)


def mixed_versions(s):
    """M9 — HR007: a released node (LAB_RELEASED_NODE: its lab node, mounted by run.sh) and a new one both reach a
    relayed home. The released dialer knows nothing of relays: it is given the home's row addresses (its LAN ones)
    and walks its own seed for a circuit, as released apps do. The new dialer uses the relays the home names."""
    released = os.environ.get("LAB_RELEASED")
    if not released:
        s.expect("a released node to run (LAB_RELEASED_NODE)", False, "unset")
        return
    h, c = unmapped(s, None, None, "no_router_protocol")
    seed = s.addr(s.seed, "11.0.0.10")
    s.net.host("old", "inet0", "11.0.0.30/24")
    binary, s.binary = s.binary, released
    try:
        old = s.node("old", "old", "--seed", seed)
    finally:
        s.binary = binary
    old.register(h, s.addr(h, "192.168.1.10"))  # what its row gives a released reader: the home's own addresses
    reached = old.reach(h, 45000)
    s.expect("the released dialer: reached by its own circuit walk", reached.get("ok") and
             reached.get("kind") in ("relayed", "punched"), reached)
    if reached.get("ok"):
        echoed = old.echo(h, 20)
        s.expect("the released dialer: echo", echoed.get("received") == 20, echoed)
    c.register(s.seed, seed)
    c.relays(h, [s.seed])
    reached_by_its_relays(s, c, h, "the new dialer")


def dht_without_its_seed(s):
    """D1 — a seed and six nodes that take part in the DHT (docs/DHT.md), each in its own /24 on one network, k = 3, so
    no node holds every record and a lookup has to walk. Once every node has published and holds contacts, the seed
    stops. Expect every node to find every other node's record from the nodes alone, some by a walk, and a node to reach
    another it was given no address of, direct, through its port (the port's open looks it up). Every node has
    published: and settled, its last publish finding the same closest as the one before, or published a third time (a
    record that went out before its closest joined is put out again until then)."""
    n = s.net
    n.bridge("inet0")
    n.host("seed", "inet0", "11.0.0.10/16")
    seed = s.node("seed", "seed", "--dht", "--dht-k", "3")
    seed_addr = s.addr(seed, "11.0.0.10")
    nodes = []
    for i in range(1, 7):
        name = f"d{i}"
        n.host(name, "inet0", f"11.0.{i}.10/16")  # its own /24: the table keeps at most 2 per /24 per bucket
        nodes.append(s.node(name, name, "--dht", "--dht-k", "3", "--seed", seed_addr))

    def settled(status):
        # Published where the closest are now: settled (the closest stood still between two publishes), or a third
        # publish, which walked a DHT every node had joined (the nodes start together; the third goes 180 s in). A walk
        # that missed a peer can move the closest again after that: the DHT's own noise, not a record left behind.
        publishes = status.get("self_publishes", 0)
        return (status.get("participate") and publishes >= 1 and
                (status.get("publish_settle_seconds", -1) == 0 or publishes >= 3) and
                status.get("routing_contacts", 0) >= 2)

    statuses = {}
    end = time.monotonic() + 300  # the settle publishes: 60 s, then 120 s
    while time.monotonic() < end:
        statuses = {node.name: node.dht_status() for node in nodes}
        if all(settled(status) for status in statuses.values()):
            break
        time.sleep(2)
    s.expect("every node published where the closest are, and holds contacts", all(settled(status) for status in statuses.values()),
             {name: {key: status.get(key) for key in ("self_publishes", "publish_settle_seconds", "last_publish_targets",
                                                       "routing_contacts", "cached_records")}
              for name, status in statuses.items()})
    time.sleep(5)  # the last stores land

    seed.quit()
    s.nodes.remove(seed)

    found, walked, missed = 0, 0, []
    for a in nodes:
        for i, b in enumerate(nodes):
            if a is b:
                continue
            answer = a.dht_find(b, 20000)
            own_address = f"/ip4/11.0.{i + 1}.10/"
            if (answer.get("ok") and answer.get("record_peer") == b.peer_id and
                    any(ma.startswith(own_address) for ma in answer.get("multiaddrs") or [])):
                found += 1
                walked += 0 if answer.get("from_cache") else 1
            else:
                missed.append(f"{a.name} → {b.name}: {answer}")
    pairs = len(nodes) * (len(nodes) - 1)
    s.expect("every node finds every other node's record, the seed gone", found == pairs,
             {"found": found, "of": pairs, "missed": missed})
    s.expect("some found by a walk, not held already", walked > 0, {"walked": walked, "of": found})

    ported = nodes[0].port_echo(nodes[-1], 20)
    s.expect("a port reaches a node it was given no address of, direct", ported.get("received") == 20 and
             ported.get("kind") == "direct", ported)


SCENARIOS = {
    "L1": same_lan,
    "L2": punched,
    "L3": relayed,
    "L4": relayed_then_direct,
    "L5": live_call_upgrades,
    "M1": mapped,
    "M2": mapped_upnp,
    "M3": double_nat,
    "M4": carrier_nat,
    "M5": no_mapping,
    "M6": hand_forward,
    "M7": relayed_home,
    "M8": no_public_node,
    "M9": mixed_versions,
    "M10": address_filtered,
    "M11": lane_stall,
    "D1": dht_without_its_seed,
}

if __name__ == "__main__":
    sys.exit(run(SCENARIOS, MeshNode))
