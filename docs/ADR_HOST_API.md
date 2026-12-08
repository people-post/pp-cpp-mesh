# ADR: What the mesh provides a host

**Status:** Proposed — design only; this change adds no code  
**Date:** 2026-12-07  
**Builds on:** [THREADING](THREADING.md), [ERRORS](ERRORS.md), [PEER_REACH](PEER_REACH.md), the comment on `MeshHost::Amp` (`include/mesh/host/MeshHost.h`). The transport under this library has the same kind of proposal: [pp-cpp-amp ADR_HOST_API](https://github.com/people-post/pp-cpp-amp/blob/docs/host-api/docs/ADR_HOST_API.md) ([#63](https://github.com/people-post/pp-cpp-amp/pull/63)).

## Context

A host that embeds the mesh needs one node, a say in which peers it may use, a way to reach someone, a place to put its own protocols, a snapshot it can read off the mesh thread, and a lookup. Punch, dial-back, the circuit and media-relay machines, and the Amp stack are the mesh's.

v11.0.0 publishes more than that. `install(DIRECTORY include/)` installs every header under `include/mesh/` (108 headers, 6 of them `include/mesh/testing`), and every folder library exposes that directory as a PUBLIC include. README says consumers link `pp_mesh` and talk to `MeshHost`. `MeshHost::Amp` is commented as mesh tests and `AttachAmpStack` only, and feature code is told to use `ChatDeps()` / `CircuitDeps()`. The same class returns a raw pointer to the Amp stack and to each coordinator: circuit server and client, media-relay server and client, punch, dial-back, DHT, directory, and `ReachabilityEngine`.

Current product code uses those pointers.

- pp-dude `ProductMesh` takes `Amp()` for the link-state listener, `SetAdvertisedNodeInfo`, and the local peer id; `AmpCircuitServer` and `AmpMediaRelayServer` for admission and `SetServeInbound`; `AmpDirectory` to list nodes.
- pp-dude `SessionMesh` treats `Amp()` as "the stack is up", calls `AmpDht()->FindPeer` and `SnapshotRecords`, and reads `Amp()->Links().RemoteCapability`.
- pp-dude `ConversationsHub` builds chat on `ChatDeps()`, then clears a warm mark through `Amp()->Links().ClearWarm`, because `IChatPeerLinks` can `MarkWarm` and cannot clear it (the comment at that call says so).
- pp-node `main` and `NodeMetrics` read `LocalPeerId`, whether circuit, media relay, and DHT are serving, `Reachability().Snapshot()`, Amp datagram counters, and the runtime stats on the circuit client, the circuit server, the media-relay server, and the DHT.

`CircuitDeps()` is the feature port in the comment, and it hands out a live `CircuitClientCoordinator` and `AmpCircuitHopRegistry`. `MeshConnectivity` already has the reach request (`TryEnsurePeerReachableAsync`) and the snapshots (`LocalView`, `ReachFacts`, `ChoosePeers`), and it also returns `Dial()`, `CircuitReach()`, and `Rendezvous()`. `IChatPeerLinks` is the seam that keeps Amp's link headers out of feature code (`docs/ERRORS.md`); its signatures take `pp::amp::ChannelPolicy`, `ChannelSession`, `LinkHandle`, and `LinkSnapshotEx`. `WhenChannelOpen` finishes with `bool`. Dial and `OpenChannel` already finish with `IChatPeerLinks::Err`, Amp's link codes by name, and a new Amp code does not compile until this enum names it.

`MeshHost.h` includes the circuit server, the media-relay server, the DHT, the directory, punch, and dial-back, so a private change in any of them rebuilds every app translation unit that includes the host.

Two behaviors are thinner than designs already written down, and they are not what this ADR schedules. Circuit reach is one hop; multi-hop is [L3.5](projects/media-hop-reachability/CURRENT_STATE.md). The DHT answers `find_peer` from its own store, `closer_peers` is empty, and a record is found only when a seed or directory node the asker already knows holds it ([DHT.md](DHT.md)). `FindPeer` stays the app's call either way.

What holds, and stays: [THREADING](THREADING.md) (the app pushes `MeshHopPolicy`; the mesh never calls the app; events come back on the io lane), and [ERRORS](ERRORS.md) (each owning layer has an `Err`, wraps only its child, and wire refusals carry a `code` string).

## Decision (proposed)

The mesh provides a host six things, and nothing else.

1. **A node.** `MeshHost` owns the socket, the identity, and the services this node hosts (circuit, media relay, DHT, directory), from `MeshHostConfig`. `Start` brings it up. `Stop` brings it down. `OnLocalNetworkChanged` and `EnsureUdpSocketAlive` stay the host's notices that the network or the socket changed. One thread, `MeshPumpThread`, drives Amp.
2. **A policy.** The app pushes `MeshHopPolicy` from any thread: peers, and the roles they may play. The mesh reads it. The mesh does not call the app to build it.
3. **A reach request.** The host names a peer and a mode (reach or await). The mesh dials, then a relay, then a punch, and completes with a coded result. The host does not receive the circuit coordinator, the hop registry, or the punch walk.
4. **A channel port.** `IChatPeerLinks`, from `ChatDeps()`, registers an endpoint, opens and binds the app's protocols, and reports `IChatPeerLinks::Err`. Marking a link warm and clearing that mark are both on this port.
5. **A snapshot.** From any thread: local peer id, listen addresses, who is reachable, which relays this node is parked on, reachability, whether each hosted service is serving, and the operator counters pp-node records today. Link-state changes are a subscription that delivers on the io lane. The host does not take Amp's lock and does not walk Amp's tables.
6. **A lookup.** Directory list, and DHT `FindPeer`, each completing with a coded result. Configuring the DHT and the directory stays on the host (`ConfigureAmpDht`, `ConfigureAmpDirectory`).

`mesh/types` stays public. It is the vocabulary an app layer can name without Amp (directory rows, hops, relay scope, address disclosure, media channel, service load, `MeshExecutors`).

A caller does not receive an `AmpStack`, a `PeerLinkManager`, a relay server, a DHT protocol object, or a `ReachabilityEngine`.

### What stays inside

Punch, dial-back, LAN mDNS, UPnP, the circuit server and client, the media-relay server and its attach machine, the DHT server and its record store, the directory server, `ReachabilityEngine`, and the Amp stack. `include/mesh/testing` stays the harness target (`pp_mesh_testing`), for this repo's tests and for consumers' tests that link that target.

Internal headers are PRIVATE on `pp_mesh` (they live under `src/`, or in a directory that target does not publish). They are not installed with the product headers. A downstream `add_subdirectory` that links `pp_mesh` cannot include them through the target. `pp_mesh_testing` still publishes the harness headers.

### Suggested changes

Land them in this order. Steps 1–4 are source-compatible additions. Step 5 is the break, and it is a major version.

1. **Mark the surface.** On acceptance, this ADR is the supported list. Each public header that is not on it says, in its first comment, that it is internal and will leave `pp_mesh`'s public include at the next major. No behavior change.
2. **Add the return values the pointers exist for.** On `MeshHost`, taking the same locks the callees take today:
   - `LocalPeerId`.
   - A link-state subscription and its removal (what `ProductMesh` registers on `Amp()->Runtime()`).
   - `SetAdvertisedNodeInfo`.
   - `RemoteCapability(peer_id)`.
   - Circuit and media relay: serving or not, `SetServeInbound`, `SetAdmissionPolicy`.
   - DHT: `FindPeer`, a record snapshot, the ops status pp-node prints.
   - Directory: whether it is started, and the node list `ProductMesh` asks `AmpDirectory()` for. `ConfigureAmpDirectory` is already on the host.
   - `ReachabilitySnapshot`, the value `Reachability().Snapshot()` returns.
   - One operator snapshot with the counters `NodeMetrics::CollectMesh` reads off the Amp endpoint, the circuit client and server, the media-relay server, and the DHT (parked relays, tunnels, reservations, bytes, sessions, participants, DHT ops).
   On `IChatPeerLinks`: `ClearWarm`, beside `MarkWarm`.
   `SetAppProtocols`, `AdvertisedListenMultiaddrs`, `AmpListenMultiaddr`, `ChatDeps`, `OnLocalNetworkChanged`, and `EnsureUdpSocketAlive` are already on `MeshHost`. Callers move to the new methods in the same step; the mesh does not add a second copy of those.
3. **One result on the channel port.** `WhenChannelOpen` completes with `ChannelRoe`. The closed callback takes the mesh's code once Amp's host API reports a code instead of `const char*` ([pp-cpp-amp#63](https://github.com/people-post/pp-cpp-amp/pull/63) step 3). Until that lands, the callback stays as Amp defines it. New mesh signatures in this step do not add further Amp types.
4. **Reach is the request that already exists.** `TryEnsurePeerReachableAsync`, `LocalView`, `ReachFacts`, and `ChoosePeers` are the reach surface. `CircuitDeps()`, `Dial()`, `CircuitReach()`, and `Rendezvous()` are marked the same way as `Amp()`: still callable, and due to leave at step 5. New call sites use the request and the snapshots. `MeshLocalView::parked_relays` is the parked-relay fact pp-node reads as `ParkedRelayCount`.
5. **Remove the pointers, and stop installing the engines.** Delete `Amp()`, the coordinator getters, `Reachability()`'s engine reference, and `CircuitDeps()`'s coordinator references from the public headers. Move the internal headers off `pp_mesh`'s PUBLIC include and out of the product install. `MeshHost`'s members leave `MeshHost.h`, so a private change in the circuit server does not rebuild the app. pp-dude and pp-node update in the same cutover. Tests that need a harness link `pp_mesh_testing`. No wire change: a v11 node keeps talking to a v12 node. Protocol ids (`/pp-mesh/…`) and the refusal `code` strings stay.

The DHT described in [DHT.md](DHT.md) — keys, a routing table, `closer_peers`, an iterative lookup — is its own work, on that document's build order. It does not wait on step 5, and step 5 does not wait on it. `FindPeer(peer_id, cb)` stays the call. Multi-hop circuit stays [L3.5](projects/media-hop-reachability/CURRENT_STATE.md).

### Callers this moves

| Caller | Today | After step 2, and only that after step 5 |
|--------|-------|------------------------------------------|
| pp-dude `ProductMesh` | `Amp()` for link state, node info, local peer id; circuit and media servers for admission and serve; `AmpDirectory()` to list | The `MeshHost` methods |
| pp-dude `SessionMesh` | `Amp()` as "up"; `AmpDht()->FindPeer` and `SnapshotRecords`; `Links().RemoteCapability` | `LocalPeerId` / listen addr for "up"; `FindPeer`, the record snapshot, `RemoteCapability` |
| pp-dude `ConversationsHub` | `ChatDeps()`, then `Amp()->Links().ClearWarm` | `ChatDeps()` and `ClearWarm` |
| pp-node `main`, `NodeMetrics` | Serving flags, reachability snapshot, datagram counters, relay and DHT stats, `FindPeer` | The host queries and the operator snapshot |
| Tests in both repos | `AmpCircuitServer()->ServeInbound()` and `FindLink` through `Amp()` | The serving flag. A test that needs a `PeerLink` lives in pp-cpp-amp |

## Consequences

- Accepting this ADR records it as a decision. Until then nothing here is scheduled.
- Steps 1–4 ship in v11. They add methods and comments.
- Step 5 is a major. The break is the include list and the removed methods.
- [THREADING](THREADING.md) and [ERRORS](ERRORS.md) are unchanged. `IChatPeerLinks::Err` keeps matching Amp's link codes by name, and the `static_assert` plus the `switch` without `default` stay the check that a new Amp code does not ship unnamed.

## Alternatives

- **Leave the pointers and treat the `Amp()` comment as the contract.** This is v11. `ProductMesh`, `SessionMesh`, `ConversationsHub`, and pp-node `NodeMetrics` show the comment is not holding: a later edit of `CircuitRelayServer` is already an app rebuild, and an app can call the server.
- **Hide the servers now and let the apps fail until they catch up.** Local peer id, `ClearWarm`, admission, and the operator counters have no other getter, so those callers would not build. Step 2 comes first so step 5 is a move, not a gap.
- **A new facade type beside `MeshHost`.** `MeshHost` is already the composer README names. A second type gives hosts two composers, which is the problem `Amp()` has today.
