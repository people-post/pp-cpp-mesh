#pragma once

#include "amp/link/AmpStack.h"
#include "common/Error.h"
#include "common/Lifetime.h"
#include "common/SerialExecutor.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/discovery/AmpDirectoryProtocol.h"
#include "mesh/host/DeviceTrafficPolicy.h"
#include "mesh/host/LocalNetworkChange.h"
#include "mesh/host/LocalNetworkGate.h"
#include "mesh/host/AmpLinkConfig.h"
#include "mesh/host/MeshHostViews.h"
#include "mesh/host/MeshIdentityConfig.h"
#include "mesh/host/MeshLinkEventLog.h"
#include "mesh/host/MeshParties.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/host/MeshBootstrap.h"
#include "mesh/host/MeshRegistration.h"
#include "amp/link/AmpDriver.h"
#include "amp/link/AmpGuest.h"
#include "mesh/host/UdpSocketProbe.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/reachability/ReachabilityEngine.h"
#include "mesh/reachability/dial_back/client/DialBackClient.h"
#include "mesh/reachability/dial_back/serve/DialBackServer.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/MeshExecutors.h"
#include "mesh/types/ServiceLoad.h"

#include <chrono>
#include <atomic>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
namespace pp::mesh {

// The mesh-internal chat port (mesh/host/ChatPeerLinks.h): the host holds one, its reach uses it.
class IChatPeerLinks;
struct MeshChatDeps;
struct MeshCircuitDeps;

/**
 * Amp-only mesh host: owns AmpStack + Amp L4 coordinators + reachability.
 *
 * Product soft migration uses Amp when coordinators are up; circuit NAT adopts bridged ChannelSessions via
 * AmpCircuitHopRegistry. Dial-back feeds an app's network status.
 */
struct MeshHostConfig {
  /** ML-DSA identity for Amp PeerId (device keys; historically shared with Libp2pHost). */
  MeshIdentityConfig host;
  /**
   * The services this node serves others (v12: one set, as Serving() reports it): the circuit relay, the media relay,
   * the DHT (taking part: answering lookups and storing records) and the directory twin. Any of them asks
   * for role ServingNode. A host builds the servers it serves (pp-specs mesh-node-boundary MB006, v13.12): the circuit
   * relay's server only when it serves it (at Start, or when SetCircuitRelayServeInbound first turns it on); the
   * dial-back server only on a ServingNode. The media relay's server is built on every host (it is also a device's own
   * in-call hop), and the punch server too (every host is a punch target, and contacts introduce each other; see
   * `punch_introducer`).
   */
  MeshServing services{};
  /**
   * Introduce linked peers to each other in a hole punch (the punch server's introducer role; v14.8). Off: this host
   * is a punch target only, for a host that carries no one else's traffic — a `connect` is refused as `target_unknown`,
   * so the initiator asks another introducer. Its target role is unchanged (SetAddressDisclosure still decides whom it
   * answers). Any role.
   */
  bool punch_introducer = true;
  /**
   * Deprecated (never read): a host pushes its relay terms (MeshHost::SetMediaRelayTerms). Kept while hosts' configs
   * still carry it; it goes in a later major.
   */
  MediaRelayBudgetConfig media_relay_budget{};
  /**
   * What the host is for: its preset limits (PresetFor). Said, never inferred (v12): a host serving any of `services`
   * must say ServingNode — Start refuses a Phone or Desktop that serves (an error naming the services); a product
   * sets Phone on a phone.
   */
  MeshRole role = MeshRole::Desktop;
  /**
   * Overrides of the role's preset limits (v12, MeshLimits: the link table, Amp's budgets, the lane's turn budget):
   * each field set replaces the role's value. The operator's and the product's config. The live paths' six timers left
   * MeshLimits at v16.0.0 (pp-cpp-mesh-types 3.0.0): a live session's owner holds them in its own options.
   */
  MeshLimits limits{};
  /**
   * What a node serving others takes on in its services: parked answerers (`reservations`), live bridges (`bridges`)
   * and group calls (`group_calls`); a device ignores it. Its `links` moved to `limits.max_links` (v12): Start refuses
   * a configuration that still sets it.
   */
  MeshCapacityConfig capacity{};
  /** Video levels the hosted media_relay carries per publisher. */
  MediaRelayVideoPolicy media_relay_video{};
  /** Whether the media relay carries data channels, and its repair window per seat (pp-specs traffic-classes TC009). */
  MediaRelayDataPolicy media_relay_data{};
  /**
   * Fire an Amp dial-back reachability probe after start (a serving node), and climb again every 30 min, sooner to
   * renew a router mapping before half its lifetime (projects/home-reach HR001).
   */
  bool start_reachability_probe = false;
  /** Old name of `router_mapping` (UPnP was the only protocol); either turns mapping on. Read `router_mapping`. */
  bool try_upnp_first = false;
  /**
   * Map the Amp port on the router when this host is not reached at its own address (HR001's mapped rung: PCP,
   * NAT-PMP, UPnP-IGD; an IPv6 pinhole), on every climb, and delete the mapping on Stop. Desktop and server builds;
   * Android and iOS have no router protocols (HR006). The mapped address is advertised once a dial-back reached it.
   */
  bool router_mapping = false;
  /** Optional probe-completion callback (worker thread). */
  std::function<void()> on_reachability_updated;
  /** Bootstrap peers for seed dial (ADP multiaddrs preferred for dial-back). */
  std::vector<std::string> bootstrap_peers;
  /** Public ADP multiaddrs this node advertises; used as dial-back probe targets (NAT/EIP hosts). */
  std::vector<std::string> advertise_multiaddrs;

