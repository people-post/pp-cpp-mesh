# pp-cpp-mesh

The mesh layer on [pp-cpp-amp](https://github.com/people-post/pp-cpp-amp): a mesh host and the
services it composes — connectivity (dial registry, listen book), reach and rendezvous, reachability
(dial-back, hole punching, LAN mDNS, router mapping), a DHT, a directory, and circuit and media relays (both
ends). Namespace `pp::mesh`, includes `mesh/…`.

It moved here, with its history, from the app it was written in; apps and
serving nodes are its consumers.

## Rules

- **Dependencies:** [pp-cpp-common](https://github.com/people-post/pp-cpp-common),
  [pp-cpp-crypto](https://github.com/people-post/pp-cpp-crypto) and pp-cpp-amp only (plus the
  vendored miniupnpc, on by default on desktop and server builds). No application code: quoted includes are `mesh/…` or a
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
| `shared/`, `l4/shared/` | `pp_mesh_shared` | Protocol IDs, channel policies, frame bodies; and the mesh's rules as helpers a library hosted on it uses too (v14.12): `PendingDones` (every callback it takes is answered exactly once) and `LogKey` (a key or id as a log line carries it, pp-specs CS029) |
| `reachability/` | `pp_mesh_reachability` | Reachability engine (the climb), dial-back, punch, LAN mDNS, router mapping (PCP, NAT-PMP, UPnP) |
| `dht/` | `pp_mesh_dht` | DHT records, store, server and client |
| `discovery/` | `pp_mesh_discovery` | Directory protocol, name directory, directory cache; the row: [docs/DIRECTORY.md](docs/DIRECTORY.md); the protocol: [MESH_DIRECTORY_AMP](docs/contracts/MESH_DIRECTORY_AMP.md) |
| `l4/circuit/` | `pp_mesh_circuit` | Circuit relay (serve / client) |
| `l4/media_relay/` | `pp_mesh_media_relay` | Media relay (serve / client) |
| `host/` | `pp_mesh_host` | `MeshHost`: composes the services above on one Amp stack |
| `reach/` | `pp_mesh_reach` | Peer reach, circuit hop reach, rendezvous, punch walk; `reach/relays/`: the circuit hop list, the relay-set rules and claims audit, and the last-good relays and node reputation files |
| `connectivity/` | `pp_mesh_connectivity` | `MeshConnectivity`: dial registry, listen book; `MeshMediaRelay`: the relay client on it, and `MediaRelayReachPorts`, what a relay user gets to reach relays (v14.12) |
| `testing/` | `pp_mesh_testing` | In-memory Amp harnesses and a probe's verbs (`host_testing.h`), for these tests and consumers' (not in `pp_mesh`) |

**Installed and internal** (v12): `include/mesh/` is what a consumer gets (installed, on `pp_mesh`'s
public include path); `internal/mesh/` (the same folders) is the mesh's own — the chat port (`IChatPeerLinks`,
`MeshChatDeps`, `NewAmpChatPeerLinks`, `DisclosureGatedPeerLinks`), the dial registry over it, the circuit hop reach,
`MeshHostInternal` (the host's composed objects: Amp, the DHT, the relays, the punch …), the park bench and the
chat-port harness — on the libraries', tests' and lab's private include path only, never installed. The build compiles
every installed header alone on a consumer's include path (`tests/public_headers`), and `scripts/check_layers.sh`
fails an installed header that includes an internal one.

Each folder under `src/` has its own `CMakeLists.txt` defining its library, and its unit tests in a
`tests/` beside its sources (`src/<folder>/tests/*_test.cpp` → `pp_mesh_<folder>_test`). A library's
`DEPS` are its allowed include edges; a test sits with the highest library it includes and may use
the harnesses (`pp_mesh_testing`) on top. `pp_mesh` links them all but `testing`. Every decoder of outside bytes has a fuzz target
in `tests/fuzz/` ([its README](tests/fuzz/README.md)).

**On Amp's supported surface** (v12): the sources, the tests, the harnesses and
the lab use only pp-cpp-amp's supported headers (its docs/HOST_API.md) and, in tests, `amp/testing/LinkFaults.h` —
nothing Amp v8 removed. The harnesses (`AmpMeshHarness`, `AmpMeshTripleHarness`) build each node with
`AmpStack::Create` on a `MemoryDatagramIo` and a `VirtualClock`; a test reaches a node through `runtime_x` (its
`AmpRuntime`) alone. A channel's end is read as Amp's `ChannelEnd` (`mesh/shared/ChannelEnds.h`), never by its text.

## The host methods

A host (a serving node, the node services on it, a calls library, an app) reads and sets a mesh through `MeshHost`'s
host methods (more at v11.3 and v12). The objects the host composes (Amp, the DHT, the directory, the relays, the
punch, reachability) and the chat port are the mesh's own since v12 (`internal/`):

- **Identity and peers:** `LocalPeerId`, `RegisterEndpoint`, `SetAdvertisedNodeInfo`, `RemoteCapability`,
  `AddLinkEventListener` / `RemoveLinkEventListener`, `WireVersions`.
- **The device identity** (v16.1): `MeshHostConfig::host` gives the ML-DSA-65 public key and a signer
  (`MeshIdentityConfig::device_signer`; `MeshIdentityConfig::FromSecretKey` makes one that holds the key once, wiped).
  The one signer proves the identity in each amp handshake and signs the DHT self record, and signs nothing else
  (`IsMeshDeviceSignMessage`), so a host's own signer can keep the key outside the process. The private-key field is
  deprecated ([docs/NEXT_MAJOR.md](docs/NEXT_MAJOR.md)).
- **Services:** `Serving` (circuit relay, media relay, DHT, directory), `SetCircuitRelayServeInbound` /
  `SetMediaRelayServeInbound`, `SetCircuitRelayAdmission` / `SetMediaRelayAdmission`, `SetDirectoryNodes` (the list
  it serves; false until the directory runs; a host's own row is `SetOwnDirectoryRow`'s, below). In
  `MeshConnectivity::LocalView()`, `media_relay_serving` (v16.19.0) says this host serves the media relay (its server
  started and taking new work), republished as `SetMediaRelayServeInbound` changes it; `media_relay_started` says only
  started.
- **What the mesh knows of others** (v11.3): `DhtNodes()` — the DHT records this node holds (`PeerRoutingRecord`;
  candidate relays and hops); `ListDirectoryNodes(done)` — the directory's query peers' node list (`done` on the io
  lane; NotStarted at once while down; v11.4.1: NotStarted at the stop for a request still queued or in flight when
  the mesh stops — every callback the mesh takes is answered once, docs/THREADING.md rule 5).
- **The io lane's slow turns** (v11.3): `AddSlowTurnObserver(threshold, observer)` / `RemoveSlowTurnObserver(id)` —
  the host owns Amp's one slow-turn reporter and tells each observer the turns that reached its threshold, on the
  driver thread after the turn. Kept across `Stop` and `Start`: one added while Amp is down applies when it starts.
- **Operators:** `OperatorSnapshot` (`MeshOperatorSnapshot`: links, open channels by protocol, datagrams, budgets,
  relay and DHT stats, reachability, the pump's busy share), `DhtOpsStatusJson`, `ReachabilityOpsStatusJson`;
  `Parties(max)` / `PartiesJson(max)` (v14.6.0): the peers it talked to in the last 24 hours, who opened each link,
  why it asked (`lookup`, `directory`, `reach_probe`, `punch`, `relay`, `media_relay`, or a product protocol's id),
  what the peer opened here, how often, when last, and whether it is a configured seed — most frequent first.
  `CollectOperatorMetrics(service_protocols)` (v14.8): the same snapshot as scrape-time series in the host's
  registry while the mesh runs (reachability, Amp's datagrams, budgets, traffic classes and open channels, the
  relays' and DHT's load; `WriteMeshOperatorMetrics` lists them), read on the scraping thread, never the io lane. Their
  names, help texts and labels are API: a change is a rename every reader hears of first.
- **A punch target only** (v14.8): `MeshHostConfig::punch_introducer = false` — a host that carries no one else's
  traffic introduces no one; a `connect` is refused as `target_unknown`, so the initiator asks another introducer.
- **Reach of a serving host** (v14.1–v14.2, projects/home-reach): `MeshHostConfig::router_mapping` maps the Amp port
  on the router (PCP, NAT-PMP, UPnP-IGD; IPv6 pinholes) when the host is not reached directly, deletes it on `Stop`,
  and climbs every 30 min. Short of mapped, the host parks on relays and names them (`AdvertisedRelays`) in its
  directory row and DHT record. The reachability snapshot's `verdict` says `direct`, `mapped`, `relayed` (with the
  relays) or `unreachable` and, short of direct, why. A dialer tries the relays a peer names
  (`MeshConnectivity::RegisterPeerRelays`, a DHT lookup), then looks the PeerId up once.
- **The protocol port, a protocol to a peer** (`MeshConnectivity::Port(protocol_id, policy)` → `MeshPort`;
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
    holds — the prefetch a product did before an invite; an open toward a peer booked alone dials its booked address at
    once and looks it up beside the reach (v16.38.0, docs/PEER_REACH.md § 4.2c) — as `MeshHopPolicy::dht_lookup` says
    (`Early`, the default; `AfterMiss`: only after a reach to it missed; `Off`; docs/DHT.md § 8.4). A lookup refused at
    the DHT's cap is not looked at, never a miss of the peer. `MeshConnectivity::LookUpPeer(peer_id, done)` is the same
    step for a caller with no port; `done` is told once — false when no address was learned, also when the wiring is
    invalidated or the mesh stops first (v11.4.1).
- **v12**: `RegisterEndpoints(peer_key, multiaddrs)` (best first); `PublishLinkState()` — Amp
  publishes its link state, so link-state reads off the io lane (a port's, the guest's) never wait for its turn; kept
  across Stop and Start; `FindPeerRecord(peer_id, done)` — a DHT lookup that hands back the record (`PeerRecordRoe`),
  registering nothing; `done` once (NotStarted at once while the DHT is down).
  - **`MeshPort` answers every open with the link's kind** (`MeshPortChannel`; the `PortOpenCb` open is gone), and
    reads what a transport checks before it opens — `IsConnected`, `IsReachable`, `HasEndpoint`, `PreferredMultiaddr`,
    `LinkSnapshot`, `Guest()` — from any thread (the published state while it is published). It opens by PeerId only:
    an account or other alias is the caller's to resolve first.
  - **The disclosure gate's reach mode** (`PeerReachRequest::mode = ExistingLinkOnly`): on a link that is up, or
    NoAddress at once — never a dial, lookup, punch or circuit (a peer outside the address-disclosure audience).
    Every other open takes the mesh's full reach (dial, then a relay circuit, then punch).
  - **The dial registry's own types** (`mesh/host/MeshDialTypes.h`): `DialErr` (Amp's `LinkErr`, code for code),
    `DialFailure`, `DialRoe`, `DialCb` — what `IDialRegistry::EnsureAssociation` speaks.
  - **A probe's verbs** in a testing header (`mesh/testing/host_testing.h`, `pp_mesh_testing`): `AttachAmpStack`,
    `EnsureAssociation`, `AbortInflightDial`, `MarkHot`, `SetPunchLocalCandidateAddrs` — what an app's call probe
    and benches do that no product does.
- **The bootstrap, the host's own row, its protocols** (v13.9; pp-specs mesh-node-boundary MB001–MB003): what every
  host wrote for itself, now the mesh's.
  - `SetDirectoryRows(rows)`: the directory's nodes the host knows. The mesh registers their endpoints (dial-worthy,
    ranked) and the configured seeds' (`bootstrap_peers`), and derives the effective seeds — the directory's nodes
    whose row offers `circuit_relay`, then the configured seeds, one per PeerId: `EffectiveSeeds()`, each with its
    origin and whether a host relaying only through trusted relays may use it — the DHT's query peers
    (`QueryPeerKeys()`: rows offering `dht`, then the configured seeds) and the directory's (`DirectoryQueryPeerKeys()`:
    the configured seeds): used by `ConfigureAmpDht` / `ConfigureAmpDirectory` when a host leaves `query_peer_keys`
    unset, and kept current as they change. A node is asked only for what its row offers; a configured seed for
    everything (docs/PEER_REACH.md § 1.1a, v14.5.0). A host's own `query_peer_keys`, once set, is exactly that list,
    and a set empty one is none (v16.0.0; v14.6.0 said it with `derive_query_peers_when_empty`).
  - `AddQueryPeers(keys, rank)`: a host's own query peers, before or after the derived ones, while the returned
    `MeshRegistration` lasts.
  - `AdvertisedAddresses()`: the configured `advertise_multiaddrs` first, then usable observed addresses, dial-worthy
    (pp-cpp-mesh-types `DialWorthyMultiaddrs`) — never a wildcard bind; empty when there is nothing to dial.
  - `SetOwnDirectoryRow(own, serve_known_rows)`: the mesh's directory serves this host's row — what it says of itself
    (`MeshOwnRow`: the account and its keys, services, version) with its PeerId and addresses at each request — and
    the rows it knows after it (`NodeHitFromDirectoryRow`). `OwnDirectoryRow()` reads it.
  - `AdvertiseProtocols(ids)`: each service advertises its own protocols while its `MeshRegistration` lasts; a shared
    id stays while any owner holds it. (`SetAppProtocols`, one list replaced whole, went in v14.)
- **A client's setup** (v16.17.0; `mesh/host/MeshClientSetup.h`): the DHT and the directory configured as a host that
  takes no part configures them, on the mesh's own types. Nothing while Amp is down: call each again after a start.
  - `ConfigureDhtClient(host, DhtClientSetup)`: the DHT with `participate` off, so no self record, no relays published,
    no walks for askers, and no DHT served (a host that served one stops). `query_peer_keys`: unset, the mesh's own
    (`QueryPeerKeys`), kept current; set, exactly that list, an empty one asking nobody. `reach_held_down`: the reach
    record holds a peer down (docs/DHT.md § 4.2, D5), and with no `reach_gone` held down is gone; unset, none is (the
    status's `reach.wired` says which). `WireDhtReach`'s other two reads are a host's own `ConfigureAmpDht`. `tunables`:
    the DHT's limits (`MeshDhtConfig`, docs/DHT.md § 4.7, with their defaults), each at its default unless the caller
    sets it. The asker's side, as `AmpDhtProtocolConfig` has it (docs/DHT.md § 8.4): `lookup` (a client's modes are
    `QueryPeers`, the default, and `Helped`; `Walk` needs taking part, so the DHT keeps `QueryPeers` and logs an error),
    `helpers`, `helper_order` and `helper_order_secret`.
  - `ConfigureDirectoryClient(host, DirectoryClientSetup)`: the directory's `query_peer_keys` as for the DHT (the
    mesh's own are `DirectoryQueryPeerKeys`), `choose_query_peers` (which of them a list asks; unset, every one; none
    chosen, nobody that time), and no directory served (a host that served one stops).
  - The rest a client sets is `MeshHostConfig`'s: its role, and `limits` (below), the overrides of its role's preset.
    `capacity` and the media relay's settings are read only by the servers a client does not build.
