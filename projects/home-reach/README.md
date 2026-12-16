# Home reach

**Status:** Accepted (Hongwei, 2026-12-15; HR008 2026-12-16). Decisions: [DECISIONS.md](DECISIONS.md) HR001–HR008.
What is built: [CURRENT_STATE.md](CURRENT_STATE.md).  
**Scope:** the mesh's side of reachability for a serving host behind a home router: how it becomes reachable with nobody
configuring the router, and the verdict it gives its host when it cannot. What a host serves on each path, which public
nodes it uses by default and the words its owner reads are the host's.

Builds on [media-hop-reachability](../media-hop-reachability/README.md) (H002: in-stack addresses, punch, circuit) and
pp-specs mesh-node-boundary (MB005 relay admission, MB006 servers by role).

## Today

- **Probe.** `ReachabilityEngine` asks a seed to dial back and reports Reachable, OutboundOnly or Blocked. A host may
  ask for UPnP first.
- **Router mapping.** UPnP-IGD only, through vendored miniupnpc, behind `PP_MESH_WITH_UPNP` (off by default; never on
  Android or iOS). The 24 h lease is not renewed, and nothing releases it on stop. No NAT-PMP, no PCP.
- **Relayed reach.** A relay serves a dial for a PeerId it holds a reservation for, and a punch through the relay as
  introducer upgrades the link where the NATs allow it. But nothing tells a dialer which relay holds the reservation,
  except a call's accept (H013). Rows and DHT records carry no relay.

## The ladder (HR001)

At start, on each network change and every 30 min, a serving host climbs until a rung holds:

1. **Direct.** The dial-back probe from outside reaches the host's own address (a public IPv4, a global IPv6, or a
   forward its owner set up).
2. **Mapped.** The host asks the router to map its Amp UDP port: PCP, falling back to NAT-PMP on the same port (5351),
   then UPnP-IGD. For a global IPv6 address behind the router's firewall it asks for a pinhole instead (PCP, or
   UPnP-IGDv2's WANIPv6FirewallControl): on many homes the likeliest way in. It renews at half the lease and deletes
   the mapping or pinhole on stop. A mapped address joins `AdvertisedAddresses` only after a dial-back to it succeeds
   (HR002).
3. **Relayed.** The host keeps reservations on two reachable nodes that admit it (HR004). Its row and DHT record name
   them (HR005). A dialer that reads the names dials a relay by the host's PeerId, then upgrades to direct by a punch
   through the relay. When the addresses and relays it was given fail (a home's address changes when its router
   restarts), it looks the PeerId up once for a fresh record.
4. **Unreachable.** None held. The verdict says why (HR003).

A rung lower down keeps running while a higher one is checked again, so a router reboot or a lost mapping falls back
without a gap.

## The verdict (HR003)

Each climb ends in one verdict, given to the host as an event and in a snapshot:

| Field | Values |
| --- | --- |
| path | `direct`, `mapped`, `relayed`, `unreachable` |
| address | the public address dialled back (direct, mapped): the home's IP, now published, which the host may tell its owner |
| relays | PeerIds holding a reservation (relayed) |
| reason | why no rung above held: `no_router_protocol`, `mapping_refused`, `double_nat` (the router's external address is private, or the mapping holds but the dial-back fails), `carrier_nat` (external address in 100.64.0.0/10), `no_public_node` (none reachable admitted us), `probe_unanswered` (no node answered the probe), `forward_unverified` (no mapping held, and the seed got in only where the host already talks to it: a hand-made forward looks the same, so its owner configures the address; HR008) |

The host turns it into its owner's words.

## Wire

- Router mapping: no wire change.
- Relay names: a new optional field in the row and the DHT record. Hosts on released mesh versions read rows key by
  key and ignore it. They reach a direct or mapped home node as before; a relayed-only one only through their own
  relay walk (HR007).
- Reservation, bridge, punch upgrade: released protocols, unchanged.
- Checked before landing by a mixed-version lab (relayed host, released dialer and new dialer).

## Costs

| Item | Size |
| --- | --- |
| PCP client with NAT-PMP fallback, gateway discovery (Linux, macOS, Windows), IPv6 pinholes (PCP, IGDv2), renewal and release for all of them | one mesh minor; about 750 lines and tests |
| Verdict with reasons, the 30 min re-climb, the mapped address verified before it is advertised | same minor |
| Parking for serving hosts, the relay names (one type in mesh-types) in row and record, dialers trying them, a PeerId lookup after given addresses fail | one mesh minor |
| A lab scenario: a router namespace running miniupnpd (UPnP + NAT-PMP + PCP), a double NAT, a carrier NAT | the Amp lab's netlab, about a day |

**What a reservation costs the public node holding it:** one link kept hot (a keepalive every 10 s), the reservation
and its renewals, about 20 KB; a stress lab held 6k parked clients at about 5% of a core (2026-11-08). On top, the
traffic it bridges: every byte between a dialer and the home node until a punch takes them direct. Most home NAT pairs
punch; a symmetric or carrier NAT on both ends stays relayed, within the node's circuit limits
(`capacity.reservations`, `bridges`) and its strangers rule (MB005).

**Call media on the relayed path:** the mechanism carries it. A circuit bridge carries a whole link, call media
included, until a punch moves the link direct. Whether a home node lets calls run through a relay is the host's rule.

**Privacy:** direct and mapped publish the home's public IP, as a public node does. Relayed hides it until a punch, which
the host's address disclosure gate governs.

**Security:** a mapping opens the one UDP port the host already listens on, for a bounded lease, deleted on stop.

**Platforms:** router protocols on desktop and server builds only; a phone is not a home node.

**Containers:** a host in a container must use the host's network. On a bridged network its gateway is the bridge, not
the router: PCP and NAT-PMP reach the bridge, and UPnP's discovery (multicast) does not cross it, so the mapped rung
always ends in `no_router_protocol`. A published port (`-p`) is the host's own forward and does not change that.

## Settled with the host and Hongwei

- The default public nodes are the host's (its seeds), and its owner may name others.
- Call media on the relayed path is the host's rule.
- The released-version limit (HR007) is accepted.
- The relay names also go into the host's link contract, in pp-specs.
