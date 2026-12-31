#pragma once

#include "common/Error.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

enum class ReachabilityStatus {
  Unknown,
  Checking,
  Reachable,
  OutboundOnly,
  Blocked,
};

/** The router protocol that holds this host's mapping (projects/home-reach HR001). */
enum class RouterMappingProtocol {
  None,
  Pcp,
  NatPmp,
  Upnp,
};

/** What the router said to this climb's mapping request (HR001's mapped rung); `tried` false when mapping is off. */
struct RouterMappingSignals {
  bool tried = false;
  /** The protocol holding the mapping; None when no router mapped. */
  RouterMappingProtocol protocol = RouterMappingProtocol::None;
  /** A router answered and refused (its error, not silence). */
  bool refused = false;
  /** The router's external IPv4 address, when it told (also on a refusal): private or 100.64.0.0/10 says why. */
  std::string external_ip;
  /** The mapped external port (IPv4); 0 when none. */
  int external_port = 0;
  /** The global IPv6 address a firewall pinhole opened, and its port; empty when none. */
  std::string pinhole_ip;
  int pinhole_port = 0;
  /** Lifetimes the router granted (s); the climb renews before half of the shorter. 0 when none. */
  uint32_t lifetime_s = 0;
  std::string error;
};

/** The rung a serving host's last climb held (HR001). */
enum class ReachPath {
  Unknown,
  Direct,
  Mapped,
  Relayed,
  Unreachable,
};

/** Why no rung above the verdict's path held (HR003). */
enum class ReachReason {
  None,
  /** No router answered PCP, NAT-PMP or UPnP. */
  NoRouterProtocol,
  /** A router answered and refused the mapping. */
  MappingRefused,
  /** The router's external address is private, or its mapping holds and the dial-back to it fails. */
  DoubleNat,
  /** The router's external address is in 100.64.0.0/10. */
  CarrierNat,
  /** No reachable node admitted this host's reservation. */
  NoPublicNode,
  /** No node answered the probe. */
  ProbeUnanswered,
  /**
   * No router mapping held, and the seed got in only at the endpoint the host already talks to it from (HR008): any
   * port-keeping NAT lets it in there, so a port forward made by hand, or a full-cone NAT, cannot be told from the NAT's
   * own state. For the owner: if a port was forwarded by hand, configure that address
   * (MeshHostConfig::advertise_multiaddrs), which is trusted.
   */
  ForwardUnverified,
  /**
   * No helper to probe from, no configured address, and no unasked inbound link seen in the period (v14.6.0): nothing
   * to judge reach by. Not unreachable — nobody checked.
   */
  NoInboundSeen,
};

/** What a verdict rests on (v14.6.0). Every verdict has one. */
enum class ReachBasis {
  /** Nothing to judge by: Unknown (before the first climb, while checking, or with no helper and no address). */
  None,
  /** A helper's dial-back decided it: direct and mapped when it passed; unreachable and relayed when it did not. */
  Probed,
  /** The operator configured a public address and no helper checked it: direct, the operator's word. */
  Configured,
  /** An outsider opened a direct link unasked in the period: direct, with no probe. */
  Seen,
};

/**
 * One climb's verdict (HR003): the path, the public address dialled back (direct, mapped), the relays holding a
 * reservation (relayed) and, short of direct, the reason. The host turns it into its owner's words.
 */
struct ReachVerdict {
  ReachPath path = ReachPath::Unknown;
  std::string address;
  std::vector<std::string> relays;
  ReachReason reason = ReachReason::None;
  /** What it rests on (v14.6.0). */
  ReachBasis basis = ReachBasis::None;
  /**
   * Unix ms of the last evidence from outside that the host is reached at `address`: a dial-back that passed, or an
   * outsider's unasked inbound link. 0 when there is none — never the climb's time (that is measured_at). Set for
   * direct and mapped; 0 for every other path.
   */
  int64_t evidence_at_ms = 0;
};

struct ReachabilitySignals {
  bool listen_is_wildcard = false;
  bool has_private_listen_ip = false;
  bool has_public_listen_ip = false;
  bool has_global_ipv6 = false;
  bool seed_dial_ok = false;
  bool dial_back_ok = false;
  bool upnp_mapped = false;
  std::string upnp_external_ip;
  int upnp_external_port = 0;
  std::string dial_back_dialed;
  /** Seed-observed reflexive Amp multiaddr for this client; may be set when dial_back_ok is false. */
  std::string dial_back_observed;
  std::string seed_dial_error;
  std::string dial_back_error;
  /** The router mapping (HR001). The `upnp_*` fields above stay for a UPnP mapping alone; read this. */
  RouterMappingSignals mapping;
  /** The dial-back succeeded to a mapped address or through a pinhole (the mapped rung), not to the host's own. */
  bool dial_back_via_mapping = false;
  /** A dial-back reached the endpoint the seed observes, which proves nothing (HR008): see ForwardUnverified. */
  bool dial_back_unproven = false;
};