- **Relay admission and terms** (v13.11; pp-specs mesh-node-boundary MB005): policy pushed in, mechanism here.
  - `CircuitRelayAdmissionPolicy` / `MediaRelayAdmissionPolicy::strangers` (`RelayStrangers`: Always, UnlessUnreachable,
    Never; each policy its own): whom a relay serves beyond its contacts, evaluated at each admission against this
    node's reachability — UnlessUnreachable refuses strangers only while OutboundOnly or Blocked. Unset: the Public bit,
    as before (one major).
  - `SetMediaRelayTerms(MediaRelayTerms)`: what the media relay's quotes state — rate, ceilings, the per-user and
    per-session bandwidth; the defaults are the quote every relay gave before; the mode label is the rate's.
    `SetMediaRelayQuoteHook`: terms per quote (on the io lane, never blocking). `MeshHostConfig::media_relay_budget` is
    never read: deprecated, kept while hosts' configs carry it (`media_relay_pricing` went in v14).
- **The guest view** (`AmpGuest()`): pp-cpp-amp's `AmpGuest` of this node's Amp — ports, the lane, the clock, dial
  registration, counts, and since v14.12 (amp v9.14) a due tick, link events, the published stats and `TryRunOnLane` —
  for a library hosted on the mesh (a ledger in a serving node, a live session's paths), instead of `Amp()`. None while
  Amp is down; good until `Stop`. A `Start` or `AttachAmpStack` that replaces the stack is a stop for its holders, in
  the same order: a holder removes its ticks and listeners and drops the guest first; one used after cannot tell.
- **The services** (`MeshHostConfig::services`, a `MeshServing`, v12): the circuit relay, the media relay, the DHT and
  the directory this node serves others — the set `Serving()` reports.
- **The role** (`MeshHostConfig::role`): Desktop, Phone or ServingNode — said, never inferred (v12): a host
  serving any of its services must say ServingNode; `Start` refuses a Phone or Desktop that serves, naming the
  services. It picks the preset limits (`PresetFor`, `MakeMeshLinkConfig`):

  | | Phone | Desktop | Serving node |
  |---|---|---|---|
  | links / pending handshakes | 48 / 16 | 48 / 16 | 16384 / 128 |
  | datagrams naming no association, per source a second | 32 | 64 | 256 (a CGNAT address fronts many phones) |
  | sources counted a window | 4096 | 4096 | 16384 |
  | plain datagrams per association before keys | 256 | 256 | 256 (a handshake at 2 s RTT needs ~128) |
  | channel opens per peer a second | 32 | 64 | 2048 (a hosted ledger opens one per request) |
  | a peer's rekeys answered at most every | 10 s | 10 s | 10 s |
  | io lane turn budget (v11.3: posted tasks and timers yield to the socket after it) | 10 ms | 10 ms | 10 ms |

  **One `MeshLimits`** (v12) holds them all — the link table, Amp's budgets, the lane's turn budget: the role's preset (`PresetFor`, every field set) and **`MeshHostConfig::limits`**, the overrides (each set
  field replaces the role's, one unset keeps it, 0 turns an Amp budget off) for an operator's or a product's
  configuration. `limits.max_links` sizes the table (it was `capacity.links`, which left pp-cpp-mesh-types at v2.0, where
  `MeshLimits` itself lives so a config carries it; `capacity` keeps what the services take on — parked answerers,
  bridges, group calls). Amp checks the
  result, and a bad one fails `Start`. `MeshHost::Limits()` and the operator snapshot (`limits`) say what the host runs
  with, beside what the budgets turned away (`budgets`) and the role. The live paths' six timers (heartbeat, silence,
  reconnect and migrate) left `MeshLimits` at v16.0.0 (pp-cpp-mesh-types 3.0.0): a live session's owner holds them in
  its own options.

