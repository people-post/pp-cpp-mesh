# The mesh DHT

Status: built — design agreed 2026-10-21 (decisions D1–D5, § 3), build order § 7, steps 1–6 done (step 6 of
docs/PEER_REACH.md § 7). Agreed 2026-12-28 and being built in minors: helping (D6, § 8), the first step toward hosts
that take part by default; § 8.7 says which parts are built (the helper's side since v16.6.0, the asker's lookup since
v16.7.0).

This is the DHT's one document: the contract a consumer builds against — the transport and messages (§ 4.3), the
record (§ 4.5a, § 4.5b), keys, lookups, publishing and limits (§ 4.1–4.8) — and the design and decisions behind it. A
consumer keeps no copy of its own (pp-specs repo-docs RD007). Where this document and the code disagree, the code
is right and this document is the one to fix.

## 1. Where it is

The DHT is `/pp-mesh/dht/1.0.0` on Amp, in `src/dht/` (headers `include/mesh/dht/`). `AmpDhtProtocol` owns it: one
per `MeshHost` while Amp is up, its client on every host, its server only on one that serves (§ 2).

| Part | Where | What |
|------|-------|------|
| Keys | `DhtKey.h` | `Key256(PeerId)`, XOR distance, bucket index (§ 4.1) |
| Routing table | `DhtRoutingTable` | 256 buckets of k; admission, eviction, the subnet cap (§ 4.2) |
| Record store | `DhtRecordStore` | the records their subjects STOREd, and the host's own: by PeerId, the highest seq kept, bounded (§ 4.8) |
| Found records | `DhtFoundRecords` | the records lookups found, kept for whom they were found and served to nobody else (§ 4.8, § 8.6) |
| Record codec | `DhtRecordCodec.h` | the v2 record, its signed bytes, the receiver's order (§ 4.5a, § 4.5b) |
| Server | `serve/DhtServer` | `ping`; `find_peer` from the store with `closer_peers` from the table; self `store` (§ 4.3) |
| Lookup | `client/DhtLookup` | iterative, α = 3 in flight, bounded (§ 4.4) |
| Client | `client/DhtClient` | lookups, the negative cache, soft reputation, publishing behind the gate, refresh, the held-down sweep (§ 4.4–4.6) |

Before step 6 it was a second directory: records keyed by PeerId with no distance, no routing table, `closer_peers`
always empty, lookups one round to the query peers, publishing to the same peers. A record was found only if a seed
or directory node the asker already knew held it. The wire `version` did not change on the way (§ 4.3).

## 2. What it is for — and not

For: **PeerId → signed routing record** when contacts, the directory and the seeds do not have it — (a) the org's
infrastructure is down or unreachable (partition escape); (b) more peers than a few seeds should hold; (c) a source
of relay candidates beyond the org, offered only to consumers that take Public hops (a consumer scopes DHT hops
Public: docs/PEER_REACH.md § 6).

The DHT only feeds candidates: a record found is addresses to try. What is dialled and which hops are used stay the
hop policy's (`MeshHopPolicy`) and the relay scope's.

Not for:

- content or blob routing; pubsub;
- a relay market;
- names or people search (the directory's job: docs/DIRECTORY.md, contracts/MESH_DIRECTORY_AMP.md);
- third-party records: a node stores only the record its own subject sent (§ 4.3, `store`);
- speaking libp2p Kademlia or any other DHT's wire.

### Who takes part

| Host | Serves `find_peer` / `store` | Publishes its record | Follows `closer_peers` | Looks peers up |
|------|------------------------------|----------------------|------------------------|----------------|
| Taking part (`AmpDhtProtocolConfig::participate`) | yes | yes | yes | yes |
| Serving only (`MeshHostConfig::services.dht`, a ServingNode) | yes | no | no | its query peers |
| Neither (the default; any phone or desktop) | no | no | no | its query peers |

Taking part is the host's choice and off by default; it is meant for an always-on node. A participant serves
whatever `services.dht` says (`AmpDhtProtocol::SetServing`): one that answered nothing would sit in others' tables
unanswering. A host that serves without taking part answers `participant: false`, so nobody admits it to a table
(§ 4.2), but it holds the records publishers store at their query peers (§ 4.5). Every host's client runs: a lookup
by one that does not take part asks only its query peers (D2). A DHT ask dials its peer at a direct address and never
builds a circuit: query peers and helpers are hosts with a direct address. One named only through a relay
(`/p2p-circuit`) has no address to be asked at, and one reached only through a link another job holds answers only
while that link is up.

These rows are today's settings, not protocol: nothing on the wire or in the record says what kind of host asks,
answers or is the subject of a record. Helping (§ 8) adds a column, a host that walks for others, and a way to look up
through such hosts without walking.

## 3. Decisions (agreed)

| # | Question | Decision |
|---|----------|----------------|
| D1 | Complete it now, or after the open reach / error-code items? | After. It is a project of its own (§ 7, ~6 steps + a lab); nothing in calls or chat waits on it — the directory and seeds carry discovery today. |
| D2 | Who looks up? | Hosts that take part walk the DHT. Others do **not** walk it: an iterative lookup tells strangers whom you are looking for (your contacts). They ask their own query peers (seeds, directory nodes) only and follow no hints. Revisit only with a privacy design (e.g. lookups through a trusted Node). *Amended 2026-12-28 (§ 8):* a host that does not take part still walks nothing; it may look up through the helpers its consumer lists (D6), which walk for it. Who takes part, who helps and who looks up through whom are a host's settings and its consumer's choice, not protocol. |
| D6 | How does a host that does not walk find a peer its query peers do not know? | Through **helpers**: hosts that take part and walk on an asker's behalf (`find_peer` with `walk`, § 8.1). A helper learns asker and target; the consumer chooses whom it trusts with that (its own listed helpers), and spreads its asks over several. A helper's own asks never carry `walk`, so helping does not cascade. Helpers bound the work per asker, per subnet and in total, and may favour askers they know (§ 8.3). |
| D3 | What does a node store? | A node STOREs only **its own** record, at the k nodes **closest to its key** (found by a lookup) and at its query peers. Third-party storage stays out. |
| D4 | How hard against Sybil / eclipse? | Records are signed and carry the signer's public key (`public_key_b64`; the key derives the PeerId), so any node checks a record on its own and a hostile node cannot forge one — it can only withhold or misroute. A record that does not check is dropped, whoever serves it. v1 mitigations: node IDs derived from PeerIds; a routing-table entry only after an authenticated exchange; ≤ 2 entries per /24 per bucket; keep long-lived entries over newcomers; ask α in parallel and accept the best valid record. Disjoint-path lookups (S/Kademlia) are later, if the labs show eclipse is cheap. |
| D5 | Where does liveness come from? | The reach record (PEER_REACH.md § 4): DHT RPCs are dials, so their outcomes land there already. The table evicts entries the record holds down; `ping` only when a full bucket's oldest entry has not been heard from for a while. The soft reputation stays for *misbehaviour* (malformed or wrongly signed records) — reachability is the record's. |

## 4. Contract and design

### 4.1 Keys and distance

`Key256(x) = BLAKE2b-256("pp-mesh/dht/peer-routing/v1\0" ‖ PeerId multihash bytes)` (`DhtKeyOfPeerId`; the PeerId's
base58 decoded). A node's ID and its record's key are the same `Key256(PeerId)`. Distance is XOR; bucket index =
the position of the highest differing bit (`DhtBucketIndex`: bucket i holds distances in [2^i, 2^(i+1))). A peer
cannot pick its ID freely — only by grinding keypairs, which is what the per-bucket subnet cap and long-lived
preference make costly to use.

| Constant | Value | Where |
|----------|-------|-------|
| `k` | 20 | bucket size, the closest a lookup gathers, the nodes a record is stored at (`MeshDhtConfig::k_bucket_size`; smaller for labs only) |
| `α` | 3 | asks in flight in one lookup (`DhtLookup::Limits::alpha`) |
| `k_closer` | 20 (= k) | most `closer_peers` in one answer (`kDhtCloserPeers`; at most 20 whatever k is) |
| Key width | 256 bits | XOR metric on `Key256(PeerId)` |

### 4.2 Routing table

256 buckets of up to `k` entries `{peer_id, key, dial multiaddr, last_heard, network}`, in memory (not persisted;
rebuilt from the query peers at start). Thread-safe: the server and the client share one table.

- **Admission:** only a peer we have exchanged an authenticated DHT RPC with (the Amp session proves its PeerId) and
  that takes part: it answered `find_peer` with `participant: true`, or its `store` was accepted, or, as a candidate (§
  4.2a), its `pong` said so. A `closer_peers` entry is a *hint* to ask, never a table entry by itself. The peer is heard
  over the link the word came on (the RPC's, or the `store`'s; v16.24.0), and its dial address is on that link's IP
  (`AddressOnLink`): the dial book's address for the peer when it is that link's own remote endpoint; else the first
  address on that IP of the peer's own signed record (the one its `store` or its answer carried, else the one held), at
  the record's port; else none, and it is not admitted. A record that names no address (relays only, § 8.5) gives none.
  A link over a carrier (§ 8.3) gives none: a newcomer heard only there is not admitted, and an entry heard there keeps
  its address. So a query peer whose record we do not hold yet is admitted where it was dialled (the link's own
  endpoint); while taking part, the client looks those records up all the same (checked every 15 s; one nobody has is
  asked about after 1 min, then twice as long each time, at most 30 min; `kWarmSeconds`, `kWarmMissFirstMs`,
  `kWarmMissMaxMs`).
- **Full bucket:** the oldest entry stays; the newcomer waits in a replacement list (8, newest kept). When the oldest
  has not been heard from for 15 min (`kQuietBeforePingMs`) it gets a `ping`: it stays if it answers `pong` with its
  PeerId (heard over the pong's link, as any admission), else it leaves and the newest replacement moves in. The ping
  goes where the dial book already reaches the peer, else over a link up to it, else to the entry's own address (taken
  on the IP of a link it was heard over), registered unproven as a walk registers a contact it asks at; if nobody
  answers there, the dial book is put back as it was. A ping this host did not send (refused here: its own link caps,
  `ConcurrencyLimit`; or the client stopped) is no word on the entry, which stays.
- **A failed ask:** at the end of a walk of the host's own (a lookup or a refresh, never a walk for an asker) that
  someone answered, each entry whose every ask in it failed gets one `ping`, as a full bucket's oldest does: it stays
  if it answers, else it leaves and the newest replacement moves in. At most 8 such pings a minute
  (`kFailedAskPingsPerMinute`), apart from the candidates'. A walk nobody answered pings nobody (the host's own network
  may be what failed). An answer from one peer does not show the path to another: an entry whose path alone failed
  can leave.
- **Liveness (D5):** the reach record marks a peer Down when a dial to it fails or its link is lost (PEER_REACH.md
  § 4.2a says which failures count). The host wires three reads of it (`WireDhtReach` over
  `MeshConnectivity::ReachFacts` does all three): `reach_held_down` (held down until its retry time, 5 min after a
  first failure), `reach_gone` (held down, with a second failure at least a minute after the first, a failure in a
  row: `ReachGone`, `kReachGoneSpanMs`) and `reach_mark` (the failures in a row, and the addresses the last was taken
  at). One reach takes its failures within seconds (a redial in its budget, a dial still out when it ends), as do two
  jobs dialing at once; a minute between them says the peer stayed away. A peer with a link up is neither held down
  nor gone here. A query peer is never held down: in this host's own outage every peer it dials fails, and the query
  peers, still asked, are what bring it back (its table entry can be gone like any other).
  - **Held down, not gone:** not dialled, not stored at, at the addresses its mark names; its table entry stays,
    passed over by walks (as a seed and as a hint) and by a full bucket's ping (the newcomer waits as a replacement)
    until the retry time, then asked again. A seed passed over leaves its place to the next closest entry (§ 4.4).
  - **Gone:** it leaves the table (swept every 30 s, `SweepHeldDown`, and at once when a full bucket would ping it);
    a replacement moves in. With `reach_gone` unset, held down is gone.
  - **Moved:** the host's own walks ask a held-down peer where a hint, or a signed record the host holds, names it at
    an address its mark does not name: dialled there alone and unproven, as the host's own work (never yielding).
    A handshake completed there makes it Live; a failure there takes nothing from the record (the address is
    unproven), and the dial book is put back as it was known, unless a record held for the peer names that address:
    the peer's own word made it the one to try, and it stays first. A table seed held down at its entry's address is
    passed over unless a held record names it elsewhere. A helped walk passes a held-down peer over wherever it is
    named: an asker's target is no reason to dial it.
  - **Stated limit:** an outage of this host's own that lasts past the retry time, while its query peers stay
    reachable, can take a second failure, minutes after the first, from entries dialled twice in it; those are gone,
    and the query peers' answers refill the table.
  - **What it says:** an INFO line each time the DHT acts on a mark (`dht: acted on a reach mark peer=… at=…
    fails_in_row=… outcome=held_down|gone`; a held-down peer once per failure count in 5 min) and three counts
    (`reach_marks_acted_on`, `reach_gone_removed`, `reach_held_asked_elsewhere` in the DHT stats; the status's `reach`
    object; `pp_dht_reach_*_total`). Silence is marked only when a peer outside the host's own networks was heard
    (§ 6), so on a host whose peers are all on its local networks nobody is marked: zero marks there says nothing
    could be marked, not that every peer answered.
- **Diversity:** at most 2 entries per IPv4 /24 (or IPv6 /48) per bucket (`kMaxPerSubnet`); the share counts the network
  an entry was last heard from on (v16.24.0; that of the link the word came over; over a carrier, that of the link
  beneath it, § 8.3), never an address a record or a hint names. An entry heard from on a network that holds its share
  already leaves, and the newest replacement whose network has room moves in; a replacement heard from on such a network
  leaves the replacement list; nothing heard where no network can be read (its link gone) admits a peer or changes an
  entry.
