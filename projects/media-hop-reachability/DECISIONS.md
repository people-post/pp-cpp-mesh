# Media hop reachability — decisions

> Moved here from the app it was written in, with the library; its decision ids (H001–H013) are unchanged.

The app's call and mesh decisions this builds on: call media on libp2p; mesh: libp2p investment, HTTP settle preferred, chain backup.

---

## H001 — Separate project; implementation in Amp mesh

**Status:** Accepted (updated 2026-09-04 — Amp underlay)  
**Decision:** This project owns the **program and consume contract**. **Implementation of reachability** lives in **Amp + the mesh (`src/`)** (ch0 addr ads, addr book, DialBack, UPnP, circuit, **Amp Coordinated Punch**). Calls/mesh **consume** dialability; they do not reimplement NAT traversal. In-tree libp2p retains PeerId/crypto helpers only — not a product Host/DCUtR path.  
**Rationale:** One peer stack; app ICE-alikes diverge and rot.  
**Alternatives:** Forever soft migration-only multiaddr glue (rejected — H007); revive libp2p DCUtR as product punch (rejected).

---

## H002 — Publish in-stack > punch > circuit > fail

**Status:** Accepted (updated 2026-09-04 — insert ACP before circuit; amended 2026-09-20 — a peer's reach runs the circuit before the punch)  
**Decision:** Prefer **stack address book + Reachable ads**, then **Amp Coordinated Punch** ([H009](#h009--amp-coordinated-punch-acp)), then **circuit**, then soft migration failure. No product dependency on mid-call addr gather.  
**Rationale:** Direct PeerLinks are cheaper/lower-latency than TURN-analogue circuit when NATs are punchable; circuit remains the PeerId-path fallback.  
**Alternatives:** App `call_hop_addrs` primary (rejected); punch after multi-hop only (rejected — parallel tracks).

**Amended 2026-09-20:** a peer's reach (a call's peer, a mesh port's open: `PeerReachCoordinator`,
`AmpCircuitHopReach::TryEnsurePeerReachable`) dials first (a 12 s budget), then builds the circuit, and punches only
after a circuit miss. Run together on the same Amp UDP path (the introducer is often the circuit's relay), punch and
circuit stalled a call's channel open for ~10 s; a relayed link can still move to direct later (H009's upgrade). A
media hop with no address (`TryEnsureHopReachable`) keeps this order: punch, then circuit.

---

## H003 — Contacts may mirror stack addrs (cache only)

**Status:** Accepted  
**Decision:** Contact `multiaddrs` remain a **TTL UX/cache** optionally filled from the stack — not the source of truth for dial. PeerId is identity.  
**Rationale:** Soft migration already reads contacts; truth should move to host address book.  
**Alternatives:** Contacts-only forever.

---

## H004 — No WebRTC / no app STUN for hops

**Status:** Accepted (updated 2026-09-04 — Amp observed addrs)  
**Decision:** No WebRTC ICE/STUN for hop dial. Observed addrs via **DialBack / ch0 ads / UPnP** (and later punch success) inside Amp mesh.  
**Rationale:** One stack.  
**Alternatives:** libjuice STUN for advertise only (rejected as product path).

---

## H005 — Circuit last resort; bill media hop

**Status:** Accepted (updated 2026-08-01 — brokered path)  
**Decision:** Circuit may enable dial to hop PeerId. Prefer contact then seed bridges. Evolve custom circuit toward PeerId-friendly semantics (L3). Successful **Amp Coordinated Punch** prefers **direct attach** over brokered.

**Billing — two attach modes:**

| Mode | When | Payer / quote |
|------|------|----------------|
| **Direct attach** | A dials **`media_relay` hop B** directly (stack dialable; no broker) | **A pays B** — a quote/ceiling on B |
| **Brokered attach** | A uses **immediate relay R1** for path and/or media (multi-hop, partition, or R1-as-service) | **A pays R1 only** — bundled circuit + subcontracted media + SLA (the immediate relay as a service broker) |

Direct attach remains the simple volunteer / friend-SFU path. Brokered attach is the unified commercial face when R1 orchestrates reachability and downstream `media_relay` capacity.

**Rationale:** Clients need a path without target public IP; friend hops should stay one quote with B; brokered paths need one payer and one SLA owner.  
**Alternatives:** Fail without circuit; always bill B even through R1 (rejected for broker UX).

---

## H006 — Mobile default Client; call-scoped listen on Wi‑Fi

**Status:** Accepted (updated 2026-08-01 — call-scoped listen)  
**Decision:** Mobile **defaults** to Client: no always-on listen, no always-on `media_relay`, no Node capability UI.

**Planned exception (a mobile listens, call-scoped, on Wi‑Fi; not a full node):** **Ephemeral listen** on **Wi‑Fi** during a **foreground call** (and optional later **Wi‑Fi helper** toggle) so peers can dial by PeerId on LAN and in-call mobile hops can attach. Scope and relay admission remain **contacts / in-call only** — not public infrastructure.

Idle background reachability still uses **outbound dial + circuit** (and later punch when an introducer Session exists), not persistent mobile listen.

**Rationale:** Role model + battery; scoped listen fixes LAN PeerId dial without full Node.  
**Alternatives:** Mobile temporary hop with no listen gating (rejected — battery/abuse); full mobile Node (rejected).

---

## H007 — No app-layer hop candidate exchange as product path

**Status:** Accepted (updated 2026-09-21 — narrow R1 announce carve-out; amended 2026-10-31 by [H013](#h013--the-callee-advertises-where-it-is-parked) — the callee's parked relays in call accept)  
**Date:** 2026-07-31  
**Decision:** Do **not** ship or reintroduce **`call_hop_addrs`** (or similar call-signaling **multiaddr / candidate-list** gather) as the durable hop reachability design. Uncommitted prototypes were removed. Temporary dogfood hacks need an explicit ADR if ever revived. Candidate exchange for punch belongs **in-stack** via introducer Sessions ([H009](#h009--amp-coordinated-punch-acp)), not call signaling.

**Narrow carve-outs:**
- ([H011](#h011--circuit-r1-rendezvous-dialer-authoritative) L3.1c): After the dialer has already chosen an immediate relay, an optional additive **single PeerId** field (`circuit_r1`) may confirm that choice so the answerer can late-reserve. **Forbidden:** lists of candidates, observed UDP endpoints, STUN, or pre-choice hop shopping over call control.
- ([H012](#h012--punch-via-call-signaling-when-no-amp-introducer)): When **no Amp introducer Session** is available (circuit not-reg / seeds cannot introduce), a **narrow ACP sync** may ride call-control — same punch semantics as H009, not a second hop-dial toolkit.

**Rationale:** Duplicates what addr book / punch / circuit should do; fights “reachability inside Amp mesh.” One post-ack PeerId is rendezvous confirm, not gather. Signaling punch is only a fallback introducer channel when Amp I is missing.  
**Alternatives:** Keep thin gather until L1 (rejected — prefer document gap + stack work).

---

## H008 — Multi-hop circuit chains (planned)

**Status:** Accepted (plan only — **not implemented**)  
**Date:** 2026-08-01  
**Updated:** 2026-09-04 (parallel to ACP; not a substitute for punch)  
**Decision:** Custom circuit must evolve from **single-hop** to **multi-hop transitive paths** (A → immediate relay **R1** → optional upstream **R2+** → target **B**). Consumer **selects and contracts with R1 only** (the immediate relay as a service broker). R1 chooses upstream relays and (when brokered) subcontracted **`media_relay`** capacity on B.

**Hop limit:** Configurable **`circuit_relay.max_hops`** (default **3** relay legs on path). The stack must **not** hardcode a protocol maximum — honor whatever limit ops/config sets (including &gt; 3). Loop detection and per-hop admission still apply.

**Parallel to punch:** Multi-hop covers **unpunchable** partitions; [H009](#h009--amp-coordinated-punch-acp) covers **punchable** direct paths. Neither blocks the other.

**Rationale:** L3 landed single-hop bridge; real meshes need transitive reachability. Broker model lets R1 own path + media economics and SLA.  
**Alternatives:** Retry only alternate single relays (rejected); consumer pays every hop (rejected); fixed compile-time hop max (rejected); wait for punch before multi-hop (rejected — different failure modes).  
**Spec:** [MULTI_HOP_CIRCUIT.md](MULTI_HOP_CIRCUIT.md). **Phase:** [L3.5](PHASES.md#l35--multi-hop-circuit-v2).

---

## H009 — Amp Coordinated Punch (ACP)

**Status:** Accepted — implemented (L3.25a–c, [HOLE_PUNCH.md](HOLE_PUNCH.md)); the upgrade-from-circuit helper (`AmpCircuitHopReach::TryUpgradeToDirectAsync`, public as `PeerReachCoordinator::UpgradeToDirect`) only punches, with the circuit's relay as introducer (on the target's side, the relays it is parked on — v14.3), and leaves the circuit up: the consumer moves onto the direct link make-before-break and releases the relayed path  
**Date:** 2026-09-04  
**Decision:** Ship hole punching as **Amp Coordinated Punch**: an introducer that already has authenticated Sessions to both peers exchanges **observed Amp UDP endpoints** and a sync window; both sides simultaneous-dial; first authenticated PeerLink wins under **A026**, with **A027** parent-only teardown for the loser. Prefer seed / Reachable contact / current circuit R1 as introducer (v1). Optional **upgrade-from-circuit** promotes a direct PeerLink then demotes the tunnel (as built: it punches and leaves the tunnel up; the consumer migrates make-before-break — see Status).

**Not product paths:** WebRTC/ICE, app STUN, `call_hop_addrs`, libp2p Host DCUtR.

**Preference:** Inserted in [H002](#h002--publish-in-stack--punch--circuit--fail) between publish and circuit — for a media hop; a peer's reach punches only after a circuit miss (H002, amended 2026-09-20).

**Rationale:** Since the move onto Amp the underlay is Amp UDP; DCUtR-class behavior must be Amp-native. Soft migration must not grow a parallel NAT toolkit. Keepalive/`MaybeLearnPath` are not punch.  
**Alternatives:** App ICE gather (rejected — H004/H007); wait forever on UPnP/IPv6 only (rejected — many outbound-only homes); circuit-only forever (rejected — cost/latency); public STUN farm (rejected — second trust plane).  
**Spec:** [HOLE_PUNCH.md](HOLE_PUNCH.md). **Phase:** [L3.25](PHASES.md#l325--amp-coordinated-punch).

---

## H010 — Circuit StartBridge attempt budget (not exhaustive search)

**Status:** Accepted; amended 2026-10-31 by [H013](#h013--the-callee-advertises-where-it-is-parked) — advertised relays first, and the same-relay not-reg retry only on an advertised relay, once; amended 2026-10-21 and 2026-11-04 — a bounded, staggered park; amended 2026-11-10 — two StartBridges out at once  
**Date:** 2026-09-21  
**Decision:** First-connect `EnsureViaCircuit` treats dialable relays as a **ranked queue with a spend limit**, not an exhaustive walk.

| Knob | Value | Notes |
|------|-------|--------|
| Envelope | **14s** (`kCircuitReachEnvelopeMs`) | Covers answerer seed park (~12s) + nest Establish |
| Per StartBridge | **≤4s**, nest slack held until last useful slice | `CircuitStartBridgeTimeoutMs` |
| Max StartBridge calls | **4** | Skips (`!endpoint`, undialable Preferred) do **not** count |
| Nest Establish | **≤8s**, clamped by remaining | After ack only |
| Order | Sticky last-good → Connected → rest | `OrderCircuitRelayAttempts` |
| Same-relay not-reg | **Repeat** until max bridges (no sticky required) | First dual-NAT often has empty sticky (dogfooding) |
| Sticky retry | **Once** on other fast-fail (incl. WaitAck `bridge timed out`) | Hop event-waits far leg |
| Hop ServeDial far-leg wait | **Event-driven** (PeerConnected / reserve / deadline ≤6s) | No Tick poll-resume; deadline is a timer event; **lost-wakeup recheck** after arm |
| Client seed park | **Event-driven** (PeerConnected on bootstrap PeerIds + 2 s grace after the first + deadline) | `EnsureBootstrapSeedParkedAsync` — no 250ms poll |
| Parallel StartBridge | **Two at once** (`kCircuitParallelBridges`; amended 2026-11-10) | Was forbidden on first connect, serial only (dogfood ADP path races) |
| Far-leg fail slack | **750ms** before dialer WaitAck | Hop must `fail_near` before dialer opaque `bridge timed out` (dogfooding) |
| Dialer link while a request waits | **Warm at both ends** until answered (`CircuitPendingRequestPolicy`, then `ChannelSession::SetKeepaliveTier(None)`) | The far-leg wait (6 s) and a dial's handshake outlast a cold link's 5 s liveness: the dialer lost the link and heard "closed", not `target_not_reserved` (v13.4, a serving node's lab). Each end alone keeps it up, so an older peer is covered; the timeouts are not reordered (liveness is tunable) |

Answerer remains punch-only + reserve (no reverse StartBridge on first pass). User Retry / TX-only escalate may open a **fresh** envelope later — not a longer first ring.

**Layering (connectivity owns readiness):** Park/reserve and ServeDial far-leg wait live in mesh / the app's call media / `CircuitClientCoordinator`. Session workflow only speaks consumer needs: `ensure_circuit_ready` (kick) and `await_circuit_ready` (Accept gate) — no seed vocabulary. Sticky not-reg retry stays in `AmpCircuitHopReach` (L3 hop reach).

**ServeDial far-leg wait (event-driven):** When peer-id-only ServeDial has no Connected far leg, hop **arms a waiter** and returns. Resume on Amp `PeerConnectedListener` (PeerId), on live `op=reserve`, or on **deadline event** (`kCircuitServeDialFarLegWaitMs`, capped by tunnel deadline − **750ms** slack). After arm, **re-check** Connected (lost-wakeup between Count and arm). Do **not** poll-retry `BeginServe` from IoTick. Amp: `PeerLinkManager::AddPeerConnectedListener` (multi-listener). Any ServeDial tunnel deadline must `fail_near` (ack) before TearDown — never leave dialer WaitAck to invent `bridge timed out`.

**Client seed park (event-driven):** `EnsureBootstrapSeedParkedAsync` finishes on PeerConnected for a bootstrap/directory PeerId (or deadline). No 250ms poll. Dialer **same-relay** not-reg retries immediately (hop already event-waits); sticky not required. On that retry, dialer re-announces R1 (`OnRelayChosen` / `call_circuit_r1`) so answerer `PreferLateReserve` can re-park.

**Reserve key / re-park:** `op=reserve` is keyed by the protocol-handler PeerId (not a possibly-empty mid-handshake `link.RemotePeerId()`). Empty remote refuses reserve. ServeDial logs `reservation_hit` / `connected_for_target`. Answerer arms a PeerConnected listener on the shared rendezvous surface and re-`StartReserve` when a surface peer reconnects after path change (stale reserve dies with the old ADP link). A host that climbs its own reach (a serving host) does so only before its first verdict and while its verdict needs relays (home-reach, v14.4.1).

**Early circuit-ready (Ringing + Accept gate):** Offerer kicks ready when the call starts; answerer on inbound invite; accepting the invite may **await** ready (up to 12s) before the call accept. Hop event wait is the primary race absorber (needs the org's relays rebuilt); Accept await is a thin product backstop.

**Seed park gate:** Before private-Preferred `EnsureAssociation` and again before circuit/punch Ensure, await up to **12s** for bootstrap/directory seeds. Prefer **all** seed PeerIds Connected before finishing early (dialer may StartBridge hop2 while answerer only parked hop1 — seen in dogfooding); deadline still accepts ≥1 Connected. A timed-out pre-assoc park must **not** be treated as success (dogfooding). After a successful park, **skip** private-Preferred `EnsureAssociation` (dogfooding). **Answerer** always skips private Preferred when circuit reach is wired. Warm/reserve: connect cold seeds serially without stopping at the first already-Connected; **reserve all** Connected seeds so dialer StartBridge can land on hop2.

**Seed park and reserve walk, amended 2026-10-21 ([docs/PEER_REACH.md](../../docs/PEER_REACH.md) § 5) and 2026-11-04:**
the park settles once min(2, seeds not held down) seeds are Connected (`SeedParkNeeds`, `kRendezvousLiveTarget`), not
all of them. Once the first is Connected the others get a 2 s grace; then, or at the deadline, ≥1 is enough. A
Connected seed not heard from in 5 s must prove it is alive (Amp `VerifyLink`) before it counts. With no seed usable
(each held down by the reach record, or without an endpoint) the park answers not parked at once. The reserve walk
reserves on every Connected relay of the surface, then dials at most 3 cold ones a round (`kReachMaxColdDialsPerRound`),
seeds first, and stops at 2 live. A cold relay that has not answered in 750 ms (`kColdParkStagger`) no longer holds up
the next: dialed one after another, an unreachable one cost its whole 8 s dial timeout. Only the seed warm
(`WarmBootstrapSeedSessions`) still dials one cold seed at a time.

**Peer-id-only ServeDial:** Never fall through to dial-book Preferred. Private Preferred hangs hop `EnsureAssociation` until dialer WaitAck `circuit-relay bridge timed out` (dogfood dual-NAT / Windows dialer). Open call-media via `FindLinkByPeerId` + `OpenChannelOnLink` on the live link. Event-wait for Connected far leg; fail `not registered` on deadline so H010 sticky retry can advance.

**Single policy home:** [`CircuitServeDialPolicy.h`](../../include/mesh/l4/circuit/CircuitServeDialPolicy.h) — shared by hop `BeginServe` / `NormalizeAmpCircuitTarget` and the app's call media seed-park skip (same dual-NAT rule, one header).

The app's circuit ensure budget tracks the envelope (~16s with settle slack), not N×20s.

**Rationale:** Directory + DHT + seeds can yield many dialable PeerIds; full WaitAck per candidate blows the connecting window even when ranking is correct. Warm/reserve + short tries beat more candidates.

**Alternatives:** Fixed 20s×N (rejected — dogfood bridge timeout stack); parallel multi-bridge (rejected — UDP path AV; two at once adopted 2026-11-10, below); truncate candidate list only without remaining clamp (rejected — still burns on slow misses).

**Amended 2026-11-10 (v6.7.0):** the walk keeps two StartBridges out (`kCircuitParallelBridges`) as it goes down its
relays. One at a time, a relay that never answered cost its whole bridge timeout (4 s) before the next was tried. The
first bridge to ack wins and the nested link is established over it alone; a second ack meanwhile is released, and
once the nested link is up every bridge still out is cancelled. A dropped bridge that had acked has its channel to the
relay closed, so nothing nested rides it. The 4-bridge cap, the 14 s envelope, the order and the not-reg retry are
unchanged. Cost: for a moment two relays each set up a bridge for one reach. Bench:
`src/reach/tests/circuit_walk_test.cpp`.

**Code:** `CircuitHopAttemptBudget.h`, `AmpCircuitHopReach::EnsureViaCircuitAsync`.

---

## H011 — Circuit R1 rendezvous (dialer-authoritative)

**Status:** Accepted — **L3.1a–d landed** (shared surface, sticky park, `call_circuit_r1`, hard-w5 STACK); amended 2026-10-21 — the answerer's cold walk stops at 2 live relays; amended 2026-10-31 by [H013](#h013--the-callee-advertises-where-it-is-parked) — the dialer stays the chooser, informed by the callee's parked relays instead of a guessed shared surface  
**Date:** 2026-09-21  
**Decision:** Immediate circuit relay (**R1**) for nested call-media is a **dialer-authoritative rendezvous**, not bilateral hop consensus.

| Party | Role |
|-------|------|
| **Dialer** | Sole selector of R1 (H010 ranked queue + budget) |
| **Answerer** | Parks/reserves a **shared rendezvous surface** covering the dialer’s likely top-K; punch-only on first pass (no reverse StartBridge) |
| **Optional confirm** | After StartBridge ack, dialer may announce **one** `circuit_r1` PeerId so answerer can late-reserve ([H007](#h007--no-app-layer-hop-candidate-exchange-as-product-path) carve-out) |

**Shared surface:** Both sides derive the same ordered PeerId list from mesh eligibility (`MeshHopPolicy::Rendezvous`; the dialer filters it by `DialableRelayIds`, the answerer orders it by `OrderRendezvousParkAttempts`). Answerer must not use a seeds-only subset that the dialer can walk past. Coverage: all Connected members of the surface, plus enough members to cover **K = `kCircuitMaxStartBridgeAttempts`**.

**Coverage, amended 2026-10-21:** the answerer reserves on every Connected member, then dials at most 3 cold ones a
round (seeds first, staggered since 2026-11-04) and stops at 2 live (`kRendezvousLiveTarget`) — not K = 4 (H010's
amendment; H013 has the dialer try the callee's parked relays first).

**Does not change:** H010 spend limits; H008 multi-hop path behind R1; the call's soft migration `media_relay` B pick; session ports (`ensure_circuit_ready` / `await_circuit_ready` stay hop-PeerId-free).

**Rationale:** Independent selection caused dual-NAT not-reg / bridge-timeout races (dialer hop2 vs answerer park hop1). Reserve-all and sticky retry are mitigations; ownership of “final R1” was undefined. Dialer-as-chooser matches H008 “consumer picks one immediate relay.”  
**Alternatives:** Bilateral vote / ICE-style pairs (rejected — H007, complexity); answerer picks and dialer follows (rejected — ServeDial is dialer-driven StartBridge); parallel StartBridge (rejected — H010; since 2026-11-10 the dialer bridges to two at once and the first to ack is R1); exhaustive search (rejected — H010); rely forever on reserve-all luck (rejected — surface asymmetry remains).  
**Spec:** [CIRCUIT_R1_RENDEZVOUS.md](CIRCUIT_R1_RENDEZVOUS.md). **Phase:** [L3.1](PHASES.md#l31--circuit-r1-rendezvous).

---

## H012 — Punch via call signaling when no Amp introducer

**Date:** 2026-09-23  
**Status:** Accepted — **implemented** (L3.25d client path)  
**Decision:** When Amp Coordinated Punch ([H009](#h009--amp-coordinated-punch-acp)) cannot run because **no introducer Session** exists to both peers (typical: circuit `endpoint not registered` on all seeds), allow a **narrow carve-out of [H007](#h007--no-app-layer-hop-candidate-exchange-as-product-path)**: exchange **ACP punch candidates + sync window** over existing **call-control / relay inbox** signaling, then both sides simultaneous-dial under A026.

| Allowed | Forbidden |
|---------|-----------|
| Observed Amp UDP endpoints already in addr book / dial-back / UPnP (same as H009 collect) | Reintroducing `call_hop_addrs` as soft migration hop shopping |
| Short punch epoch (nonce / window) mirrored from H009 | App STUN / WebRTC ICE (H004) |
| Trigger only after Amp introducer path failed or is unavailable | Using signaling punch as the **primary** path when seeds can introduce |

**Wire:** `call_punch_offer` / `call_punch_answer` (the call's control messages) carrying candidate multiaddrs + sync window; `AmpPunchCoordinator::TrySignalingPunchBurstAsync` runs BurstDial without an Amp Session to I. When the mesh's punch walk runs out of introducers (`PunchIntroducerWalk`), it calls the consumer's signaling hook (`MeshConnectivity::SetSignalingPunch`), which exchanges the candidates over its call signaling.

**Rationale:** Cross-net dogfood: ICMP to the right IPv6 answered but punch never burst because introducer needed circuit registration. Signaling already delivers Invite/Accept; it can stand in for I when Amp I is down without inventing a second reachability stack.

**Alternatives:** Wait for the relay's reserve-key fix only (rejected — leaves punch dead until seeds work); public STUN farm (rejected — H004); circuit-only forever (rejected — cost/latency).

**Spec:** [HOLE_PUNCH.md](HOLE_PUNCH.md#signaling-introducer-fallback-h012). **Phase:** [L3.25d](PHASES.md#l325--amp-coordinated-punch).

---

## H013 — The callee advertises where it is parked

**Status:** Accepted (2026-10-31)  
**Date:** 2026-10-31

**Context:** The callee parks on at most 2 relays (`kRendezvousLiveTarget`); the caller walks up to
4 of its own 7 in its own order (sticky, then its Connected relays), with no knowledge of the callee's set.
H011's shared surface assumed both sides derive the same ordered list, but the dialer reorders it, the callee
stops at 2 (not K = 4), and each side builds the list from its own directory, DHT and contacts. The fallback
(`call_circuit_r1`, then a late reserve) rides the HTTPS inbox and arrives long after the relay's far-leg
wait (about 3.25 s per StartBridge, not the 14 s envelope). Meanwhile the answerer — Await without punch for
a mobile pair — gave up about 31 s after answering, while the caller only starts once the call accept
crossed the inbox (up to 19 s on cellular). Two calls never tried either relay the
callee held.

**Decision:**
- **The call accept carries `circuit_parked`:** the relay PeerIds holding a reservation for the callee when it
  answers (at most 4 = the caller's StartBridge cap; relay ids only, never addresses). Read from the mesh's
  published view (`MeshLocalView::parked_relays`), which republishes as reservations change.
- **The caller tries them first,** in the callee's order, ahead of its own ranking (sticky, Connected, the
  refusal demotion). The dialer is still the sole chooser (H011); it is now informed.
- **Same-relay retry on `not registered` only on an advertised relay, once** (its reservation may be
  renewing). A relay the callee did not advertise is advanced past at once: nothing would make the callee
  appear there in time (amends H010's "repeat until max bridges").
- **The answerer waits for the caller** (`await_hold_ms` = 60 s from the start of its reach). The wait ends
  on whichever comes first: a link comes up; the caller sends **`call_connect_give_up`** `{call_id, identity}`
  when its own connect gives up (both screens leave "connecting" together); or the 60 s hold.
- Both additions are additive: old callers ignore `circuit_parked` and old answerers ignore
  `call_connect_give_up` (each keeps today's behaviour); a new caller facing an old callee orders as before.

**Rationale:** The callee knows where it is reachable; the caller can only guess, and every miss costs
3–4 s of a 14 s envelope. Advertising facts the callee already holds is not the candidate gathering H007
forbids (no addresses, no STUN, no pre-choice hop shopping), and the caller learns only which public relays
the callee uses. Aligning the answerer's wait with the caller's real start costs the answerer nothing — on
this path it only listens.

**Alternatives:** Publish parked relays in the mesh (directory / peer record, like libp2p circuit addresses)
— rejected for now: only as fresh as a heartbeat while reservations last 15 s, needs directory-server work,
and publishes the parking set to anyone; a possible later generalisation beyond calls. Deterministic shared
ordering with K = 4 coverage — rejected: double the reservations, still fails when the callee cannot reach
some of the four, still assumes the same directory on both sides.

**Code:** pp-cpp-mesh `PutAdvertisedRelaysFirst` / `CircuitShouldRetrySameRelayOnNotReg`
(`CircuitHopAttemptBudget.h`), `PeerReachRequest::advertised_relays` / `await_hold_ms`,
`CircuitClientCoordinator::ParkedRelays`, `MeshLocalView::parked_relays`; in the app, the call accept's
`circuit_parked`, the call's connect give-up message, and the reach request and give-up handling of its media.

