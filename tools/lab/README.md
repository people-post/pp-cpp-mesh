# The mesh's lab

pp-cpp-mesh owns reach, punch and relay, so it checks them on real network shapes itself. Before the mesh is tagged,
the lab should be green (its nightly, or a run by hand).

- **`pp-mesh-lab-node`** (`LabNode.cpp`; build with `-DPP_MESH_BUILD_LAB=ON`): a `MeshHost` on a real UDP socket, wired
  as a product wires it (the mesh's connectivity, a `PeerReachCoordinator` with the bootstrap-seed park), serving an
  echo protocol. Commands on stdin, answers on stdout, one JSON object per line:

  | In | Out |
  |---|---|
  | `{"cmd":"register","peer":P,"multiaddr":M}` | `{"event":"register","ok":…}` (through the mesh's dial registry) |
  | `{"cmd":"reach","peer":P,"timeout_ms":N}` | `{"event":"reach","ok":…,"kind":"direct"\|"punched"\|"relayed","ms":…}` |
  | `{"cmd":"echo","peer":P,"count":N,"timeout_ms":N}` | `{"event":"echo","ok":…,"sent":…,"received":…,"relayed":…}` |
  | `{"cmd":"port_echo","peer":P,"count":N,"timeout_ms":N}` | the same through the mesh's port (`MeshPort`: reach + open in one); `"kind"`: the channel's link (`direct`\|`punched`\|`relayed`) |
  | `{"cmd":"port_open","peer":P,"timeout_ms":N}` | `{"event":"port_open","ok":…,"kind":…}` (the channel held) |
  | `{"cmd":"port_send","count":N,"timeout_ms":N}` | `{"event":"port_send","ok":…,"received":…,"kind":…}` (on the held channel; `kind`: its link now, `gone` when it went) |
  | `{"cmd":"port_close"}` | `{"event":"port_close","ok":true}` |
  | `{"cmd":"upgrade","peer":P,"timeout_ms":N}` | `{"event":"upgrade","ok":…,"direct_links":…,"relayed_links":…}` (punch a relayed peer direct, the circuit's relay introducing) |
  | `{"cmd":"park","timeout_ms":N}` | `{"event":"park","ok":…}` (park on a bootstrap seed, as a callee does) |
  | `{"cmd":"warm","peer":P}` | `{"event":"warm","ok":true}` (keep the link up while idle, as a product holds one) |
  | `{"cmd":"call","peer":P,"timeout_ms":N}` | `{"event":"call","ok":…,"kind":…,"ms":…}` (a call on the mesh's live paths, `LivePaths`: control, hello, media on the answer — ready; one call held at a time, an answered one too) |
  | `{"cmd":"call_upgrade","on":B}` | `{"event":"call_upgrade","ok":…}` (the held call's auto-upgrade: onto a direct link as soon as one is up) |
  | `{"cmd":"call_stream","interval_ms":N}` / `{"cmd":"call_stream_stop"}` | a media frame every N ms from a thread of its own (a capture thread) / stop: `"sent"` |
  | `{"cmd":"call_state"}` | `{"event":"call_state","kind":…,"gen":…,"standby":…,"retiring":…,"reconnecting":…}` |
  | `{"cmd":"call_stats"}` | `{"event":"call_stats","received":…,"missing":…,"max_gap_ms":…,"on_relayed":…,"on_direct":…,"kind":…}` (the frames this end received, the longest wait between two, the path each came on) |
  | `{"cmd":"call_close"}` | `{"event":"call_close","ok":true}` (with the call's bye) |
  | `{"cmd":"snapshot"}` | `{"event":"snapshot",…}` (the operator snapshot: links, datagrams, relay) |
  | `{"cmd":"reachability"}` | `{"event":"reachability","path":…,"reason":…,"address":…,"relays":[…],"advertised":[…],…}` (the verdict; `probing` while a climb runs) |
  | `{"cmd":"climb"}` | `{"event":"climb","ok":true}` (climb again now) |
  | `{"cmd":"relays","peer":P,"relays":[R…]}` | `{"event":"relays","ok":true}` (the relays P names, as its row says: a port's open tries them) |
  | `{"cmd":"dht_find","peer":P,"timeout_ms":N}` | `{"event":"dht_find","ok":…,"record_peer":…,"multiaddrs":[…],"from_cache":…}` (P's record from the DHT: a lookup, or the record this node held) |
  | `{"cmd":"dht_status"}` | `{"event":"dht_status",…}` (the DHT's operator status: `routing_contacts`, `self_publishes`, `cached_records`, …; `advertised`, the addresses its record publishes; `query_peers`) |
  | `{"cmd":"quit"}` | exits 0 |

  Flags: `--port N`, `--relay` (serve circuit relay), `--dht` (take part in the DHT, as an always-on node: serve it,
  publish its record, walk lookups; it climbs, so the record publishes the address a dial-back verified), `--dht-k N`
  (the DHT's k), `--seed <multiaddr>` (repeatable: a bootstrap seed, rendezvous
  relay and punch introducer), `--introducer <multiaddr>` (repeatable: one that only introduces punches). It prints `{"event":"ready","peer_id":…,"listen":[…]}` first.
- **The labs' machinery is pp-cpp-amp's** (`tools/lab` there; this build fetches it): `netlab.py` (namespaces, NAT
  and core routers, netem, conntrack, the runner), `labnode.py` (drives a node), the container, `nightly_issues.py`.
  Here: `lab.py` (`MeshNode`, the scenarios), `run.sh` (it mounts Amp's; `LAB_LIB` to use another copy), and
  `smoke.py <node> <LAN IPv4>` (two nodes on this machine, a direct reach and an echo).
- **The container** (Amp's): one privileged container builds each scenario's network from
  namespaces — a namespace per host, routers doing NAT with nftables (cone: Linux's port-keeping masquerade;
  symmetric: `fully-random`), core routers between two edges (a routed "internet" on 11.0.0.0/16, which the mesh
  counts as public and which never leaves the container), `tc netem` for latency. The node is built on the host and
  mounted in; the image is the host's distribution (`LAB_BASE_IMAGE` names another). When a scenario fails, each NAT
  router's conntrack table is kept beside the nodes' logs. M1–M4 need the image's miniupnpd to take
  `ext_allow_private_ipv4` (2.3.9 does, Debian 13's; 2.3.4, Ubuntu 24.04's, refuses its config and a private WAN
  address): on an older one the router's log (`<router>-miniupnpd.log`) says so and the climb finds no mapping.

  `tools/lab/run.sh <pp-mesh-lab-node> [--repeat N] [scenario …]` (needs Docker; logs and `summary.json` in `LAB_OUT`,
  default `./lab-out`; `LAB_RELEASED_NODE`: a released lab node, for M9). **Nightly** on `main`
  (`.github/workflows/lab-nightly.yml`): every scenario three times in a Debian 13 image on an Ubuntu runner, M9
  against v14.1.1's lab node (built beside this one); a failing scenario opens or updates an issue labelled
  `lab-nightly`, and one that passes again closes it. Not on pull requests: run it by hand (`workflow_dispatch`, or
  `run.sh` locally) for a change to reach, punch, relay or the host.

  | Scenario | Shape | Expect |
  |---|---|---|
  | L1 | Two peers on one LAN behind a router; a relay seed outside | A direct link (the same-LAN dial) |
  | L2 | Each peer behind its own cone NAT, two core routers between, 20 ms per access link; an introducer | A punched link, usable (NAT primers and a hold before the burst; without them a NAT gave its side another port and 5 punches in 10 failed) |
  | L3 | Each peer behind its own symmetric NAT; a relay seed | A relayed link (the target parked on the relay) |
  | L4 | L2's shape with a relay seed in the middle; each peer drops the other's NAT's UDP, then stops | A port's channel opens relayed; once a direct link lands (the relay introduces a punch) the open channel stays on its relayed link and a new open goes direct |
  | L5 | L4's shape; a call on the live paths carrying media both ways (a frame every 20 ms) | The call opens relayed; once the drops go and the relay introduces a punch, the call (auto-upgrade) migrates onto the direct link make-before-break: at both ends on it, frames arriving there, no gap past 250 ms, no frame missing |
  | M1 | A home node (`--map`) behind a router running miniupnpd (Amp's netlab `mapping`), a relay seed and another node outside | The climb ends `mapped` by PCP at the router's address, advertised; the node outside reaches it there, direct; the router's mapping is gone once the node stops |
  | M2 | M1 with UPnP-IGD only | `mapped` by UPnP |
  | M3 | The mapping router behind another NAT (10.9.0.0/24) | The climb short of mapped, `double_nat`; then `relayed`, parked on the seed and naming it; no outside address advertised |
  | M4 | The mapping router behind a carrier NAT (100.64.0.0/10) | As M3, `carrier_nat` |
  | M5 | A router that maps nothing | As M3, `no_router_protocol`: the seed's dial-back, from another socket (v14.4), is kept out by the NAT (before v14.4 the seed's own link answered it: `forward_unverified`) |
  | M6 | M5 with a port forwarded by hand on the router | Without a configured address: `forward_unverified`, no outside address; with `--advertise`: `direct` at it, reached from outside |
  | M7 | M5; the node outside knows no address of the home, only the relays it names (and the relay's address) | A port opens to it through the named relay; frames both ways (HR005) |
  | M8 | M5 with a seed that relays for nobody | `unreachable`, `no_public_node`, no relays named (HR004) |
  | M9 | M5, with a released node's lab node outside too (`LAB_RELEASED_NODE`) | The released dialer, given the home's own addresses, reaches it by its own circuit walk over its seed; the new dialer by the relays the home names (HR007) |
  | M10 | M5 with a router that filters by address alone (RFC 4787's address-dependent filtering: any port of an address the home sent to gets in) | As M5, `forward_unverified`: the seed's dial-back, from another socket of its address (v14.4), gets in and counts for nothing (`dial_back_unproven`); the node outside does not reach the home at the NAT's address, direct |
  | M11 | M7's home, whose IO lane stalls 8 s just after it sent the seed a reliable frame (a suspended app) | No path limit on its link to the seed after it (the stall is no congestion); a node outside reaches it through the relay it names, frames both ways (pp-cpp-amp v9.11: before, the stall held the path at its floor rate and the nested handshake's tail was dropped at the uplink on every resend) |
  | D1 | A seed and six nodes that take part in the DHT, each in its own /24 on one network, k = 3 | Once every node has published where the closest are (settled: its last publish found the same closest as the one before; or a third publish, after every node joined) and holds contacts, the seed stops: every node finds every other node's record from the nodes alone, some by a walk (not held already); a node reaches another it was given no address of, direct, through its port (the open looks it up) |

  L1–L3 also open through the mesh's port (`port_echo`) and expect its channel on the same kind of link. L4 needs
  pp-cpp-amp v7.5 (its port takes a direct link over a relayed one under the key; v7.4 kept opening relayed).

  L5 is the live paths' (v11.4): the move an app's calls make, on real NATs.

  Next: L6 (CGNAT), L7 (L3 under loss).