  /**
   * Peer mesh on/off. When true, bind UDP + AmpStack (Amp is required). Requires `host.device_ml_dsa_*` so AMP PeerId
   * matches identity. Failure fails `MeshHost::Start` (no TCP underlay fallback).
   */
  bool mesh_enabled = false;
  /** ADP UDP listen port; 0 = ephemeral. */
  uint16_t amp_udp_port = 0;
};

/**
 * The networks this host gave Amp as the ones it is attached to (AmpRuntime::SetAttachedNetworks): its interfaces'
 * prefixes, as last listed. A peer at an address inside one is on a local network: its packets never count as heard
 * from outside (docs/PEER_REACH.md § 4).
 */
struct MeshAttachedNetworks {
  /** The list the running Amp holds; empty when none was set or none runs (Amp's fixed local ranges judge alone). */
  std::vector<std::string> networks;
  /** Lists Amp took, over this host's life (each Amp it ran). */
  uint64_t sets_applied = 0;
  /** Lists Amp refused (the one held stays). */
  uint64_t sets_refused = 0;
};

class MeshHost {
public:
  /**
   * `executors`: where this mesh hands work off its I/O lane (empty: inline — manual-drive harnesses).
   * `metrics`: where this mesh records its operator metrics (docs/THREADING.md § Metrics); it must outlive the host.
   * A node or an app passes the process's registry; tests may pass their own.
   */
  MeshHost(MeshExecutors executors, MetricsRegistry& metrics);
  ~MeshHost();

  MeshHost(const MeshHost&) = delete;
  MeshHost& operator=(const MeshHost&) = delete;

  Roe<void> Start(const MeshHostConfig& config);
  void Stop();
  void Tick();
  bool IsRunning() const;

  bool MeshPumpRunning() const { return driver_ && driver_->IsRunning(); }
  /** Where this mesh hands work off its I/O lane (given at construction). */
  const MeshExecutors& Executors() const { return executors_; }
  /** The I/O lane mesh control runs on (Amp's io executor); null when Amp is down. */
  std::shared_ptr<pp::SerialExecutor> IoLane() const;
  /** `task` on the io lane while the caller waits (inline without Amp). Never from the lane's own callbacks into the app. */
  void RunOnLane(const std::function<void()>& task);
  /**
   * The host is going away (an app's quit, which it may still cancel): synchronous reach waits are
   * refused from now on, so nothing parks a thread on a mesh about to stop. Any thread.
   */
  void SetStopping(bool stopping) { stopping_.store(stopping, std::memory_order_release); }
  bool IsStopping() const { return stopping_.load(std::memory_order_acquire); }

  /** Bumped by every local network change: facts gathered before it describe another network. */
  uint64_t NetworkChangeGeneration() const { return network_change_gen_.load(std::memory_order_acquire); }
  /**
   * The Amp socket's own listen address (`/ip…/udp/<port>/adp/…/p2p/<PeerId>`); empty while Amp is down. It follows the
   * socket: after a socket check whose reopen came back on another port (UdpSocketCheck::port_changed) it names the new
   * port, before the check's observer is told. A copy: any thread.
   */
  std::string AmpListenMultiaddr() const;
  /**
   * Ranked dialable Amp listen MAs for ch0 / DHT / invite (global /ip6 before private /ip4).
   * Empty when Amp is down. May expand wildcard binds via LAN + GlobalIpv6Addresses.
   */
  std::vector<std::string> AdvertisedListenMultiaddrs() const;
  /** Set when Amp was requested but failed (Start returns error; for diagnostics). */
  const std::string& AmpLastError() const { return amp_last_error_; }

  /**
   * This node's service levels (docs/PEER_REACH.md § Service load): its servers
   * set the pressures they see, a tick adds the link table's, and an operator
   * adds more (CPU, uplink) or drains it. They say the level in their replies.
   */
  ServiceLoadMonitor& OwnLoad() { return own_load_; }
  /** What other nodes said about their own load, as this host's clients heard
   * it. */
  PeerLoadBook& PeerLoads() { return peer_loads_; }
  const PeerLoadBook& PeerLoads() const { return peer_loads_; }
  /**
   * Who may learn this node's address: applied to the services that disclose it (punch target), now and whenever
   * they are rebuilt. Null = everyone. Not owned.
   *
   * The same gate is the floor for this node's own reaches toward a peer (PeerReachRole::Peer, the default), read
   * live. Toward a peer outside the audience the mesh by itself starts nothing direct: no dial by address or on the
   * LAN, no association by key (IDialRegistry::EnsureAssociation answers DialErr::OutsideAudience), no redial for a
   * fresh link, no punch as initiator (PunchErr::OutsideAudience), no direct upgrade
   * (PeerReachCoordinator::Err::OutsideAudience), and no DHT lookup for it (MeshPort's warm and lookups). A reach
   * toward it takes a circuit only and settles Relayed; a link to it that is already up still settles a reach, and a
   * port opens on that link. The gate is closed until its first publish: until then every peer is outside. What stays
   * the caller's: ExistingLinkOnly, which never dials. A contact outside the audience is never asked to introduce.
   *
   * ThirdParty (a relay, store, node, seed or hop the caller dials for its own needs) is not held by the gate: the
   * role is the caller's word (the mesh cannot tell a relay's PeerId from a person's device). The mesh's own third
   * parties (seeds, introducers, DHT query peers, relays, media-relay hops) are not held by it either.
   */
  void SetAddressDisclosure(const AddressDisclosureGate* gate);
  void ConfigureAmpDht(AmpDhtProtocolConfig config);
  /** Hot refresh: advertisement + participate flag without restart. */
  void RefreshAmpDhtHosting(bool host_dht);

