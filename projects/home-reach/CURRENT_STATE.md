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

**Not yet:**

- The relayed rung (HR004, HR005): parking, the `relays` field (mesh-types), dialers trying them, the PeerId lookup.
  `no_public_node` and `relays` stay empty until then. This is minor B, with the mixed-version lab that checks HR007.
- Known limits:
  - A host with a public IPv4 address behind a stateful firewall is still taken at its word (HR008).
  - IPv6 is the same when the host talks to the seed over IPv6 and has no pinhole.
  - Windows lists no global IPv6 addresses (`reachability_netif`), so it opens no pinhole.
  - The lab checks IPv4 mapping only; pinholes are checked against a fake PCP router in the unit tests.