- **Bootstrap:** the query peers (`MeshHost::QueryPeerKeys`: a host's own first ones, the directory rows the host
  pushed that offer `dht`, the configured `bootstrap_peers`, and a host's last ones; docs/PEER_REACH.md § 1.1,
  § 1.1a) are the first contacts; the walk to our own key at each publish fills the table around us.

### 4.2a Candidates

A host whose only entries toward one side of the space are gone (moved, stopped) never gains new ones by § 4.2 alone:
only peers that answered are admitted, and the walks it runs ask its own entries, so they never reach that side. The
hints those walks are given still name live peers there. So, taking part only, a hint can make its peer a
*candidate*: not an entry, but pinged when its bucket has room, and admitted if it answers.

- **Sources:** the `closer_peers` of answers to the host's own walks (its lookups, publish, refresh, the query peers'
  records), from a server whose answer was not bad. Never a helped walk's (§ 8.2), never a peer that asks us.
- **Never a candidate:** ourselves, an entry or a replacement already, a peer the reach record holds down, one in its
  soft-reputation cooldown, a hint whose address does not end in its own `/p2p/`, or one whose address is not a
  direct ADP address (`/ip4` or `/ip6`, no hostname, no relay the server chose) of at most `kCandidateAddrMaxBytes`
  (256). A hint never changes a candidate's or an entry's address.
