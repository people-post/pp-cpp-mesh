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
  to renew each 15 s lease. Its verdict is then `relayed` with the relays and the reason no rung above held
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

**Not yet:**

- A row from a directory outside the mesh carries `relays` once that directory stores and serves them, and a host
  that publishes its own row there names them once it sends `AdvertisedRelays`. Both are the consumers' changes.
- Known limits:
  - A host with a public IPv4 address behind a stateful firewall is still taken at its word (HR008).
  - IPv6 is the same when the host talks to the seed over IPv6 and has no pinhole.
  - Windows lists no global IPv6 addresses (`reachability_netif`), so it opens no pinhole.
  - The lab checks IPv4 mapping only; pinholes are checked against a fake PCP router in the unit tests.
