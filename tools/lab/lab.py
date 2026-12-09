#!/usr/bin/env python3
"""The mesh's lab (tools/lab/README.md): network shapes built from namespaces, lab nodes in them, and what the mesh
must do on each shape. Runs inside the lab's privileged container (run.sh); exits non-zero when a scenario fails.

The "internet" has public-looking addresses (11.0.0.0/16: public to the mesh; they never leave the container). A flat
one is a bridge on 11.0.0.0/24; a routed one puts two core routers between the edges, as the real one has hops between
two homes — what a NAT primer (a punch's low-TTL datagram) needs to die on before the peer's NAT. A LAN is a bridge
behind a router namespace doing NAT with nftables: cone (Linux's masquerade keeps the port: the same mapping for every
destination) or symmetric (`fully-random`: a new port per destination). Every node listens on 4001.
"""

import argparse
import json
import os
import subprocess
import sys
import time
import traceback

from labnode import LabNode

PORT = 4001
# veth names are unique for the whole run: a namespace's removal takes its pairs with it, but not at once.
_veth_count = 0


def sh(cmd):
    subprocess.run(cmd, shell=True, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


class Topology:
    """Namespaces, bridges and veth pairs; all removed on close."""

    def __init__(self):
        self.namespaces = []
        self.routers = []
        self.bridges = []
        self.host_veths = []

    def bridge(self, name):
        sh(f"ip link add {name} type bridge && ip link set {name} up")
        self.bridges.append(name)

    def namespace(self, name):
        sh(f"ip netns add {name} && ip -n {name} link set lo up")
        self.namespaces.append(name)

    def attach(self, ns, ifname, bridge, cidr, gateway=None):
        global _veth_count
        _veth_count += 1
        host, peer = f"vh{_veth_count}", f"vp{_veth_count}"
        self.host_veths.append(host)
        sh(f"ip link add {host} type veth peer name {peer}")
        sh(f"ip link set {peer} netns {ns} && ip -n {ns} link set {peer} name {ifname}")
        sh(f"ip -n {ns} addr add {cidr} dev {ifname} && ip -n {ns} link set {ifname} up")
        sh(f"ip link set {host} master {bridge} && ip link set {host} up")
        if gateway:
            sh(f"ip -n {ns} route add default via {gateway}")

    def host(self, name, bridge, cidr, gateway=None):
        self.namespace(name)
        self.attach(name, "eth0", bridge, cidr, gateway)

    def router(self, name, wan_bridge, wan_cidr, lan_bridge, lan_cidr, nat, wan_gateway=None):
        """A NAT router: `nat` is "cone" or "symmetric"."""
        self.namespace(name)
        self.routers.append(name)
        self.attach(name, "wan", wan_bridge, wan_cidr, wan_gateway)
        self.attach(name, "lan", lan_bridge, lan_cidr)
        sh(f"ip netns exec {name} sysctl -qw net.ipv4.ip_forward=1")
        flags = " fully-random" if nat == "symmetric" else ""
        rules = (
            "table ip nat {\n"
            "  chain post {\n"
            "    type nat hook postrouting priority 100;\n"
            f'    oifname "wan" masquerade{flags}\n'
            "  }\n"
            "}\n"
        )
        subprocess.run(["ip", "netns", "exec", name, "nft", "-f", "-"], input=rules, text=True, check=True)

    def core(self, name, links, routes):
        """A core router: `links` are (bridge, cidr) it sits on, `routes` (prefix, via) it adds."""
        self.namespace(name)
        for index, (bridge, cidr) in enumerate(links):
            self.attach(name, f"c{index}", bridge, cidr)
        sh(f"ip netns exec {name} sysctl -qw net.ipv4.ip_forward=1")
        for prefix, via in routes:
            sh(f"ip -n {name} route add {prefix} via {via}")

    def routed_internet(self):
        """Edges A (11.0.1.0/24) and B (11.0.2.0/24), joined through core1 – mid (11.0.0.0/24) – core2: an edge is
        four hops from the other's router. Services sit on mid (11.0.0.10, …): `service_routes` reach both edges."""
        for bridge in ("edgea", "mid", "edgeb"):
            self.bridge(bridge)
        self.core("core1", [("edgea", "11.0.1.1/24"), ("mid", "11.0.0.1/24")], [("11.0.2.0/24", "11.0.0.2")])
        self.core("core2", [("edgeb", "11.0.2.1/24"), ("mid", "11.0.0.2/24")], [("11.0.1.0/24", "11.0.0.1")])

    def service_routes(self, ns):
        sh(f"ip -n {ns} route add 11.0.1.0/24 via 11.0.0.1")
        sh(f"ip -n {ns} route add 11.0.2.0/24 via 11.0.0.2")

    def netem(self, ns, ifname, spec):
        sh(f"ip netns exec {ns} tc qdisc add dev {ifname} root netem {spec}")

    def close(self):
        for ns in reversed(self.namespaces):
            subprocess.run(["ip", "netns", "del", ns], stderr=subprocess.DEVNULL)
        for veth in self.host_veths:
            subprocess.run(["ip", "link", "del", veth], stderr=subprocess.DEVNULL)
        for bridge in self.bridges:
            subprocess.run(["ip", "link", "del", bridge], stderr=subprocess.DEVNULL)


class Scenario:
    """A topology, its nodes, and the checks; `failures` says what did not hold."""

    def __init__(self, name, binary, out):
        self.name, self.binary, self.out = name, binary, out
        self.net = Topology()
        self.nodes = []
        self.failures = []
        self.results = {}

    def node(self, name, ns, *args):
        node = LabNode(
            self.binary,
            name,
            ["--port", str(PORT), *args],
            prefix=["ip", "netns", "exec", ns],
            log_path=os.path.join(self.out, f"{self.name}-{name}.log"),
        )
        self.nodes.append(node)
        return node

    @staticmethod
    def addr(node, ip):
        return f"/ip4/{ip}/udp/{PORT}/adp/2/p2p/{node.peer_id}"

    def expect(self, what, ok, detail):
        self.results[what] = detail
        if not ok:
            self.failures.append(f"{what}: {detail}")

    def close(self):
        if self.failures:  # what each NAT mapped, for the failure's reader (e.g. a port changed under a race)
            for router in self.net.routers:
                with open(os.path.join(self.out, f"{self.name}-{router}.conntrack"), "w") as f:
                    subprocess.run(["ip", "netns", "exec", router, "conntrack", "-L", "-p", "udp"], stdout=f,
                                   stderr=subprocess.STDOUT)
        for node in self.nodes:
            node.quit()
        self.net.close()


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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--node", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--repeat", type=int, default=1, help="run each scenario this many times; every run must pass")
    parser.add_argument("scenarios", nargs="*")
    args = parser.parse_args()
    names = args.scenarios or list(SCENARIOS)
    runs = [name if args.repeat == 1 else f"{name}#{i + 1}" for name in names for i in range(args.repeat)]
    summary = {}
    for run in runs:
        name = run.split("#")[0]
        s = Scenario(run.replace("#", "-"), args.node, args.out)
        began = time.monotonic()
        try:
            SCENARIOS[name](s)
        except Exception:  # a scenario that breaks is a failure, with its trace
            s.failures.append(traceback.format_exc().strip().splitlines()[-1])
        finally:
            s.close()
        summary[run] = {
            "ok": not s.failures,
            "seconds": round(time.monotonic() - began, 1),
            "failures": s.failures,
            "results": s.results,
        }
        print(f"{run}: {'ok' if not s.failures else 'FAILED'} ({summary[run]['seconds']} s)", flush=True)
        for failure in s.failures:
            print(f"  {failure}", flush=True)
    with open(os.path.join(args.out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2, default=str)
    return 0 if all(r["ok"] for r in summary.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