- **Per bucket**, `kCandidates` 8, and not steerable by the newest hint:
  - at most one candidate from each hinting server (by the PeerId its session proved), across walks;
  - at most `kMaxPerSubnet` (2) from one IPv4 /24 (IPv6 /48), read from the parsed address, so another spelling of
    one network (`1.2.03.4`) is that network;
  - a full list refuses newcomers, until one is admitted, dropped, or ages out (`kCandidateAgeMs`, 1 h, pinged or
    not: a ping whose end never came frees its bucket's turn then).
- **Pings:** on the tick, a candidate is picked at random among the buckets with room (fewer than `k` entries) and
  then among that bucket's candidates; one ping in flight a bucket, at most `kCandidatePingsPerMinute` (4) a minute
  in all, however many lists are full. Its address is dialled by the rule for a hint: only when none is known for the
  peer, never in place of one; when it is not taken in, the dial book is put back as the ping found it (a link it
  made stays), as a helped ask's is, so an unsigned hint is left as nobody's address. A ping is upkeep, so yielding
  work as a helped walk's ask is (§ 8.2): its dial and link give way to the host's own, and a dial that fails holds
  nobody down in the reach record.
- **Admission:** a `pong` as itself (the session proves the PeerId) with `participant: true` admits it as § 4.2 does,
  heard over the pong's link (v16.24.0): counted under that link's network (its bucket's subnet share still holds), at
  its address on that link's IP: where its ping reached it when that is the link's own endpoint, else its held record's
  address on that IP, else none, and it is not admitted. A held record may be an old one: the endpoint the session
  proved comes first. Its hint's address never counts for either. A bucket that filled since its ping went out holds it
  as a replacement, and pings its oldest, as for any newcomer. Any other answer, or none, drops it: it is not pinged
  again unless a later hint names it anew. A ping this host did not send (its own caps refused it) says nothing of the
  peer: the candidate waits for another turn.
- **What a party gains.** A place in the list frees when its candidate is admitted or dropped, so over time one server
  brings in many peers, as its answers could already make a walk ask them. What holds is: candidates fill only room
  (a full bucket takes none, and no entry is ever pushed out for one), the subnet share holds for candidates and
  entries alike, and at most 4 are pinged a minute.

### 4.2b An entry follows its peer

A peer that moved to a new address may link in to this host from it now and then, for a few seconds at a time, while
its table entry here still names the old one: every ask outside those seconds dials the old address and fails, and
with its mark (§ 4.2) the entry stays and stays useless. So, taking part (v16.18.0), the link in tells the entry
where its peer is now:

- **When:** a link in (Amp's `Connected`) from a routing-table entry or a replacement, from another address than the
  entry's (an address that cannot be compared, a relayed link's or a hostname, differs from nothing). Not a link this
  host dialled: that one carries an ask of the host's own, and its answer moves the entry (to its address on that link's
  IP, § 4.2). A peer the table does not know, or an entry linking in at the address it holds, is asked nothing: held
  down there or not, a peer with a link up is not held down (§ 4.2), so the next walk asks it there while the link is
  up. A link whose remote changes while up (`PathChanged`) asks nothing: table entries are hosts that take part, which
  rarely move a live link, and the common change is a source port rebound on the same IP, where the entry could not move
  (the answer below), so it would only spend asks.
- **The ask:** `find_peer` for itself, sent to itself at once, over that link alone: its server answers its own
  record (no new wire). The host's own work, not yielding; it is never dialled (the link gone, it fails at once), and
  it holds nothing: the channel closes with the answer, or at the one timeout (`find_peer_timeout_ms`), and the link
  idles out as it would. A slow or missing answer changes nothing.
- **The answer:** only the subject's own record counts, checked as any found record (§ 4.4): it names the peer, and its
  signature holds under the key the session proved, and it is not older than the record this host holds for the peer
  (`Held`: stored or found). One above the `seq` held is kept as found and its dial address is registered in the dial
  book unproven (the peer's word; only this host's own completed dial proves it, § 6); one at the `seq` held (its STORE
  here, or a lookup of this host's own, came first) is neither, and moves the entry all the same. The entry (or the
  replacement) moves only to an address on the IP the link came from (v16.24.0), by § 4.2's rule (`AddressOnLink`: the
  record's first there, at the record's port, unless the dial book holds that link's own endpoint): its address and the
  network it is counted under (§ 4.2 Diversity: on a network that holds its share already, it leaves), not when it was
  heard nor its place in the bucket. A record that names no address on that IP moves nothing (a host whose source IP is
  not one it names, such as a multi-homed one, or one behind a NAT that names only its LAN address, stays where it was,
  moved as before by the host's own asks). A record below the `seq` held (an older one) changes nothing, nor does any
  other answer.
- **Bounds:** after an ask a peer is held, however often it links in and from wherever: a link in within its hold
  asks nothing. The hold starts when the ask goes, a minute at first (`DhtClient::kFollowAskPerPeerMs`); each answer
  that moved nothing (an older record, no address on the link's IP, the address the entry holds, or no record of its
  own) doubles it, up to 30 minutes (`DhtClient::kFollowAskHoldTopMs`), and one that moved the entry puts it back to
  the minute. No answer leaves it as it is, so a silent peer keeps the minute. And at most 8 asks a minute in all
  (`DhtClient::kUpkeepAsksPerMinute`, a sliding minute: `DhtAskBudget`), so one peer takes at most one of the 8. Past
  the ceiling the ask is dropped, not queued (and the peer not held): the next link in asks again. The ceiling is for
  every ask the host sends of its own accord to keep its table true, so others of that kind take from the same
  budget. The holds of at most 240 peers are kept (`DhtClient::kFollowHeldPeers`, `DhtFollowHolds`); past that the
  peer asked longest ago is forgotten. Under the ceiling 240 asks take at least 30 minutes, so that peer's hold had
  ended: only how far it had doubled is lost.
- **What it says:** an INFO line when an entry moves (`dht: an entry follows its peer peer=… from=… to=… seq=…`) and
  five counts: `follow_asks`, `follow_moved`, `follow_dropped` (at the ceiling), `follow_not_newer` (an older record)
  and `follow_not_there` (a record not older, and no address on the link's IP) in the DHT stats, the status's
  `follow` object (`asks`, `moved`, `dropped`, `not_newer`, `not_there`) and `pp_dht_follow_*_total`.

### 4.3 Wire

| Field | Value |
|-------|-------|
| `protocol_id` | `/pp-mesh/dht/1.0.0` (`kDhtProtocolId`) |
| Channel | Amp control channel (reliable, `ControlJsonChannelPolicy`): one request, one answer, then closed |
| Framing | one JSON object (UTF-8) per DATA frame |
| Crypto | the Amp session's AEAD, as for other mesh control; no second UDP stack |
| Timeout | `MeshDhtConfig::find_peer_timeout_ms` (5 s) per RPC, plus 2 s for the channel open |

Every request and answer carries `op` (string), `req_id` (string, a UUID; the answer echoes it) and `version` (= 1,
`kDhtWireVersion`). The server checks `version` first (§ 4.5a). A peer that serves no DHT refuses the channel open
(no handler): the client's `NotServed`, a refusal, not silence. The client then holds that peer (v14.5.0): it is
not dialed again, and every request to it fails `NotServed` at once, for 1 min, then twice as long after each further
`NotServed`, at most 30 min (`DhtClient::NextNotServedHoldMs`). An ask it serves ends the hold, and so does its
directory row changing what it offers (`MeshHost::SetDirectoryRows` → `ForgetNotServed`).

**`ping`** → `{"op":"pong","req_id":…,"version":1,"peer_id":"<its PeerId>","participant":true|false}`. Not rate
limited.

**`find_peer`** `{"op":"find_peer","req_id":…,"version":1,"peer_id":"Qm…"}` →

```json
{
  "op": "find_peer_result",
  "req_id": "…",
  "version": 1,
  "peer_id": "Qm…",
  "records": [ { …PeerRoutingRecord… } ],
  "closer_peers": [ { "peer_id": "Qm…", "multiaddr": "/ip4/…/udp/…/adp/2/p2p/Qm…" } ],
  "participant": true
}
```

| Field | Meaning |
|-------|---------|
| `records` | the responder's stored record for `peer_id`: none or one. Not having it is an answer with no record, never an error |
| `closer_peers` | up to `k_closer` contacts from the responder's table closest to `Key256(peer_id)`, never the asker. A reader keeps at most 20, each a base58 PeerId whose `multiaddr` ends in `/p2p/<peer_id>` (dialling it authenticates the peer), once each; it skips the rest (`DhtCloserPeersFromResponse`). A hint, never a table entry |
| `participant` | the responder takes part (§ 2). Absent means `false` (older nodes) |

`find_peer` doubles as FIND_NODE: the asker uses `closer_peers` whether or not a record came back.

**`store`** (self record only) `{"op":"store","req_id":…,"version":1,"record":{…PeerRoutingRecord…}}` →
`{"op":"store_result","req_id":…,"version":1,"ok":true}`. The server checks, in this order, and refuses with the
first that fails:

| Check | Refusal `code` |
|-------|----------------|
| a `record` object is there | `missing_record` |
| it reads (§ 4.5a steps 1–3) | `invalid_record` (malformed); `bad_version` (older, newer, unknown algorithm) |
| its `peer_id` is the sender's (the session's PeerId) | `not_self` |
| not expired (§ 4.5b: 60 s grace) | `expired` |
| its `issued_at`, and its `seq` read as ms, no more than 5 minutes ahead of this node's clock (§ 4.5b) | `ahead` |
| its signature holds under the sender's session key | `bad_signature` (`invalid_record` for other failures) |
| no unknown critical extension | `bad_version` |
| its `public_key_b64`, if any, is the sender's key | `bad_key` |
| its `seq` is not below the stored one's (a live one: an expired one refuses nothing, v16.15.0, nor one now more than 5 minutes ahead of this node's clock) | `seq_regression` |
| the store takes it (§ 4.8) | `store_failed` |

An accepted record is stored with the sender's session key as its `public_key_b64`, so anyone it is served to can
check it; the sender is admitted to the table (§ 4.2). An equal `seq` replaces the stored record.

**Errors**: `{"op":"error","req_id":…,"version":1,"code":"…","message":"…"}`. Codes: `invalid_json` (with an empty
`req_id`), `bad_version` (with `supported_versions` `[1]`, or for a record `record_versions` `[2]` and
`signature_algs` `["ml-dsa-65"]`), `unsupported_op`, `rate_limited` (§ 4.8), and the `store` refusals above
(docs/ERRORS.md). The client reads `bad_version` as `VersionMismatch` (update needed) and any other code as
`ProtocolError`.

There are no other ops: `ping` and `store` are as v1 had them. The `version` stays 1: `closer_peers` and
`participant` came in without it, and a node from before them sends `closer_peers` empty and no `participant`, which
a reader takes as "no hints" and "not taking part". `k_closer` is k, not α as first written: too few to converge.
(8 was proposed next; the publish walk showed it too few: with 8, a walk meets only about the 8–10 closest, never
all k it must store at.)

### 4.4 Lookup

`DhtClient::FindPeer(peer_id, cb)` answers a record or a failure, once. A record in the local store answers at once
(`from_cache`); otherwise one iterative lookup (`DhtLookup`) runs:

- **Seeds:** the query peers, plus — taking part — the table's k closest to the key that are not passed over. Peers
  in soft reputation cooldown are passed over, and table entries held down at their address (a host's own walk seeds
  one where a signed record it holds names it elsewhere, § 4.2 Liveness; a helped walk passes over any held down);
  each one passed over leaves its place to the next closest (v16.18.0), until k are seeded or the table runs out. So a
  target whose closest entries are all held down still walks from k entries, not from the query peers alone. A query
  peer's own table entry (by its PeerId, or for an alias key by the PeerId its link proved) takes no place, and its
  address there is kept as one to try again at: the next closest takes the place, and if the query peer's own dial
  fails, it is asked again at that address (a retry, as a hint's address is; under an alias key the entry is asked as
  one of its own). Beyond the k, a lookup for a record keeps up to α more entries, judged the same way, as its reserve,
  and counts the held-down entries it passed over nearer than its last seed. The query
  peer's own entry, the reserve and a record with no way here (below): v16.20.0.
- **Walk:** a shortlist ordered by XOR distance to the key; α = 3 asks in flight to the closest not yet asked; an
  ask still unanswered 1.5 s after it went (`DhtLookup::kSlowAskMs`, its dial included) is slow: it gives up its place
  among the k closest and its slot among the α, and the next is asked beside it, while its answer, when it comes,
  still counts in full and once. A first ask to a peer with no link takes about three round trips with its dial and
  handshake, so an honest one turns slow at a round trip of about 500 ms (about 250 ms one way); on such paths the
  walk asks more peers. `closer_peers` hints join the shortlist (once each; not ourselves, not in cooldown, not held
  down at the hint's address, and in a helped walk not held down at all). A host that does not take part
  follows no hints (D2). A peer whose ask fails is asked again at an address a hint named it at and it was
  not asked at, whether the hint came before or after the failure (it may have moved; the table and older hints still
  name where it was). A lookup keeps at most 3 such addresses a peer (`kHintedPerPeer`), in order of arrival and at most
  one from each server that answered, so one server cannot fill them; later ones are dropped. A retry asks first at the
  one the most servers named, the earliest on a tie. At most 3 such asks a lookup (`DhtLookup::kRetriesPerLookup`),
  counted apart from the 30 and sent only with the slots the peers never asked leave free, so they take no one's turn.
  Such an ask dials the hint's address first unless the peer is connected; if nobody answers there, the address it was
  dialled at first before is dialled first again, and one the ask registered where none was known is taken back,
  unless a record held for the peer names the hint's address (v16.20.0). A
  hint is not signed, so a lying server chooses those addresses: it can make a host dial at most 3 addresses of its
  choosing a lookup, each for a PeerId the lookup already asked, and the session proves the PeerId, so a wrong address
  yields no answer. One that answers first, alone in naming each, can spend the 3 on its own addresses; the lookup then
  ends as it did before retries.
- **Stop:** a walk ends when it holds a record, when the k closest it knows that have not failed have answered (an
  ask slower than `kSlowAskMs` (v16.20.0) gives up its place but may still answer), or at its asks (30) or time (8 s,
  `kLookupBudgetMs`); for each peer near the target that gave it no answer, it first asks one more entry of its own
  table, nearest first, up to α. A peer that gave no answer is a table entry passed over as held down nearer than its
  last seed, an ask that failed, or a slow one, each counted once; one is drawn from the reserve when the k closest
  have all been asked and a slot is free, so a walk whose near peers all answer asks its reserve nothing. Reserve
  asks count among the 30, and a walk to the closest (publishing, refresh) has no reserve. A walk finishes when the
  asks in flight settle; one that holds a record does not wait on its slow asks, and lets them go. The best record
  wins: a self answer (the subject answering for itself) over any other at any `seq`, else the highest `seq`.
- **A record with no way here:** a record whose every way this host holds down (each direct address, and each relay
  way, held down by the reach record) does not end a host's own walk: the walk asks on to its normal end and keeps
  the newest record seen; so for a peer that is simply down while its record lives, the walk does not stop at the
  first holder. A way is a direct address in `multiaddrs` (naming the subject) the mark on the subject does not hold, a
  relayed address (`/p2p-circuit`) whose relay is not held down there, or a relay the relays entry names that is not
  held down; a subject not held down is reached as any. A record with a way ends the walk as any does, and is answered
  before one kept with none. A record older than the newest one the walk has seen gives no way, whatever it names:
  its subject has said otherwise since. So it is not taken, and a newer record with none that comes before the walk
  ends takes the place of an older one with a way, and the walk asks on; a self answer still comes first at any
  `seq`. With the reach record unwired nothing is held down, so every record ends the walk. The
  lookup after the dial to such a record misses runs no second walk inside the minute (`FindPeerAfterMiss` answers
  `nothing_newer` at once): the walk already went past it. A helped walk ends on the first valid record whatever the
  helper holds down: the record is for its asker, who dials it from its own place, and the helper's marks say only
  that the helper cannot reach it.
- **Result:** a record is kept with the records this host found (§ 4.8: answered to its own lookups, never served
  to others) and answered. A lookup that someone answered and nobody had a record for is
  `NotFound`, and asking for that PeerId again answers `NotFound` at once for 60 s (`kNotFoundCacheMs`, the negative
  cache). One where nobody answered is not cached (that is our link, not the network): it answers the last ask's
  failure. Nor is one that could not ask one of the k closest it knew at the end because this host refused the ask
  itself (§ 8.2: its own dial cap or table full): it did not look there, so no record is not a miss.
  `DhtLookup::Outcome::not_looked` says so.

**After a miss** (`FindPeerAfterMiss`: a port's lookup after a reach to the peer missed, § 8.4), what this host holds
for the peer is what that reach just failed at, if it is the record a lookup's answer registered last (v16.23.0)
(`MeshConnectivity` keeps its `seq` and `issued_at`, per peer): then it does not answer, nor does a miss in the negative
cache. Any other record held (a STORE taken here, a walk of the DHT's own; a lower `seq` held once a higher one
registered expired, or the same `seq` issued at another time) was not dialled: it is registered and dialled first, with
no walk and no turn of the minute spent, unless every way it names is one the reach record holds down (a record with
no way here, as the walk judges it): that one was reached for all the same (v16.23.0), and the lookup looks past it.
The record a lookup registered last counts as one not dialled when the reach's dials found the peer's key out of the
dial book (v16.32.0; `PeerReachCoordinator::DialsSeen::none_booked`, carried in `MeshConnectivity::ReachTried`): a full
dial book lets its keys used least go first, those with no proved address before those with, so a peer found long ago
can be held with nothing booked. The reach's own dials say so (one was due and no key was booked, or its dial was
answered `EndpointNotRegistered`); so does the book when the lookup runs and holds none of the peer's own addresses (a
peer booked alone, whose reach dialled only the booked address; v16.38.0). It is registered again as any other record
held. A record the reach dialled and failed at is still looked past when every way it names was tried since the reach
began (below), whatever the book holds when the lookup runs; one naming a way the reach did not try is registered again
and dialled, its untried ways with it. A dial this host ended by its own timeout at an address not proved for the peer
is not among the tried, so a record naming only such an address is registered and dialled once more when the peer's own
addresses left the book before the lookup (as when the book let the key go; one lookup an open). That
answer also ends a dial that had started and was waiting on its host name's address when the key left the book: it
reads the same, at the cost of one more registration and dial of the held record in that open. Amp tells no link event
for a dial it refuses so, so no lookup starts beside the reach for it (PEER_REACH.md § 4.2a).
A port's lookup after its reach missed also looks past a held record that names no way but those the reach tried here
(v16.27.0): the proved addresses the reach record's last failed dial of the peer tried
(`PeerReachFacts::dial_failed_at`, PEER_REACH.md § 4.2a), taken or not, when that dial failed since the open's first
reach started; since v16.28.0 also every address this host's dials of the peer went to and failed at since then, proved
for it or not (`PeerReachFacts::dial_tried`: a fact about this host's own dials, never a verdict on the peer); and the
relays the reach had (`MeshConnectivity::ReachTried`). An address it did not try, or a relay it did not have, is a way.
Amp tells a failed dial's last attempt after the dial's `DialFailed` (the attempt's link is dropped at Amp's next
turn), so a lookup after a miss asked while the peer's failed dial is still closing (`PeerReachRecord::DialClosing`)
waits for that attempt, at most 200 ms; past that it reads without it and logs `DHT lookup after a miss: the dial's
last attempt was not told in 200 ms; read without it`, and a held record that names only that address is dialled once
more.
Two lookups' answers registered out of order cost at most one such dial. The lookup runs with a `seq` floor, the
held record's (`DhtLookup::Limits::seq_floor`): a record at or below it is nothing found, and the walk goes on
(helped: the next helper is asked, § 8.4). A newer record answers as any record does. If none turns up, the held
record answers with `nothing_newer`: it stays held, no miss is kept, and the port does not dial it again
(`LookUpPeerAfterMiss` answers `known: false`, `nothing_newer`; `known: true` if the walk left the peer connected).
One such walk a target runs per 60 s (`kNotFoundCacheMs`); another inside that answers the same at once, with no
walk. A walk nobody answered (refused here before it asked anyone, § 8.2; nobody to ask; no answer heard) does not
use up the 60 s; one whose asks left and none was answered fails `NobodyAnswered` (v16.27.0), its message the last
ask's failure. An ask that ended before anything was sent (no address known for the peer, or its not-served hold
answering for it, § 8.4) did not leave, and the hold's "serves no DHT" is no word given in this walk. A second
lookup after a miss while the first still walks answers `nothing_newer` at once: that open fails, and the next finds
what the first registered. With nothing held it is an ordinary lookup. The floor stays on
this host: nothing on the wire changes. The status counts `after_miss_lookups` and `after_miss_nothing_newer`.

**Beside the reach (v16.25.0).** The port does not wait for the reach's whole budget when one of the reach's dials fails
at a proved address (PEER_REACH.md § 4.2a), whether the record takes its answer or its silence or, since v16.27.0, does
not take its silence only because nobody outside was heard: at that failure it starts the lookup after a miss, and the
reach goes on meanwhile. A record the lookup registers is newer than what the reach dialled, so the reach's next dial
goes where it says (a dial still in flight elsewhere is cut: PEER_REACH.md § 4.4). If the reach misses all the same, the
port reaches once more, as after any lookup after a miss that registered a record; if it misses while the lookup still
walks, the lookup's answer decides, as above. One that found nothing newer leaves the open with the reach's failure,
which says so, as the lookup after the reach does. Since v16.28.0 a dial that tried only unproven addresses starts it
too when the record held for the peer (its own, signed) names an address the dial went to and failed at: a peer that
moved, known here only from its record, whether nobody or another node answers at its old address. That one starts once
the dial is closed (its last attempt told, above, and known by its dial's handle, not by the identity that answered it:
PEER_REACH.md § 4.2a). Any other miss at unproven addresses only, or a carried one, starts nothing early: the lookup
follows the reach, as before. At most two walks an open: the early one (only after a failed dial at a proved address, or
at an address the record held names, or at once beside the reach to a peer booked alone, PEER_REACH.md § 4.2c), handed
back once when nobody answered (`NobodyAnswered`, v16.27.0: asks left this
host and none was answered; this host's own count, never a helper's word) or when refused here (§ 8.4), then the one at
the reach's end. No hold from either when nobody answered, as above.

An answered record is used only when it reads (§ 4.5a), names the target `peer_id`, is not expired (§ 4.5b), and
verifies: when its subject answered, under the session's key (which then becomes its `public_key_b64`); otherwise
under its own `public_key_b64`, whose raw key must derive the `peer_id`. A record from anyone but its subject with no
`public_key_b64` is malformed. What counts against the answering peer: § 4.8.

Lookups run on the io lane; `AmpDhtProtocol::FindPeer` may be called from any thread and posts there, never waiting.
`cb` is never dropped: `NotStarted` at once while stopped, and at Stop for a lookup still queued or in flight.

### 4.5 Publish

Taking part only. Gate: reachability ≠ Blocked (or relayed: parked on relays the record names, home-reach HR005)
and at least one dialable ADP multiaddr under our own PeerId (an address that names no PeerId, as one configured
without `/p2p/`, is ours and goes out with `/p2p/<our PeerId>`; one that names another peer stays out; each goes
out once). MeshHost wires both live (`may_publish`, `current_listen_multiaddrs` — `MeshHost::AdvertisedAddresses`,
the same list as the host's directory row since v13.10: configured addresses first, then usable observed ones,
dial-worthy); they are looked at no more than once a second (`kGateCheckMs`). Dial-worthy drops a LAN address
beside a public one: a LAN address in a global record is a dial nobody outside can use, and private topology in
public. A LAN peer finds the node by mDNS; where mDNS does not
cross (subnets, VLANs, container networks), LAN peers reach each other at the public address or through a relay. A
node with no public address still publishes its LAN one. Then: sign a record with its `seq` (below), `ttl_seconds` =
`MeshDhtConfig::record_ttl_seconds` (3600), `issued_at` = now, the capabilities the host publishes
(`publish_circuit_relay`, `publish_media_relay`) and its public key; walk to our own key
(`DhtLookup::Limits::WalkToClosest`: past any record, up to 3k asks); STORE our record at the (up to) k closest that
answered — and at the query peers too, because a host that does not take part asks only those (D2). Held-down peers
are skipped. Re-publish at `ttl / 2` (at least 30 s), and at once when the addresses or the named relays change.
A record sits at the closest the walk found when it went out, and a lookup ends at the closest there are now: peers
closer to our key that joined since would not hold it until `ttl / 2`. So a heard publish whose closest (those that
answered the walk) differ from the last one's (the first publish always) goes out again in 60 s
(`kPublishSettleFirstSeconds`), then twice as long each time while they keep changing, at most `ttl / 2`
(`DhtClient::NextPublishSettleSeconds`): peers churning near our key, or one of the closest missing a walk on a lossy
link, cost at most one more publish per wait. One that finds the same closest settles it. `publish_settle_seconds` in
the status shows the wait (0: settled); only a heard publish sets it. The publisher does this, not the nodes that hold
its record: a record need not reach peers that joined after its publisher left, because it names addresses that nobody
answers at.

A record's `seq` (v16.15.0) is the publisher's wall time in ms since the Unix epoch, or one above its last `seq` if
that is not above it (`DhtClient::NextSelfSeq`). Its publishes are at least a second apart (`kGateCheckMs`), so on a
clock that did not step back, a record signed after a restart is above any signed before it: stores take it at once (§
4.3), and a lookup past the old one (§ 4.4) finds it. The `seq` is an order, bounded only by the readers' clocks (§
4.5b): it is never more than 5 minutes ahead of the host's own clock; past that (the clock stepped back that far), it
is the wall time again, and a held record that far ahead of a reader's clock gives way to it (§ 4.5b). A limit: across
a restart with the clock set back, the new records are below the last one signed before, so a store that holds that
one refuses them (`seq_regression`) and lookups keep to it, until the host's clock passes its `seq` or it expires; a
store whose clock finds the held one more than 5 minutes ahead lets it give way. The `seq` is not kept across
restarts: kept, and never past the skew ahead, it shortens only a set-back of less than 5 minutes.
Nothing in the DHT pauses it while a host is in the background: taking part is for always-on nodes (§ 2).

