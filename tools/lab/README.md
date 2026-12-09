# The mesh's lab

pp-cpp-mesh owns reach, punch and relay, so it checks them on real network shapes itself (pp-dude capability-repos
CR031, NETWORK_LAYERS § *The mesh's own lab*). The lab is required to tag the mesh.

- **`pp-mesh-lab-node`** (`LabNode.cpp`; build with `-DPP_MESH_BUILD_LAB=ON`): a `MeshHost` on a real UDP socket, wired
  as a product wires it (the mesh's connectivity, a `PeerReachCoordinator` with the bootstrap-seed park), serving an
  echo protocol. Commands on stdin, answers on stdout, one JSON object per line:

  | In | Out |
  |---|---|
  | `{"cmd":"register","peer":P,"multiaddr":M}` | `{"event":"register","ok":…}` (through the mesh's dial registry) |
  | `{"cmd":"reach","peer":P,"timeout_ms":N}` | `{"event":"reach","ok":…,"kind":"direct"\|"punched"\|"relayed","ms":…}` |
  | `{"cmd":"echo","peer":P,"count":N,"timeout_ms":N}` | `{"event":"echo","ok":…,"sent":…,"received":…,"relayed":…}` |
  | `{"cmd":"park","timeout_ms":N}` | `{"event":"park","ok":…}` (park on a bootstrap seed, as a callee does) |
  | `{"cmd":"snapshot"}` | `{"event":"snapshot",…}` (the operator snapshot: links, datagrams, relay) |
  | `{"cmd":"quit"}` | exits 0 |

  Flags: `--port N`, `--relay` (serve circuit relay), `--seed <multiaddr>` (repeatable: a bootstrap seed, rendezvous
  relay and punch introducer), `--introducer <multiaddr>` (repeatable: one that only introduces punches). It prints `{"event":"ready","peer_id":…,"listen":[…]}` first.
- **`labnode.py`**: drives nodes (optionally inside a network namespace, through a command prefix) and waits on their
  answers. **`smoke.py <node> <LAN IPv4>`**: two nodes on this machine, a direct reach and an echo.
- **Next:** one privileged container that builds the topologies from network namespaces (NAT with nftables: cone,
  symmetric, CGNAT; `tc netem`), and the scenarios L1–L6.