struct ReachabilitySnapshot {
  ReachabilityStatus status = ReachabilityStatus::Unknown;
  ReachabilitySignals signals;
  /** The climb's verdict (HR003); Unknown while checking or before the first climb. */
  ReachVerdict verdict;
  std::chrono::steady_clock::time_point measured_at{};
  /**
   * A router mapping nobody verified (a climb with no helper, v14.6.0): the mapped address, for the host to offer
   * the people it serves as a hint to try among others. Never in the verdict, and never advertised (HR002: only
   * what was verified). Empty otherwise.
   */
  std::string unverified_mapping;
};

/** Machine-readable status id for i18n / ops (`reachable`, `outbound_only`, …). */
const char* ReachabilityStatusKey(ReachabilityStatus status);

/** Guided help sheet id (`outbound_only`, `blocked`, `reachable`, empty). */
const char* ReachabilityHelpKey(ReachabilityStatus status);

ReachabilityStatus ClassifyReachability(const ReachabilitySignals& signals);

/** The verdict for a climb's signals (HR003): direct, mapped, or short of both Unreachable and why. */
ReachVerdict ClassifyReachVerdict(const ReachabilitySignals& signals);

/** The relayed rung (HR004): the relays holding this host's reservations now, and whether a park round has ended. */
struct RelayParkSignals {
  std::vector<std::string> relays;
  bool tried = false;
  bool operator==(const RelayParkSignals&) const = default;
};

/**
 * The climb's verdict with the relayed rung on top (HR001, HR003). Short of direct and mapped, a host parked on a
 * relay is Relayed: its relays (at most kMaxNamedRelays, in the park's order), and the reason no rung above held. A
 * host whose park found none stays Unreachable, `no_public_node`, unless no node answered its probe at all. Direct,
 * mapped and a climb still under way are left as they are.
 */
ReachVerdict WithRelayedRung(ReachVerdict climbed, const RelayParkSignals& park);

/** `direct`, `mapped`, `relayed`, `unreachable`; `unknown`. */
const char* ReachPathKey(ReachPath path);
/**
 * `no_router_protocol`, `mapping_refused`, `double_nat`, `carrier_nat`, `no_public_node`, `probe_unanswered`,
 * `forward_unverified`; empty.
 */
const char* ReachReasonKey(ReachReason reason);
/** `pcp`, `nat_pmp`, `upnp`; empty. */
const char* RouterMappingProtocolKey(RouterMappingProtocol protocol);

/** True for 100.64.0.0/10, a carrier NAT's shared space (RFC 6598). */
bool IsCarrierNatIpv4(const std::string& dotted_quad);

bool IsPrivateIpv4(const std::string& dotted_quad);
bool IsPublicIpv4(const std::string& dotted_quad);
bool IsGlobalIpv6(const std::string& addr);

/**
 * True for IPs that are private but typically undialable from LAN peers
 * (libvirt virbr default 192.168.122.0/24). Used to filter call/mDNS advertise.
 */
bool IsLikelyUndialableLanIpv4(const std::string& dotted_quad);

/** True for virtual NIC names (virbr*, docker*, veth*, …) that should not be advertised. */
bool IsVirtualLanIfaceName(const std::string& ifname);

/** Extract `/ip4/<addr>` or `/ip6/<addr>` host portion from a multiaddr prefix. */
std::string IpHostFromMultiaddrPrefix(const std::string& multiaddr);

/**
 * Build Amp dial-back probe targets: global IPv6, public IPv4 + UPnP external + bound listen.
 * Preference: global `/ip6` before public `/ip4` before private listen.
 * `advertised_multiaddrs` (configured public ADP addrs): only public IPv4 / global IPv6 entries are used;
 * wildcard, loopback and private entries are ignored.
 */
std::vector<std::string> BuildAmpReachabilityProbeTargets(const std::string& amp_listen_multiaddr,
                                                          const std::string& local_peer_id,
                                                          const std::string& upnp_external_ip,
                                                          const std::vector<std::string>& advertised_multiaddrs = {});

/** The configured addresses that are public (public IPv4, global IPv6, ADP with a port), each naming `local_peer_id`. */
std::vector<std::string> ConfiguredPublicAddresses(const std::vector<std::string>& advertised_multiaddrs,
                                                   const std::string& local_peer_id);

/** Unix ms now (a verdict's evidence time). */
int64_t ReachWallMsNow();