A relayed host's record names its relays (`current_relays` — `MeshHost::AdvertisedRelays`, those it is parked on while
its verdict is relayed) in the relays entry (§ 4.5b). Its multiaddrs are its LAN ones, so the record stays valid for
readers that require one. A dialer that looks the PeerId up (`MeshConnectivity::LookUpPeer`) registers the relays it
names (`MeshConnectivity::RegisterPeerRelays`), and its port's open tries them.

A publish nobody answered is tried again in 10 s (`kPublishRetrySeconds`) — a network blip. One
that every peer asked *refused* — each answered `bad_version` (it does not read our version) or
serves no DHT (the channel open refused: no handler) — is not cured in 10 s: it backs off, 10 s
then twice as long each time, at most `ttl / 2` (`DhtClient::NextPublishBackoffSeconds`); a
publish someone heard resets it. `publish_backoff_seconds` in the status shows it.

### 4.5a Versions

Every request carries `version` 1 and the server checks it first, before the op and any crypto
(strictly, as v9.0.0 did: a missing `version` is refused too); a mismatch is `{"op":"error","code":"bad_version",
"supported_versions":[1]}` and the client reads it as `VersionMismatch` (update needed), not a
protocol error. The wire stays at 1; the record inside it is v2 (§ 4.5b).

A record is read in the receiver's order (`PeerRoutingRecordFromObject`, then the signature, then
`PeerRoutingRecordHasUnknownCritical`; `ReadPeerRoutingRecord` does all of it for a record checked on
its own), each refusal a `PeerRoutingRecordErr`:

| Step | Refusal | Answered record (client) | `store` (server) |
|------|---------|--------------------------|------------------|
| 1 version | `version` above 3, 3 with addresses (§ 8.5), or not a number: `NewerVersion` | skipped, `records_update_needed` | `bad_version` |
| 1 version | `version` below 2 or none (every v9 record): `Older` | skipped, `records_older` | `bad_version` |
| 2 parse | type, peer_id, multiaddrs, `ext_b64`, a missing signature, a typed blob of id 0 or the wrong size: `Malformed` | soft reputation | `invalid_record` |
| 3 algorithms | the signature's or key's id is not one this build knows: `UnknownAlgorithm` | skipped, `records_update_needed` | `bad_version` |
| 4 signature | does not hold, or the key is not the subject's: `BadSignature` | soft reputation | `bad_signature` (`bad_key`: not the sender's key) |
| 5 extensions | verifies, and carries an unknown critical entry: `UnknownCritical` | skipped, `records_update_needed` | `bad_version` |

Only steps 2 and 4 count against the soft reputation of the peer that served the record: the
others are versions, not misbehaviour. A record's `bad_version` names `record_versions`
(`[2]`) and `signature_algs` (`["ml-dsa-65"]`).

### 4.5b The record (v2)

Since the release-1 cutover (pp-cpp-mesh 10.0.0) a `PeerRoutingRecord` is v2, and v2 is its
floor: a v1 record is not read (pre-release cutover, no reader for older forms). `type` is `peer_routing`, the only
record type.

```json
{
  "type": "peer_routing",
  "version": 2,
  "peer_id": "Qm…",
  "seq": 42,
  "ttl_seconds": 3600,
  "issued_at": 1767225600,
  "multiaddrs": ["/ip4/203.0.113.10/udp/443/adp/2/p2p/Qm…"],
  "capabilities": { "circuit_relay": true, "media_relay": false },
  "ext_b64": "…",
  "signature_b64": "…",
  "public_key_b64": "…"
}
```

- `version` is read first, before any parse or signature check.
- `multiaddrs`: at least one (none only in version 3, § 8.5), and each names the record's `peer_id`
  (`/p2p/<peer_id>`); otherwise the record is malformed. A publisher puts in only ADP addresses (§ 4.5). A reader registers them ranked for dialling, skipping
  likely undialable LAN ones (`MeshConnectivity::RegisterPeerListenMultiaddrs`).
- `seq` orders one subject's records, the higher the newer; no reader takes a time from it (`issued_at` is the
  record's time), only a bound: a publisher picks it as its wall time in ms (§ 4.5), so a reader takes no record whose
  `seq` is more than 5 minutes ahead of its own clock, nor one whose `issued_at` is (`DhtRecordAhead`, internal). A
  store refuses one (`ahead`, § 4.3); a lookup skips one in an answer, not held against whoever served it; a store or
  the found-record cache holding one that its clock, stepped back, now finds that far ahead lets the subject's next
  record take its place, whatever its `seq`. The writer's time is bounded by the reader's clock plus that skew.
- `seq`, `ttl_seconds`, `issued_at` (Unix seconds): a record is expired once now > `issued_at` + `ttl_seconds` +
  60 s of clock grace, and at once when `ttl_seconds` or `issued_at` is not positive (`PeerRoutingRecordExpired`).
  An expired record is not stored, not served and not used; it is not held against whoever served it. A store keeps
  the highest `seq` per PeerId and holds a record at most its `ttl_seconds`, capped at 24 h, from the earlier of its
  `issued_at` and when the store took it (v16.16.0, § 4.8).
- `capabilities` (optional, signed): the relay services the publisher offers, the same vocabulary as a directory
  row's; present only when one is on. A reader maps a record to a directory-shaped node
  (`MeshDirectoryNodeFromDhtRecord`: addresses, caps, named relays) for its hop candidates
  (`MeshHopAffinity::DhtDiscovered`, pp-cpp-mesh-types).
- `signature_b64` and `public_key_b64` are **typed blobs** (pp-cpp-crypto `AlgId`): the first
  byte is the algorithm id (signature kind; 1 = ml-dsa-65), then the raw bytes (3309 for a signature, 1952 for a key;
  the blobs are 3310 and 1953 bytes). The `signature_alg` field is gone: the signature's id names the algorithm, it
  verifies only with a key of the same id, and the PeerId (key type 4: ML-DSA-65) is derived
  from the raw key, as before. `public_key_b64` is not signed (the PeerId binds it). A publisher sets it; a `store`
  server replaces it with the sender's session key (§ 4.3).
- `ext_b64` is the signed extension area's entries (pp-cpp-common `ExtArea`), standard base64;
  absent means empty, and writers omit it when empty. Unknown non-critical entries are ignored and
  kept (a stored record is served with them, so it still verifies), an unknown critical one makes
  the record "update needed" once it verifies. Defined entries:

  | Type | Critical | Value | Since |
  |---|---|---|---|
  | `0x0009` relays (`kPeerRoutingExtRelays`) | no | u8 count ‖ count × (u8 len ‖ PeerId text): the relays the host is parked on, best first, at most 4 (mesh-types `RelayNames.h`). A reader keeps the whole names it reads, then drops non-PeerIds, the host itself and repeats (`PeerRoutingRecordRelays`) | v15.1.0 |

  Versions 14.2.0 to 15.0.x wrote the relays as type `0x0001`; the DHT was never on in a deployed node. A reader
  since v15.1.0 does not know `0x0001`: kept, signed, ignored, as is the frozen vectors' non-critical entry
  (`0x0001`, value `01 02 03`). Readers before v14.2.0 do not know `0x0009`: kept, signed, ignored.

The signed bytes (`BuildPeerRoutingSignBytes`): the header (domain, 00, version byte), v1's fields from
`type=peer_routing` on unchanged, and the extension area last. `Len(x)` is a u32 big-endian
byte length, then the UTF-8 bytes; numbers are decimal text inside their field, as in v1. The signature is
ML-DSA-65 over these bytes.

```text
"pp-mesh:dht-record" 00 ‖ u8 2
‖ Len("type=peer_routing") ‖ Len(peer_id)
‖ Len("seq=" seq) ‖ Len("ttl_seconds=" ttl_seconds) ‖ Len("issued_at=" issued_at)
‖ u32 n ‖ n × Len(multiaddr)
‖ u8 caps_present [‖ u8 circuit_relay ‖ u8 media_relay]
‖ u64 entries_length ‖ entries                       (the extension area)
```

v1 had the domain `pp-mesh:dht-record-v1` 00 and a `Len("sign_version=1")` field where v2 has
the version byte; it had no area. Frozen vectors: pp-specs `vectors/dht_record_vectors.json`
(the signed bytes of a fixed input with an empty area and with
one unknown non-critical entry, signed records that verify, and the refusals of the table above),
checked by `dht_record_vectors_test.cpp`; `PP_WRITE_DHT_RECORD_VECTORS=<path>` writes a fresh
file (new hedged signatures, everything else equal).

### 4.6 Refresh

Taking part only. A bucket not heard from for an hour gets one walk toward one of its own contacts' PeerId (a key in
its range, so no new wire op is needed — `find_peer` takes a PeerId); looked for every 10 min, at most 3 refreshes an
hour in total. An empty bucket gets none: its candidates' pings (§ 4.2a) fill it, and a walk toward one would let
the server that named it choose the walk's target. No other background traffic but the publish (§ 4.5), the query
peers' records (§ 4.2) and the candidates' pings (§ 4.2a: one a bucket at a time, at most 4 a minute).

### 4.7 What a consumer does

The mesh does the DHT's work; a host configures it and reads what it finds.

- **Configure** (`MeshHost::ConfigureAmpDht`, `AmpDhtProtocolConfig`): `participate`; the device's signing keys
  (`device_signing_secret`, `device_signing_public`), which a host leaves unset (v16.1: its device signer signs the
  self record, checked against the device's public key before it goes out); the capabilities to publish;
  `reach_held_down`, `reach_gone` and `reach_mark` (the reach record, D5; `WireDhtReach` wires them, § 4.2); the
  tunables (`MeshDhtConfig`, below). The host fills in what is left unset: the query peers (kept current as the seeds
  and the directory change), the published addresses and relays, and the gate. A client (it takes no part and serves
  nothing) is configured by `ConfigureDhtClient` (README, "The host methods"): its query peers, `reach_held_down`, the
  tunables, and the asker's side of § 8.4 (`lookup`: `QueryPeers` unless `Helped`; `helpers`, `helper_order`,
  `helper_order_secret`); `participate` off, no DHT served.
- **Serve** (`MeshHostConfig::services.dht`, a ServingNode; `MeshHost::RefreshAmpDhtHosting` changes it live).
- **Look up**: a mesh port's open and `Warm` look a peer with no known address up themselves
  (`MeshHopPolicy::dht_lookup`, `Early` by default; a consumer turns it to `AfterMiss` or `Off`, § 8.4);
  `MeshConnectivity::LookUpPeer` is the same step for a caller with no port, and registers the record's addresses and
  relays; `MeshHost::FindPeerRecord` hands back the record and registers nothing. Each answers once, never dropped:
  on the io lane, or at once on the caller while the DHT (or the wiring) is down.
- **Hop candidates**: `MeshHost::DhtNodes` (the records held) through `MeshDirectoryNodesFromDhtRecords`, with the
  `DhtDiscovered` affinity, scoped Public (§ 2).
- **Status**: `MeshHost::DhtOpsStatusJson` / `DhtOpsStats` — started, participate, cached records (a PeerId once; `found_records`
  of them found by its lookups), routing contacts, inbound and outbound counts, soft-reputation skips,
  `records_update_needed`, `records_older`, `publish_backoff_seconds`, `publish_settle_seconds`; `reach`: `wired`
  (v16.17.0; true when `reach_held_down` is set, so the reach record holds peers down; false, the DHT holds none down)
  and the counts of what it did with the marks (§ 4.2).

`MeshDhtConfig` (pp-cpp-mesh-types `MeshConfigTypes.h`):

| Field | Default | What |
|-------|---------|------|
| `record_ttl_seconds` | 3600 | the self record's TTL; re-published at half |
| `find_peer_timeout_ms` | 5000 | one RPC's timeout |
| `max_concurrent_lookups` | 4 | lookups in flight per process |
| `k_bucket_size` | 20 | k (§ 4.1) |
| `inbound_ops_per_peer_per_window` | 60 | inbound `find_peer` + `store` per remote peer per window |
| `inbound_rate_window_seconds` | 60 | that window |
| `soft_reputation_penalty_threshold` | 3 | bad answers before a peer's cooldown |
| `soft_reputation_cooldown_seconds` | 300 | the cooldown |

A client reads `find_peer_timeout_ms`, `max_concurrent_lookups`, `k_bucket_size` and the two `soft_reputation_*`;
`record_ttl_seconds` is read at a publish (a host that takes part) and the two `inbound_*` by a server.

### 4.8 Limits

