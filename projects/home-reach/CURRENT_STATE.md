# Home reach: current state

**Built (minor A, pp-cpp-mesh v14.1.0):**

- **The mapped rung (HR001, HR006):** `RouterPortMapper` tries PCP, then NAT-PMP when the router answers PCP in
  NAT-PMP's version, then UPnP-IGD. For a global IPv6 address it asks for a pinhole instead (PCP, then UPnP-IGDv2). It
  renews with the same nonce on each climb, drops a mapping when the router changes, and deletes it on `Stop`. Gateway
  discovery covers Linux, macOS and Windows. Desktop and server builds only; UPnP-IGD is built there by default
  (`PP_MESH_WITH_UPNP`). A host turns it on with `MeshHostConfig::router_mapping` (`try_upnp_first` is the old name).
- **The climb (HR001, HR002):** a dial-back to the host's own addresses first (direct). Short of that, a mapping and a
  dial-back to the mapped address (mapped). Only a verified mapped address is advertised. A serving host
  (`start_reachability_probe`) climbs every 30 min, sooner to renew before half the granted lifetime, and on network
  changes.
- **The verdict (HR003):** `ReachabilitySnapshot::verdict` holds the path, the address and, short of direct, the reason
  (`ReachPathKey`, `ReachReasonKey`). It is also in `ReachabilityOpsStatusJson`.
- **Dial-back proof (HR008):** a dial-back to the endpoint the seed already sees is no proof for a host behind a NAT,
  and rows carry no seed-observed endpoint. Such a host, with no mapping held, gets `forward_unverified`: a hand-made
  forward is trusted once its address is configured.
- **Lab:** `tools/lab` M1–M6 on Amp's netlab mapping (miniupnpd). Mapped by PCP and by UPnP, reached from outside, and
  deleted on stop; double NAT, carrier NAT, no router protocol; a hand-made forward without and with its address.