Each answers safely while Amp is down.

## A live session's paths

Up to v14 this repository carried a live session's paths (`live/`, `LivePaths`), the media relay attach
(`media_plane/`) and three call-only reach pieces (`SignalingPunchExchange`, `CircuitR1Hint`, `PeerMediaRelayCaps`).
v15 removed them: they live above the mesh now (pp-specs DG007), on the stated surface v14.12 made for them —
`MeshHost::AmpGuest()`, `MeshMediaRelay` and `MediaRelayReachPorts` (`connectivity/`), `LogKey`, `LaneFramePoster`.
The removed names, for a consumer moving up: `MeshMediaRelay::RelayAttachPorts()` is `RelayReachPorts()`, and
`MediaRelayAttachPorts` is `MediaRelayReachPorts`.

## Projects

What is changing, or was designed as a project, lives under `projects/`, each with its decisions:

- [media-hop-reachability](projects/media-hop-reachability/README.md): dialling a hop by PeerId (the address book,
  punching, circuits, R1 rendezvous; H001–H013), moved here from the app with its ids.
- [home-reach](projects/home-reach/README.md): a serving host behind a home router (HR001–HR008).

## Contracts

Wire contracts this library alone implements, under `docs/contracts/`:
[MESH_DIRECTORY_AMP](docs/contracts/MESH_DIRECTORY_AMP.md) (`/pp-mesh/directory/1.0.0`, the Amp twin of the relay's
HTTP phone book; moved from the app).

