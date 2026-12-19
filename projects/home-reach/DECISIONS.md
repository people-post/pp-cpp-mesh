# Home reach — decisions

Accepted (Hongwei, 2026-12-15) for pp-specs first-loop FL008. The design is in [README.md](README.md).

---

## HR001 — A serving host climbs direct, mapped, relayed

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** A serving host tries, in order: its own address dialled back from outside; a router mapping (PCP, NAT-PMP,
UPnP-IGD), or for a global IPv6 address a firewall pinhole (PCP, UPnP-IGDv2); reservations on reachable nodes. It climbs at start, on each network change and every 30 min, and keeps the
lower rung until a higher one is verified.  
**Rationale:** Most homes are behind a router. Some routers map ports, and some homes can't be mapped at all (double NAT,
carrier NAT). A relayed path covers the rest, and a punch takes most of its traffic direct.  
**Alternatives:** Mapping only (fails behind carrier NAT and on routers with mapping off). Relayed only (puts every
home's traffic on public nodes that a mapping would have spared).

---

## HR002 — A mapped address is advertised only after a dial-back to it

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** A router's mapping is a claim, not reach: the mesh dials back to the mapped address before it enters
`AdvertisedAddresses`, and drops it when a renewal fails or the dial-back stops answering.  
**Rationale:** A router behind another NAT maps a private address, and some routers accept a mapping they don't honour.
An advertised address that nobody can reach costs every dialer a timeout.  
**Alternatives:** Trust the router's answer (today's UPnP path: the advertised address can be unreachable).

---

## HR003 — One verdict with a reason

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** Each climb ends in one verdict (path `direct`, `mapped`, `relayed` or `unreachable`, with its address,
relays and, short of direct, a reason), given to the host as an event and in a snapshot.  
**Rationale:** FL008: the owner is told plainly when the node can't be reached, and why. The mesh knows the why; the
host writes the words.  
**Alternatives:** The current three statuses alone (they don't say why, or what would help).

---

## HR004 — Any reachable node that admits the host can hold its reservation

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** A host parks on two reachable nodes from the directory that admit it under their strangers rule (MB005),
or on nodes its owner names. The host gives the default list (its seeds, say). When one goes, it parks on
another.  
**Rationale:** FL008: a public node used for reach is a default, not a dependency.  
**Alternatives:** Fixed org relays (a dependency). One relay (a single point of failure for a home's reach).

---

## HR005 — Rows and DHT records name the relays

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** A relayed host's directory row and own DHT record carry the PeerIds of the relays holding its
reservations, in a new optional field. The field is one type in pp-cpp-mesh-types, so anything else that hands out a
host's addresses (a link, another directory) can carry it too. A dialer tries, in order: the addresses it was given,
the named relays by the host's PeerId (then a punch through the relay), and once those fail, a lookup of the PeerId for
a fresh record (a home's address changes when its router restarts).  
**Rationale:** Today only a call's accept says where a host is parked (H013). A home node must be found by PeerId alone,
from a row or record.  
**Alternatives:** A circuit multiaddr in the address list (hosts on released versions would read it as an address
and fail to dial it).

---

## HR006 — Router protocols on desktop and server builds

**Status:** Accepted (Hongwei, 2026-12-15)  
**Decision:** The mesh builds PCP and NAT-PMP (its own client, IPv6 pinholes included) and UPnP-IGD (vendored
miniupnpc, IGDv2 pinholes included) for desktop and server platforms; a host turns mapping on. Android and iOS build none of them.  
**Rationale:** Home nodes run on desktops and small servers. A phone moves between networks and is not a home node.  
**Alternatives:** Vendor libnatpmp (NAT-PMP only, no PCP).

---

## HR007 — Hosts on released versions reach a relayed-only home node only through their own relay walk

**Status:** Accepted (Hongwei, 2026-12-15; a stated limit, accepted by name)  
**Decision:** The relay names (HR005) are new, and released versions ignore them. A released dialer tries the home
node's row addresses (none, for a relayed-only home node: it advertises only addresses verified from outside), then its
own circuit walk: its seeds, its Connected relays and the circuit relays it knows from directory and DHT. It reaches
the home node when the node is parked on one of those (the default relays, if they are the same seeds). Otherwise it
gets the coded reach failure (unreachable) once its circuit budget ends, about 14 s: a clean failure, never a hang.
Direct and mapped home nodes are reached as today.  
**Rationale:** Wire compatibility holds (no released message changes), and the first loop's people run new versions
(pp-specs first-loop FL007).  
**Alternatives:** Put the relay into the address list (released versions would read it as an address and fail to dial
it). Delay relayed reach until released versions age out (leaves most homes unreachable now).

---

## HR008 — A dial-back through the host's own NAT is no proof

**Status:** Accepted (Hongwei, 2026-12-16)  
**Decision:** The seed dials back from the socket the host already talks to, so a dial-back to exactly the endpoint the
seed observes passes the host's own NAT as a reply, reachable or not. For a host without a public IPv4 address on its
interfaces, such a dial-back proves nothing; the operator's configured addresses are still trusted. The mapped rung asks
the router for an external port other than that endpoint's, so its dial-back tests the mapping itself. Rows and records
(`AdvertisedAddresses`) carry no seed-observed endpoint: it only answers peers already in touch (HR007's "verified from
outside"); ch0 and the punch keep it.  
**Rationale:** The lab's home node behind a plain cone NAT, mapping nothing, was told `direct` and advertised its NAT's
address; a node outside could not reach it there. Released versions do the same: a serving host behind a NAT reports
reachable.  
**Cost:** Two kinds of host that were reachable are now told otherwise, and their rows lose that address:
- **A port forward made by hand,** with no address configured and a router that answers no mapping protocol. The host
  falls to relayed, and until the relayed rung is built (minor B) its row holds no outside address at all.
- **A full-cone NAT with its router protocols off,** which does answer at the observed endpoint.
For both, the remedy is the configured address (`MeshHostConfig::advertise_multiaddrs`), which is still trusted. The
verdict names the case: `forward_unverified` (no router mapping held, and the seed got in only where the host already
talks to it). The true fix for both is the other-socket dial-back below. A release of minor A without minor B
needs a note for operators with a hand-made forward: set the address.  
**Alternatives:** The seed dials back from another socket or another node (a true outside view, also for a stateful
firewall in front of a host's own address; a server change on every seed, later if needed; it only widens `direct`).
Keep trusting the dial-back (the verdict and the rows would be wrong for most homes).  
**Update (2026-12-19, v14.4.0):** the seed's dial-back had never dialed: the asker's link to the seed answered every
target. Each probe now dials from a node of its own (another socket, the same address). A pass at the endpoint the seed
observes stays no proof (a NAT that filters by address alone lets the other socket in there). The remaining case, a
host with a public IPv4 address on its interface behind a firewall that filters by address alone, is accepted; a
dial-back from another node is the fix if a real node shows it. The public-address exemption is IPv4 only; if it ever
covers IPv6 or widens, that verdict needs a probe from another address first.

