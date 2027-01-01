# Peer reach: what we know about reaching peers, and choosing seeds

Status: design agreed 2026-10-21; built — build order § 7, steps 1–6 done (step 6, the DHT: docs/DHT.md).

A mesh node reaches other peers for many jobs — a call's peer, a media hop, a rendezvous relay, a
punch introducer, a directory provider, a DHT peer. Before this design each job built its own
candidate list, and none of them remembered whether a peer answered. This document defines one
per-peer reach record the mesh keeps, the roles a peer can play, how the jobs that need "a few live
seeds" choose them, and where the DHT fits. Sections 1–2 describe the lists and the DHT as they
are; 3–6 the design; 7 the order it was built in.

Terms: **seed** = any peer used for a supporting role (relay, introducer, directory, DHT), whether
configured, an org node or a friend's node listed by the directory ("volunteer"). **Peer** = any
mesh PeerId.

## 1. The lists

### 1.1 Peer lists

The lists the jobs read: where each is built, its sources, order and cap. The app pushes one
candidate list, each candidate with its roles (`MeshHopPolicy::candidates`, `SetHopPolicy`); the
mesh reads each role's view from it, and derives the effective seeds and the query peers itself.
File references (**M**) are this repo's.

| List | Built at | Sources, order | Cap / cadence | Used by |
|------|----------|----------------|---------------|---------|
| Effective seeds | M `MeshHost::EffectiveSeeds` (`mesh/host/MeshBootstrap.h`, `MeshSeedsFor(Relay, …)`) | the directory's nodes the host pushes (`SetDirectoryRows`) whose row offers `circuit_relay`, then config `bootstrap_peers`; one per PeerId (§ 1.1a) | none; follows the rows and the config | the app's candidate list |
| `MeshHopPolicy::Seeds()` | the app's candidate list, role `kReachRoleSeed` | the app's sources and order (e.g. configured seeds only under `trusted_relays_only`) | pushed whenever its inputs change | seed warm / park (M `src/reach/CircuitRendezvousCoordinator.cpp`) |
| `MeshHopPolicy::Rendezvous()` | the app's candidate list, role `kReachRoleRendezvous` | contacts ∪ directory ∪ DHT ∪ seeds, the circuit relays the app allows | none | reserve, park, `DialableRelayIds` |
| Park surface | M `CircuitRendezvousCoordinator::OrderedParkSurface`, `OrderColdWalk` | sticky R1 (only one on the surface), then Connected, then the rest; full / draining relays skipped; the cold walk seeds first, last good relays first in each band, open before busy | reserve on every Connected relay; ≤3 cold dials a round, staggered 750 ms, stopping at 2 live (§ 5) | PeerReach park gate, Accept |
| Circuit reach relays | M `src/reach/AmpCircuitHopReach.cpp` (`PutAdvertisedRelaysFirst`, `OrderCircuitRelayAttempts`, `CircuitRelayRefusals`) | the relays the target advertised (`PeerReachRequest::advertised_relays`: a call's accept names where the callee is parked), in its order; then sticky R1, Connected, the rest; a relay that refused a circuit in the last 10 min goes behind all but the advertised | 4 bridges in a 14 s envelope, two at once; a `not registered` or timed-out miss retries once only on an advertised relay (a timed-out one after the untried relays), a fast miss on the sticky R1 once, and no relay more than once a reach | `EnsureViaCircuit` |
| `MeshHopPolicy::Introducers()` | the app's candidate list, role `kReachRoleIntroducer` | contacts, then the others (seeds); Connected first in each | walk with a tried set; ≤3 cold dials per walk | cold punch (M `src/reach/PunchIntroducerWalk.cpp`) |
| Directory query peers | M `MeshHost::DirectoryQueryPeerKeys` | a host's first ones (`AddQueryPeers`: its directory providers), the configured seeds, a host's last ones; no directory node (§ 1.1a); a list asks the ones `choose_query_peers` picks (§ 5) | every 300 s | directory refresh |
| DHT query peers | M `MeshHost::QueryPeerKeys` | a host's first ones, the directory's nodes whose row offers `dht`, the configured seeds, a host's last ones (§ 1.1a) | per lookup; never held down (§ 2); one that said it serves no DHT held 1–30 min (docs/DHT.md § 4.3) | DHT store / find_peer |
| Reachability probe seed | M `src/reachability/ReachabilityEngine.cpp` (`FirstAdpBootstrap`) | first ADP addr of config `bootstrap_peers` | Node at start; any role on network change | sets `seed_dial_ok` |
| Media hops | the app | the same merge, ranked by capacity × affinity, filtered by media_relay ads | per call | calls, soft migration |

### 1.1a Asked only for what it offers (v14.5.0)

A host asks a directory node only for what the node's row says it offers (`MeshRowOffers`): relays, rendezvous and
introducers for `circuit_relay`, DHT lookups and stores for `dht`. No row says it serves the directory, so the
directory's query peers are the host's own and its configured seeds. A seed the host's operator configured
(`bootstrap_peers`) is asked for everything, whatever its row says: the operator named it. Being listed no longer
makes a home node the target of every host's walks; only what it offers is asked of it.

Every released publisher of a mesh row sends its ads, so a row without one offers nothing; this reading has no
fallback for an older row. A directory that drops `dht` from the rows it serves leaves the DHT to the configured
seeds and the host's own query peers until it carries the ad.

When a node's row changes what it offers, `SetDirectoryRows` ends any hold the DHT client keeps on it (a node that
said it serves no DHT is asked again at once).

A host that asks only the parties it names (v14.6.0) gives `ConfigureAmpDht` / `ConfigureAmpDirectory` its list in
`query_peer_keys`: a set list is always exactly that list, never added to, and a set empty one is none. Unset (the
default) means the mesh's own (v16.0.0; before it, an empty list meant the mesh's own unless
`derive_query_peers_when_empty` was false).

### 1.2 What is remembered

- The reach record (§ 4): each peer's last outcome and its Down marks, in memory.
- Amp's per-peer dial backoff (1 s → 30 s); the seed park clears it before redialing.
- `seed_dial_ok` from the reachability probe — a Client never probes, so it always reads "ok".
- The sticky last-good relay (M `src/reach/AmpCircuitHopReach.cpp`, `NoteRelayChosen`), for one
  run. Across a restart only what the app keeps: `MeshHopPolicy::last_good_relays` (§ 5, the park).
- The nodes this device caught contradicting their directory row (`MeshNodeReputation`, § 3.2): kept
  across a restart at the caller's path, local only.
- DHT soft reputation (M `DhtClient::NoteSoftReputationBad`) for malformed or wrongly signed
  answers, in memory, DHT only.
- The directory cache's refresh backoff; a call's UI-only "seed unreachable" flag.
- `MeshHopCandidate::recently_failed` and `residual_capacity` (pp-cpp-mesh-types
  `mesh/types/MeshHopTypes.h`): a consumer's media ranking sets them from `ReachFacts` and `PeerLoads()`.

Beyond what the record keeps (the path, the failure kind), a reach result is used once and dropped.

### 1.3 Seed contact over a session

- **All roles:** the directory refresh dials every directory provider and seed every 300 s
  (60 s after a failure) — the only regular seed contact. Its outcomes are not kept per peer.