## Build

```sh
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
scripts/check_layers.sh
```

| Option | Default | |
|--------|---------|---|
| `PP_MESH_BUILD_TESTS` | on as the top-level project, else off | Unit and in-memory integration tests (GoogleTest, from pp-cpp-third-party) |
| `PP_MESH_BUILD_LAB` | on as the top-level project, else off | The lab node (tools/lab) |
| `PP_MESH_WARNINGS_AS_ERRORS` | `PP_WARNINGS_AS_ERRORS` when set, else on as the top-level project | `-Werror` / `/WX` on this library's targets (and on the dependencies it adds) |
| `PP_MESH_WITH_UPNP` | `ON` (`OFF` on Android / iOS) | UPnP-IGD mapping besides PCP and NAT-PMP (vendored miniupnpc, credited in `THIRD_PARTY_NOTICES.md`, or a `miniupnpc::miniupnpc` the build has; never on Android / iOS) |
| `PP_CPP_{COMMON,CRYPTO,MESH_TYPES,AMP}_SOURCE_DIR`, `PP_SIBLINGS_DIR` | — | Local checkouts instead of the pinned release tags |

Dependencies come at the pins in `cmake/PpPins.cmake` (`cmake/PpFetchPin.cmake`, pp-cpp-common's mechanism): a build
that already defines `pp_common`, `pp_crypto`, `pp_mesh_types` and `pp_amp_link` keeps its own, and one that pinned a
repository first keeps its tag. Consumers add this repo and link `pp_mesh` (and `pp_mesh_testing` in tests): building
inside another project, and the pins, [docs/BUILD.md](docs/BUILD.md).

## Versions

The version is `project(pp-cpp-mesh VERSION …)` in `CMakeLists.txt`. A release bumps it in the feature PR — with the
change, or as that PR's last commit — never in a PR of its own. Once every check of the PR has passed, its merge
commit is tagged `vX.Y.Z`; consumers pin that tag.

Breaking changes kept for the next major, each with why it waits: [docs/NEXT_MAJOR.md](docs/NEXT_MAJOR.md).

**Moving a pin to v16.0.0** (pp-specs DG008 step 6):

- The person calls are gone (`INameDirectory::Resolve`, `DirectoryClientNameDirectory::Resolve`,
  `NameRecordFromDirectoryHit`, `AmpDirectoryClient::SearchPeople` / `LookupByAccount`), and with them the whole name
  directory (`mesh/discovery/NameDirectory.h`: `INameDirectory`, `DirectoryClientNameDirectory`, `NameRecord`,
  `NameCapabilities` and their converters). List the nodes with `IDirectoryClient::ListMeshNodes` and turn the hits
  into rows with `MeshDirectoryNodesFromHits` (`mesh/discovery/MeshDirectoryCache.h`).
- The pin to pp-cpp-mesh-types 3.0.0 comes with it: `MeshLimits` has no live-path timers and `IDirectoryClient` no
  people calls.
- **`query_peer_keys` (`AmpDhtProtocolConfig`, `AmpDirectoryProtocolConfig`) is an optional list, and one old line
  still compiles but now does the opposite.** `config.query_peer_keys = keys;` with `keys` empty used to mean "the
  mesh's own" (the default `derive_query_peers_when_empty = true`); it now sets an empty list, which **asks nobody**.
  To have the mesh's own, leave `query_peer_keys` unset (assign nothing, or `std::nullopt`). A set list, empty or
  not, is exactly that list. `derive_query_peers_when_empty` is gone, so a line that set it fails to build.

**Moving the Amp pin to v9.19.0 or later:** move the mesh pin to v16.6.0 or later with it. Amp v9.19.0 added
`LinkErr::Yielded`, and mesh before v16.6.0 has no case for it, so the pair does not build under `-Werror`.

**Building with GCC 12:** v16.6.0 does not build with GCC 12; pin v16.6.1 or later. With warnings as errors, GCC 12
builds the mesh from v16.11.1.

## Formatting

Every first-party C/C++ source is formatted with [`.clang-format`](.clang-format) by exactly clang-format 23.1.5 (`pip install clang-format==23.1.5`; other versions format differently). Run `./scripts/check_format.sh --fix` before committing; CI fails on an unformatted file. Vendored code is left as it came.