| Control | Behaviour |
|---------|-----------|
| Inbound rate | per remote PeerId, a sliding window over `find_peer` and `store` (`DhtRateLimiter`): over it, `rate_limited` |
| Store | the records their subjects STOREd, and the host's own; one record per PeerId, the highest `seq`; at most 4096 records (full of live ones: `store_failed`); held at most its TTL, capped at 24 h, from the earlier of its `issued_at` and when it was taken. `find_peer` answers from it alone |
| Found records | the records the host's lookups found, kept for whom they were found (§ 8.6); the highest `seq` per PeerId; at most 2048, the least recently used evicted; held at most its TTL, capped at 24 h, from the earlier of its `issued_at` and when it was found. Answered to the host's own lookups, served to nobody else (v16.4.0; servers before it serve them to anyone) |
| Soft reputation | an answer with a malformed record (step 2), a record for another PeerId, one with no key from someone not its subject, or one that does not verify (step 4) counts against the peer that answered; 3 such and it is skipped for 300 s. Expired records and version refusals do not count |
| Concurrency | at most `max_concurrent_lookups` lookups in flight; more answer `ConcurrencyLimit` (a store hit does not count) |
| One lookup | α = 3 in flight not slow (`kSlowAskMs`), 18 open at most; 30 asks (publish, refresh: 3k); 8 s of asking |
| Negative cache | 60 s per PeerId after a lookup someone answered without a record, every one of its k closest asked |

## 5. Tests and the lab

- Unit: Key256 / XOR / bucket index; table admission, eviction, diversity cap; the iterative
  lookup over a simulated network (in-process fake RPC, 200 nodes) converging in O(log n)
  rounds; a lookup through a few lying nodes still returning the valid record.
- Mesh compose: three Amp stacks (existing harness) — publish at the closest, find from the far
  one with no direct query peer holding the record.
- The mesh's lab, nightly (tools/lab/README.md, D1): a seed and six nodes that take part, each in its own /24, k = 3;
  once every node has published where the closest are (settled, § 4.5, or a third publish, after every node joined)
  and holds contacts, the seed stops, and every node finds every other node's record from the nodes alone, some by a walk; a
  node's port reaches another it was given no address of, direct.
- Lab (a consumer's DHT suite): ~12 Node containers; the org seeds stop after the
  table fills; every node finds every other node's record; a call between two of them connects
  through a DHT-found address.

## 6. Risks

- **Privacy:** a lookup reveals its target to the nodes asked (D2 keeps hosts that do not take part out of walks).
  A walk tells its target to each peer it asks: the k closest it knows that answer, and, where near peers gave no
  answer, up to α more of its own table.
  Records publish a node's addresses to anyone — that is what taking part means (opt-in, default off).
- **Addresses from other peers:** every address the DHT registers in Amp's dial book is another peer's word, and is
  registered unproven (`AddressProof::Unproven`): a hint's or a candidate's address it pings or asks at, a table
  contact's address a walk asks at or a full bucket's ping goes to, one it puts back after a walk, and a found or held
  signed record's addresses. A record that names no address on the host's LAN leaves the address the peer is dialled at
  in the list when that one is on the host's LAN (PEER_REACH.md § 4.4): it keeps only an address already first in this
  host's list for the peer, never one this record chooses. Only the host's own completed dial or configuration proves an
  address. A dial that tried only unproven addresses and failed proves nothing of the peer, and the peer reach record
  does not count it (PEER_REACH.md § 4.2a). An answer counts only from an address proved for the peer (Amp's
  `proved_answer`), at that address; an unproven address's answer counts for nothing, even when a proved one was tried
  too. Silence counts only if a peer outside the host's own networks was heard during the dial or since the lost link
  last heard its peer, so when every peer is on the host's local networks nobody is marked for silence; a carried link's
  loss proves nothing. The host's networks are those of its last interface listing; when the interfaces cannot be read,
  Amp's fixed local ranges judge alone.
- **A held-down peer named elsewhere:** a hint is not signed, so a lying server can name a held-down peer at an
  address of its choosing, and the host's own walk dials it there (§ 4.2 Liveness). It buys one dial a walk for each
  peer it names: one server's names count once a peer in a walk, the retry bounds hold (3 addresses a peer, 3 retries a
  lookup), and the session proves the PeerId, so nobody answers as the peer at a wrong address. The failure there is
  unproven: the record takes nothing from it, so the peer is neither held longer nor made gone by it.
- **An entry that follows its peer (§ 4.2b):** a peer can make this host ask it for its own record by linking in: at
  most once in its hold for each peer (a minute, doubling up to 30 for answers that moved nothing), and 8 a minute in
  all, whoever links in (past that the ask is dropped). Only its own signed record moves its entry, only one not older
  than the record held, so an older record changes nothing, and only to an address on the IP its link came from. Its
  dial address is its word, registered unproven: failed dials there are not counted by the reach record (§ 6,
  addresses from other peers). Peers that keep linking in, answering or not, can keep the ceiling used; that costs
  this rule only, and entries then move as before it, by the host's own asks.
- **Hints naming peers that never answer:** a lying server can name, near the target, peers that never answer. An
  ask to each turns slow after 1.5 s (`kSlowAskMs`) and the next is asked beside it, so such a walk opens α more asks
  every 1.5 s: up to 18 open at once in its 8 s, and 30 asks (and 3 retries) in all, as any walk. Each peer it names
  is asked once, and their silence draws at most α entries of the host's own table. Amp's dial caps bound the dials in
  flight at once, and a helped walk's dials keep their pace (dials from helping, below).
- **Load:** nodes answer strangers' `find_peer`; the inbound rate limits stay, plus the per-lookup
  RPC bound.
- **A lookup nobody answered is handed back (§ 4.4):** the port's lookup beside the reach that ends `NobodyAnswered`
  gives the open its lookup back, once, and the one at the reach's end walks. With this host's own network down, that
  is one walk more an open than before, each sent to nobody; the opens are the caller's, and the lookups in flight keep
  their cap (§ 4.8). Only this host's own count hands it back: any reply, from any peer or helper, is an answer.
- **Eclipse:** v1 mitigations above; the lab measures how many hostile nodes it takes. The subnet share counts the
  network an entry was last heard from on (§ 4.2 Diversity), and a record cannot point an entry at an IP its peer was
  not heard from on (v16.24.0): every way in takes its address on the IP of the link the word came over, at the link's
  own endpoint or at a port the peer's own signed record names there, never one a hint or another peer names. Candidates
  (§ 4.2a) take hints from the host's own walks only, at most one a bucket from each server at a time and 2 from one
  subnet, picked at random, and admit only a peer whose own pong says it takes part. They fill only a bucket's room: a
  full bucket takes none and no entry is pushed out for one, the subnet share holds, and at most 4 are pinged a minute.
- **Helping (§ 8):** a helper sees whom each asker looks for. The cover that many askers give one another grows with
  a helper's volume and is promised nowhere. `ByTarget` limits each helper to a share of an asker's targets; `InTurn`
  spreads load and lets each learn all of them in time (§ 8.4). Neither hides a target from the helper asked. Step 1
  keeps what one asker's walk found from showing in another's answers (§ 8.6); more cover is the consumer's, later.
- **A helped not-found is one helper's word:** a wrong or hostile helper hides a peer from an asker for up to the
  negative cache's 60 s each time it is asked (§ 8.4). It cannot forge a record.
- **Load from helping:** a helper answers strangers' walks with its own links and CPU, bounded by § 8.3.
- **Dials from helping:** an asker chooses a helped walk's target, so the servers near that target choose, by their
  hints, which addresses the helper dials, and a hostile one can name any address. A dial to an address that never
  answers sends 7 handshake packets over about 6.3 s (Amp's `kPreAuthDialMaxRtx`); one that answers costs a handshake.
  At the starting limits, helped walks dial as yielding work, at most 4 at once (Amp's `max_concurrent_dials` of 6, less
  2): about 38 dials (about 270 packets) a minute toward addresses that never answer, and up to 120 walks of 30 asks a
  minute toward ones that answer at once. Toward any one network (a /24 or /48; every hostname counts as one), a
  helper's helped walks dial at most 12 a minute (`kHelpDialsPerNetworkPerMinute`, about 84 packets toward addresses
  that never answer). An ask past that fails at once and sends nothing. The pace counts the address dialled first, the
  peer's preferred one (a hint's, while the ask lasts). When Amp's dial book holds further addresses for the peer (from
  its signed record, or kept by the host's own lookups), a dial that moves on to them is not paced again: they were in
  the book before the helped walk, and a helped walk's hint adds only the one address it dials first and takes it back
  (§ 8.2), so the pace bounds what hints choose. The host's own lookups are not paced.

## 7. Build order

Status: steps 1–6 done — `DhtKey`, `DhtRoutingTable` (thread-safe, shared by server and client);
the server fills `closer_peers` (never the asker) and admits accepted `store` senders; the client
admits participants that answer and pings a full bucket's oldest when it has been quiet 15 min;
`FindPeer` is the iterative `DhtLookup` with the negative cache; publishing walks to the k closest
behind the gate and follows address changes; stale buckets are refreshed; the reach record (wired
by the host, § 4.2 Liveness) keeps held-down peers out of walks and stores at the addresses they
failed at and gone ones out of the table (swept every 30 s); the soft reputation counts only
malformed or wrongly signed answers (an expired record is skipped, not held against its server).

1. Key256, XOR, buckets, admission / eviction / diversity — pure, unit-tested.
2. `closer_peers` filled by the server from the table; the table fed by authenticated RPCs.
3. Iterative lookup in `DhtClient::FindPeer` (replaces the one-round fan-out); negative cache.
4. Publish to the k closest; the publish gate; refresh.
5. Soft reputation narrowed to misbehaviour; liveness from the reach record.
6. The lab; the contract update (`closer_peers ≤ k_closer`, admission, publish target,
   `public_key_b64` in the record, `participant` in answers) — done; the contract is this document now. A
   consumer's DHT lab suite: a seed and 12 Nodes on an internal network, each in its own /24, k = 3; once the
   tables fill the seed stops, and every Node finds every other Node's record (about 110 of 132
   by lookup); then a caller on a consumer's full stack, bootstrapped from a Node and handed a dead
   address for the callee, finds the callee's record and the call connects at that address. A
   node's DHT smoke test passes again (a publish nobody answered retries in 10 s; missing
   query-peer records are looked up every 15 s; the reachability probe no longer opens a second
   link to its seed).

## 8. Helping (agreed, being built)

The first step toward hosts that take part by default: hosts that take part walk for others (helpers), and a host
that does not walk looks peers up through helpers its consumer lists. Agreed 2026-12-28 as step 1; when built, these
sections fold into § 2–§ 4 and the status line changes. Every value below is a starting value, to be measured before
release (§ 8.8).

Nothing here assumes what kind of host asks, helps, or is a record's subject. Who takes part, who helps, who publishes
and who looks up through whom stay settings (§ 2). A later step that has more hosts take part or be findable changes
a setting or adds an op, not the meaning of a field (§ 8.9).

### 8.1 Wire

The `version` stays 1. Every new field is optional, and a reader takes an absent one as `false` or "not given". A
field of the wrong type (a `walk` that is not a bool, a `retry_after_ms` that is not a whole number) reads as
absent.

| Message | New field | Meaning |
|---------|-----------|---------|
| `find_peer` | `walk` (bool) | the asker asks the server to walk for it if it has no record. Only an asker sets it: a helper's own asks for that walk never carry it, so helping never cascades |
| `find_peer_result` | `walked` (bool) | this answer reflects a walk for the target, run for this asker, that ended with someone answering and every one of the k closest it knew asked: the one the server ran for this ask, or one for this asker whose "nobody had it" is still in the server's negative cache (§ 4.4). Absent or `false` with no record: no such walk (the server does not help or is older, nobody could be asked, nobody answered, one of the closest was refused at the helper itself, or the answer is `unfinished`) |
| `find_peer_result` | `unfinished` (bool) | the walk for this ask had not ended by its deadline (§ 8.2): the answer says nothing of the target, with `walked: false` and no record. The asker does not take it as a miss (§ 8.4) |
| `find_peer_result`, `pong` | `helps` (bool) | the server walks for askers that set `walk` |
| `error` `rate_limited` | `retry_after_ms` (int) | how long before the server takes the same asker's ask again. Any `rate_limited` may carry it; the asker bounds it (§ 8.4) |

An older server ignores `walk` and answers as § 4.3 does, with no `walked` and no `helps`, so an asker reads it as a
server that did not walk and asks another helper (§ 8.4). An older asker never sets `walk` and ignores the new
fields. A walk answer's `closer_peers` may be empty: the asker that set `walk` follows no hints (§ 8.4).

### 8.2 The server

A server that helps (`AmpDhtProtocolConfig::help`, off by default; only a host that takes part may set it) answers a
`find_peer` with `walk`, in order:

1. The § 4.3 checks, and the per-peer window (§ 4.8), which counts the ask once as it counts any `find_peer`.
2. A record its subject STOREd here (the store, § 8.6) answers at once, `walked: false`. So does what a walk for this
   same asker found or missed (the found-record cache and the negative cache, both keyed by the asker, § 8.6): with
   the record, or with none and `walked: true`. A found record answers so only for 60 s from when it was last found
   (`kNotFoundCacheMs`, as long as a miss is kept): an asker's own memory answers its repeats, so an ask after that is
   its lookup after a miss (§ 4.4), and the server walks again.
3. A walk for this same asker and target that was answered at its deadline and still settles (below): this ask
   waits for it.