- **Node role:** the reachability probe at start; the DHT publishes its record (at the k closest and
  its query peers) every max(30 s, ttl/2), when its addresses or relays change, and sooner while the
  closest to its key keep changing (from 60 s, doubling; DHT.md § 4.5).
- **During a call:** reserve on every Connected surface peer, and on the cold ones the park dials
  until 2 are live (§ 5), renewed by the app every 10 s; a reservation is held 30 s
  (`kParkReserveHoldMs`). That keeps those links Hot (10 s keepalive, ~25 s liveness window).
- **Between calls:** nothing keeps seed links up; they fall back to the 5 s liveness window and
  are evicted when idle. A serving host on the relayed rung (projects/home-reach) parks again
  every 10 s.

### 1.4 What this cost before the record

Each is addressed now: § 5 (the bounded, staggered park; held-down seeds skipped), § 8 (a seed that
dies in use).

- A silent dead seed costs **every** call ~10–12 s: the park dials it (8 s Amp dial timeout),
  redials once, then gives up — and the caller's private dial waits behind that park. Seen as the
  app lab's `seed_down` flake (5 of 12 runs over 8 s). "Fail early" (b3d10fe) only
  covers seeds that refuse.
- A seed that dies **during** use still looks Connected until its liveness window ends: the park
  answers "parked" at once and the call goes for a circuit through it, losing the circuit budget
  (~16 s).
- The surface is unbounded and the park cold-dials all of it serially; the park's "all Connected"
  rule counts every volunteer.
- The same "is this peer up" question is answered (or not) separately by each list.

## 2. The DHT

Built to docs/DHT.md (its § 7 has the steps):

- One record type, `PeerRoutingRecord` (signed self-record: multiaddrs, optional caps, the relays
  a relayed host names), keyed by `Key256(PeerId)` with XOR distance (M `DhtKey.h`); `store`
  accepts only the sender's own record.
- A Kademlia routing table (M `DhtRoutingTable`) admits only peers that answered an authenticated
  DHT RPC. `find_peer` answers from the local store and with `closer_peers` from the table, never
  the asker (M `DhtServer`).
- `FindPeer` is an iterative lookup (M `DhtLookup`: α = 3 asks in flight, the k closest, an 8 s
  budget) from the query peers — the mesh's, `MeshHost::QueryPeerKeys` — and, taking part, the
  table's closest, following `closer_peers` hints. A lookup that someone answered and nobody had a
  record for is not repeated for 60 s (the negative cache).
- Taking part (serving, publishing, following hints) is Node role with `capabilities.dht` (default
  off). A participant publishes its record at the k closest a walk to its own key finds and at its
  query peers, behind the publish gate (a dialable address; not Blocked, unless relayed).
  A Client runs lookups too, asking its query peers only (DHT.md D2): a mesh port's open and
  `Warm` look a peer with no address up (`MeshHopPolicy::dht_lookup`, `Early` by default; DHT.md § 8.4).
- Liveness is the reach record's (`reach_held_down`, `reach_gone`, `reach_mark`, wired by the host;
  `WireDhtReach` wires all three from `MeshConnectivity::ReachFacts`): a peer it holds down is not
  asked at the addresses it failed at and is passed over until its retry time; at a second failure
  at least a minute after the first (a failure in a row) it is gone and leaves the table. A query
  peer is never held down there (DHT.md § 4.2).
  The soft reputation counts only malformed or wrongly signed answers.
- Consumers: hop lists (`DhtDiscovered` affinity), peer lookups before an open. DHT hops are scoped
  Public (§ 6).

## 3. Roles, sources and the split

### 3.1 Roles

A peer can be used for any of:

| Role | Needed for | How many live are enough |
|------|------------|--------------------------|
| **Rendezvous** | park / reserve, circuit R1, ServeDial | 2 |
| **Introducer** | coordinated punch | 2 |
| **Directory** | `list_mesh_nodes` | 1 (all providers are asked today) |
| **DHT** | store / find_peer | the DHT's own k (§6) |
| **Media hop** | a group call's media_relay | ranked per call; not a seed job |
| **Probe** | the reachability dial-back | 1 |

A seed usually holds several roles; a contact may be a rendezvous or introducer.

### 3.2 Sources and trust (the app's)

Candidates come from configured seeds, org seeds, friends' nodes listed by the directory
(volunteers — they **count**, as configured seeds do), DHT records and contacts. Which sources are
allowed (`trusted_relays_only`, prefer contacts), how they are ordered and which roles each source
may play is **candidate policy: the app's** (THREADING.md rule 1). The app pushes it.

The parts that list is built from are the mesh's (`mesh/reach/relays/`, in `pp_mesh_reach`): the circuit
hop list (`BuildCircuitHopList` over contact rows, directory nodes, DHT nodes and seeds; `KeepCircuitRelays`,
`TrustedRelayPeerIds`, `KeepTrustedRelays`), the relay-set rules (`ApplyRelaySetRules`, `AnchorLed`, and
`AuditNodeClaims`, which checks a directory row against what this device saw of the node), and the two files a
device keeps across a restart: `LastGoodRelayStore` (what feeds `last_good_relays`) and `MeshNodeReputation` (the
nodes and operators it caught claiming what they are not; local only, it only ever demotes). Each is a function of
what the caller passes, and the caller still pushes the result; the files are the same bytes as before they moved.

### 3.3 The split

- **App — candidate policy:** one candidate list with each peer's sources and allowed roles,
  pushed as today (`SetHopPolicy`).
- **Mesh — the reach record (§4):** facts the mesh observes on its I/O lane about each peer.
- **Mesh — role selection (§5):** picks, for a job, up to N candidates from the policy using the
  record. Bounded, deterministic, no app call.
- **Mesh → app — a published record view:** the record as a snapshot (like `MeshLocalView`), so
  app-side ranking (media hops: `recently_failed`) reads the same facts.

## 4. The peer reach record

One record per PeerId, owned by `MeshConnectivity`, living on the mesh I/O lane, in `src/reach/`
(next to `PeerReachCoordinator`). `src/reachability/` stays "is **this** node reachable".

### 4.1 What it holds

| Field | Meaning |
|-------|---------|
| `state` | **Unknown** (no outcome yet), **Live**, **Down** |
| `last_ok_at`, `last_ok_path` | when it was last Connected, and how (direct / punched / relayed) |
| `last_fail_at`, `last_fail_kind` | dial timeout, refused / link table full, keepalive lost, OS unreachable, version mismatch (it answered in another wire version) |
| `down_since`, `retry_at` | when it went Down and when it may be tried again |
| `fails_in_row` | for the retry backoff |
| `failed_at` | where the last counted failure was: the proved addresses tried, or the lost link's (§ 4.2a) |
| `unanswered_at` | when a proved address last went unanswered, nobody outside heard: a fact (§ 4.2a, v16.21.0) |
| `dial_failed_at` | the proved addresses the last failed dial tried (taken or not), and when: a fact (§ 4.2a) |
| `dial_tried` | every address this host's dials went to and failed at, proved or not: a fact (§ 4.2a, v16.28.0) |