  void ConfigureAmpDirectory(AmpDirectoryProtocolConfig config);
  /** Hot refresh: advertise `/pp-mesh/directory/1.0.0` when serving. */
  void RefreshAmpDirectoryHosting(bool host_directory);

  /**
   * Advertise `protocol_ids` — the protocols one of the host's services serves on this mesh's links (a chat, a
   * hosted ledger's RPC, a relay's API) — beside the mesh's own, while the returned registration lasts (pp-specs
   * mesh-node-boundary MB003): each service registers its own, and none replaces another's. Two registrations may
   * name the same id; it stays while either lasts. Any thread, before or after Start; a change re-advertises, and
   * reaches links made after it (the offer is sent at the handshake). The mesh does not serve them: the owner binds
   * their handlers.
   */
  [[nodiscard]] MeshRegistration AdvertiseProtocols(std::vector<std::string> protocol_ids);
  // The mesh's bootstrap (pp-specs mesh-node-boundary MB001, MB002; v13.9). From MeshHostConfig::bootstrap_peers and the
  // directory rows a host pushes, the mesh registers the seeds' and the nodes' endpoints, derives the effective seeds
  // and the DHT's and directory's query peers, and keeps them current; a host only pushes what it knows.

  /**
   * The directory's nodes as the host knows them (its HTTP directory, its cache): the mesh registers their endpoints
   * (their dial-worthy addresses, ranked), puts each first among the seeds for what its row says it offers
   * (MeshRowOffers: relays for `circuit_relay`, DHT query peers for `dht`), and serves them in its own directory when
   * asked (SetOwnDirectoryRow). A node whose row changes what it offers is asked again at once, even one that said it
   * serves nothing (the DHT's NotServed hold). Pushed again whenever they change. Any thread.
   */
  void SetDirectoryRows(std::vector<MeshDirectoryNode> rows);
  /**
   * The effective seeds: the directory's nodes that offer `circuit_relay`, then the configured seeds, one per PeerId,
   * each with its origin and whether a host that relays only through trusted relays may use it. What calls' relay
   * ranking and a host's hop policy read. A configured seed is always one, whatever its row says. Any thread.
   */
  std::vector<MeshSeed> EffectiveSeeds() const;
  /**
   * The parties (v14.6.0; pp-specs node-services NS018): the peers this host talked to in the last 24 hours — who opened
   * each link, why this host asked it (MeshPartyPurpose), what it opened here, how often and when last, and whether it
   * is a configured seed — most frequent first, at most `max`. Kept from Amp's start. Any thread.
   */
  std::vector<MeshParty> Parties(size_t max = 64) const;
  /** Parties(max) as a JSON array, for an operator's status. */
  std::string PartiesJson(size_t max = 64) const;
  /**
   * The DHT's query peers now: a host's first ones, the directory's nodes that offer `dht`, the configured seeds, a
   * host's last ones.
   */
  std::vector<std::string> QueryPeerKeys() const;
  /**
   * The directory's query peers now: a host's first ones, the configured seeds, a host's last ones. No directory row
   * says it serves the directory, so none is asked for one (v14.5.0).
   */
  std::vector<std::string> DirectoryQueryPeerKeys() const;
  /**
   * Add query peers of the host's own (an app's configured directory providers before, a feature's extra ones after)
   * while the returned registration lasts. Any thread.
   */
  [[nodiscard]] MeshRegistration AddQueryPeers(std::vector<std::string> peer_keys, MeshQueryPeerRank rank);
  /**
   * The addresses this host advertises (MB002): the configured MeshHostConfig::advertise_multiaddrs first (the
   * operator's word: a public address behind a load balancer, a name), then its usable verified ones (listen, and a
   * router mapping or an address a dial-back reached; not the seed-observed endpoint of a NAT: projects/home-reach
   * HR002), dial-worthy (DialWorthyMultiaddrs), each once — never an unusable bind (a wildcard): empty when there is
   * nothing to dial. What this machine can be dialed at, so it depends on the machine (a wildcard bind is read as its
   * usable interfaces): compare against it, not against fixed values. The DHT's record publishes the same list
   * (v13.10). Any thread; empty while Amp is down.
   */
  std::vector<std::string> AdvertisedAddresses() const;
  /**
   * The relays this host names (HR005), best first, at most kMaxNamedRelays: those it is parked on while its verdict is
   * relayed, else none. Its directory row and DHT record carry them beside AdvertisedAddresses. Any thread.
   */
  std::vector<std::string> AdvertisedRelays() const;
  /**
   * Serve this host's own directory row in the mesh's directory (MB002): what it says of itself (`own`) with its PeerId
   * and AdvertisedAddresses at each request, and, when `serve_known_rows`, the directory rows it knows
   * (SetDirectoryRows) after it. Set before or after Start; a later SetDirectoryNodes replaces it. Any thread.
   */
  void SetOwnDirectoryRow(MeshOwnRow own, bool serve_known_rows = false);
  /** This host's own row as the directory would serve it now; none before SetOwnDirectoryRow. */
  std::optional<MeshNodeHit> OwnDirectoryRow() const;

