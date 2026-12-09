# pp-cpp-mesh

The mesh layer on [pp-cpp-amp](https://github.com/people-post/pp-cpp-amp): a mesh host and the
services it composes — connectivity (dial registry, listen book), reach and rendezvous, reachability
(dial-back, hole punching, LAN mDNS, UPnP), a DHT, a directory, and circuit and media relays (both
ends). Namespace `pp::mesh`, includes `mesh/…`.

It moved here from [pp-dude](https://github.com/people-post/pp-dude) (`src/domain/mesh/`) with
its history; pp-browser and its headless node `pp-node` are its first consumers.

## Rules

- **Dependencies:** [pp-cpp-common](https://github.com/people-post/pp-cpp-common),
  [pp-cpp-crypto](https://github.com/people-post/pp-cpp-crypto) and pp-cpp-amp only (plus the
  vendored miniupnpc, off by default). No application code: quoted includes are `mesh/…` or a
  dependency's (`common/…`, `crypto/…`, `amp/…`) — `scripts/check_layers.sh` holds the line.
- **Protocols and bytes, not product types.** Product policy (which peers make good hops, contacts,
  UI) stays with the app and is pushed in as snapshots.
- **Threads:** control runs on the mesh's I/O lane; the host gives each instance `work` / `blocking`
  executors and a metrics registry; the mesh never calls app code synchronously —
  [docs/THREADING.md](docs/THREADING.md).
- **Wire IDs are contracts.** The mesh's protocol ids are `/pp-mesh/…` (and the mDNS service type
  `_pp-mesh._udp`); an id names the repo that owns it, never an app. Renaming one breaks every
  deployed peer.

## Layout

| Folder (`include/mesh/`, `src/`) | Library | What |
|----------------------------------|---------|------|
| `types/` (not here) | `pp_mesh_types` | Vocabulary shared with app code: directory rows, hops, relay scope, address disclosure, public address, media channel, config, the executors a host gives a mesh (`MeshExecutors`). Its own repo since v11.1, [pp-cpp-mesh-types](https://github.com/people-post/pp-cpp-mesh-types) (pinned in `cmake/PpMeshDeps.cmake`): pp-cpp-common only, so an app's lower layers use it without Amp or the mesh |
| `shared/`, `l4/shared/` | `pp_mesh_shared` | Protocol IDs, channel policies, frame bodies |
| `reachability/` | `pp_mesh_reachability` | Reachability engine, dial-back, punch, LAN mDNS, UPnP |
| `dht/` | `pp_mesh_dht` | DHT records, store, server and client |
| `discovery/` | `pp_mesh_discovery` | Directory protocol, name directory, directory cache; the row: [docs/DIRECTORY.md](docs/DIRECTORY.md); the protocol: [MESH_DIRECTORY_AMP](docs/contracts/MESH_DIRECTORY_AMP.md) |
| `l4/circuit/` | `pp_mesh_circuit` | Circuit relay (serve / client) |
| `l4/media_relay/` | `pp_mesh_media_relay` | Media relay (serve / client) |
| `host/` | `pp_mesh_host` | `MeshHost`: composes the services above on one Amp stack |
| `reach/` | `pp_mesh_reach` | Peer reach, circuit hop reach, rendezvous, punch walk |
| `connectivity/` | `pp_mesh_connectivity` | `MeshConnectivity`: dial registry, listen book |
| `media_plane/` | `pp_mesh_media_plane` | `MeshMediaRelay`, `MediaRelayAttach` |
| `testing/` | `pp_mesh_testing` | In-memory Amp harnesses, for these tests and consumers' (not in `pp_mesh`) |

Each folder under `src/` has its own `CMakeLists.txt` defining its library, and its unit tests in a
`tests/` beside its sources (`src/<folder>/tests/*_test.cpp` → `pp_mesh_<folder>_test`). A library's
`DEPS` are its allowed include edges; a test sits with the highest library it includes and may use
the harnesses (`pp_mesh_testing`) on top. `pp_mesh` links them all but `testing`.

## The host methods

A host (pp-node, pp-cpp-core's node services, pp-cpp-comms, pp-dude) reads and sets a mesh through `MeshHost`'s host
methods (pp-dude capability-repos CR031, step 4b; more at v11.3, step 8), not through the pointers it also hands out
(`Amp()`, `AmpDht()`, `AmpDirectory()`, the relay servers, `Reachability()`), which leave at v12:

- **Identity and peers:** `LocalPeerId`, `RegisterEndpoint`, `SetAdvertisedNodeInfo`, `RemoteCapability`,
  `AddLinkEventListener` / `RemoveLinkEventListener`, `WireVersions`.
- **Services:** `Serving` (circuit relay, media relay, DHT, directory), `SetCircuitRelayServeInbound` /
  `SetMediaRelayServeInbound`, `SetCircuitRelayAdmission` / `SetMediaRelayAdmission`, `SetDirectoryNodes` (a list
  pushed) or `SetDirectoryNodesProvider` (pulled at each request, on the `work` executor; false until the directory
  runs).
- **What the mesh knows of others** (v11.3): `DhtNodes()` — the DHT records this node holds (`PeerRoutingRecord`;
  candidate relays and hops); `ListDirectoryNodes(done)` — the directory's query peers' node list (`done` on the io
  lane; NotStarted at once while down; a request still queued when the mesh stops goes unanswered).
- **The io lane's slow turns** (v11.3): `AddSlowTurnObserver(threshold, observer)` / `RemoveSlowTurnObserver(id)` —
  the host owns Amp's one slow-turn reporter and tells each observer the turns that reached its threshold, on the
  driver thread after the turn. Kept across `Stop` and `Start`: one added while Amp is down applies when it starts.
- **Operators:** `OperatorSnapshot` (`MeshOperatorSnapshot`: links, open channels by protocol, datagrams, budgets,
  relay and DHT stats, reachability, the pump's busy share), `DhtOpsStatusJson`, `ReachabilityOpsStatusJson`.
- **The chat port** (`IChatPeerLinks`) gains `ClearWarm`, beside `MarkWarm`.
- **The protocol port, a protocol to a peer** (`MeshConnectivity::Port(protocol_id, policy)` → `MeshPort`, step 4c-4;
  Amp's `ProtocolPort` is the other half, a protocol on a link): `Serve`, `StopServing`, `Open(peer_id, within,
  handlers, done)`, `Warm` / `ClearWarm`. An open reaches the peer first (dial, punch or relay, with the bootstrap-seed
  park), then opens through Amp's port by PeerId, within `within`, with one `PortOpenErr`. Null while not wired; a
  rewire or stop detaches it (its opens answer `LinkGone`): make a new port after one.
  - **By class and link** (v11.3, Amp v7.7): `Port(protocol_id, PortPolicies)` takes a policy per channel class — a
    call's control and media on one protocol id; `Serve` binds each inbound with its class's (`PortChannel::cls`).
    `Open(link, cls, within, handlers, done)` opens on a link that is up (no reach); `Open(peer_id, PeerReachRequest,
    cls, within, handlers, done)` reaches with the caller's knobs (Await, `exclude_direct`, `race_circuit`, the
    standby priority, advertised relays, …), then opens with that class — `exclude_direct` on the peer's relayed link,
    never a direct one. Both answer a `MeshPortChannel`: the channel and the link's kind (`PeerLinkKind`: direct,
    punched, relayed).
  - **A peer with no address** (v11.3): an open and `Warm` look it up in the DHT first and register what its record
    holds — the prefetch a product did before an invite — while `MeshHopPolicy::dht_peer_lookup` allows (on by
    default). `MeshConnectivity::LookUpPeer(peer_id, done)` is the same step for a caller with no port.
- **The guest view** (`AmpGuest()`, step 6): pp-cpp-amp's `AmpGuest` of this node's Amp — ports, the lane, the clock,
  dial registration, counts — for a library hosted on the mesh (pp-ledger in pp-node), instead of `Amp()`. None while
  Amp is down; good until `Stop`.
- **The role** (`MeshHostConfig::role`, step 4d): Desktop, Phone or ServingNode — a host serving others is a
  ServingNode whatever it says. It picks the link table and turns on Amp's budgets (`MakeMeshLinkConfig`,
  `BudgetsFor`; Amp leaves them off in v7.x):

  | | Phone | Desktop | Serving node |
  |---|---|---|---|
  | links / pending handshakes | 48 / 16 | 48 / 16 | 16384 (`capacity.links`) / 128 |
  | datagrams naming no association, per source a second | 32 | 64 | 256 (a CGNAT address fronts many phones) |
  | sources counted a window | 4096 | 4096 | 16384 |
  | plain datagrams per association before keys | 256 | 256 | 256 (a handshake at 2 s RTT needs ~128) |
  | channel opens per peer a second | 32 | 64 | 2048 (a hosted ledger opens one per request) |
  | a peer's rekeys answered at most every | 10 s | 10 s | 10 s |
  | io lane turn budget (v11.3: posted tasks and timers yield to the socket after it) | 10 ms | 10 ms | 10 ms |

  These are defaults: **`MeshHostConfig::tuning`** (`MeshTuning`, v11.3) overrides any of them field by field — an
  unset field keeps the role's, 0 turns that limit off — for an operator's or a product's configuration;
  `capacity.links` sizes the table. Amp checks the result, and a bad one fails `Start`. The operator snapshot says
  what the host runs with (`limits`) beside what the budgets turned away (`budgets`) and the role.

Each answers safely while Amp is down.

## Design history

Project notes that moved here from pp-browser keep their decision ids and live under `docs/projects/`:
[media-hop-reachability](docs/projects/media-hop-reachability/README.md) (dialling a hop by PeerId: the
address book, punching, circuits, R1 rendezvous; H001–H013).

## Contracts

Wire contracts this library alone implements, under `docs/contracts/`:
[MESH_DIRECTORY_AMP](docs/contracts/MESH_DIRECTORY_AMP.md) (`/pp-mesh/directory/1.0.0`, the Amp twin of the relay's
HTTP phone book; moved from pp-browser).

## Build

```sh
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DPP_MESH_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
scripts/check_layers.sh
```

| Option | Default | |
|--------|---------|---|
| `PP_MESH_BUILD_TESTS` | `OFF` | Unit and in-memory integration tests (GoogleTest) |
| `PP_MESH_WARNINGS_AS_ERRORS` | `ON` | `-Werror` / `/WX` on this library's targets |
| `PP_MESH_WITH_UPNP` | `OFF` | UPnP port mapping (vendored miniupnpc 2.3.3; never on Android / iOS) |
| `PP_CPP_{COMMON,CRYPTO,AMP}_SOURCE_DIR` | — | A local checkout instead of the pinned release tag |

Dependencies are release tags fetched with FetchContent (`cmake/PpMeshDeps.cmake`); a consumer that
already defines `pp_common`, `pp_crypto` and `pp_amp_link` keeps its own. Consumers fetch this repo the
same way and link `pp_mesh` (and `pp_mesh_testing` in tests).

## Formatting

Every first-party C/C++ source is formatted with [`.clang-format`](.clang-format) by exactly clang-format 23.1.5 (`pip install clang-format==23.1.5`; other versions format differently). Run `./scripts/check_format.sh --fix` before committing; CI fails on an unformatted file. Vendored code is left as it came.