Facts only: no addresses to dial (the dial book has them; `failed_at` says only where a failure was), nothing a peer
reports about itself or others.
Bounded (LRU, ~512 peers); in memory — a restart starts Unknown (a Down mark from a previous run
says little about the network now).

### 4.2 What feeds it

Implemented: Amp's link events, subscribed by `MeshConnectivity::Wire` (one listener per Amp
stack) — `Connected` (Live, with its path), `DialFailed` (a dial that missed every dial-book
candidate; pp-cpp-amp adds it for this) and a connected link's `Dropped` that means the peer is
gone: `ConnectionDead` on a link with a keepalive cadence (pp-cpp-amp adds `keepalive_interval_ms`;
a cold link timing out is idle, not dead) or `TransportFailed` (no route). Every outcome below
reaches it through those events — no extra traffic:

- dial outcomes (`EnsureAssociation`), circuit and punch results, reserve answers;
- link events from Amp: Connected, evicted (`ConnectionDead` = keepalive lost, OS unreachable);
- the directory refresh's RPC outcomes (every 300 s) — the regular seed signal;
- the reachability probe.

The record takes no failure and no drop from work done for others: a `DialFailed` or `Dropped` with `yielding` set
(Amp v9.21; a helped walk's dials and links, DHT.md § 8.2) is not taken. Those dials give up a silent address at
800 ms, and their targets are another's choice, so taking them would let an asker hold the host's own reach down. It
takes a finished handshake as from any dial: a yielding `Connected` is taken, since the peer is up whoever chose it.

Transitions: any Connected → **Live**. A failure → **Down** only when it says the peer cannot be
reached now (dial timeout, OS unreachable, keepalive lost on a link we used); a proved address's
answer → Down with a short retry (the peer is there: a refusal, a full table), or, when it named
versions we do not speak, for the longest hold at once (§ 4.2a). A network change marks every Down peer
**Unknown** (the old verdict was about the old network).

### 4.2a What a failure proves

A failure counts toward Down only when it says something about the peer (Amp v9.22 and v9.23 give the facts):

- **Only the host's own completed dial or configuration proves an address.** A `DialFailed` counts only when the dial
  tried at least one address proved for the peer (`proved_addresses_tried` not empty). An address is proved when a dial
  of this host's to it completed, or when the host registered it as its own word. A dial that tried only unproven
  addresses counts for nothing. Amp keeps proofs per dial key; an unproven registration keeps a proof the key's address
  has and adds none.
  - Registered proved, as the host's own word: configured seeds and the reachability engine's seed (its
    configuration), the directory rows the app pushes (`SetDirectoryRows`, from its own directory), and what the app
    registers itself (`MeshHost::RegisterEndpoint(s)`, the chat port's, `RegisterPeerListenMultiaddrs`). A rendezvous
    hop's address is proved when the app's policy named the hop (a contact, a directory node, a seed); the app chose it.
  - Registered unproven, as another peer's word: every address the DHT registers (DHT.md § 6), and a rendezvous hop the
    DHT found; a circuit bridge's target address, named by the requester; a punch's addresses, from signaling or from
    the introducer, and the winner it names (for the punch's own peer, § 4.2b); a dial-back's targets, named by the
    requester.
  - Registered unproven, as a copy of what the dial book held: every put-back of a preferred address (the punch's,
    the rendezvous surface's), and the copy of an alias's address onto its PeerId. A put-back of a proved address stays
    proved under its key; the copy onto another key proves nothing there.
- **A proved address's answer counts.** Amp names it (`LinkEvent::proved_answer`): the last attempt of the dial that
  went to an address proved for the peer and ended on the peer's word, a packet from that address on that attempt's own
  association. It proves the network worked: it counts without `heard_outside`, and its `failed_at` is that address
  alone. Nothing else in the event makes an answer: a failed dial with no proved answer, whatever its `reason` and
  `peer_close_reason` say (a later attempt's, an unproven address's, this host's own error), is judged as silence. The
  hold comes from what the answer said, its kind and its Close's reason together, never from the event's `reason`:

  | Answer (`DialAnswerKind`) | Close reason | Taken as | Hold |
  |---|---|---|---|
  | `VersionReply` | — | version mismatch | 30 min (`kRetryMaxMs`) |
  | `Close` | `UnsupportedMshVersion` | version mismatch | 30 min |
  | `Close` | `TableFull`, `Admission`, `HandshakeFailed`, `Shutdown` | refused | 60 s (`kRetryRefusedMs`) |
  | `Close` | none, or a byte this release does not know (`unknown_close_reason`) | refused | 60 s |
  | `HandshakeMessage` | — | refused | 60 s |
  | `OtherIdentity` | — | refused | 60 s |

  Versions hold longest: no dial works until one side changes. Every other answer is the short hold: something is at
  that address and answered, and what it said passes (a restart ends a shutdown, a full table frees a place). A Close
  with no reason, from an older peer, is most often a full table. Another identity answering is held the same way; a
  later change reads it as the peer no longer being at that address, for that peer and that address alone.
- **Silence counts only if an outside peer was heard** during the dial, or since the lost link last heard its peer
  (`heard_outside`): an authenticated packet from a peer at an address outside the host's own networks. A failed
  dial's window is the dial itself, so a dial that fails quickly by silence (an error this host's network gives at
  once) counts only if someone outside was heard in that short time. Otherwise the failure may be the host's own
  network's, and it counts for nothing, for a `DialFailed` and for every connected link's `Dropped`. So when every peer
  the host hears is on its local networks, only proved answers count, and no peer is marked Down for silence. A
  silence is taken as no answer (as unreachable when the last attempt's network said so) and holds 5 min, doubling.
- **A carried link's loss proves nothing.** A link through a carrier (`path_kind` Carrier) never has `heard_outside`
  set, and its loss is not counted.

The host's own networks are Amp's fixed local ranges (private, loopback, link-local, shared and unique-local ranges)
and the networks its interfaces are attached to. The host lists its interfaces' prefixes (each interface that is up,
from its netmask on POSIX and its `OnLinkPrefixLength` on Windows; loopback interfaces, IPv6 link-local addresses and a
prefix of 0 left out) and gives them to Amp (`SetAttachedNetworks`) each time its Amp starts, and after each listing
that changed them (the listing is process-wide: every host hears it, on the thread that listed, and gives only the
Amp it runs), at most 64 (the rest are left out, and the log line says how many were listed). After a prefix change
the networks are those of the last listing. When the interfaces cannot be read the list is empty, and the fixed ranges
judge alone. A list Amp refuses is logged, and Amp keeps the one it held. `MeshHost::AttachedNetworks()` gives the
list Amp holds and counts the lists taken (`sets_applied`) and refused (`sets_refused`). The log lines are
`attached networks set count=<n> networks=<list>` (with ` listed=<n>` when more were listed) and
`attached networks refused count=<n> error=<message>`. The list writes each network as the log rule writes an address
(`LogAddress`: a public one by its network part, `203.0.113.x/24` or `2001:db8:85a3:x:x:x:x:x/64`; a local one whole).

A counted failure keeps `failed_at`: a proved answer's address; else the proved addresses the failed dial tried, or the
lost link's address when this host dialled it (none for a link the peer dialled). `PeerReachRecord::Stats()` counts the
failures taken (`failures_taken`; of them, proved answers: `failures_taken_answers`) and those not taken: no proved
address tried (`failures_not_taken_unproven`), silence while no outside peer was heard
(`failures_not_taken_nobody_heard`), and a carried link's loss (`failures_not_taken_carried`).

`PeerReachFacts::unanswered_at_ms` (v16.21.0) keeps when a dial at a proved address last went unanswered while nobody
outside was heard (a dial that would have been taken had someone outside been heard), a fact for ordering and never a
verdict: it sets no state and no retry time, the peer is still dialled, and a connect or a network change clears it.

`PeerReachFacts::dial_failed_at` (v16.27.0) keeps the proved addresses the last failed dial of the peer tried, and when
(`dial_failed_at_ms`), whether the failure was taken or not taken because nobody outside was heard: what a dial here
just failed at, for a port's lookup after its reach missed (DHT.md § 4.4). It does not judge the peer (the
down-judgement reads nothing from it), and a connect or a network change clears it.

`PeerReachFacts::dial_tried` (v16.28.0) keeps every address this host's own dials of the peer went to and failed at,
proved for it or not, each with when it last failed there: the last 8 (`kMaxTried`), for at most 128 peers
(`kMaxTriedPeers`, the oldest go; kept apart from the entries above, so a dial that says nothing of its peer still
touches none). Amp tells each failed attempt as a `Dropped` of a link that never connected, at the endpoint it went to;
an outbound, direct, not yielding one is kept, an IPv4 address carried in IPv6 as its IPv4 one. An attempt this side
ended failed at nothing and is not kept: a dial given up (`DialAborted`, as a dial a newer record cut, § 4.4) or
displaced, a drop asked for, a shutdown, room made for the host's own dial, a dual dial lost. Whose dial an attempt was:

- **The last attempt** is the `DialFailed`'s own link, known by that handle alone. It is kept for the peer the
  `DialFailed` named, whatever its dial key (an alias) or the identity that answered it there (an address another node
  now holds), and as failed when the dial failed, so a reach that started after the `DialFailed` tried nothing there.
- **An earlier attempt** is kept under its dial key when that is a PeerId. Under an alias key it is not kept: the
  attempt names no peer the record can tell, and the identity that answered may be another's.

It is a fact about this host's own dials, for the lookup after a miss (DHT.md § 4.4), never a verdict: the
down-judgement reads nothing from it, so a record naming another host's address takes no Down mark from a dial there.
A connect or a network change clears it. A peer's list can be pushed out by other peers' failed dials (128 peers):
the lookup after a miss then reads without it, and a held record naming only addresses tried is dialled once more.

A failed dial is closing (`PeerReachRecord::DialClosing`) from its `DialFailed` until its last attempt's `Dropped` (the
`DialFailed`'s own link, which Amp drops at its next turn) is told, or for 1 s (`kDialCloseWaitMs`) at most. Both ends
are events of this host's own dial, so nothing a peer sends holds it open. `PeerReachRecord::OnLinkEvent` returns the
peer whose dial an event closed, and the lookup beside the reach (DHT.md § 4.4) starts for that peer. A second dial of
the peer that fails while the first is closing takes its place: the first's last attempt is then kept as tried at the
time it is told, and the closing ends at the second's.

### 4.2b What a job books

A job that dials a peer on another peer's word (a punch's burst, the DHT's own walk asking a hint, DHT.md § 8.2) books
the addresses it dials for that peer alone, and puts the dial book back as it found it when it ends without a use for
the peer. One helper does it for every such job (`JobBookings`, one per Amp runtime while a job holds it):

- **Only the job's own peer.** A punch target books the offer's initiator, a punch initiator its target, a signaling
  burst the first peer its addresses name; each at the addresses that name that peer, and nothing when none does. A
  punch's winner is the given address the peer's direct link stands at (Amp's `BurstDialResult::dialed`), booked for
  the punch's peer only when it names that peer (or no peer). A burst whose link stands at none of them, or that
  failed beside a direct link that came up another way, names no winner: its result's `winner_multiaddr` is empty,
  and nothing is booked for it.
- **In front, unproved.** The booked addresses are dialled first. A job that dials the peer at its own addresses alone
  (the walk asking a held-down peer elsewhere) gives the list the key held, to put back in their place.
- **At the end.** A job that kept the peer (a burst that connected at a given address, its winner; the walk's own rule,
  DHT.md § 8.2) leaves the book.
  Otherwise the book goes back: a key that held nothing before is let go, one that did has its first address before
  dialled first again (or the job's list in place of what it booked). Two jobs on one key: the last to end puts it
  back, and one that kept it keeps it for both.
- **A registration meanwhile stays.** The book goes back only while the key's first address is still one the jobs
  booked; and a job that begins while another runs and finds first an address no job booked (registered by anything
  else since) takes that address as the one to put back, in front of what was to go back before. Each read of the book
  and the registration or put-back that follows it are one turn of the io lane (every job begins on the lane; an end
  off it is posted there), so a registration posted through a port lands before or after, never between.
- **Every job ends.** A job holds its booking in the callbacks it waits on; a callback dropped without being called
  ends the booking as not kept when it goes. An end posted while the runtime stops, or after it went, is dropped, and
  the book is not put back: the host does not start a stopped runtime again, it makes a new one.

**How many offers a punch target takes.** Each offer it takes books its initiator and starts a burst, so it is counted
before anything is booked or dialled (`PunchTargetAdmission`), and declined at once past a cap: per introducer (the
peer the offer came through) 64 sessions at once and 256 offers a minute; in all, 128 sessions at once and 1024 offers
a minute. The introducer is usually the host's one relay, so its numbers hold every initiator reaching the host
through it: about 150 devices within a minute (a phone coming online, a node after a restart; sized on a few devices
an account) and about 50 offers at once at a call's start, each with room. A session holds its place from its accepted
offer until both its channel and its burst are gone, however it ended. An initiator reads the refusal as `declined`,
as it reads a target outside its audience: its walk tries no other introducer, and a link it meant to move off a
circuit stays on the circuit. Bench: `PunchTargetAdmissionTest.*`, `PunchTargetCapsTest.*`.

How many addresses one key holds is Amp's bound (16 in Amp v10); how many keys the book holds, Amp's too
(`PeerLinkConfig::dial_book_room` past links and dials). Bench: `JobBookingsTest.*`, and each job's own
rows (`AmpPunchCoordinatorTest.ATargetBooksTheInitiatorAloneAndPutsItsBookBack`, `…AnInitiatorBooksTheTargetAlone…`,
`…ASignalingBurstBooksItsFirstPeerAlone…`, `PunchLogicTest.AWinnerNamingAnotherPeerBooksNothing`, the DHT's in
DHT.md § 8.2).

### 4.2c An address on another peer's word, behind (v16.36.0; v16.37.0; v16.38.0)

A host told where a peer may be by another peer (a message naming an address) books it with
`IDialRegistry::BookBehind(peer_id, multiaddr, most)`, which returns a `DialBooking`:

- **Behind, unproven.** The address goes last in the peer's candidates (Amp's `AppendEndpoint`, v10.2): the address
  dialled first, a dial under way and the peer's backoff stay as they are. A peer the dial book does not hold is booked
  at this address alone.
- **For a while.** The booking ends once: at `DialBooking::End`, when the handle goes, or `most` after booking
  (held to 60 s, `IDialRegistry::kBookBehindMost`), whichever comes first. At the end of a booking that added its
  address, in this order:
  - another open booking of the same peer and address, on the same links, whose append has run on the io lane, takes
    it over: the address goes at that booking's end, by these same steps. The lane's order decides, not the order of
    the calls: a booking whose append runs after the address is taken back appends it again itself;
  - the address is kept as the peer's own (Amp's `KeepEndpoint`, v10.3) where the peer's direct link stands at it: a
    connected link, not over a carrier, whose remote address (an IPv4-mapped one read as IPv4) is the booked IP and
    port;
  - otherwise it is taken back (Amp's `RemoveEndpoint`).

  The booking holds its address (Amp v10.4) whether the address is the peer's own or not: a booking of an address the
  peer holds as its own holds it where it stands, still the peer's own, and its end leaves it the peer's own. A
  booking that found the address held by another booking takes nothing back.
- **Not the peer's own (v16.37.0).** A dial tries a booked address (`PreferredMultiaddr`, `IsDialable`), and nothing
  else takes it as an address of the peer's: a booking changes nothing about how this host finds, registers or keeps an
  address of its own. `IDialRegistry::HeldMultiaddr` and `IsDialableByOwnAddress`, `MeshPort::HeldMultiaddr` and
  `MeshPeerLinkSnapshot::has_own_endpoint` pass over it (Amp's `HeldMultiaddr` and `has_own_endpoint`, v10.3; a
  registration is the key's own at once, before the book has it). So a peer booked alone is looked up as one with no
  address (`LookUpPeer`, `Warm`; an open looks it up beside its reach, below), the DHT pings and asks it where its entry
  or a hint names it, a hop booked alone is not taken as reachable, a relay's bridge target held only booked is
  registered and forgotten by the bridge as a target it does not hold (the booked address stays, below), the
  reachability probe registers its configured seed, and neither a job's put-back (§ 4.2b), the LAN address kept beside a
  record (§ 4.4), the rendezvous surface's hops nor an alias copied onto a PeerId (`PreferDialKey`) make a booked
  address the peer's own. An open toward a peer booked alone (`MeshDhtLookup::Early`, the default) dials the booked
  address at once and looks the peer up beside its reach (`MeshPort::LookUpBeside`; v16.38.0): a record found cuts a
  dial to an address it does not name and the reach's next dial goes where it says (§ 4.4); a lookup that finds nothing
  leaves the dial alone, and the reach's end looks no more. A lookup refused here or answered by nobody hands the open's
  lookup back once, so the one at the reach's end still walks. The record a lookup registered last is a way again,
  beside the reach and at its end (`AfterMiss` too), since none of it is in the dial book: it is registered with no
  walk, and the reach goes on to it. With the DHT off it does
  not look. So a booking can make this host look the peer up; an open makes no lookup for a peer the direct-connections
  audience holds (`MeshPort::HeldByAudience`), booked or not.
- **It leaves only by its own end (Amp v10.4).** A booked address leaves the dial book only by its booking's end
  (`RemoveEndpoint`), by the dial book letting the peer go when full, or by the book's stop: what is registered or
  forgotten for the peer meanwhile goes ahead of it or around it. A single registration (`RegisterEndpoint`) puts its
  address first. A list of the peer's own addresses (`RegisterEndpoints`: a found record, a peer's listen addresses, a
  job's put-back) takes the first places, and the booked address stays behind it, still booked, unless the list names
  it (the peer's own then, and still booked). A forget of the peer's own addresses (`UnregisterEndpoint`: the undo of
  a DHT ask, a ping or a job that failed, a relay's bridge target at the tunnel's end) leaves every booked address,
  the peer's own or not, booked alone from then on, in its order, the first dialled next, with the peer's backoff as
  it is. So a DHT ask or ping at the very address booked, answered or not, leaves it booked. An address registered or
  proved meanwhile, or taken among the peer's own, stays the peer's own at its booking's end.
- **Limit: 16 candidates.** A peer holds 16 candidates in the dial book. A registration or a proof past that lets the
  last address booked alone go first, then the last of the peer's own; a list of 16 of the peer's own leaves no room
  for one booked alone, which goes with its hold, and its booking holds nothing from then on.
- **Refused.** An address that does not name the peer, a hostname, and an address not usable from here by the punch
  paths' rule (`IsUsableAdpListen`, on the address as parsed, in any spelling: the unspecified address, loopback
  127.0.0.0/8 and ::1, link-local 169.254.0.0/16 and fe80::/10, 192.168.122.0/24; an IPv4-mapped address read as its
  IPv4 one); `most` of 0 or less.
- **How many.** 64 bookings open at once on a registry (`kBookBehindOpen`) and 4 for one peer (`kBookBehindPerPeer`);
  one more is refused until one ends. A booking holds its place until it ends, and its end gives the place back
  whatever the links: only the taking back needs the links it was made on.
- **Amp's book refuses.** The booking is returned before Amp's dial book takes the address, on the io lane. Refused
  there (the peer's 16 candidates full, a new peer in a full book), it holds nothing and counts until its end.
- **The backoff.** Taking back a peer's only address lets the peer go from the dial book with its backoff, so a peer
  booked again right after a failed dial to its last booking is dialled at once. A registration that changes the
  address the peer is dialled at first clears its backoff, so after one forgotten again the booked address may be
  dialled at once too. These bounds (64, 4, 60 s) are what limit how often another peer's word makes this host dial an
  address.
- **A reset.** `MeshConnectivity::ResetDialRegistry`, with the transport running, ends the open bookings while the
  links are set: what each added is taken back as at any end. At the mesh's stop the dial book goes with the
  transport; a booking open then is not taken back, and its end and its time running out do nothing.

Bench: `DialBookBehindTest.*`, `MeshPortTest.ABookingBehindGoesAfterWhatTheKeyHoldsAndItsEndTakesItBack`,
`MeshPortTest.APeerBookedAgainRightAfterItsBookingsDialFailedIsDialledAtOnce`,
`MeshPortTest.AResetOfTheDialRegistryTakesBackWhatItsBookingsAdded`, `MeshPortTest.APeerBookedAlone*`,
`MeshPortTest.LookUpPeerWalksForAPeerBookedAlone`, `MeshPortTest.AnOpenTowardAPeerBookedAloneLooksItUpFirst`,
`MeshPortTest.ARecordNamingNoLanAddressKeepsNoLanAddressBookedBehind`,
`AmpLinkCallsOffLaneTest.ARegistrationOfAKeyBookedAloneIsItsOwnAtOnce`, and the rows named `…BookedAlone…` /
`…BookedBehind…` of the DHT, circuit, job, probe and reach benches.

### 4.3 Retry

A Down peer is not dialed for a job before `retry_at`: 5 min, doubling to 30 min; after a refusal
60 s (`kRetryRefusedMs`); after a version mismatch 30 min at once (M `PeerReachRecord`; an answer's hold:
§ 4.2a). Outcomes that arrive anyway (the directory refresh dials it, the peer dials us) update it at once.

### 4.4 A newer record cuts a dial (v16.25.0)

A DHT record registered for a peer (a lookup's answer, or a record held that a lookup after a miss registers, DHT.md
§ 4.4) moves the peer's dial list to the addresses it names. A direct dial already in flight to an address the record
does not name would run on to its handshake timeout, spending the reach's budget on a place the peer's own word says it
left. The host cuts that dial when all of these hold:

- The record is newer than the one a lookup's answer registered last for the peer (a higher `seq`), or none was
  registered. An older record, or the same `seq` issued at another time, cuts nothing.
- The dial is direct (not a relayed dial, not over a carrier), and goes to an address none of the record's names,
  compared as IP and port, an IPv4-mapped IPv6 address read as its IPv4 one. A record that names a hostname cuts
  nothing (it may name the same place), nor does one with no address this host reads.

The dial key and, when it differs, the PeerId the record's first ADP address names are each checked. The cut is the
host's own act: Amp's `AbortInflightDial`, then at once a fresh dial over the list just registered
(`EnsureAssociation`). The cut dial's waiters hear `amp link: dial aborted` (a `Generic` failure) and are not joined to
the fresh dial: a reach coordinator goes on as after any failed dial, and its next dial finds the fresh one in flight or
its link up. Amp arms no backoff and reports no `DialFailed` for an aborted dial, so the reach record takes nothing from
the cut: it is no failure of the peer's. The log line is `dial cut: a newer record names other addresses peer=<id>`.

**A record that names no address on this host's LAN keeps the one the peer is dialled at.** A publisher leaves its LAN
addresses out of its record beside a public one (DHT.md § 4.5), so such a record says nothing of them. When a DHT record
names no address on this host's LAN (a private IPv4 address on one of its /24s, as the dial ranking reads it) and the
address the peer is dialled at, as its own (its `HeldMultiaddr`: never one booked behind, § 4.2c), is on this host's LAN
now, that address stays in the list beside the record's: ranked first, as a same-LAN address always is, within Amp's 16
a key. A private address off this host's LAN is not kept: there it can be another host. The cut still goes by what the
record itself names, so a dial under way to the kept address is cut, and the fresh dial tries it first for Amp's attempt
time for an address with others after it (`dial_attempt_timeout`, 800 ms), then walks on to the record's. A peer still
on this host's LAN is reached there, at the cost of one restarted handshake. The price for a peer that has left this
host's LAN: each dial to it spends one such short attempt at the old address, until a dial elsewhere wins and becomes
the address it is dialled at; the next record's registration then drops the old one.

## 5. Choosing seeds for a job

`SelectForRole(role, n)` over the pushed candidates allowed that role:

1. **Live** first (most recent `last_ok_at` first, keeping the policy's order among equals),
   then **Unknown** (policy order); **Down** before `retry_at` never. A candidate unanswered lately
   (`unanswered_at` set less than 5 min ago, `kReachUnansweredLatelyMs`, § 4.2a) goes after the others, in the same
   order among its kind (v16.22.0): an order, never a hold, so with no internet the cold dials a round reach past
   relays that did not answer, and when every candidate is unanswered the order is as without it.
2. Stop at the role's target (§3.1).

Rules built on it:

- **At most 3 cold dials per round** for a role, stopping once **2 are live**.
- **No dedicated periodic check.** The directory refresh supplies the regular signal. One round
  runs after mesh start and after a network change **only if** no outcome is recent; none while
  the app is backgrounded (mobile).
- **The park:** reserve on the selected set (every Connected relay, then the cold walk, seeds
  first; a cold relay that has not answered in 750 ms does not hold up the next — Happy Eyeballs:
  dialed one after another, an unreachable one cost its whole 8 s dial timeout, and a call's caller
  had walked its relays before the answerer was parked anywhere), and wait on
  **bootstrap seeds only**: settle once enough are Connected — the target, or
  every seed not held down (and dialable) when there are fewer; ≥1 after a short grace or at the
  deadline, as before. When every seed is held down, the park answers **not parked at once**.
  A seed's miss is redialed within the park only when it may pass (the record does not hold it
  down, or it refused — up but busy). Other rendezvous relays are never waited on or redialed: one
  may be the very peer being reached (a contact that relays), and dialing it is the dual-NAT dial
  the park exists to prevent (hard lab `B-HARD-CALL-NAT-COLD-DIRTY` caught a surface-wide park).
  The walk books each relay's address again right before it dials it, and a redial books the seed again first: what
  the surface booked when the walk started can have left the dial book by then (a job put its book back, or the book's
  key cap let the key go; § 4.2b). Bench: `ParkTest.TheWalkBooksASeedAgainBeforeItDialsIt`,
  `…ARedialBooksTheSeedAgain`.
  The park runs on a bench too: `mesh::test::ParkHarness` (`mesh/testing/park_harness.h`, internal to the mesh since
  v12) puts a
  phone's MeshHost and the product's `CircuitRendezvousCoordinator` with relays that answer, answer
  slowly (`DelayedDatagramIo`: every exchange `rtt_ms` longer) or never do, on one in-memory hub and
  one virtual clock; `src/reach/tests/park_test.cpp` checks the stagger (an unreachable first seed,
  parked in under 2 s — 8 s serially; a near seed behind a 1.5 s one, under 2 s — 4.6 s serially),
  that slow seeds are still parked on, the walk's stop at two live relays, seeds first, the chosen
  R1 and the deadline. A park rule changes there first; the app lab
  (`call_path_*_two_hops`) is the end-to-end check.
- **After a start** the mesh knows no good relay yet (the sticky R1 lives for one run), so the cold
  walk went in the app's order — to whichever seed was listed first (the first call after a
  launch took 71 s; 6 of 8 seed dials then ended `handshake-timeout`).
  `MeshHopPolicy::last_good_relays` (default empty) lets the app hand back what
  `MeshConnectivity::SetOnRelayChosen` and `SetOnRelayParked` (v14.3: a new reservation, not a renewal) reported in
  earlier runs, best first. A node that only parks — it dials no circuits — learns its list from the second; without
  it a phone relaunched into the configured seeds' order and spent two of its three cold dials a round on seeds that
  had gone (8 s handshake timeouts, every launch and network change). Within each band
  (seeds, then the other relays) those go first, then the rest — staggered as always (750 ms), so
  a last good relay that no longer answers holds the next by the stagger only. A choice made in
  this run (the sticky R1) still leads. A preferred relay must be one the host's relay list allows (v14.12.2):
  `CircuitRendezvousCoordinator::PreferLateReserve` acts only on a relay on the rendezvous surface as it is then, so
  preferring can reorder the surface but never add to it; and a chosen relay the surface no longer holds leads
  nothing. Bench: `ParkTest.TheLastGoodRelayIsDialedFirstAfterAStart`,
  `…TheOthersAreStaggeredBehindTheLastGoodRelay`, `…APreferredRelayOffTheSurfaceIsNeitherDialedNorReservedOn`,
  `…APreferredRelayOnTheSurfaceIsParkedOnFirst`, `…AChosenRelayTheSurfaceDropsIsNoLongerPreferred`. Nothing in the
  mesh dials seeds all at once at start: a Client dials them only when the app asks (a park's cold walk, ≤3 a
  round, staggered; overlapping rounds share Amp's dial; a missed seed redialed once within a park; the directory's
  two chosen peers; the serial warm). Seed misses right after a launch that coincide with the
  app's HTTP timeouts (three inbox-poll timeouts in one case) say the network was not up yet — no dial
  order fixes that.
- **Circuit dial:** the relays circuit reach may bridge through leave out those held down
  (unless Connected) — a StartBridge through one would only time out. Relays the target
  advertised go first (media-hop-reachability H013): the target knows where it holds a
  reservation; the dialer only guesses. Only those get a second try on `not registered`, and on a timeout too (v16.3.1):
  the relay answers `not registered` 750 ms before the dialer's deadline as the relay counts it, from when the request
  reached it (`kCircuitServeDialFarLegDeadlineSlackMs`), so on a path whose round trip, resends included, takes longer
  than that, the answer comes late and reads as a timeout. The retry after `not registered` is told as chosen
  (`on_relay_chosen`, H011), so the target re-parks there meanwhile, and goes before the relays not yet tried. After a
  timeout the retry is not told as chosen: the relay may only hang. It waits until every relay not yet tried has had
  its bridge (`TakeNextCircuitRelay`). A relay gets one retry a reach, this one or the sticky R1's
  (`TakeSameRelayRetry`).
  The walk bridges to the first two relays at once (`kCircuitParallelBridges`) and keeps two out
  as it goes down the list: one that never answers no longer costs its whole bridge timeout (4 s)
  before the next is tried (9.6 s for a circuit whose first relay was silent,
  ~3.2 s otherwise). The first bridge to ack wins and the nested link is established over it
  alone; a second ack meanwhile is released, and once the nested link is up every bridge still
  out is cancelled. A dropped bridge that had acked has its channel to the relay closed
  (`CancelTunnel` only forgets a bridged tunnel), so its relay ends the splice — nothing nested
  rides it. Both missing, the walk goes on down the list; the 4-bridge cap, the 14 s envelope,
  the order and the refusal memory are as before. Costs: for a moment two relays each set up a
  bridge for one reach, and the target sees a second carrier that closes at once. On a bench:
  `src/reach/tests/circuit_walk_test.cpp` (`ParkHarness::AddCaller`: a caller whose circuit
  reach bridges to the parked phone, virtual ms) — a silent first relay, then a live one: under
  2 s (4.6 s one at a time); two live: one splice left, at the winner.
- **Awaiting side:** `PeerReachRequest::await_hold_ms` keeps an await open at least that long from
  its start, waiting for the peer's circuit (a call's answerer: the caller starts only once our
  call accept crossed its inbox). The waiter ends it sooner by cancelling.
- **PeerReach:** the park before a private dial uses the selection; with no seed usable (every
  seed held down or without an endpoint, or no seeds at all) it answers not parked at once and the
  private dial goes ahead — other rendezvous peers do not count (as above). A same-LAN private Preferred (on one
  of our listen addresses' /24s, `PeerReachPorts::local_listen_addrs`) is dialed first, without
  the park — the dual-NAT case the park guards cannot arise there. Two homes on the
  same 192.168.1.0/24 look alike, so that dial gets 1.5 s (a LAN handshake takes milliseconds);
  without an answer it is abandoned and the reach parks as before. Reach only: the awaiting side
  keeps its seed link untouched.
- **The local network switch** (`MeshHost::SetLocalNetworkAllowed`, on by default): on iOS and macOS
  the first send to a private, link-local or multicast address raises the system's "Local Network"
  alert, so an app that asks in context turns the switch off until the person agreed. While it is
  off, the host's socket (`LocalNetworkGateIo`) refuses those sends as unreachable: a same-LAN dial
  or a private candidate fails at once and the reach goes on by its other paths (public addresses,
  the park, the circuit). Each refused destination is logged once, every send counted in
  `pp_local_network_sends_refused`. LAN discovery (mDNS) has its own socket: the app starts it or not.
- **Racing the circuit** (`PeerReachRequest::race_circuit`, off by default): by default a reach
  gives its direct dial a 12 s budget (redialing within it — not after a version mismatch, which a
  redial would get again, docs/ERRORS.md) and only then builds the circuit — a
  peer the dial cannot reach costs 12 s and then the circuit (a 9 s handshake
  timeout, the pivot at 12 s, then a 9.6 s circuit). With the option the circuit starts with the
  dial (after its seed park, as always) and the first link to connect settles the reach: a direct
  link that lands first still settles it Direct; a circuit that lands first, Relayed. Neither is
  cancelled when the other wins — the circuit is shared (`AbortPending` would end every reach's),
  and the dial's state is Amp's (`FinishDial`): a late relayed link stays as a standby, a late
  direct link is Amp's to prefer. The racing circuit does not punch (`TryEnsureCircuitOnlyAsync`);
  the dial keeps redialing within its budget, and the punch — the last resort — runs only once the
  dial is done or past its budget, so it never shares the peer's path with our own dial. Once the
  punch has ended, the dial redials again (the same backoff, not after a version mismatch) until the
  reach's deadline, as a reach that does not race does; the reach's failure stays the circuit's. Only a
  dial to a public Preferred is raced: a private one is still parked for first, and once parked it
  is skipped and the circuit starts at once anyway (H010). Await and `exclude_direct` ignore it.
  The reach deadline covers the circuit from its start (16 s), the dial overlap after a miss
  and the watchdog as before. For: call pairs whose relay is the anchor anyway — any mobile
  end, where a direct path would not be kept; the app sets it there. Costs a
  circuit (a bridge at a relay) for a pair whose direct dial would have landed. On a bench:
  `src/reach/tests/peer_reach_race_test.cpp` (one ManualExecutor lane, virtual ms;
  `PeerReachPorts::now_ms` is the lane's clock).
- **Introducers:** the punch walk skips an introducer the record holds down (unless its link is
  up) and dials at most kReachMaxColdDialsPerRound introducers that are not connected, per walk.
  A contact outside the host's audience (`MeshHost::SetAddressDisclosure`) is never asked (an introducer reads the
  asker's addresses); a seed is asked as any introducer. A walk toward a Peer outside the audience is refused
  (`OutsideAudience`); toward a ThirdParty (a hop) it is not.
- **A peer outside the audience:** a reach for a `PeerReachRole::Peer` (the default) toward it starts nothing direct,
  whatever the mode (no LAN dial, no association, no punch, no race): its circuit step is circuit only and settles
  Relayed. A link that is up settles it as any reach, and a port opens on that link, never by key (one that went
  answers `LinkGone`); ExistingLinkOnly stays the caller's (it never dials). `UpgradeToDirect` answers
  `OutsideAudience`, as does the dial registry's `EnsureAssociation` for the key (`DialErr`). A reach for a
  `ThirdParty` (a relay, store, node, seed or hop the caller dials for its own needs; the caller's word) is not held:
  it dials, punches and looks up as any reach, and so does the circuit's hop punch.
- **Directory / DHT query peers:** the app lists them, so the mesh offers the selection:
  `MeshConnectivity::ChoosePeers(candidates, max)` — up peers first, then the record's latest
  successes, then the rest in the app's order, none held down. The directory client takes it as
  `AmpDirectoryProtocolConfig::choose_query_peers` (a list asks only the chosen peers; none
  worth asking answers at once, and the app falls back to HTTP). The DHT reads the record itself
  (§ 2): a table entry it holds down is not asked at the addresses its mark names, and leaves the
  table once gone; its query peers are always asked. `ReachFacts(peer_id)`
  is the published view (media ranking's `recently_failed`).
- **Probe:** left as it is. It runs at mesh start (the record is empty) and right after a network
  change (every Down mark reads Unknown then) — the record has nothing to say at either moment.

## 5a. Service load

A node says how busy it is, per service, as it judges it: not the numbers behind it (`ServiceLoad.h`). The reach
record (§4) holds what the mesh observes; what a node says of itself is kept apart, in the
host's `PeerLoadBook`.

- **Services:** `park` (a circuit reservation and the link holding it), `relay` (a 1:1 call's bridge),
  `media_relay` (hosting a group call).
- **Levels**, each an action for the client:

  | Level | The client |
  |-------|------------|
  | `open` | prefers it |
  | `busy` | uses it when nothing better is around |
  | `full` | sends it nothing new; it would be refused (`code: "busy"`). What it already serves goes on: a phone parked there renews, a call it hosts still takes its members |
  | `draining` | moves off when it can; it takes nothing new and is going away |

- **On the wire:** `"load": "open" | "busy" | "full" | "draining"` beside `ok`, in circuit reserve and bridge replies
  (the park level for a reserve, the relay level for a bridge) and media_relay quote / accept replies — refusals
  included. Absent: an older node, or nothing to say (Unknown). An unknown word reads Unknown. Beside it,
  `"loads": {"park": …, "relay": …, "media_relay": …}` says every service the node serves (v6.4.0), so a phone that
  parks on a hop knows its group-call level before planning a call there (`NoteReplyLoads`); a service it does not
  serve is not named. Each server also republishes its pressures on its own tick, not only on a request: a level
  others read from other services' replies must not stay full after the work ended.
- **The node's rule** (`ServiceLoadMonitor`): each service's pressure is the worst of its sources, 0 (idle) to 1 (at
  capacity) — reservations, bridges, hosted calls, the link table (sampled once a second), and what the operator feeds
  in (CPU, uplink: `SetPressure`). Busy from 0.70 (back to open below 0.60), full from 0.95 (back below 0.90): a gap
  between on and off, so a node near a line does not flap. Draining (the operator's) sets every service. The servers
  admit by the same level they say: full is exactly when a node refuses new work. The rule can change without a
  client: clients act on the level only. The levels are on the node's metrics as `pp_service_load{service}` and
  `pp_service_pressure{service}`.
- **The client:** a level is good for 2 min (`PeerLoadBook::kFreshMs`), then reads Unknown.
  - The park (`CircuitRendezvousCoordinator`) does not count a relay that said draining, nor one that said full
    unless it holds a reservation there (its renewal is accepted). It skips them for the round, orders the rest open
    before busy (seeds still first), and on a full refusal or a draining ack starts a new round at once (at most every
    5 s) instead of at the app's next renewal. A reservation held on a draining relay is renewed meanwhile.
  - The bridge walk (`AmpCircuitHopReach`) tries open relays before busy ones and full / draining ones last; the
    relays the target advertised still go first (H013).
  - The app's group-call hop ranking reads `PeerLoads()` for `media_relay`.

## 6. Where the DHT fits

- DHT RPCs are dials, so their outcomes feed the record, and the record's Down marks keep peers out
  of DHT walks and stores at the addresses they failed at, and out of the routing table once gone
  (§ 2). Its records stay a candidate **source** (§3.2)
  — signed self-records of reachable nodes. DHT hops are scoped **Public** (strangers): media
  ranking offers them only to consumers that take Public hops.
- Completing it — keys and XOR distance, a routing table, `closer_peers`, iterative lookup,
  publishing at the closest nodes, the publish gate, the negative cache — was a design of its own:
  docs/DHT.md, built (§ 2). The DHT must not hold up calls.

## 7. Build order

Status: 1–6 done. Step 5's last part (pp-cpp-mesh after v1.3.0): the app pushes one candidate
list, each candidate with its roles (`MeshHopCandidate::roles`, `MeshReachRole`); the mesh reads
the rendezvous surface, the bootstrap seeds and the introducers from it (`MeshHopPolicy::
Rendezvous` / `Seeds` / `Introducers`). The DHT (step 6) is docs/DHT.md.

Each step ships on its own (unit tests + the app's labs):

1. **Settle on connect during a park**.
2. **The record** (§4), fed by dial / link / circuit / punch / directory outcomes; published view.
3. **Seed selection for rendezvous** (§5): bounded park and reserve, "all Down → answer now",
   the same-LAN private dial. Fixes `seed_down`; add a lab `seed_dies_in_use` (seeds used, then
   stopped; call inside and after the liveness window).
4. **Introducers** use the record; **directory and DHT query peers** get `ChoosePeers` for the app
   to call; the probe stays (§ 5).
5. **The app's lists**: the directory config sets `choose_query_peers` to
   `ChoosePeers` (where an app or a node configures the directory and the DHT); the app's media ranking reads
   `recently_failed` from `ReachFacts`; DHT hops get a relay scope; then one candidate list with
   roles in `MeshHopPolicy` — `bootstrap_seeds` / `punch_introducers` / effective-bootstrap
   merging go.
6. **DHT completion** — separate design (§6).

## 8. Open

- **A seed that dies while its link still looks Connected** (§1.4): addressed. A park asks every
  Connected seed not heard from in the last 5 s to prove it is alive (Amp `VerifyLink`: a probe;
  no answer within ~2 s evicts the link as `unresponsive`, the record marks the seed down) and
  counts it only once it answers. A live seed costs the park one round trip; a dead one ~2 s
  instead of a circuit through it. Same-LAN pairs dial before the park anyway (§ 5).
- **Persisting Down marks** across restarts: not now (§4.1); revisit if cold starts stay slow.
- **Targets per role** (§3.1) are first guesses; the labs will tell.
- **One peer, two dial keys** (addressed): the reachability probe dialled a seed as
  `reachability:seed` while the DHT / directory dial it by PeerId; dialled at once, the two links
  dropped each other (`connection-closed`) and the first exchanges on the other key failed (seen
  in the node's DHT smoke test). The probe now dials the seed under its PeerId (and
  keeps an endpoint already registered for it). The DHT also retries a publish nobody answered in
  10 s, and looks up again every 15 s (`kWarmSeconds`) the query peers whose record it lacks; a
  query peer whose record nobody holds is asked about from 1 min, backing off to 30 min (a find
  resets it). The seed's dial-back proves a fresh inbound
  dial: since v14.4 it dials from a node of its own (another socket, a throwaway identity). Before, its own key was not
  enough: Amp answered it from the link the asker already had.

## Related

- THREADING.md (here) — lanes, and rule 1 (candidate policy is the app's).
- [contracts/MESH_DIRECTORY_AMP.md](contracts/MESH_DIRECTORY_AMP.md) (here); [DHT.md](DHT.md) (here).
- [projects/media-hop-reachability/DECISIONS.md](../projects/media-hop-reachability/DECISIONS.md) (here)
  H010 (seed park gate), H011 (R1 rendezvous).
