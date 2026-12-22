# Threading

How a mesh instance uses threads, and what it asks of the application that hosts it. Decided
2026-10-19, before the mesh moved here (the app keeps the history and its own side).

## Lanes

A mesh runs on two kinds of thread:

| Lane | Runs | Given by |
|------|------|----------|
| **I/O** — one serial lane, Amp's driver | Amp, the L4 engines, **and mesh control**: connectivity, reach, rendezvous, reachability steps, media-relay attach orchestration. Timers are Amp timers (`PostAfter`, Amp's clock). | The mesh's runtime, as a `pp::SerialExecutor` (`AmpRuntime::IoExecutor()`): post = `PostToIo`, timers = `PostAfter`, on-lane = `OnDriverThread`; tests pass a `pp::ManualExecutor` |
| **Work** — `work` and `blocking` executors | Off-lane work the mesh hands out: `work` is short and bounded (signature checks, disk, a lock-order hop such as relay quote / attach); `blocking` waits on the outside world (HTTP directory refresh, UPnP discovery) | The host, per mesh instance (`MeshExecutors` in `mesh/types/`, two `pp::Executor`s — an app's lower layers can name them); empty executors run inline (manual-drive harnesses) |

| Amp / mesh dispatch | Through | Examples |
|---------------------|---------|----------|
| Sole driver | `AmpDriver` (Amp's driver thread) (claims the driver: `AmpRuntime::ClaimDriver`) | `AmpRuntime::Drive` |
| I/O work | `AmpRuntime::PostToIo` | PeerLink mutations, state-machine steps, dial start |
| Deferred teardown | `AmpRuntime::PostDeferred` | Abort, Close, DropLink, L4 `on_done` |
| Timers | `AmpRuntime::PostAfter` | punch window, channel-open deadlines |
| Off the I/O lane | `MeshExecutors::work` / `blocking` | L4 inbound handlers, relay quote / attach, directory refresh, UPnP |

Frame size caps: `pp::amp::AmpChannelLimits`.

**When the pump runs.** `AmpDriver` (Amp's driver thread) drives when a datagram arrives (it waits on the socket),
when the runtime's next deadline comes (`AmpRuntime::Drive` returns it: timers, resends, the link
walk's keepalives and timeouts, the io ticks'; at most `kMaxIdleWait`, 1 s), and when another
thread's change on the lane is due sooner (`AmpRuntime::SetWakeHandler` → `AmpDriver`'s wake:
a post, a sooner timer, a reliable send, or any change while it waits past the 50 ms housekeeping
interval). Mesh io ticks say when they are next due (`AddIoDueTick`): the load sample and the DHT
gate once a second, circuit tunnels and reservations at their deadlines, the media relay while it
keeps sessions; a tick that polls state other events change (a link gone) is run soon after those
events. It waited 5 ms at a time before — 200 wakeups a second on an idle phone.
A wait that ends for nothing again and again (a socket "ready" with nothing to read) does not spin:
the pump waits plainly (no poll; at least 5 ms) for a second, and a receive that fails reaches the
host, which checks the socket and reopens a dead one (`UdpSocketCheckReason::ReceiveError`, at most
every `kReceiveErrorCheckGap`).

## Rules

1. **The mesh never calls app code synchronously.** What the mesh needs from the app is **pushed**: the
   app computes snapshots off the mesh's lanes and hands them in (`MeshConnectivity::SetHopPolicy`).
   Candidate policy — contacts, directory, DHT, seeds, trusted relays — is the app's and is computed
   by it; the mesh only reads the snapshot.
2. **What the mesh tells the app is an event**, delivered on the I/O lane; the app's handler must not
   block and moves the work to its own thread. The mesh has no notion of a UI.
3. **Waits go one way: the app may wait on the mesh, never the reverse.** Lifecycle edges (wire,
   rewire, teardown) run on the I/O lane and the caller waits (`SerialExecutor::RunAndWait`); steady
   state is posts and completions. Nothing on the I/O lane waits on anything.
4. **Control lives with its runtime.** Control state is created and freed with the runtime it runs on,
   so its timers and completions never outlive their clock; what must survive a mesh restart is the
   app's input, which it pushes again.
5. **Every callback the mesh takes is answered exactly once** (v11.4.1) — never dropped. Its work
   answers it; when the mesh, a service or a wiring stops first, the stop answers it with its stopped
   answer: a port's opens `LinkGone` (a detach), `LookUpPeer` false, `RegisterPeerListenMultiaddrs`' `on_registered`
   an empty PeerId, `SignalingPunchBurstAsync` an error, `TryEnsurePeerReachableAsync` `Unavailable` (v12.0.1), the
   directory's list and the DHT's `FindPeer` `NotStarted` (`AmpDirectoryProtocol::Stop`, `AmpDhtProtocol::Stop`), a
   live-paths call `NotStarted` (`LivePaths::Stop`). A stop answers inside its edge — on the I/O lane while there is
   one, else on the thread that stops — so a call queued on a lane that will not run again, or a link
   that never calls back, is answered all the same (`mesh/shared/PendingDones.h`). A call made while
   stopped is answered at once, on the caller.

**Why.** Evaluating hop policy on the I/O lane once called into the app — the candidates read the
contacts store (a mutex the UI holds; the first read loads from disk), the directory and the DHT —
which could stall packet handling. The mesh's own control work is all reactions to I/O events and
timers, cheap and non-blocking. Rule 1 removes the callouts, and with them the reason for a second
thread: no hops between control and I/O, one clock for the whole mesh (a `VirtualClock` test covers
control too), and no separate serial lane the library must require of its host.

**The live paths** (`LivePaths`, v11.4) keep their state on the I/O lane behind one lock of their own, taken inside the
lane's (the lane calls in holding the io lock) and never around a call out: events and dones are collected under it and
run once it is released (the call layer's rule, kept). The app's threads may call a set at any time: `Send`,
`State` and `Counters` take only that lock (a frame then goes to the lane through `MediaLanePosters`: audio and video
wait apart, each with its own cap, and audio frames run as tier-1 posts, before the turn's others — pp-specs
traffic-classes TC014), every other call posts to the lane. `Create`, `Serve` and `Stop` are lifecycle edges.

**Calls that never wait for the lane's turn.** An app thread (a status bar, a capture thread) may make these while the
lane is busy, and they answer at once:

- `MeshHost::OperatorSnapshot`: Amp's link count, the lane's own counts asked for and not waited for.
- With the link state published (`MeshHost::PublishLinkState`, or `AmpRuntime::PublishLinkState` under a set of live
  paths), `MeshPort::IsConnected` and `IsReachable`, and a live set's `Counters`. These read Amp's published views.
  Unpublished, they read live and wait while a turn runs.
- A live set's `Send`: the frame is posted.

Tests hold the lane on another thread (`mesh/testing/lane_held.h`) and check each one answers:
`TheOperatorSnapshotNeverWaitsForTheLane`, `PublishedAPortsLinkReadsNeverWaitForTheLane` and
`ACallsSendAndCountersNeverWaitForTheLane`. A call added to this list gets a check there too.

**A port's reads across the mesh's stop** (v14.9). `MeshPort`'s reads (`IsConnected`, `IsReachable`, `HasEndpoint`,
`PreferredMultiaddr`, `LinkSnapshot`) each count themselves in flight for the whole read (the port's read gate: a
count under the port's mutex, taken only to count, never across the read; no read ever waits on it).
`MeshConnectivity::InvalidateAsyncOps` detaches the ports in its edge, then waits on the caller for the reads still in
flight. The mesh's stop, which comes next, never frees the runtime under a read. `Clear` and a `Wire` onto another
mesh detach ports too, and do the same: the edge on the lane, the wait after it on the caller. The only thing a read waits for is the
lane's turn (unpublished), so this wait is short, and the stop must not hold the lane while it waits. `MeshPort::Guest`
names the runtime without keeping it, so it is for work on the lane; a reader off the lane uses the port's reads.
A read made on the lane while a drain waits finishes at once (the port is detached by then); a gate that held new
reads back behind a waiting drain would stop the lane, and with it the read the drain waits for. Tests:
`TheStopWaitsForAReadInFlight`, `AClearWaitsForAReadInFlightOffTheLane` and
`ARewireOntoAnotherMeshWaitsForTheOldPortsReads`.

## Lifecycle edges stay synchronous

The waits left are lifecycle edges only — start, stop and teardown, a rewire on a settings change —
rare and driven by the user or bring-up, never steady-state traffic. Each is bounded: a wait on the
I/O lane holds it for at most a drive turn (~5 ms) plus the edge's own work, and waits go one way
(app → I/O lane), so none can close a cycle. Edges stay `RunAndWait` on the I/O lane — simple for
every embedder.

## Metrics

Each mesh instance records into the `pp::MetricsRegistry` its host gives `MeshHost` (with the
executors). A process with one mesh passes `MetricsRegistry::Global()`; a test can give a host its own
and read only that host's series.