- **Release note owed (HR008's cost):** minor A without minor B takes the outside address from hosts with a hand-made
  forward and no configured address; a release carrying it tells their operators to set the address.

**Built (minor B, pp-cpp-mesh v14.2.0, with pp-cpp-mesh-types v2.6.0):**

- **The relayed rung (HR004):** a serving host whose climb found neither direct nor mapped parks on the reachable
  nodes its hop policy offers (`CircuitRendezvousCoordinator::ReserveOnBootstrapSeeds`: two live), again every 10 s
  to renew each 30 s lease (`kParkReserveHoldMs`). Its verdict is then `relayed` with the relays and the reason no rung above held
  (`WithRelayedRung`, `ReachabilityEngine::SetRelayPark`). If no node will hold it after a park round, the verdict is
  `unreachable`, `no_public_node`. A climb under way keeps the last verdict, so the relays stay named meanwhile.
- **Naming the relays (HR005):** `MeshHost::AdvertisedRelays`. The host's own directory row carries them in the
  endpoint's `relays` (mesh-types `DirectoryEndpoint::relays`). Its DHT record carries them in the signed `0x0001`
  entry and publishes again when they change (docs/DHT.md § 4.5, § 4.5b). A relayed host publishes even while its
  status is Blocked. Rows, the directory cache and DHT reads keep the relays a node names
  (`MeshDirectoryNode::relays`).
- **Dialers (HR005):** `MeshConnectivity::RegisterPeerRelays` keeps what a peer names (rows, links, a DHT lookup). A
  mesh port's open tries the peer's addresses, then the relays it names, as a circuit by PeerId, even when they are
  not on the dialer's own surface. When those fail it looks the PeerId up once, then tries again.
- **Released dialers (HR007):** they read a row with `relays` (the field is ignored) and a record with the entry (an
  unknown non-critical entry, kept and signed). They reach a relayed host by their own circuit walk over their seeds.
- **Lab:** M3–M5 now end relayed on the seed; M7 (a dialer knowing only the named relays), M8 (`no_public_node`), M9
  (a v14.1.1 lab node and a new one both reach a relayed home).

**Fixed (pp-cpp-mesh v14.4.0): the dial-back really dials.**

- The seed's dial-back never left the seed. The asker is linked to it already, and Amp's `EnsureAssociation` answered
  every target from that link. So every serving host behind a NAT was told `direct` at an address no one could dial
  (seen in a node lab: a host behind a symmetric NAT, dialed :4001 while its NAT gave the seed's flow another port).
  The mapped rung's check was empty the same way.
- Each probe now dials from a node of its own (`DialBackServer`, `MakeOsDialBackProbeNode`). It has its own UDP socket
  on an ephemeral port and a throwaway identity, runs on the seed's IO lane, and goes when the probe ends. It is HR008's
  "another socket", the same address. The asker sees a stranger's brief inbound link: no reuse, and no dual-dial
  election with its link to the seed. The answer says so (`"from": "other_socket"`, `DialBackProbeResult::
  from_other_socket`). No wire change; only seeds need it.
- The probe dials its targets at once, and the cap takes the address families in turn. A home host lists its global
  IPv6 addresses first, and has four or more of them on a phone or a desktop. One after another, their timeouts used
  the client's whole wait; four of them left no room for the IPv4 address.
- The verdict rule is unchanged (`DialBackProvesReach`). A host behind a NAT that filters by port (Linux, most home
  routers) now fails the dial-back outright: `no_router_protocol`, where it said `forward_unverified` before. A NAT
  that filters by address alone lets the other socket in at the seed flow's endpoint; that pass is still no proof
  (lab M10).
- The lab node gives its mesh threads of its own (`work`, `blocking`), as a product does. With none, the climb's UPnP
  discovery ran on its IO lane for seconds: the seed dropped the home's first link as silent, and M7's circuit always
  ran over a second one. With the dial-back's longer wait the stall came later, inside the circuit's handshake.

**Fixed (pp-cpp-mesh v14.4.1): a direct host stops parking.** A serving host judged `direct` or `mapped` still
reserved on a seed each time its link to that seed came back (about once a minute on a real home node): the
rendezvous coordinator's re-park on reconnect did not ask whether the host needs relays, though its own park
(`KeepHomeParkedOnLane`) did. Now a host that climbs reach re-parks on a reconnect only before its first verdict
and while it is `unreachable` or `relayed` (`CircuitRendezvousDeps::wants_park`, set by `MeshConnectivity`); a host
that does not climb (parking is its owner's, around calls) re-parks as before. Before the first verdict the reservation
also keeps alive the seed link the climb asks through: gated from the start, the seed dropped the idle link after 5 s,
the first round lost the seed's view of the host's port, and the router was asked for that very port (lab M1, M2
failed). The climb leaning on someone else's reservation for a live seed link is noted under "Not yet". Test: `ParkTest.AReconnectReParksOnlyAHostThatWantsParking`.

**Built (pp-cpp-mesh v14.6.0, pp-specs node-services NS018): named parties only.**

- **No query peers unless named:** `derive_query_peers_when_empty` beside `query_peer_keys` (DHT and directory). A
  non-empty list is always exactly that list; the flag only says what an empty one means — the mesh's own (default),
  or none.
- **A climb with no helper (no configured seed):** it still maps the router when the host maps, and judges by what is
  configured. A configured public address: `direct`, basis `configured`. None: `unknown`, reason `no_inbound_seen` —
  nobody checked, so neither `unreachable` nor Blocked. A mapping nobody verified is only a hint
  (`ReachabilitySnapshot::unverified_mapping`): never the verdict's address, never advertised (HR002); the host may hand
  it to the people it serves.
- **What a verdict rests on:** `ReachVerdict::basis` — `none` (unknown), `probed` (a helper's dial-back: direct,
  mapped, unreachable, relayed), `configured`, `seen` — and `evidence_at_ms`, Unix ms of the last evidence from
  outside for the verdict's address (a dial-back that passed, or an unasked inbound link), 0 when there is none, never
  the climb's time (`measured_at`). Both in `ReachabilityOpsStatusJson` (`basis`, `evidence_at_ms`,
  `unverified_mapping`).
- **Reach from links seen:** an outsider's unasked direct link is evidence of reach with no probe. Amp (v9.12.0) marks
  an inbound link whose first datagram came from an endpoint this host's socket had sent nothing to in 10 minutes
  (`LinkEvent::unasked`; a primer counts as sent, so a punch never is). The engine hears its runtime's links and takes
  one that is also direct over ADP (not relayed, not punched) from a public address, not a carrier's shared space
  (`ReachabilityEngine::IsUnaskedOutsideLink`). Within 30 min of one (`kSeenFresh`), a climb asks no helper: it maps
  when the host maps and says `direct`, basis `seen`, its evidence time the link's; a host not yet direct or mapped
  climbs at once. A configured `direct` carries the later of that and a dial-back that passed for its address. Needs
  pp-cpp-amp ≥ v9.12.0: built against an older Amp, the mesh stops with an `#error` saying so.
- **Who it talks to:** `MeshHost::Parties` / `PartiesJson` — each peer of the last 24 hours (counted by the hour,
  at most 1024 kept, the least recent out first): who opened each link, why this host asked it (the purpose of each
  channel it opened: `lookup`, `directory`, `reach_probe`, `punch`, `relay`, `media_relay`, or a product's protocol
  id), what the peer opened here, a count, the last time and whether it is a configured seed. Fed by Amp's link events
  and its channel-open listener (pp-cpp-amp v9.12.0).

**Not yet:**

- The climb asks the seed for a dial-back over a link nothing of its own keeps alive. The startup re-park reservation
  holds it today; without it the seed drops the idle link after 5 s, a round can lose the seed's view of the host's
  port, and the mapped rung then asks the router for that port and cannot test it. The climb should hold its seed
  link itself.

- A row from a directory outside the mesh carries `relays` once that directory stores and serves them, and a host
  that publishes its own row there names them once it sends `AdvertisedRelays`. Both are the consumers' changes.
- Known limits:
  - A host with a public IPv4 address on its own interface, behind a firewall that filters by address alone, is still
    taken at its word: the seed's other socket has the same address (HR008). Accepted (2026-12-19); a dial-back from
    another node, vouched for by the asked seed, is the fix if a real node shows the case. If that exemption ever
    covers IPv6 or widens, its verdict needs a probe from another address first: home routers' IPv6 firewalls may filter
    by address alone (RFC 6092).
  - IPv6 is the same when the host talks to the seed over IPv6 and has no pinhole.
  - Windows lists no global IPv6 addresses (`reachability_netif`), so it opens no pinhole.
  - The lab checks IPv4 mapping only; pinholes are checked against a fake PCP router in the unit tests.