  const std::string& LastError() const { return last_error_; }

  void AbortInflightCircuitRequests();

  /**
   * Build deps and run Amp reachability probe (async): one climb. `try_upnp_first` maps for this climb too (old
   * name); with MeshHostConfig::router_mapping every climb maps.
   */
  void StartReachabilityProbe(bool try_upnp_first = false);
  /**
   * The device's network changed (any thread). Per `DecideLocalNetworkReaction`: Amp probes
   * every direct link and evicts the silent ones fast; reachability is probed again once that
   * settled, refreshing advertised and punch addresses. A newer change supersedes a pending re-probe.
   */
  void OnLocalNetworkChanged(const LocalNetworkChange& change);
  void RunReachabilityProbeBlocking(bool try_upnp_first = false);
  /**
   * Is Amp's UDP socket alive? Amp checks it (AmpRuntime::CheckSocket, v7.4: a probe to its own port, a reopen
   * on that port when nothing arrives, the links probed); after a reopen this host re-learns its reachability. Run on
   * every online network change; the product adds what the mesh cannot see (the app coming back to the foreground).
   * Amp also checks by itself when receives fail. Any thread; the outcome goes to SetOnUdpSocketCheck's observer. A
   * request while a check runs joins it (one outcome).
   */
  void EnsureUdpSocketAlive(UdpSocketCheckReason reason);
  /**
   * May the mesh send to the local network (LocalNetworkGateIo: private, link-local and multicast addresses)? On iOS and
   * macOS the first such send raises the system's "Local Network" alert, so an app that wants to ask in context turns
   * this off until the person agreed. Off: those sends are refused before the socket (a dial to such an address fails at
   * once, as unreachable; LAN dials and LAN hole punches with it), and each refused destination is logged once, with the
   * count in pp_local_network_sends_refused. Default on (unchanged behaviour). Any thread, before or after Start. LAN
   * discovery (mDNS, LanMdnsDiscovery) has its own socket and is the app's to start or not.
   */
  void SetLocalNetworkAllowed(bool allowed);
  bool LocalNetworkAllowed() const;
  /**
   * What the device is under now (pp-specs traffic-classes TC013): its Amp runtime holds the classes
   * DecideDeviceTrafficPolicy says (AmpRuntime::SetTrafficPolicy) — held ones wait on every link, and their
   * TransferBudget says paused. Any thread, before or after Start (kept, and applied when Amp starts); a change is
   * logged once.
   */
  void SetDeviceConditions(const MeshDeviceConditions& conditions);
  MeshDeviceConditions DeviceConditions() const;
  /** Told every EnsureUdpSocketAlive outcome, on the IO lane (must not block). Set before Start. */
  void SetOnUdpSocketCheck(std::function<void(const UdpSocketCheck&)> on_check);

  // The host methods (more at v11.3 and v12): what a host reads and sets on its mesh — the pointers it once reached
  // for (Amp(), AmpDht(), AmpDirectory(), the relay servers, Reachability()) are the mesh's own since v12. Each answers
  // safely while Amp is down: empty, false, or nothing done. Any thread unless said.

