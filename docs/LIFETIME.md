# Lifetime tickets

The owners in pp-cpp-mesh that post work capturing their own raw pointer, and the `pp::Lifetime` ticket that makes
that safe ([cpp-source-layout § 12](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md#12-ownership-and-lifetime),
rule 7; pp-cpp-common `common/Lifetime.h`). Everything else follows rules 1–5: a weak pointer, an id it looks up, or
a finish callback that does not capture the owner. A new owner that captures raw self enters this list in the pull
request that adds the capture. Threads: [THREADING.md](THREADING.md).

## One ticket

| Owner | Ticket | Guards | Invalidated |
|---|---|---|---|
| `DhtServer`, `DirectoryServer`, `DialBackServer`, `PunchServer` (their `Impl`, `serve/`) | `deferred` | The protocol handler's and the lane posts' raw `Impl*` past `Stop` | `Stop` |
| `AmpDhtProtocol`, `AmpDirectoryProtocol` | `lane_calls_` | `FindPeer` / `ListMeshNodesAsync` posts | `Stop` (their requests are answered there) |
| `MeshConnectivity` | `self_` | Everything it `Post()`s | Its destructor drops what is queued and waits for one running |
| `ReachabilityEngine` | `self_` | Its posted steps (the mapping's blocking step among them) | Its destructor drops them and waits for one running |
| `MeshHost` | `owner_lists_lifetime_` | The owner lists' change callback: a registration released on another thread never reaches a host that went | Its destructor |
| `SignalingPunchExchange` | `alive_` | The bursts' completions | Its destructor |
| `CircuitRendezvousCoordinator` | `deferred_` | Its lane posts (warm, reserve, the chosen relay) and association callbacks | `Invalidate()` (stop, rewire); parks still waiting are answered then |
| `MeshDirectoryCache` | `lifetime_` | A late result from its blocking executor (last member: invalidated first) | Its destructor |

`MeshConnectivity` also holds `deferred_` (its lane posts and timers: the local view refresh, the parked-changed
callback; invalidated on a move to another mesh's lane and on stop) and `objects_` (what the current wiring's ports
point at; invalidated by the next rewire and on stop).

## Two tickets (abort mid-life, keep running)

An owner that aborts its in-flight work while it keeps serving holds two (§ 12 rule 7):

| Owner | `deferred` (an abort cancels) | `lifetime` (only `Stop` cancels) |
|---|---|---|
| `CircuitRelayServer` | `PostIo(raw Impl*)`; `AbortInflight` (`Stop` calls it) | IoTick, PeerConnected listener, protocol handler |
| `CircuitClientCoordinator` | `PostIo(raw Impl*)`; `AbortInflight` | IoTick |
| `MediaRelayServer` | `PostIo(raw Impl*)`; `AbortInflight` | IoTick, protocol handler |
| `MediaRelayClientCoordinator` | `PostIo(raw Impl*)`; `AbortInflight` | IoTick |