/** `basis`'s key for ops and the host's words: `none`, `probed`, `configured`, `seen`. */
const char* ReachBasisKey(ReachBasis basis);

/**
 * Whether a dial-back that succeeded proves inbound reach (HR001, HR002). Not when it went to exactly the endpoint the
 * seed already sees this host at: the host's own NAT or firewall lets the seed's packets in on that endpoint, as the
 * replies of the conversation they already hold, mapped or not. Trusted: a host with a public IPv4 address on its own
 * interfaces (no NAT in front), and an address the operator configured (`configured`, multiaddrs).
 */
bool DialBackProvesReach(const ReachabilitySignals& signals, bool host_has_public_ipv4,
                         const std::vector<std::string>& configured);

/**
 * Dial-back targets for a router mapping (HR002): the mapped public IPv4 address and port, and the pinholed global
 * IPv6 address. A private or carrier-NAT external address gives none: nobody outside could dial it.
 */
std::vector<std::string> BuildMappedProbeTargets(const RouterMappingSignals& mapping, const std::string& local_peer_id);

/**
 * Retry target from the seed's observed endpoint: observed public host + our listen UDP port.
 * Empty when the observed host is not public or the listen multiaddr has no port.
 */
std::string BuildObservedHostProbeTarget(const std::string& observed_multiaddr, const std::string& amp_listen_multiaddr,
                                         const std::string& local_peer_id);

/** UDP port from `/udp/<n>` in a multiaddr, if present. */
std::optional<int> UdpPortFromMultiaddr(const std::string& multiaddr);

/**
 * An ADP listen address at another port: the same host (IPv4, IPv6, or a wildcard of either) and PeerId, `port` in
 * place of its own. Nothing for port 0, or an address that is not ADP or names a hostname.
 */
std::optional<std::string> AdpListenAtPort(const std::string& listen_multiaddr, uint16_t port);

/** True when listen IP is public — a seed on a public address skips UPnP. */
bool ShouldSkipUpnpForListen(const std::string& bound_listen_multiaddr);

/**
 * LAN private IPv4 ADP multiaddrs for Amp PreferLocal / invite advertise. Expands a (possibly wildcard) Amp listen MA
 * across dialable LAN interface IPs. If no LAN IPs, returns the input multiaddr when it already has a concrete host.
 */
std::vector<std::string> BuildAmpLanAdvertisedAddrs(const std::string& amp_listen_multiaddr,
                                                    const std::string& local_peer_id);

/**
 * Global (non-link-local, non-ULA) `/ip6/.../adp/...` ADP multiaddrs for the Amp UDP port.
 * Uses `hosts` when provided; otherwise enumerates via `GlobalIpv6Addresses()`.
 */
std::vector<std::string> BuildAmpGlobalIpv6AdvertisedAddrs(const std::string& amp_listen_multiaddr,
                                                           const std::string& local_peer_id,
                                                           const std::vector<std::string>& hosts = {});

/** Dialable LAN IPv4 host strings (same filters as call-scoped advertise). */
std::vector<std::string> EnumerateDialableLanIpv4Hosts();

/**
 * Stable dial/advertise preference (H002): global `/ip6` > public `/ip4` > private `/ip4` >
 * other. First entry is PreferredMultiaddr ingest order.
 */
std::vector<std::string> RankAmpDialMultiaddrs(std::vector<std::string> multiaddrs);

/** What the local host can actually dial; feeds RankAmpDialMultiaddrs(multiaddrs, ctx). */
struct AmpDialLocalContext {
  std::vector<std::string> lan_ipv4_hosts; // dialable local LAN IPv4 hosts (same filters as advertise)
  bool has_global_ipv6 = false;            // false → Amp socket is v4-only; /ip6 peers are unsendable
};

/** Snapshot of the local interfaces for AmpDialLocalContext. */
AmpDialLocalContext CollectAmpDialLocalContext();

/** A private IPv4 address on one of this host's /24s (`ctx`): a peer on its own LAN, reached with no NAT between. */
bool OnOurLan(const std::string& multiaddr, const AmpDialLocalContext& ctx);

/**
 * RankAmpDialMultiaddrs with local knowledge: a private IPv4 on one of our /24s ranks first
 * (same-LAN call), and /ip6 is demoted below IPv4 when we have no global IPv6 to send from.
 * Ties fall back to AmpDialMultiaddrRank.
 */
std::vector<std::string> RankAmpDialMultiaddrs(std::vector<std::string> multiaddrs, const AmpDialLocalContext& ctx);

/** Rank key for tests (lower is preferred). */
int AmpDialMultiaddrRank(const std::string& multiaddr);

} // namespace pp::mesh
