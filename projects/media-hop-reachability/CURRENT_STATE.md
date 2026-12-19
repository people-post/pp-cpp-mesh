# Media hop reachability — current state

> Moved here from the app it was written in, with the library; its decision ids (H001–H013) are unchanged.

> **2026-09:** Product mesh is Amp-only; hop reachability uses `AmpCircuitHopReach` + `MeshHostInternal::CircuitDeps`. Hole punch planned as **Amp Coordinated Punch** ([HOLE_PUNCH.md](HOLE_PUNCH.md), H009) — not libp2p DCUtR.

**Last updated:** 2026-12-18 (v14.3: from two devices' call logs — the target side upgrades, park tells, fast fails)

## Direction

Hop **reachability** = **Amp mesh stack work** (H001/H007). App-layer `call_hop_addrs` prototype **removed**; do not re-land without ADR. Preference (H002, amended): a peer — **publish (dial) → circuit → punch → fail**; a media hop with no address — punch, then circuit.

**Spec:** [DESIGN.md](DESIGN.md) (concept-first). **Build order:** [PHASES.md](PHASES.md).

The mesh builds `AmpCircuitHopReach` (`MeshConnectivity::WireCircuitHopReach`) whenever its circuit client is started — **not** gated on `capabilities.circuit_relay` (that flag is Node hosting only).

## Landed

| Area | State |
|------|-------|
| Project docs | Ownership: Amp mesh implements; soft migration consumes |
| ADRs | H001–H013; circuit multi-hop plan (the immediate relay as a service broker); punch plan H009; **H010** StartBridge budget; **H011** R1 rendezvous (spec) |
| **L1 peer address book** | Stack upsert on bootstrap/register/connect/dial-success; preferred dial addr helpers |
| **L2 advertised listen set** | Amp ch0 + dial-back / UPnP-derived ads |
| **L3 circuit PeerId dial** | Circuit tunnel / hop reach — **single-hop**; soft migration circuit fallback via `ICircuitHopReach` / `AmpCircuitHopReach`; **H010** attempt budget (envelope, ≤4 StartBridge, sticky+Connected order) |
| **L3 compose (in memory)** | A, relay R and target B on one in-memory hub (`AmpMeshTripleHarness`, `mesh/testing/mesh_triple_harness.h`): call-media nested via R; media_relay quote/attach and media both ways via R |
| **Circuit reserve** | `op=reserve` + `StartReserve` — answerer parks **shared rendezvous surface** (`OrderRendezvousParkAttempts`: reserve on every Connected relay, then ≤3 cold dials a round, seeds first, staggered 750 ms, stopping at 2 live; H011 L3.1a, amended in H010) |
| **L3.1a R1 rendezvous** | Shared collect/reserve builder + `CircuitRendezvousPolicy.h`; dialer/answerer no longer seeds-only asymmetric |
| **L3.1b–d** | Sticky park + `call_circuit_r1` announce (flush after Invite) + hard-w5 STACK gate |
| **v14.3 (call logs, 2026-12-18)** | The circuit's target upgrades too: no hop of its own, it asks the relays it is parked on in turn (it failed with "no circuit hop to upgrade" before any punch left it). `SetOnRelayParked` tells a new reservation, so a node that only parks keeps last good relays across launches (it walked gone seeds first). A peer key that is no PeerId and has no address fails reach at once (an account-keyed port open ran four bridges and a punch walk). The signaling fallback's answer is posted back to the lane; `AbortInflight` and the metrics install are marked teardown/setup for the off-lane report |
| **H013** | Call accept `circuit_parked` (from `MeshLocalView::parked_relays`) tried first by the caller; same-relay not-reg retry only on advertised relays; answerer `await_hold_ms` 60 s, ended early by `call_connect_give_up` (pp-cpp-mesh v2.4.0) |

## In progress / gaps

| Area | State |
|------|-------|
| **L3.1 Circuit R1 rendezvous** | **L3.1a–d landed** — [CIRCUIT_R1_RENDEZVOUS.md](CIRCUIT_R1_RENDEZVOUS.md) |
| **L3.25 Amp Coordinated Punch** | Spec done; **L3.25a–c complete** + gap tests — dual-dial A026 race, sync-window expiry → PunchFailed / soft migration circuit fallback; hard-lab must not overclaim CGNAT punch — [HOLE_PUNCH.md](HOLE_PUNCH.md) |
| **L3.5 multi-hop circuit** | Spec done — [MULTI_HOP_CIRCUIT.md](MULTI_HOP_CIRCUIT.md); parallel to punch |
| **L4 soft migration consume** | Rank hops; skip undialable after circuit; drop empty contact ma — **in-memory compose green**; punch upsert flips `IsDialable` (L3.25b) |
| **L5 directory / DHT** | Planned; closed-set for media hops |

## Code anchors (elsewhere)

| Piece | Location |
|-------|----------|
| Soft migration hop pick | `MeshHopPolicy`, the app's call topology |
| Custom circuit | `CircuitClientCoordinator`, circuit L4 |
| DialBack / Reachability / UPnP | `src/reachability/` |
| Amp underlay | pp-cpp-amp (`PeerLink`, keepalive, `MaybeLearnPath`) |
| Hop reach helper | `AmpCircuitHopReach` |
| R1 rendezvous policy | `CircuitRendezvousPolicy.h`, the app's rendezvous candidates |
| Partition compose tests | `src/reach/tests/` (`amp_circuit_hop_reach_test`, `circuit_hop_media_relay_test` on `AmpMeshTripleHarness`; `park_test`, `circuit_walk_test` on `ParkHarness`) |
| Hard lab (forced A↛B nets) | The app's hard lab — Wave 1–2 scaffold |

## Next

1. **L3.5** — multi-hop circuit v2 when transitive reachability is needed (R1↛B, R2 can) — parallel
2. Mesh invest: libp2p investment, HTTP settle preferred, chain backup (the app's decision)
3. Punch hard-lab Wave 7 (the hole-punch wave) only after measured NAT shapes — do not treat Wave 5 CGNAT-ish as punch coverage