4. The help limits (§ 8.3): over one, `rate_limited` with `retry_after_ms`.
5. Otherwise one ordinary walk for this asker, as a host that takes part runs one for itself (§ 4.4: the table's
   closest and the query peers as seeds, `closer_peers` followed), its asks without `walk`, with a hard deadline of
   8 s from the ask's arrival (`kHelpWalkDeadlineMs`). The answer goes back through the inbound reply the server
   already uses (`InboundReply`), so the channel stays open for the walk, and it has no `closer_peers`. When the walk
   ends: the record if it found one, with `walked: true`; none, with `walked: true` if someone answered and every
   one of the k closest it knew was asked, or `walked: false` if nobody could be asked, nobody answered, or one of
   the closest was refused here (below; counted apart, `help.not_looked`). At the deadline, if it has not ended:
   `walked: false, unfinished: true`, and no record. Its slot in the help limits is held until the answer; asks still
   open at the deadline settle on their own (at most α), and what they find is kept too. What it finds or misses is
   kept for this asker only (§ 8.6); a walk nobody answered keeps nothing. Holding a record found for this asker
   before, the walk looks past it (its `seq` is the walk's floor, § 4.4), so it never answers an older one; if nothing
   newer turns up, the one held answers, `walked: true`, and is held for another 60 s.

**A walk that settles.** While a walk answered at its deadline settles, its asker may ask again for the same
target. That ask waits for the walk and does not start another. It holds its link as any helped ask does (below), and
is answered when the walk ends, with what the walk found, or at its own deadline, `unfinished`. Only one ask waits: a
further ask from that asker for that target, while one waits, is answered `unfinished` at once. A walk's entry goes
when the walk ends (a minute after its deadline if it never did), so what the server keeps for settling walks is
bounded by the walks the limits let start.

**A helped walk and the table.** An asker chooses a helped walk's target, so it would choose which peers the helper
asks and hears from. So a helped walk never touches the routing table (§ 4.2): its answers admit nobody, move no
address and refresh nobody's last heard, its hints are no entry and no candidate (§ 4.2a), and an ask of it that
fails takes nobody out. The table changes only through the host's own walks (its lookups, publish, refresh) and what
it serves.
The reach record (PEER_REACH.md § 4) is apart from the table. It takes no failure and no drop from a helped walk:
Amp names a yielding dial's failure and a yielding link's drop (`LinkEvent::yielding`, v9.21), and the record leaves
them out, so a helped walk holds nobody down and takes nobody out of the table through the record's sweep. It takes a
finished handshake as from any dial (the peer is up, whoever chose it); the table still takes nothing from that
handshake, not even a last-heard refresh. A yielding dial's failure arms a backoff only yielding dials see: the host's
own dial to that peer is never refused for it.

**A helped walk and the dial book.** For the same reason a helped walk leaves Amp's dial book as it found it. An
address it registers to dial a hint's peer (the host knew none for it) is taken back when that ask ends, answered or
not. When it asks a peer again at a hint's address after a failure (§ 4.4), the address dialled first before is put
back, answered or not. Neither happens if another address was registered for the peer meanwhile, or if a record the
host holds for the peer names the hint's address. A link a helped
walk made stays, as Amp's rule is for any link, and goes when idle as any link does. The host's own walks put the
book back by the same rule (PEER_REACH.md § 4.2b) unless the peer is of use to them: a peer that answered stays booked
when it is the walk's target or the table holds it; one that did not answer, when a link to it is up; either, when a
record the host holds names the hint's address. A helped walk's dials are paced per network (§ 6). For a peer
registered only for the ask, taking the address back also clears Amp's yielding backoff for it, so there the pace,
not that backoff, bounds how often it is dialled again.

**A helped walk's dials and links.** Every ask of a helped walk is Amp's yielding work (`LinkWork::Yielding`, its
channel opened and bound `yielding`): its dials start only with headroom under the dial cap and the link table, and give
way to the host's own; a link it made stays yielding until the host's own work claims it (Amp's YIELDING.md). An ask
this host refuses itself, before anything reaches the peer, is not asked: its link caps or a yielding dial's headroom
(`TooManyConcurrentDials`, `MaxLinksReached`, `Yielded`, read as `ConcurrencyLimit`), or the pace. That is the host's
own state, no fact about the peer: the walk skips it (not failed, so no ask again at a hint's address, and no reach
hold, soft reputation or table change) and counts it (`asks_refused_here`, the host's own walks' too). Skipped is for
the rest of that walk, the host's own lookups' too: a slot that frees later does not bring the peer back (a refusal
answers at once, so asking again as slots free could spin on it), and the next lookup asks it as any other. A host's own
lookup meets this only when the host's other own work fills its dial cap or its table: a lookup asks α (3) at once,
under the cap of 6, and yielding dials never count against it. A walk whose asks were all refused here answers `walked:
false`: nobody in the network was asked, which is not a walk nobody answered. Nor is a walk that missed one of the k
closest it knew this way a miss: it did not look there. It answers `walked: false` and keeps nothing for the asker, as
the host's own lookup keeps no negative cache from it (§ 4.4). A helped walk dials only directly: the DHT starts no
nested dial (over a carrier), so it reaches a peer without an address only over a link the host already has. A bad
answer met in a helped walk still counts against its server's soft reputation (§ 4.4): it is the server's own act,
whoever the walk was for.

Walks are not shared between askers. One asker's walk joined to another's would answer sooner than its own, which
tells it that someone looked the same target up in the last 8 s; the help limits bound the cost of walking twice.

**The deadline against the channel.** A server's channel resets when nothing arrives on it for its read timeout,
counted from the request frame (Amp `ChannelPolicy::read_timeout`, `ControlJsonChannelPolicy`'s 8 s today), and that
still bounds a reply held by `InboundReply`. A walk's 8 s deadline equal to it would answer onto a closed channel.
So the server binds the DHT's channels with a 12 s read timeout (`kDhtServeReadTimeoutMs`): a walk's answer leaves
by 8 s, 4 s before the server's channel would reset. Asks without `walk` are answered at once as before; the longer
timeout only holds a channel that sends nothing 4 s longer. The asker's side: its walk ask's timeout is 10 s
(`kHelpedAskTimeoutMs`, which its channel's read timeout follows, as today's 5 s ask does) plus 2 s for the open,
2 s after the helper's deadline.

**The link meanwhile.** Nothing crosses the link while the walk runs, and Amp lets a link that neither end keeps a
keepalive cadence on go after 5 s silent (`kAliveTimeoutMs`, Amp's KEEPALIVE.md). So the helper's channel for a helped
ask holds its link warm (`ChannelSession::SetKeepaliveTier`) while it waits. Only an ask the limits let in, or the one
that waits for a settling walk, holds: one answered at once (from the store, from what was held, `unfinished`, or
refused) holds nothing. Every way out closes the channel, and the close lets the link go back to whatever else holds it:
the answer, the deadline, the asker closing the channel first, the 12 s read timeout (a backstop: the deadline answers
first), and the server's Stop, which closes the helped asks still open. The helper's end is enough for both: its
keepalives announce their cadence, and each end's window follows the longer of the two (KEEPALIVE.md), so an asker that
holds nothing on its end keeps the link too. The asker's lookup holds its own end as well (§ 8.4), so as not to lean on
the helper's.

A server that does not help answers a `walk` ask as § 4.3 does, `helps: false`. Helped walks are counted apart from
the host's own lookups (`max_concurrent_lookups`, § 4.8), so askers cannot starve the host's own lookups, nor its
own lookups the askers.

The asker checks the record on its own, as § 4.4 says for any answered record; a helper that served a bad one counts
against its soft reputation as any server's does.

### 8.3 Help limits

The limits are the operator's settings (`AmpDhtProtocolConfig::help_limits`); these are the starting values. Each
is held within the one above it: the strangers' pool is a share of the helper's limits, and the network limit a
share of the strangers' pool, so no one network can take the whole pool and strangers can never take all of the
helper.

| Limit | Starting value | Over it |
|-------|----------------|---------|
| per helper | 8 walks in flight, 120 a minute | `rate_limited` |
| strangers (askers `help_priority` calls `Stranger`), together | 6 of the 8 in flight, 90 of the 120 a minute: known askers always have at least 2 in flight and 30 a minute | `rate_limited` |
| per asker's network, strangers only | half the strangers' pool: 3 of the 6 in flight, 45 of the 90 a minute | `rate_limited` |
| per asker (PeerId) | 1 walk in flight, 6 a minute | `rate_limited`, `retry_after_ms` until the asker's next slot |

The limits are keyed by the asker's PeerId and network, whatever kind of host it is: an asker that also takes part
counts the same.

**An asker's network** is the IPv4 /24 or IPv6 /48 of its link's remote address when the link is direct or punched (an
IPv4 address in IPv6 is its IPv4 /24). An asker whose link runs over a carrier (Amp `LinkPathKind::Carrier`) has no
address of its own there: its network is that of the far side of the direct link the carrier rides on
(`LinkSnapshotEx::carrier_remote`, followed down through carriers on carrier links, Amp v9.18.0). Never a PeerId: any
peer with a link to the helper may open carriers on it and nest askers of any PeerId, and those askers, with its own
direct asks, are one network. So strangers behind one relay share half the strangers' pool, and so do strangers behind
one carrier's NAT on one /24: at the starting values, 3 walks in flight and 45 begun a minute at a helper, all of them
together. That is meant: many strangers from one place is what the limit is for. When the link under
a carrier is gone, the asker's network is not known; every such stranger shares one network, under the same limit, never
none. Known askers are not held to it, so the devices of one household behind one relay or one NAT do not share it; each
is still held to its own 1 in flight.

**`help_priority(asker)`** (`AmpDhtProtocolConfig::help_priority`) → `Known` or `Stranger`: the consumer says which
askers it knows. Known askers use the whole of the helper's limits; strangers share the strangers' pool. With no hook,
every asker is a stranger. The hook is given the asker only, never the target.

**Logs and status** count, never name: helped walks, known and stranger; refused by limit (by which); answered
from what an earlier walk for the same asker found or missed; answered `unfinished` at the deadline; waited for a
settling walk, and answered `unfinished` at once since one already waited; asks not dialled, past the pace to a
network (§ 6); in flight; the found records held. The status's `help` object and the `pp_dht_help_*` metrics carry
them while the host helps. No log line names an asker and a target together.

### 8.4 Looking up through helpers

`AmpDhtProtocolConfig::lookup` chooses how `FindPeer` looks up when the record is not held (built in v16.7.0; the
port's side below is the next minor):

| Mode | Who it asks | Hints | Default for |
|------|-------------|-------|-------------|
| `QueryPeers` | its query peers, as § 4.4 says for a host that does not take part | none | a host that does not take part (today's behaviour, unchanged) |
| `Helped` | only `helpers`, with `walk` | none | none: a consumer sets it |
| `Walk` | the query peers and the table's closest, as § 4.4 | followed | a host that takes part |

- **The mode in force** is readable: `AmpDhtProtocol::Lookup()` and `HelperOrder()`, and the status's `lookup`
  (`query_peers`, `helped`, `walk`) with a `helped` object (`helper_order`, and counts: `asks`, `out_of_time`,
  `helpers_held`) while it is `Helped`. `lookup` unset is `Walk` for a host that takes part and `QueryPeers` for one
  that does not. `Walk` needs `participate` (today's policy, D2, a setting a later step may lift): asked for without
  it, the mode in force stays `QueryPeers` and an error is logged; Configure returns nothing, so a consumer that must
  know reads the mode in force.
- **`helpers`** (`AmpDhtProtocolConfig::helpers`, Amp dial keys as the query peers are; a Configure with a new list
  changes it for the lookups after) is a list of its own, apart from the query peers: the query peers remain what the
  host publishes to and bootstraps from (§ 4.2, § 4.5).
- **Helped**: one helper asked at a time. A helper that answers a record ends the lookup. One that answers no record
  with `walked: true` ends it as `NotFound`. One that answers `unfinished` is asked once more, at once, before the
  next helper: its walk is still settling and the second ask waits for it (§ 8.2), while the next helper would be one
  more that learns the target (what `ByTarget` keeps small). A second `unfinished` passes the lookup on, and an
  `unfinished` answer never enters the negative cache. One that did not walk (an older server, or `walked` absent or
  of another type), answered a bad record, failed, or answered `rate_limited` passes the lookup on to the next in the
  order. A bad record counts against the helper's soft reputation (§ 4.4) and is no word on the target.
- **How many**: at most 3 helpers asked a lookup (`kHelpersAskedPerLookup`). A helper held (by `retry_after_ms`, or
  after it said it serves no DHT), refused here (the host's own link caps, § 8.2) or with no address known is skipped
  and not counted, since nothing reached it; the list is the consumer's, so a lookup looks at most 8 places down its
  order, asked or skipped (`kHelpersLookedAtPerLookup`). The status's `asks` counts the asks that left this host, one
  let go at the budget included.
- **An address for each helper.** A helper is asked only when this host holds an address for it, even while a link to it
  is up (one nested over a carrier, say): with none the ask ends here (`EndpointNotRegistered`) and the helper is
  skipped as one with no address known. So an ask goes only to a host this host could dial itself: "a DHT ask dials its
  peer at a direct address" (§ 2). The consumer's list gives each helper's address, so it costs nothing there. A helper
  reached only over a carrier needs more than this rule: its address kept all the same, and a relay that already holds a
  link to it, since a circuit that names its target by PeerId alone opens only on a link the relay holds to the target,
  and otherwise the relay answers `TargetNotReserved` after its wait for one (at most 6 s,
  `kCircuitServeDialFarLegWaitMs`).
- **The lookups in flight**: a helped lookup holds one of the `max_concurrent_lookups` (4, § 4.8) as any lookup does,
  for up to its 24 s. While helped lookups hold all of them, another `FindPeer` fails `ConcurrencyLimit` at once, and
  the look for a query peer's own record (§ 4.2) waits for its next turn, 15 s on; that refusal is no miss, so it
  does not back the look off.
- **`NoHelpers`** (a new `DhtClient::Err`, after `Generic`): `helpers` is empty, or no helper it looked at could be
  asked now. It fails at once and never falls back to the query peers, since the consumer chose whom its lookups go
  to. It is no miss: nothing is negative-cached for the target.
- **`NobodyAnswered`** (a new `DhtClient::Err`, v16.27.0, after `NoHelpers`): a lookup's asks left this host and none
  was answered: no query peer a walk asked replied (§ 4.4), or no helper a helped lookup asked replied, whatever the
  reason (no reply in time, the link failed, the channel ended with no reply: `ChannelFailed`). With no ask sent it is
  `NoHelpers`, or `InvalidRequest` for a walk with nobody to ask, as before. A reply of any kind is an answer: an
  error reply or one that does not read (`ProtocolError`), a refusal (`VersionMismatch`, `NotServed`), a helper's
  unfinished walk. The lookup then fails as the last one said. It is no miss: nothing is kept for the target, and a
  lookup after a miss gives its minute back (§ 4.4).
- **A whole lookup's time** is at most 24 s (`kHelpedLookupBudgetMs`): the first helper and its one ask again, then
  one more. At it the lookup fails `Timeout` (`NobodyAnswered` if no helper replied), which is no miss either
  (nothing is negative-cached), and the ask still in flight is let go: its channel closes, which ends the ask at the
  helper too and frees its slot there. A walk still settling at that helper keeps what it finds for this asker
  (§ 8.6), so the next lookup of the target is answered from it.
- **The asker's link.** Its ask waits up to 10 s (`kHelpedAskTimeoutMs`) and its channel holds the link warm until
  answered, as the helper's does (§ 8.2), and lets it go on any way out.
- **Which helper first** (`AmpDhtProtocolConfig::helper_order`, the consumer's choice):
  - `InTurn` (the default): each lookup starts at the next helper in turn. Load spreads, and a lookup a wrong helper
    missed goes to another next time; but a target looked up again and again reaches every helper in time, so each
    learns every target.
  - `ByTarget`: each target has its own order of the helpers, ranked by HMAC-SHA256 of the target and the helper under
    a secret of the host (`helper_order_secret`). Each helper learns its share of the targets and no more.
    - The secret: the consumer keeps it across restarts so each target keeps its helper. With none, one is drawn when
      the protocol is first configured; it lasts the process, so the helper a target goes to changes at each restart,
      and each helper learns more. One shorter than 16 bytes (`kHelperOrderSecretLeastBytes`) is refused: the order in
      force is `InTurn`, and an error is logged.
    - A `NotFound` moves that target's next lookup one further in its order, so one wrong helper does not hide a
      target from it for good, but at most 2 places (`kHelpersAskedPerLookup` − 1), then back to its first: most
      helped lookups are of a peer that is simply not there, and each such miss is honest, so the move must not carry
      the target round the whole list. A wrong helper then hides it for one lookup in three (measured, one helper of
      three answering every lookup `NotFound` at once: 69.5 % of lookups toward records found, against 74.8 % under
      `InTurn`; § 8.8). The move is kept 30 min from the last miss (`kHelperShiftMs`), for at most 1024 targets
      (`kHelperShiftTargets`, the oldest going first); then the target's order is as before.
    - What it costs: by misses alone a target is learned by its first three helpers, however often it is looked up. A
      helper that fails passes the lookup on as above, which tells the next one the target too and can add to that.
- **A helped `NotFound`** is one helper's word, and the asker cannot check it. It enters the asker's negative cache
  for 60 s as any `NotFound` does (§ 4.4): one wrong or hostile helper hides a peer from that asker for at most that
  long, and then the next lookup goes to another helper (`InTurn`) or the next in the target's order (`ByTarget`).
- **`retry_after_ms`** is taken within 1 s and 300 s (the soft reputation's cooldown; `kRetryAfterLeastMs`,
  `kRetryAfterMostMs`): one below is 1 s, one above is 300 s, and an absent one, or one that is not a whole number,
  is 10 s (`kRetryAfterAbsentMs`). The helper is asked nothing for that long, and lookups pass to the next.
- The walks a host that takes part runs for itself (publish § 4.5, refresh § 4.6, the query peers' records § 4.2)
  are walks in any mode.
- The result names the helper whose answer carried the record (`DhtFindPeerResult::helper`, as `helpers` names it;
  empty when held or not helped), and so does `MeshHost::FindPeerRecord`, which hands the result on.

**When a port looks up** (`MeshHopPolicy::dht_lookup`, replacing the `dht_peer_lookup` switch; that field stays and
`false` still means `Off` until the next major):

| Value | A mesh port looks a peer with no known address up |
|-------|-----------------------------------------------------|
| `Off` | never |
| `AfterMiss` | only after a reach to it missed (`MeshPort::LookUpAfterMiss`), not before the open nor in `Warm` |
| `Early` (default, today's) | before the open (beside the reach for a peer booked alone), in `Warm`, and after a miss |

`AfterMiss` asks a helper only when the peer's known addresses and relays did not answer, so a helper learns fewer
targets. A peer the port has nothing to try for (no address, no relay named) is a miss at once, so `AfterMiss` looks
it up then. An open looks a peer up at most twice: before the reach (`Early`; beside it for a peer booked alone,
PEER_REACH.md § 4.2c) and after a miss. The one before is answered by a record held, if there is one; so is every one
after a miss toward a peer with none of its own addresses in the dial book (a peer booked alone), beside the reach or
at its end, the record a lookup registered last included (§ 4.4). Otherwise the one after a miss looks past it (§ 4.4),
and inside 60 s of the last such walk for that peer answers `nothing_newer` with no walk. A refused one (below) does
not count.

**After a miss, one more helper may learn the target.** A helper that found the target for this asker answers from
memory for 60 s (§ 8.2); a lookup after a miss passes over what it answers at or below the record held, and asks the
next helper in the order, which then learns the target too. That helper's STOREd copy (§ 8.6) is passed over the same
way: the floor is the asker's, so an old record handed back on purpose is never taken.

**A lookup refused here is not looked at.** The port's lookups share the DHT's one cap on lookups in flight
(`max_concurrent_lookups`) with the host's own. A lookup refused at it (`ConcurrencyLimit`) learned nothing of the
peer, so it is never read as a miss: `MeshConnectivity::LookUpPeerFound` answers `not_looked` (and `LookUpPeer` not
known), nothing is kept against the peer, the refused lookup is not the open's one lookup (an open whose lookup before
the reach was refused still asks after a miss), and the next reach asks again. A refusal after the miss ends the open:
it fails, and says the DHT did not look.

**The helper as carrier.** A consumer may rank the helper that found a peer lower as a relay for the connection that
follows, so the same node does not see both the lookup and the connection. What mesh gives for it: the result names
the helper (above), for the lookups the consumer starts (`MeshHost::FindPeerRecord`, and `MeshConnectivity::LookUpPeer`
answering the helper beside `known`). One more thing is needed for a port's own lookups, which look up and reach in
one step, too soon for the consumer to push a new hop order: `MeshHopPolicy::helper_as_carrier` (`Same`, the default,
or `Lower`). The consumer chooses; mesh only applies it, and exactly here:

- Only to the reach that follows the port's own lookup in the same open (before the reach or after a miss), when a
  helper found the peer. Not to later opens, nor to the lookups and reaches the consumer starts itself.
- Only in the circuit's relay walk (`AmpCircuitHopReach`'s), as its last step: after the walk's own ranking (the
  relay that worked last and connected relays first, recent refusals later, the relays' load) and after the relays
  the peer names are put first. The helper then goes after the other relays of its band: the relays the peer names
  are one band, the rest the other (`PutRelayLastInBand`). A direct dial and a punch are not touched.
- It only reorders: the helper stays in the walk, and is tried when the relays before it miss; when it is the only
  relay, it is walked as before. Nothing is dropped from the order.
- But the walk still stops at its bridges and its time (at most 4 bridges, `kCircuitMaxStartBridgeAttempts`, within
  14 s, `kCircuitReachEnvelopeMs`). With that many relays bridged before the helper, the helper is not tried in this
  open; if it was the one relay that would have carried, the open fails. That is what `Lower` costs. A same-relay
  retry can also take the helper's turn: the retry at a relay the peer names, after a `not registered` (or the one at
  the relay that worked last), goes before the relays not yet tried.
- What follows such a failure: nothing is kept against the peer or the helper (no refusal is noted for a relay not
  bridged, and the ranking is not stored). The next open has the peer's record, so it does no lookup before its reach,
  and that reach walks the helper in its usual place. Only if that reach misses does its lookup after the miss rank
  the helper lower again, for the reach after it.
- The helper is matched by the PeerId of the link its dial key reaches (`PeerLookUp::helper`), as a relay is keyed.
  The port passes it as `PeerReachRequest::relay_last_in_band`, and the reach as `CircuitReachHints::last_in_band`
  (`ICircuitHopReach::TryEnsurePeerReachableWithAsync`, `TryEnsureCircuitOnlyWithAsync`; a circuit reach that does
  not override them gets the older calls, without it).

### 8.5 The record without addresses

To settle before deployed hosts take part by default. A host on relays alone (a relayed host with no address worth
publishing, or a host that is findable but does not take part, § 8.9) would publish a record naming its relays and no
address. § 4.5b requires at least one address, and a reader before this change reads a record with none as malformed
(step 2), skips it, and counts it against the soft reputation of the server that served it: three such and that
server is skipped for 300 s. Every host that looks up runs such a reader today.

A record with no address is **version 3**, and only such a record is (built in v16.5.0:
`kPeerRoutingRecordRelaysOnlyVersion`, `PeerRoutingRecordVersionOf`).

- v3 is v2's form, field for field, and one rule changed: `multiaddrs` may be empty (or absent) when the relays entry
  (`0x0009`) names at least one relay. A record that names neither is malformed, as in v2.
- A record labelled 3 that carries addresses is a form this build does not read: update needed (`NewerVersion` at
  step 1), not held against the server, as any newer version. Version 3 means the relays-only form and nothing
  else, which leaves the rest of 3 to no one. It is also what the frozen vectors require: the published case
  `version_plus_one` is v2's JSON with its addresses labelled 3, verdict update needed at step 1, and a published
  case never changes its verdict (pp-specs vectors/README); `version_3_with_addresses` is the rule's own case.
- The signed bytes carry the record's own version, which its form gives: 3 with no address, else 2. Before v16.5.0
  `BuildPeerRoutingSignBytes` wrote the build's constant (`kPeerRoutingRecordVersion`, 2), and the device signer
  took that byte alone; it takes 2 and 3 now. A v3 record relabelled 2 is malformed (v2 carries an address) and
  would not verify either.
- A writer writes v2 whenever it has an address, so every reader reads it; v3 only when it has none.
- A reader before this change refuses v3 at step 1, `NewerVersion`: skipped as `records_update_needed`, not held
  against the server. A `store` server before it answers `bad_version` (the publisher backs off, § 4.5).
- A reader from this change reads 2 and 3, and a v3 record gives relays only: no table entry (§ 4.2 needs a dial
  address), no hop candidate (`MeshDirectoryNodesFromDhtRecords` gives none for a record with no address), its
  relays registered as today's relayed records' are (§ 4.5; `MeshConnectivity::LookUpPeer` answers such a peer
  known by its relays). A `store` server from this change takes a v3 record.
- A record's `bad_version` names `record_versions` `[2, 3]` from this change.

The alternative, v2 with the rule relaxed, would have every older reader count such records against the servers that
hold them. Step 1 ships the v3 reader and frozen vectors for it (pp-specs `dht_record_vectors.json`, the cases after
the first ones, each naming its version byte); it publishes no v3 record: the publish gate (§ 4.5) still needs an
address, and who is findable without one is § 8.9's.

### 8.6 The store and the found-record cache

Before v16.4.0 the store (§ 4.8) held the records subjects STOREd and the records lookups found, and `find_peer`
served both to anyone. That has two faults once hosts help. Askers choose what a helper looks up, so found records
could fill the store and refuse publishers (`store_failed`). And a record (or a miss) answered at once tells the
asker that the server held it: for a target not near the server's key, that someone looked it up there lately; a
negative-cache answer says so outright. A host's own lookups showed this; helping would add every asker's. Step 1
splits it (v16.4.0 for the host's own lookups; the parts for askers come with helping, § 8.2):

| Part | Holds | Answers | Bound | When full |
|------|-------|---------|-------|-----------|
| Store (`DhtRecordStore`) | records their subjects STOREd (§ 4.3), and the host's own | anyone's `find_peer`, and `FindPeer` | 4096 | refuses, as today |
| Found-record cache (`DhtFoundRecords`) | records lookups found, each with whom it was found for: the host itself, or the asker a helped walk was for | `FindPeer` for the host's own; a helped asker's `find_peer` for its own, within 60 s of being found (§ 8.2) | 2048 | evicts the least recently used |

The negative cache (§ 4.4) is keyed the same way: a miss walked for one asker answers only that asker. So what a
server answers at once tells an asker nothing about anyone else's lookups; another asker after the same target gets a
walk of its own. Both parts keep the highest `seq` per PeerId and a record at most its TTL (at most 24 h) from when
they took it at the latest. Where both hold a record for one PeerId, the higher `seq` is the one used, as one store
kept it: both are signed by the subject, and the newer is its later word; on a tie, the STOREd one. The status counts
each, and `cached_records` a PeerId held in both once.

This changes what every server serves, helping or not: from v16.4.0, records it found for itself are no longer
served to others; servers before it still serve them to anyone. Records are served where their subjects STOREd
them (the k closest and the query peers, § 4.5), which is what lookups find.

### 8.7 Step 1, in order

1. The store split, found records and misses kept for whom they were found (§ 8.6). Built in v16.4.0 for the
   host's own lookups.
2. The v3 record reader, the record's version in its signed bytes, and the vectors (§ 8.5).
3. The wire fields (§ 8.1); the server's help with its deadline, `unfinished` and the settling walk's one waiting
   ask, its channels' read timeout, its limits and `help_priority`, the dial book left as found, the pace of its
   dials, its asks as Amp's yielding work and asks refused here skipped (§ 6, § 8.2, § 8.3; Amp v9.19). Built for the
   server; the asker's side is item 4.
4. In two minors. First, the DHT client: `lookup` with `helpers`, `helper_order` and `NoHelpers`; `retry_after_ms`'s
   bounds; the whole lookup's time; the result's helper (§ 8.4). Built in v16.7.0. Then the port: `dht_lookup`,
   `LookUpPeer`'s helper, `helper_as_carrier`.
5. Tests: the help limits under load, relayed and direct askers; end to end, a peer that asks directly and nests
   askers over a carrier on the same link, all held to one network; a walk answered at its deadline; an older server's
   answer to `walk`; fields of the wrong type; a helped lookup over the simulated network under each order; the lab
   with helpers and hosts that look up only through them.
6. The routing table's candidates (§ 4.2a): hints from the host's own walks pinged into buckets with room. In before
   item 5's labs are judged and before any default changes.

All in mesh (`AmpDhtProtocolConfig`, `MeshHopPolicy`), no mesh-types change. Additive: a minor (`DhtLookup`'s
answer callback takes a `DhtLookupReply`, which an answer, `std::nullopt` and an optional answer convert to, so a
caller that passed those builds as before).

### 8.8 Measured before release

The costs, estimated and to be measured: a walk sends at most 30 asks, about 7 KB a record and 2.5 KB of hints an
answer, so up to about 300 KB and up to about 30 Amp handshakes a helped walk, and 1–3 ML-DSA-65 verifies typical.
The limits of § 8.3 follow from what a helper can carry.

**Links.** An asker's link to its helper is the asker's: it dialled, so the link is inbound at the helper, counts
against Amp's `max_links` as any inbound link does, and is taken when idle as Amp's rule is. That is the cost of
serving. A helped walk's own dials and links yield to the host's (Amp's yielding work), so they never cost the host's
own lookups a dial or a link. To measure at the starting limits and a busy hour: how often the helper refuses for its
dials or its link table (Amp counts dials refused at the dial cap and at a full table, inbound links refused at a
full table, yielding dials refused and yielding links taken), and how often helped walks are answered `unfinished`
for it.

**First number: the lab** (`DhtHelpLoadLab`, run by hand). One helper at the starting limits (8 walks in flight,
α = 3, Amp's dial cap of 6, so 4 yielding dials at once), cold (no links), in 150 hosts taking part with an 80 ms
round trip, each on its own /24, and a share of them gone, their dials unanswered as for a stale table. Eight askers
each keep one walk in flight for a minute, toward live hosts' records the helper does not hold, so 48 walks a minute
are let in (each asker's 6). Over seven runs at Amp's own settings:

| Hosts gone | Asks refused here | Walks with a real answer |
|------------|-------------------|--------------------------|
| none | 43–62 % | 44–48 of 48 |
| a quarter | 67–86 % | 13–34 of 48 |
| half | 79–91 % | 5–22 of 48 |

Asks refused here are not what costs: the walk skips them and asks the next. What costs is a dial to an address that
never answers: it holds one of the walk's α asks and one of the 4 yielding dials for as long as a walk's deadline (Amp's
`dial_timeout`, 8 s; § 6). Fewer walks in flight do not help (4 does as 8 does; 2 does worse), nor do more dials (a dial
cap of 26 refuses almost nothing here, and finds 18–21 and 1–13 of 48). The helper's dials given up after 1 s, at the
dial cap of 6: 46–47, 48 and 39–46 of 48, with 50–76 % of asks still refused here. So the walk limits stay, and a
yielding dial gives up an address that has not answered at Amp's `dial_attempt_timeout`, 800 ms (Amp v9.21; one that
answers keeps `dial_timeout`, and the host's own dials are unchanged). On it, at the starting limits, three runs found
45–48, 36–48 and 35–46 of 48, none left unfinished; what is still lost at half gone is walks whose dials could not
start (refused here, or paced). At 8 s, 7–16 asks
a minute also had no answer at all. The hold held while they waited (each held link sent its keepalive and heard the
echo), but the answer ended it: the answer closed the channel, the link's cadence fell to none, and its liveness window
fell back at once to Amp's cold 5 s, against a last packet heard 6–8 s before (the echo, just after the ask came). So
the helper dropped the link (`connection-dead`) at its next walk, 5 ms after the answer, which under load was still
queued. An answer sent within 5 s of the asker's last packet, as most are with 1 s dials, is not met. The cause is
Amp's: a link let go after a quiet hold was judged against the cold window at once, where a link just warmed announces
its cadence first. Amp v9.20 judges a link let go against the cold window from the moment it was let go, and a full
table counts a link idle only 1 s after it was let go, so a newcomer does not take the link with the answer still
queued. On it the same lab lost no answer and dropped no asker's link in any of its 12 settings. Test:
`DhtHelpServerTest.AnAnswerAfterAQuietWaitReachesTheAskerWhenItMustBeSentAgain`.

**Second number: hosts that look up only through helpers** (`DhtHelpedLookupLab`, run by hand). 150 hosts take part,
each on its own /24 with an 80 ms round trip. Three of them are helpers; askers set `lookup` to `Helped` and list the
three. The helpers run the serving-node preset, as a node runs (`MakeMeshLinkConfig(MeshRole::ServingNode)` at
v16.38.2: 16384 links, 128 handshakes pending), at the starting help limits and Amp's dial cap of 6, so 4 yielding
dials. Askers and the other hosts have a desktop's settings. Each cell is 5 seeds; an asker looks up once a minute
toward a live host's record or toward a PeerId with none. The bars, set before the runs:

- known askers keep the record bar under any flood of strangers (T1);
- a flood from one network leaves honest strangers of other networks within 1 % (T2);
- the honest mix (40 askers, 5 % of lookups with no record) meets the record bar pooled.

"Pooled" counts records found and lookups with no record answered `NotFound` together: a lookup toward a PeerId with
no record has no record to find, and `NotFound` is its honest answer.

The honest mix, 40 askers, over each order, warm and cold, and none, a quarter and half of the hosts gone:

| Lookups with no record | Records found | Pooled | Pooled, none gone |
|------------------------|---------------|--------|-------------------|
| 5 % | 100 % in every cell | 99.7–100 % | 100 % |
| 25 % | 100 % in every cell | 93.3–99.7 % | 97.7–99.7 % |

Every miss is a lookup with no record whose helper did not walk: every ask of its walk met the dial cap here. The
worst asker looks up only PeerIds with no record (none gone, warm, `InTurn`):

| Askers | 5 | 10 | 20 | 30 | 40 |
|--------|---|----|----|----|----|
| Answered `NotFound` | 97.8 % | 94.6 % | 82.7 % | 68.1 % | 56.1 % |

At this preset the link table never binds: a helper holds at most 215 of its 16384 links in any cell, and of the asks
refused here 86–100 % meet the yielding dial cap, the rest the pace to one network (§ 6), none the table. At a dial
cap of 12 or 24 (the yielding headroom kept at 2), 20 and 40 such askers are answered `NotFound` every time, p95 3.2 s.
Whether a serving node runs more dials is not decided: this lab does not measure what 10 or 22 handshakes at once
cost a node.

The flood: 40 known askers and 10 honest strangers, each looking up a record once a minute, beside strangers that look
up only PeerIds with no record at the asker limit (one each 10 s), from many networks or all from one /24. Records
found by the honest strangers:

| Flooders | 10 | 20 | 40 | 80 |
|----------|----|----|----|----|
| from one /24, with `network_per_minute` (§ 8.3) | 100 % | 100 % | 100 % | 100 % |
| from one /24, the in-flight limit alone | 100 % | 100 % | 100 % | 94–96 % |
| from many networks | 100 % | 99–100 % | 87–88 % | 78–83 % |

The in-flight limit alone is `network_per_minute` at 90, the strangers' minute (`LAB_NETWORK_PER_MINUTE=90`); its cell
at 80 is two runs of the five seeds, whose hosts' PeerIds are fresh in each run. Known askers find every lookup but one:
at 40 flooders from many networks with `network_per_minute` set, 395 of 396. T1 is met, and T2 is met with the network's
minute limit set: with the in-flight limit alone, at 80 from one /24 the network's walks take the strangers' minute and
the misses are `rate_limited` by the strangers' pool. A flood from many networks is a limit of step 1: it meets the
strangers' pool (90 walks a minute, 6 in flight), which every honest stranger shares, and honest strangers' misses pass
1 % between 20 and 40 flooders whatever the dial cap (85 % found at 80 with a dial cap of 12 or 24). What bounds it is
that pool; the step that prices help answers it.

Askers behind one carrier: one stranger on its own /24 looks up records directly and relays N strangers, whose only
links to the helpers are nested over circuits through it, beside the flood case's known askers and honest strangers.
A helper counts each of them under the carrier's network (`NetworkOfLink`, sampled each 500 ms), apart from 0–4
samples a cell taken as a carried link goes, under the unknown network (§ 8.3). Looking up records once a minute, the
nested askers find 100 % at N = 10, 20, 40 and 80 (one miss in 197 at 20), p95 1.4 s at most, the carrier its own
100 %, everyone else 100 %. Looking up only PeerIds with no record at the asker limit, they are refused by the network
limit (3303–3455 refusals a run at 80) and nobody else misses; the carrier finds its own 100 %, 9 of 10 at 80 with the
network's minute limit, since it shares its network with them. Beside that cell: the carrier's relay refuses more of
their circuits in the lab than in real time (16 new targets a minute per dialer), since its minute runs on the real
clock and the lab's virtual minutes outrun it.

One helper of three bad, lookups toward records, warm:

| The bad helper | Found | p95 |
|----------------|-------|-----|
| gone (its dial unanswered) | 100 % | up to 8.6 s |
| answers each walk `unfinished` at the deadline | 100 % | 17.5 s |
| answers at once with no record and `walked: true` | 69.5 % (`ByTarget`), 74.8 % (`InTurn`) | 1 s |

A helper that answers a false `NotFound` is a limit of step 1: a `NotFound` with `walked: true` ends the lookup
(§ 8.4), and the asker cannot tell it from an honest one. What bounds it is the consumer's own choice of helpers (D6),
and under `ByTarget` the move after a miss, which keeps such a helper to one lookup in three for a target.

**Tried and not taken.** The cells at Amp's defaults (48 links) measure a helper at a device's table, which no step-1
helper runs: the table binds there (36–53 % of the asks refused here at 20 and 40 askers), the honest mix pools
95.5–100 % at 5 % with no record and 77.2–91.8 % at 25 %, and known askers keep the record bar up to 20 flooders and
find 62–89 % at 80. At that size:

- A table of 96 or 192 links: 192 meets T1 in every cell, 96 up to 40 flooders. It is the host's setting, not taken
  as a fix.
- A helped walk's links let go 1 s after its last ask (a stand-in in the lab; neither Amp nor the DHT has the setting):
  worse in 10 of 12 cells, since every redial meets the pace and the dial cap.

A helped walk asking its peers refused here again within its deadline (each 250 ms, up to α a turn), as built
beside asking again, all lookups with no record, none gone, warm, at 48 links:

| Askers | Build | Answered `NotFound` | p95 | Timeouts | `rate_limited` | Answered at the deadline |
|--------|-------|---------------------|-----|----------|----------------|--------------------------|
| 5 a minute | as built | 89–100 % | 4.2–9.1 s | 0 | 0 | 0 |
| 5 a minute | asking again | 100 % | 4.0–11.5 s | 0 | 0 | 0 |
| 10 a minute | as built | 79–100 % | 6.3–6.9 s | 0 | 0 | 0 |
| 10 a minute | asking again | 87–100 % | 6.1–24 s | 0–2 | 0 | 0–12 |
| 20 a minute | as built | 49–79 % | 6.3–7.2 s | 0 | 0 | 0 |
| 20 a minute | asking again | 16–75 % | 24 s | 8–20 | 0–3 | 44–119 |
| 40 a minute | as built | 12–18 % | 5.6–6.7 s | 0 | 0–1 | 0 |
| 40 a minute | asking again | 4–13 % | 24 s | 28–32 | 26–34 | 180–202 |

Asking again turns a walk that did not walk, after which the asker goes to the next helper at once, into one that
holds its slot for the whole 8 s. The dial room is the same 4 yielding dials, so at 20 walks a minute and more the peers
refused here get no room within the deadline either: helpers answer at it, askers ask again, meet `rate_limited`, and
end on their own 24 s. The limit that binds is the helper's dial room, not the rule that skips an ask refused here.

### 8.9 Left for later

- **Yielding nested dials.** A helped walk starts no nested dial (§ 8.2). In step 1 every host taking part
  publishes an address, so walks lose little. Once hosts without an address take part, walks must reach them over
  carriers, and those dials must be yielding work too: an Amp minor, a nested dial marked yielding.

- **Table persistence:** the table is in memory (§ 4.2) and rebuilt at each start; a host saving its contacts and
  seeding from them.
- **The eclipse lab:** n honest and m hostile hosts, to measure how many it takes to hide a record from a helped
  lookup (§ 6).
- **Where pricing hooks go:** `help_priority` is where a consumer's admission sits today; a later hook may admit or
  refuse an asker with a code and a retry, and be told each walk's cost (asks, bytes, time). Nothing on the wire
  carries a price.
- **Every host findable, or taking part.** Step 1 does neither and closes neither. A host's own record with relays
  only is v3 (§ 8.5). Still to design: who publishes for a host that is often away (itself while up, or a host it
  trusts, which needs a rule for a record its sender did not sign, since `store` takes the sender's own record
  only), churn (relays that change as it moves, a TTL fitting how often it can publish), battery and the
  background (nothing pauses publishing today, § 4.5), and dialling a host on relays alone for DHT asks (no table
  entry without an address, § 4.2), with limits sized for many more hosts taking part.