  /** This node's PeerId (empty while Amp is down). */
  std::string LocalPeerId() const;
  /**
   * Where `peer_key` (a dial key or PeerId) is reached. An error while Amp is down. A registered key can leave the dial
   * book when it is full (the ones used least go first, those with no proved address before those with), so a host
   * registers a key again before it dials it.
   */
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr);
  /**
   * Where `peer_key` is reached: several addresses, best first (v12; Amp's RegisterEndpoints — the dial book tries them
   * in order, the first is the Preferred). An error while Amp is down, or for an empty or unusable list.
   */
  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs);
  /** The networks given Amp as this host's own, and how often a list was taken or refused. Any thread. */
  MeshAttachedNetworks AttachedNetworks() const;
  /**
   * Publish Amp's link state from now on (v12; AmpRuntime::PublishLinkState): the link-state reads off the io lane —
   * MeshPort's and the guest's IsConnected, GetLinkSnapshot, IsReachable … — answer as the lane last published and
   * never wait for its turn. For a host whose UI or transports read link state on their own threads (an app's).
   * Off by default (a host that reads none pays for none). Kept across Stop and Start: asked while Amp is
   * down, it applies when Amp starts. Any thread.
   */
  void PublishLinkState();
  /** What a DHT lookup answers: the peer's record (its addresses, signed), or why not (AmpDhtProtocol's FindPeerRoe). */
  using PeerRecordRoe = AmpDhtProtocol::FindPeerRoe;
  /**
   * Look `peer_id` up in the DHT and hand back its record (v12): the addresses it published, for a caller that reads them
   * (a node's lab lookup, an app's probe). Registers nothing — `MeshConnectivity::LookUpPeer` and a port's open do
   * that. `done` once, never dropped: on the io lane; at once on the caller with NotStarted while Amp or the DHT is
   * down; NotStarted at the stop for a lookup still in flight then (AmpDhtProtocol::FindPeer's rule).
   */
  void FindPeerRecord(const std::string& peer_id, std::function<void(PeerRecordRoe)> done);
  /** What this node advertises about itself in the capability offer (its version, its features). */
  void SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features = {});
  /** What `peer_id` advertised in its capability offer, once its link exchanged one. */
  std::optional<pp::amp::CapabilityPayload> RemoteCapability(const std::string& peer_id) const;
  /** Told each link's up and down (Amp's LinkEvent). 0 while Amp is down (nothing to remove). */
  pp::amp::LinkEventListenerId AddLinkEventListener(pp::amp::LinkEventListener listener);
  void RemoveLinkEventListener(pp::amp::LinkEventListenerId id);
  /** The wire versions this build speaks (constants). */
  static MeshWireVersions WireVersions();
  /** The services this node serves now. */
  MeshServing Serving() const;
  /** The limits it runs with (v12): its role's preset with its configuration's overrides, every field set. */
  MeshLimits Limits() const;
  /**
   * Whether the circuit relay / media relay take new work (they stay registered either way). False: not running.
   * Turning the circuit relay on builds and starts its server if this run has none (MB006: a host serving no circuit
   * relay has none); turning it off keeps the server, whose circuits finish.
   */
  bool SetCircuitRelayServeInbound(bool serve);
  bool SetMediaRelayServeInbound(bool serve);
  /**
   * Who the circuit relay / media relay admit. False when the service is not running (set it after Start). The circuit
   * relay's policy is kept and applied to a server built later in the run (SetCircuitRelayServeInbound).
   */
  bool SetCircuitRelayAdmission(CircuitRelayAdmissionPolicy policy);
  bool SetMediaRelayAdmission(MediaRelayAdmissionPolicy policy);
  /**
   * What the media relay's quotes offer (pp-specs mesh-node-boundary MB005; v13.11): the host's terms (its pricing and
   * bandwidth policy), stated in each quote; the defaults are the quote every relay gave before. Kept across Stop and
   * Start; any thread.
   */
  void SetMediaRelayTerms(MediaRelayTerms terms);
  /**
   * Terms per quote — contacts free, strangers at a rate — or none for SetMediaRelayTerms'. On the io lane at each quote:
   * must not block or call back into the mesh. Kept across Stop and Start; any thread. Empty: the pushed terms for all.
   */
  void SetMediaRelayQuoteHook(MediaRelayQuoteHook hook);
  /** The node list this directory serves. False when it is not running. */
  bool SetDirectoryNodes(std::vector<MeshNodeHit> nodes);
  /** What a directory answer holds: the nodes, or why not (AmpDirectoryProtocol's ListRoe). */
  using DirectoryNodesRoe = AmpDirectoryProtocol::ListRoe;
  /**
   * Ask the directory's query peers (ConfigureAmpDirectory) for the mesh nodes they list — the Amp twin of the relay's
   * HTTP phone book (v11.3). `done` once, never dropped: on the io lane, or at once on the caller with NotStarted
   * while Amp or the directory is down. A request still queued or in flight when the mesh (or the directory) stops
   * answers NotStarted at the stop, on the thread that stops it (AmpDirectoryProtocol's rule, v11.4.1).
   */
  void ListDirectoryNodes(std::function<void(DirectoryNodesRoe)> done);
  /**
   * The DHT records this node holds now — its own and those it stored or found (v11.3): the candidate relays and hops
   * an app reads (its list of DHT nodes). Empty while Amp is down.
   */
  std::vector<PeerRoutingRecord> DhtNodes() const;
  /** A Drive turn of the io lane that took longer than an observer's threshold (Amp's SlowTurn). */
  using SlowTurn = pp::amp::AmpRuntime::SlowTurn;
  using SlowTurnObserverId = uint64_t;
  /**
   * Be told every io lane turn of at least `threshold` (v11.3): the host owns Amp's one slow-turn reporter and tells
   * each observer whose threshold the turn reached. Kept across Stop and Start: one added before Start (or while Amp
   * is down) applies when Amp starts. Told on the driver thread after its turn, outside the io lock: quick, and
   * never waiting on the mesh (rate-limit a log there). An id, never 0. Any thread but the io lane's own tasks.
   */
  SlowTurnObserverId AddSlowTurnObserver(std::chrono::milliseconds threshold,
                                         std::function<void(const SlowTurn&)> observer);
  /** Stop telling it (a report already under way may still reach it once). Unknown ids: nothing. As Add. */
  void RemoveSlowTurnObserver(SlowTurnObserverId id);
  /** The DHT's and reachability's operator status, as JSON ("{}" while down). */
  std::string DhtOpsStatusJson() const;
  std::string ReachabilityOpsStatusJson() const;
  /** One copy of what an operator reads (MeshOperatorSnapshot). Not from the io lane's own callbacks. */
  MeshOperatorSnapshot OperatorSnapshot();
  /**
   * Turn on the mesh's scrape-time operator metrics (v14.8; WriteMeshOperatorMetrics): at each scrape of this host's
   * registry, one OperatorSnapshot written as series, on the scraping thread, never the io lane. While the mesh runs:
   * from Start to Stop, again at the next Start (kept across them, like the call); while it is stopped, a stopped
   * mesh's empty snapshot, written at Stop (reachability `unknown`; the Amp and service series as they last were).
   * `service_protocols`: the host's own
   * services' protocol ids and labels for `pp_amp_channels_open`, beside the mesh's own; their strings outlive the
   * host. Calling again replaces them. From the host's thread, as Start and Stop.
   */
  void CollectOperatorMetrics(std::vector<MetricLabelKey> service_protocols = {});
  /**
   * The guest view of this node's Amp (pp-cpp-amp's AmpGuest, v7.6): what a library hosted on
   * this mesh uses — ports, the lane, the clock, dial registration, counts — and a transport's link-state reads, due
   * ticks, link events and published stats (amp v9.14). None while Amp is down. It and every port it made are good
   * until Stop: stop the hosted library first. A Start or AttachAmpStack that replaces the stack is a stop for its
   * holders too, in the same order: a holder removes its ticks and listeners and drops the guest before it.
   */
  std::optional<pp::amp::AmpGuest> AmpGuest();

