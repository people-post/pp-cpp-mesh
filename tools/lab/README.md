# The mesh's lab

pp-cpp-mesh owns reach, punch and relay, so it checks them on real network shapes itself (pp-dude capability-repos
CR031, NETWORK_LAYERS § *The mesh's own lab*). Before the mesh is tagged, the lab should be green (its nightly, or a
run by hand).

- **`pp-mesh-lab-node`** (`LabNode.cpp`; build with `-DPP_MESH_BUILD_LAB=ON`): a `MeshHost` on a real UDP socket, wired
  as a product wires it (the mesh's connectivity, a `PeerReachCoordinator` with the bootstrap-seed park), serving an
  echo protocol. Commands on stdin, answers on stdout, one JSON object per line:

  | In | Out |
  |---|---|
  | `{"cmd":"register","peer":P,"multiaddr":M}` | `{"event":"register","ok":…}` (through the mesh's dial registry) |
  | `{"cmd":"reach","peer":P,"timeout_ms":N}` | `{"event":"reach","ok":…,"kind":"direct"\|"punched"\|"relayed","ms":…}` |
  | `{"cmd":"echo","peer":P,"count":N,"timeout_ms":N}` | `{"event":"echo","ok":…,"sent":…,"received":…,"relayed":…}` |
  | `{"cmd":"park","timeout_ms":N}` | `{"event":"park","ok":…}` (park on a bootstrap seed, as a callee does) |
  | `{"cmd":"warm","peer":P}` | `{"event":"warm","ok":true}` (keep the link up while idle, as a product holds one) |
  | `{"cmd":"snapshot"}` | `{"event":"snapshot",…}` (the operator snapshot: links, datagrams, relay) |
  | `{"cmd":"quit"}` | exits 0 |

  Flags: `--port N`, `--relay` (serve circuit relay), `--seed <multiaddr>` (repeatable: a bootstrap seed, rendezvous
  relay and punch introducer), `--introducer <multiaddr>` (repeatable: one that only introduces punches). It prints `{"event":"ready","peer_id":…,"listen":[…]}` first.
- **The labs' machinery is pp-cpp-amp's** (`tools/lab` there; this build fetches it): `netlab.py` (namespaces, NAT
  and core routers, netem, conntrack, the runner), `labnode.py` (drives a node), the container, `nightly_issues.py`.
  Here: `lab.py` (`MeshNode`, the scenarios), `run.sh` (it mounts Amp's; `LAB_LIB` to use another copy), and
  `smoke.py <node> <LAN IPv4>` (two nodes on this machine, a direct reach and an echo).
- **The container** (Amp's): one privileged container builds each scenario's network from
  namespaces — a namespace per host, routers doing NAT with nftables (cone: Linux's port-keeping masquerade;
  symmetric: `fully-random`), core routers between two edges (a routed "internet" on 11.0.0.0/16, which the mesh
  counts as public and which never leaves the container), `tc netem` for latency. The node is built on the host and
  mounted in; the image is the host's distribution. When a scenario fails, each NAT router's conntrack table is kept
  beside the nodes' logs.

  `tools/lab/run.sh <pp-mesh-lab-node> [--repeat N] [scenario …]` (needs Docker; logs and `summary.json` in `LAB_OUT`,
  default `./lab-out`). **Nightly** on `main` (`.github/workflows/lab-nightly.yml`, as pp-dude's lab): every scenario three
times; a failing scenario opens or updates an issue labelled `lab-nightly`, and one that passes again closes it. Not on
pull requests: run it by hand (`workflow_dispatch`, or `run.sh` locally) for a change to reach, punch, relay or the host.

  | Scenario | Shape | Expect |
  |---|---|---|
  | L1 | Two peers on one LAN behind a router; a relay seed outside | A direct link (the same-LAN dial) |
  | L2 | Each peer behind its own cone NAT, two core routers between, 20 ms per access link; an introducer | A punched link, usable (NAT primers and a hold before the burst; without them a NAT gave its side another port and 5 punches in 10 failed) |
  | L3 | Each peer behind its own symmetric NAT; a relay seed | A relayed link (the target parked on the relay) |

  Next: L4 (relayed, then a direct path opens: open channels stay, new ones go direct), L5 (CGNAT), L6 (L3 under loss).