private:
  // The mesh's own reach into its host (v12): the objects a host composes, for the mesh's other folders, its lab and
  // its tests through MeshHostInternal (internal/mesh/host/MeshHostInternal.h, not installed). A consumer uses the host
  // methods above, MeshConnectivity's MeshPort and the guest view.
  friend class MeshHostInternal;

  ReachabilityEngine& Reachability();
  /** The chat port bundle (none while Amp is down). */
  std::optional<MeshChatDeps> ChatDeps();
  /** Circuit + hop registry + links for the reach. */
  std::optional<MeshCircuitDeps> CircuitDeps();
  pp::amp::AmpStack* Amp();
  const pp::amp::AmpStack* Amp() const;
  /** circuit serving side (bridge / reserve for others); null while this run serves no circuit relay (MB006). */
  CircuitRelayServer* AmpCircuitServer();
  /** circuit client side (our bridges and reservations on relays). */
  CircuitClientCoordinator* AmpCircuitClient();
  /** media_relay serving side (inbound quote / attach, hosted sessions); gated by services.media_relay. */
  MediaRelayServer* AmpMediaRelayServer();
  /** media_relay client side (outbound quote / attach, the attached session). */
  MediaRelayClientCoordinator* AmpMediaRelayClientCoord();
  AmpCircuitHopRegistry* AmpCircuitHops();
  /** Amp dial-back for reachability chrome; null when Amp is down. */
  DialBackClient* AmpDialBack();
  /** Amp coordinated punch (H009 / L3.25a); null when Amp is down. */
  AmpPunchCoordinator* AmpPunch();
  /** Amp mesh DHT (n2); null when Amp is down. */
  AmpDhtProtocol* AmpDht();
  /** Amp directory twin; null when Amp is down. */
  AmpDirectoryProtocol* AmpDirectory();

  /** Who drives an attached stack's Amp turn loop (the testing header's AttachAmpStack). */
  enum class AttachDrive {
    /** Caller Ticks (VirtualClock / MemoryDatagramIo tests — MeshPump is not clock-safe). */
    Manual,
    /** Own MeshPump and hand L4 work to the host's executors like product Start (wall-clock harnesses, e.g. pp-call-probe). */
    MeshPump,
  };
  /** Run on a stack the caller built: tests and probes (mesh/testing/host_testing.h). */
  Roe<void> AttachAmpStack(std::unique_ptr<pp::amp::AmpStack> stack, std::string listen_multiaddr = {},
                           AttachDrive drive = AttachDrive::Manual);

  /** AddSlowTurnObserver's observers, shared with the one reporter Amp holds (a report may run past a Remove). */
  struct SlowTurnObservers {
    std::mutex mu;
    SlowTurnObserverId next_id = 1;
    std::map<SlowTurnObserverId, std::pair<std::chrono::milliseconds, std::function<void(const SlowTurn&)>>> observers;
  };
  std::shared_ptr<SlowTurnObservers> slow_turns_ = std::make_shared<SlowTurnObservers>();
  /** Set Amp's one slow-turn reporter from the observers (none: unset). Amp up; not from the lane's tasks. */
  void ApplySlowTurnReporter();
  /** PublishLinkState was asked: kept across Stop and Start (ApplyLinkStatePublishing turns it on in each Amp). */
  std::atomic<bool> publish_link_state_{false};
  void ApplyLinkStatePublishing();

  /** CollectOperatorMetrics was called: its labels, and the collector, installed while the mesh runs. */
  std::optional<std::vector<MetricLabelKey>> operator_metrics_protocols_;
  ScopedMetricsCollector operator_metrics_;
  void InstallOperatorMetrics();
  void WriteStoppedOperatorMetrics();

  /** The io lane's last open-channel count (OperatorSnapshot posts the next). */
  struct LaneCounts {
    std::mutex mu;
    std::unordered_map<std::string, size_t> open_channels;
  };
  std::shared_ptr<LaneCounts> lane_counts_ = std::make_shared<LaneCounts>();

  Roe<void> StartAmpFromConfig(const MeshHostConfig& config);
  void StopAmp();
  void ApplyAmpAdvertisement(const MeshHostConfig& config);
  /** What this host hosts now (for rebuilding the advertisement). */
  MeshHostConfig CurrentHosting() const;
  std::vector<std::string> AppProtocols() const;
  void EnsureAmpL4Coordinators();
  /** Build, configure and start the circuit relay's server if there is none (MB006: only when it is served). */
  CircuitRelayServer* EnsureCircuitRelayServer();
  /** The circuit relay's server, read from any thread (null: none built this run). */
  CircuitRelayServer* CircuitServerNow() const;
  /** The relays' strangers rule reads it: this node is OutboundOnly or Blocked. */
  bool Unreachable() const;
  void RefreshAdvertisedListenAddrs();
  /** When `refresh_listen_addrs` is false, keep caller-supplied listen multiaddrs (AttachAmpStack /
   * MemoryDatagramIo tests) instead of expanding from real LAN NICs. */
  void StartAmpL4Hosting(bool host_circuit, bool host_media, bool host_dht, bool host_directory,
                         bool refresh_listen_addrs = true);
  AmpReachabilityProbeDeps MakeReachabilityDeps(bool try_upnp_first) const;
  void StartOwnedThreads();
  void StopOwnedThreads();
  std::function<void(std::function<void()>)> MakeL4IoPost() const;
  /** AmpRuntime::PostAfter — Amp-clock delayed work (deadlines). */
  std::function<void(std::chrono::milliseconds, std::function<void()>)> MakeL4IoAfter() const;
  /**
   * Where L4 work leaves the IO strand: `executor` (one of `executors_`) once this host drives its
   * own MeshPump (product, wall-clock harnesses); inline on the driving thread for manual-drive
   * harnesses. Nothing posted here may wait on the mesh.
   */
  std::function<void(std::function<void()>)> MakeL4WorkerPost(std::shared_ptr<pp::Executor> executor) const;

  std::unique_ptr<ReachabilityEngine> reachability_;
  const MeshExecutors executors_;
  MetricsRegistry& metrics_;
  std::atomic<bool> stopping_{false};
  /** Set while MeshPump drives: L4 work goes to `executors_` (MakeL4WorkerPost). */
  std::atomic<bool> l4_on_workers_{false};
  /** The latest network change; a delayed re-probe for an older one stands down. */
  std::atomic<uint64_t> network_change_gen_{0};
  /** MeshHostConfig::router_mapping (or its old name), for every climb. */
  bool router_mapping_ = false;
  /** Climb again periodically (a serving node: start_reachability_probe). */
  bool periodic_climb_ = false;
  /** The scheduled climb's generation: a newer schedule, or Stop, retires the older. */
  std::atomic<uint64_t> climb_gen_{0};
  /** The last climb `on_updated` timed the next one from (its measured_at, in steady ticks): a park change is not one. */
  std::atomic<int64_t> climb_timed_from_{0};
  void ReprobeAfterNetworkChange(uint64_t gen, int attempts_left);
  /** The next periodic climb (HR001) `after` from now, replacing any scheduled one. */
  void ScheduleClimb(std::chrono::seconds after);
  /** Amp's socket check outcomes, on the io lane: after a reopen, re-learn reachability; then the host's observer. */
  void WatchSocketChecks();
  void OnSocketCheck(const pp::amp::SocketCheck& amp_check);
  /** Amp clock of the last check a receive error asked for (io lane); INT64_MIN: none. */
  std::function<void(const UdpSocketCheck&)> on_udp_socket_check_;
  std::unique_ptr<pp::amp::AmpStack> amp_;
  /** The runtime's one driver (Amp's AmpDriver; was this host's own pump thread). After amp_: goes first. */
  std::unique_ptr<pp::amp::AmpDriver> driver_;
  std::unique_ptr<AmpCircuitHopRegistry> amp_circuit_hops_;
  /** Built only when served (MB006); set and reset under circuit_server_mu_ (Serving and snapshots read it anywhere). */
  std::unique_ptr<CircuitRelayServer> amp_circuit_server_;
  mutable std::mutex circuit_server_mu_;
  /** What a circuit relay built later in the run takes (Start's capacity, the last admission policy). */
  MeshCapacityConfig circuit_capacity_{};
  std::optional<CircuitRelayAdmissionPolicy> circuit_admission_;
  std::unique_ptr<CircuitClientCoordinator> amp_circuit_client_;
  std::unique_ptr<MediaRelayServer> amp_media_relay_server_;
  /** Holds a pointer to the server (local hop): declared after it, so freed first. */
  std::unique_ptr<MediaRelayClientCoordinator> amp_media_relay_client_;
  /** Only on a ServingNode (MB006): devices are never probe seeds. */
  std::unique_ptr<DialBackServer> amp_dial_back_server_;
  std::unique_ptr<DialBackClient> amp_dial_back_;
  std::unique_ptr<AmpPunchCoordinator> amp_punch_;
  /** SetAddressDisclosure's gate: set on the caller's thread, read on the io lane (the floor, the Blocked drop). */
  std::atomic<const AddressDisclosureGate*> address_disclosure_{nullptr};
  /** The Amp stack the Blocked-peer link listener is installed on (one listener per stack). */
  const void* blocked_listener_amp_ = nullptr;
  /** Apply the gate to Amp's ch0 capability (listen multiaddrs per peer); after every Amp (re)build. */
  void ApplyAddressDisclosureToAmp();
  /**
   * The networks the interfaces are attached to, given Amp (AmpRuntime::SetAttachedNetworks, any thread). After every
   * Amp (re)build, BindAttachedNetworks binds the new runtime and gives it the snapshot's reading; each listing that
   * changed them calls OnListedNetworks, on whichever thread listed (the snapshot is process-wide). StopAmp unbinds the
   * runtime before it stops. Neither reads amp_: the runtime they use is the bound one, under attached_mu_.
   */
  void BindAttachedNetworks();
  void OnListedNetworks(const std::vector<std::string>& networks);
  /** attached_mu_ held: give the bound runtime `networks` (at most Amp's 64; the rest left out, logged). */
  void ApplyAttachedNetworksLocked(std::vector<std::string> networks);
  mutable std::mutex attached_mu_;
  MeshAttachedNetworks attached_;
  pp::amp::AmpRuntime* attached_runtime_ = nullptr; // the running Amp's, from Bind to StopAmp
  bool listed_since_bind_ = false;                  // a listing was applied since the bind
  std::unique_ptr<AmpDhtProtocol> amp_dht_;
  /** The device's signer and public key (MeshIdentityConfig) from Start, for amp and the DHT; empty after Stop. */
  MeshDeviceSigner device_signer_;
  std::vector<uint8_t> device_public_key_;
  /** The DHT's self-publish io tick (0: none). */
  pp::amp::AmpRuntime::IoTickId dht_tick_ = 0;
  ServiceLoadMonitor own_load_;
  PeerLoadBook peer_loads_;
  /** Samples the link table's pressure into own_load_ (once a second). */
  pp::amp::AmpRuntime::IoTickId load_tick_ = 0;
  size_t max_links_ = 0;
  /** This host serves others (seed, relay, DHT, directory): its link table and the admission gate are a server's. */
  bool serves_others_ = false;
  /** MeshHostConfig::punch_introducer, from Start (applied when the punch coordinator is built). */
  bool punch_introducer_ = true;
  /** The role it runs as (a ServingNode when it serves others): its link table and Amp's budgets. */
  MeshRole role_ = MeshRole::Desktop;
  /** The limits it runs with: the role's preset with MeshHostConfig::limits applied (EffectiveLimits). */
  MeshLimits limits_ = EffectiveLimits(MeshRole::Desktop);
  /** The pump's busy share reached full (load tick): new inbound links are refused before their handshake. */
  std::atomic<bool> pump_saturated_{false};
  /** The bound socket (shared with the stack), for its buffers and kernel drops. */
  std::shared_ptr<pp::adp::DatagramIo> io_;
  /** The switch and the socket's gate it drives (io_ is this gate; null before Start and after Stop). */
  mutable std::mutex device_conditions_mu_;
  MeshDeviceConditions device_conditions_;               // device_conditions_mu_
  pp::amp::AmpRuntime* device_policy_runtime_ = nullptr; // device_conditions_mu_: Amp's runtime while it runs
  mutable std::mutex local_network_mu_;
  bool local_network_allowed_ = true;                      // local_network_mu_
  std::shared_ptr<LocalNetworkGateIo> local_network_gate_; // local_network_mu_
  std::unique_ptr<AmpDirectoryProtocol> amp_directory_;
  bool host_dht_ = false;
  bool host_directory_ = false;
  /** The media relay's terms and quote hook (SetMediaRelayTerms / SetMediaRelayQuoteHook), under relay_terms_mu_. */
  mutable std::mutex relay_terms_mu_;
  MediaRelayTerms media_relay_terms_;
  MediaRelayQuoteHook media_relay_quote_hook_;
  /** The bootstrap's inputs and what the host configured (MB001, MB002), under bootstrap_mu_. */
  mutable std::mutex bootstrap_mu_;
  std::vector<MeshDirectoryNode> directory_rows_;
  std::optional<AmpDhtProtocolConfig> dht_config_;
  std::optional<AmpDirectoryProtocolConfig> directory_config_;
  /** Who this host talked to (Parties); its listeners hold it, so it outlives each Amp stack. */
  std::shared_ptr<MeshPartiesLog> parties_ = std::make_shared<MeshPartiesLog>();
  bool dht_derives_keys_ = false;
  bool directory_derives_keys_ = false;
  std::optional<MeshOwnRow> own_row_;
  bool serve_known_rows_ = false;
  /** Register the seeds' and nodes' endpoints and re-derive the query peers into the DHT's and directory's config. */
  void ApplyBootstrap();
  /** The query peers for `use` (MeshSeedUse::Dht or ::Directory): a host's first, the seeds for it, a host's last. */
  std::vector<std::string> QueryPeerKeysFor(MeshSeedUse use) const;
  void ApplyOwnDirectoryRow();
  /** What the host's owners register (AdvertiseProtocols, AddQueryPeers); held weakly by their registrations. */
  std::shared_ptr<MeshOwnerLists> owner_lists_ = std::make_shared<MeshOwnerLists>();
  /** Guards the lists' change callback: a registration released on another thread never reaches a host that went. */
  pp::Lifetime owner_lists_lifetime_;
  void OnOwnerListChanged(MeshOwnerLists::Kind kind);
  std::unique_ptr<IChatPeerLinks> chat_links_;
  std::shared_ptr<pp::adp::Clock> amp_clock_;
  /** Guards amp_listen_multiaddr_: written on start, attach, stop and a port change (the io lane); read anywhere. */
  mutable std::mutex listen_mu_;
  std::string amp_listen_multiaddr_;
  void SetAmpListenMultiaddr(std::string listen);
  /** A socket check's reopen came back on another port: the listen address and what is built on it follow. */
  void OnAmpPortChanged();
  /** MeshHostInternal::SetOnAddressesMoved: the io lane's. */
  std::function<void()> on_addresses_moved_;
  std::string amp_last_error_;
  std::string last_error_;
  std::vector<std::string> bootstrap_peers_;
  std::vector<std::string> advertise_multiaddrs_;
  /**
   * The addresses the link-event log writes whole (pp-specs cpp-source-layout CS031): the configured seeds and the
   * configured advertised addresses, from Start to Stop. Its own lock: the log reads it on the io lane.
   */
  mutable std::mutex published_mu_;
  LinkEndpointPublished published_;
};

} // namespace pp::mesh
