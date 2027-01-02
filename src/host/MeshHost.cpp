#include "mesh/reachability/NetIfSnapshot.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/host/MeshOperatorMetrics.h"

#include "common/ValueJson.h"

#include "mesh/host/AmpLinkConfig.h"
#include "mesh/host/MeshLinkEventLog.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/reachability/punch/PunchTypes.h"
#include <algorithm>
#include <array>

#include "mesh/host/MeshPorts.h"
#include "mesh/types/DialWorthyMultiaddrs.h"

#include <utility>

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/link/Types.h"
#include "amp/link/AdpMultiaddr.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "crypto/Secret.h"
#include "common/Logger.h"
#include "common/LogText.h"
namespace pp::mesh {

namespace {

logging::Logger& MeshHostLog() {
  static logging::Logger logger = logging::getLogger("MeshHost");
  return logger;
}

/**
 * Each started host's hold on the interface snapshot (reachability_netif::NetIfSnapshot): its blocking worker lists
 * the interfaces, so no lane of its waits on the system for them. Kept here, by host, from Start to Stop.
 */
class NetIfHolds {
public:
  void Hold(const MeshHost* host, reachability_netif::NetIfSnapshot::Registration registration) {
    std::lock_guard lock(mu_);
    holds_[host] = std::move(registration);
  }
  /** Waits out a listing being posted through `host`'s worker. */
  void Drop(const MeshHost* host) {
    reachability_netif::NetIfSnapshot::Registration gone;
    {
      std::lock_guard lock(mu_);
      const auto it = holds_.find(host);
      if (it == holds_.end()) {
        return;
      }
      gone = std::move(it->second);
      holds_.erase(it);
    }
  }

private:
  std::mutex mu_;
  std::map<const MeshHost*, reachability_netif::NetIfSnapshot::Registration> holds_;
};

NetIfHolds& HostNetIfHolds() {
  static NetIfHolds* holds = new NetIfHolds; // never destroyed: a host may stop at exit
  return *holds;
}

} // namespace

MeshHost::MeshHost(MeshExecutors executors, MetricsRegistry& metrics)
    : reachability_(std::make_unique<ReachabilityEngine>()), executors_(std::move(executors)), metrics_(metrics) {
  owner_lists_->SetOnChanged(
      owner_lists_lifetime_.Bind([this](const MeshOwnerLists::Kind kind) { OnOwnerListChanged(kind); }));
}

MeshHost::~MeshHost() {
  owner_lists_->SetOnChanged(nullptr);
  owner_lists_lifetime_.InvalidateAndWait();
  Stop();
}

MeshRegistration MeshHost::AdvertiseProtocols(std::vector<std::string> protocol_ids) {
  const auto kind = MeshOwnerLists::Kind::AppProtocols;
  return MeshRegistration(owner_lists_, kind, owner_lists_->Add(kind, std::move(protocol_ids)));
}

void MeshHost::OnOwnerListChanged(const MeshOwnerLists::Kind kind) {
  if (kind == MeshOwnerLists::Kind::AppProtocols) {
    if (amp_) {
      ApplyAmpAdvertisement(CurrentHosting());
    }
    return;
  }
  ApplyBootstrap(); // query peers
}

MeshRegistration MeshHost::AddQueryPeers(std::vector<std::string> peer_keys, const MeshQueryPeerRank rank) {
  const auto kind = rank == MeshQueryPeerRank::BeforeDerived ? MeshOwnerLists::Kind::QueryPeersBefore
                                                             : MeshOwnerLists::Kind::QueryPeersAfter;
  return MeshRegistration(owner_lists_, kind, owner_lists_->Add(kind, std::move(peer_keys)));
}

void MeshHost::SetDirectoryRows(std::vector<MeshDirectoryNode> rows) {
  // The nodes whose rows now offer something else (or are new): a node that said it serves nothing is asked again.
  std::vector<std::string> offers_changed;
  {
    std::lock_guard lock(bootstrap_mu_);
    for (const MeshDirectoryNode& row : rows) {
      const auto old = std::ranges::find(directory_rows_, row.peer_id, &MeshDirectoryNode::peer_id);
      if (old == directory_rows_.end() || old->circuit_relay != row.circuit_relay ||
          old->media_relay != row.media_relay || old->dht != row.dht || old->ledger_gateway != row.ledger_gateway) {
        offers_changed.push_back(row.peer_id);
      }
    }
    directory_rows_ = std::move(rows);
  }
  if (amp_dht_) {
    for (const std::string& peer : offers_changed) {
      amp_dht_->ForgetNotServed(peer);
    }
  }
  ApplyBootstrap();
}

std::vector<MeshSeed> MeshHost::EffectiveSeeds() const {
  std::lock_guard lock(bootstrap_mu_);
  return MeshSeedsFor(MeshSeedUse::Relay, bootstrap_peers_, directory_rows_);
}

std::vector<MeshParty> MeshHost::Parties(const size_t max) const {
  std::unordered_set<std::string> configured;
  {
    std::lock_guard lock(bootstrap_mu_);
    for (const std::string& ma : bootstrap_peers_) {
      if (auto peer_id = PeerIdFromAdpMultiaddr(ma); peer_id && !peer_id->empty()) {
        configured.insert(*peer_id);
      }
    }
  }
  const int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count();
  return parties_->Snapshot(configured, now_ms, max);
}

std::string MeshHost::PartiesJson(const size_t max) const {
  std::vector<common::Value> rows;
  for (const MeshParty& party : Parties(max)) {
    common::Object o;
    o.set("peer_id", party.peer_id);
    if (!party.address.empty()) {
      o.set("address", party.address);
    }
    o.set("links_opened_by_us", static_cast<int64_t>(party.links_opened_by_us));
    o.set("links_opened_by_them", static_cast<int64_t>(party.links_opened_by_them));
    common::Object asked;
    for (const auto& [purpose, n] : party.asked) {
      asked.set(purpose, static_cast<int64_t>(n));
    }
    o.set("asked", common::ObjectValue(std::move(asked)));
    common::Object opened;
    for (const auto& [protocol, n] : party.opened) {
      opened.set(protocol, static_cast<int64_t>(n));
    }
    o.set("opened", common::ObjectValue(std::move(opened)));
    o.set("count", static_cast<int64_t>(party.count));
    o.set("last_at_ms", party.last_at_ms);
    o.set("configured_seed", party.configured_seed);
    rows.push_back(common::ObjectValue(std::move(o)));
  }
  return common::DumpJson(common::ArrayValue(std::move(rows)));
}

std::vector<std::string> MeshHost::QueryPeerKeysFor(const MeshSeedUse use) const {
  std::vector<MeshSeed> seeds;
  {
    std::lock_guard lock(bootstrap_mu_);
    seeds = MeshSeedsFor(use, bootstrap_peers_, directory_rows_);
  }
  return MeshQueryPeerKeys(owner_lists_->List(MeshOwnerLists::Kind::QueryPeersBefore), seeds,
                           owner_lists_->List(MeshOwnerLists::Kind::QueryPeersAfter));
}

std::vector<std::string> MeshHost::QueryPeerKeys() const {
  return QueryPeerKeysFor(MeshSeedUse::Dht);
}

std::vector<std::string> MeshHost::DirectoryQueryPeerKeys() const {
  return QueryPeerKeysFor(MeshSeedUse::Directory);
}

std::vector<std::string> MeshHost::AdvertisedRelays() const {
  if (!reachability_) {
    return {};
  }
  ReachVerdict verdict = reachability_->Snapshot().verdict;
  return verdict.path == ReachPath::Relayed ? std::move(verdict.relays) : std::vector<std::string>{};
}

std::vector<std::string> MeshHost::AdvertisedAddresses() const {
  const std::string listen = AmpListenMultiaddr();
  if (!amp_ || listen.empty()) {
    return {};
  }
  const auto observed = CollectAmpObservedAddrs(listen, amp_->LocalPeerId(), reachability_->Snapshot());
  // The operator's word first, as configured: it knows what no observation can (a public address behind a load
  // balancer, a name). Then what the host observes, usable only.
  std::vector<std::string> addresses;
  for (const std::string& ma : advertise_multiaddrs_) {
    if (!ma.empty() && std::find(addresses.begin(), addresses.end(), ma) == addresses.end()) {
      addresses.push_back(ma);
    }
  }
  // Verified only (projects/home-reach HR002, HR007): a dialer reading the row was not in touch with this host, so the
  // seed-observed endpoint of a NAT would cost it a timeout.
  for (std::string& ma : observed.MergedVerified()) {
    if (IsUsableAdpListen(ma) && std::find(addresses.begin(), addresses.end(), ma) == addresses.end()) {
      addresses.push_back(std::move(ma));
    }
  }
  return DialWorthyMultiaddrs(std::move(addresses));
}

void MeshHost::SetOwnDirectoryRow(MeshOwnRow own, const bool serve_known_rows) {
  {
    std::lock_guard lock(bootstrap_mu_);
    own_row_ = std::move(own);
    serve_known_rows_ = serve_known_rows;
  }
  ApplyOwnDirectoryRow();
}

std::optional<MeshNodeHit> MeshHost::OwnDirectoryRow() const {
  std::optional<MeshOwnRow> own;
  {
    std::lock_guard lock(bootstrap_mu_);
    own = own_row_;
  }
  if (!own) {
    return std::nullopt;
  }
  MeshNodeHit hit = OwnNodeHit(*own, LocalPeerId(), AdvertisedAddresses(), WireVersions().amp_wire);
  if (!hit.endpoints.empty()) {
    hit.endpoints.front().relays = AdvertisedRelays(); // HR005
  }
  return hit;
}

void MeshHost::ApplyOwnDirectoryRow() {
  {
    std::lock_guard lock(bootstrap_mu_);
    if (!own_row_) {
      return;
    }
  }
  if (!amp_directory_ || !amp_directory_->IsStarted()) {
    return;
  }
  // At each request, on the `work` executor: this host's row with its addresses now, then the rows it knows. The
  // directory that calls it is this host's own, stopped (Stop) before the host goes.
  amp_directory_->SetNodesProvider([this]() {
    std::vector<MeshNodeHit> nodes;
    if (auto own = OwnDirectoryRow()) {
      nodes.push_back(std::move(*own));
    }
    const std::string self = LocalPeerId();
    std::lock_guard lock(bootstrap_mu_);
    if (serve_known_rows_) {
      for (const MeshDirectoryNode& row : directory_rows_) {
        if (!row.peer_id.empty() && row.peer_id != self) {
          nodes.push_back(NodeHitFromDirectoryRow(row));
        }
      }
    }
    return nodes;
  });
}

void MeshHost::ApplyBootstrap() {
  if (!amp_) {
    return; // applied at the next start
  }
  std::vector<std::string> configured;
  std::vector<MeshDirectoryNode> rows;
  std::optional<AmpDhtProtocolConfig> dht;
  std::optional<AmpDirectoryProtocolConfig> directory;
  {
    std::lock_guard lock(bootstrap_mu_);
    configured = bootstrap_peers_;
    rows = directory_rows_;
    if (dht_derives_keys_) {
      dht = dht_config_;
    }
    if (directory_derives_keys_) {
      directory = directory_config_;
    }
  }
  // The seeds' and the nodes' endpoints: a usable ADP address naming a PeerId; a node's dial-worthy ones, best first.
  for (const std::string& ma : configured) {
    if (const auto peer_id = PeerIdFromAdpMultiaddr(ma); peer_id && !peer_id->empty() && IsUsableAdpListen(ma)) {
      (void)RegisterEndpoint(*peer_id, ma);
    }
  }
  const std::string self = LocalPeerId();
  for (const MeshDirectoryNode& row : rows) {
    if (row.peer_id.empty() || row.peer_id == self) {
      continue;
    }
    std::vector<std::string> addrs = DialWorthyMultiaddrs(row.multiaddrs);
    std::erase_if(addrs, [](const std::string& ma) { return IsAdpMultiaddr(ma) && !IsUsableAdpListen(ma); });
    if (!addrs.empty()) {
      (void)RegisterEndpoints(row.peer_id, RankAmpDialMultiaddrs(std::move(addrs), CollectAmpDialLocalContext()));
    }
  }
  if (dht && amp_dht_) {
    dht->query_peer_keys = QueryPeerKeys();
    RunOnLane([&]() { amp_dht_->Configure(std::move(*dht)); });
  }
  if (directory && amp_directory_) {
    directory->query_peer_keys = DirectoryQueryPeerKeys();
    amp_directory_->Configure(std::move(*directory));
  }
}

Roe<void> MeshHost::Start(const MeshHostConfig& config) {
  Stop();
  last_error_.clear();
  amp_last_error_.clear();

  // Amp is the only product underlay. mesh_enabled=false leaves mesh off.
  if (!config.mesh_enabled) {
    reachability_ = std::make_unique<ReachabilityEngine>();
    if (config.on_reachability_updated) {
      reachability_->SetOnUpdated(config.on_reachability_updated);
    }
    last_error_ = "mesh host: mesh_enabled required (TCP Host underlay retired)";
    return Error(last_error_);
  }
  // The interfaces are listed here, before any lane of this host runs, and from now on on its blocking worker.
  reachability_netif::NetIfSnapshot::Prime();
  HostNetIfHolds().Hold(this, reachability_netif::NetIfSnapshot::Register(
                                  MakeL4WorkerPost(executors_.blocking),
                                  [this](const std::vector<std::string>& networks) { OnListedNetworks(networks); }));

  // What Start is given is in place before any service of the host runs: Amp's start runs the bootstrap (ApplyBootstrap
  // registers the seeds' endpoints and makes them query peers, so the DHT's first walk can reach them), serves the
  // directory (its own row names the advertised addresses) and logs links (the published addresses written whole).
  {
    std::lock_guard lock(bootstrap_mu_);
    bootstrap_peers_ = config.bootstrap_peers;
  }
  advertise_multiaddrs_ = config.advertise_multiaddrs;
  {
    std::vector<std::string> published = config.bootstrap_peers;
    published.insert(published.end(), config.advertise_multiaddrs.begin(), config.advertise_multiaddrs.end());
    std::lock_guard lock(published_mu_);
    published_ = PublishedAmong(published);
  }
  if (auto amp_started = StartAmpFromConfig(config); !amp_started) {
    // A host that did not start names no seeds (EffectiveSeeds, Parties, query peers) and advertises nothing.
    {
      std::lock_guard lock(bootstrap_mu_);
      bootstrap_peers_.clear();
    }
    advertise_multiaddrs_.clear();
    {
      std::lock_guard lock(published_mu_);
      published_ = {};
    }
    amp_last_error_ = amp_started.error().message;
    last_error_ = amp_last_error_;
    return amp_started.error();
  }

  reachability_ = std::make_unique<ReachabilityEngine>();
  // Always refresh ch0 / punch candidates when dial-back or UPnP lands, then notify product.
  // Runs on the io lane (the probe's): the link / punch updates belong there too, after it.
  router_mapping_ = config.router_mapping || config.try_upnp_first;
  periodic_climb_ = config.start_reachability_probe;
  reachability_->SetOnUpdated([this, engine = reachability_.get(), product_cb = config.on_reachability_updated]() {
    MakeL4IoPost()([this]() { RefreshAdvertisedListenAddrs(); });
    const ReachabilitySnapshot snap = engine->Snapshot();
    const int64_t measured = snap.measured_at.time_since_epoch().count();
    if (periodic_climb_ && snap.status != ReachabilityStatus::Checking &&
        climb_timed_from_.exchange(measured) != measured) {
      ScheduleClimb(engine->NextClimbIn()); // the climb ended: the next one, timed by what it holds
    }
    if (product_cb) {
      product_cb();
    }
  });
  if (config.start_reachability_probe) {
    StartReachabilityProbe(router_mapping_);
  }
  InstallOperatorMetrics();
  return {};
}

void MeshHost::CollectOperatorMetrics(std::vector<MetricLabelKey> service_protocols) {
  operator_metrics_protocols_ = std::move(service_protocols);
  if (IsRunning()) {
    InstallOperatorMetrics();
  } else {
    WriteStoppedOperatorMetrics();
  }
}

void MeshHost::WriteStoppedOperatorMetrics() {
  if (operator_metrics_protocols_) {
    // What a scrape of a stopped mesh reads: its empty snapshot (reachability `unknown`), written once — nothing of a
    // stopped mesh changes until it starts again.
    WriteMeshOperatorMetrics(metrics_, MeshOperatorSnapshot{}, *operator_metrics_protocols_);
  }
}

void MeshHost::InstallOperatorMetrics() {
  if (!operator_metrics_protocols_) {
    return;
  }
  operator_metrics_.Reset(); // waits out a scrape running the one it replaces
  operator_metrics_ =
      ScopedMetricsCollector(metrics_, [this, protocols = *operator_metrics_protocols_](MetricsRegistry& registry) {
        WriteMeshOperatorMetrics(registry, OperatorSnapshot(), protocols);
      });
}

Roe<void> MeshHost::StartAmpFromConfig(const MeshHostConfig& config) {
  const auto& host_cfg = config.host;
  if (!host_cfg.device_ml_dsa_public_key || (!host_cfg.device_signer && !host_cfg.device_ml_dsa_private_key)) {
    return Error("mesh host: mesh_enabled requires the device ML-DSA public key and a signer (or the private key)");
  }
  if (host_cfg.device_ml_dsa_public_key->size() != crypto::kMlDsa65PublicKeyBytes) {
    return Error("mesh host: the device ML-DSA public key is not ML-DSA-65 size");
  }
  // One signer for amp's handshakes and the DHT self record: the host's own, else one holding a single wiped copy of
  // the private key. No link and no DHT config holds the bytes.
  MeshDeviceSigner signer = host_cfg.device_signer;
  if (!signer) {
    auto made = MeshDeviceSignerFromSecretKey(crypto::SecretBytes::CopyOf(*host_cfg.device_ml_dsa_private_key));
    if (!made) {
      return Error("mesh host: the device ML-DSA keys are not usable: " + made.error().message);
    }
    signer = std::move(*made);
  }
  pp::amp::MshIdentity identity;
  identity.ml_dsa_public_key =
      pp::amp::ByteVector(host_cfg.device_ml_dsa_public_key->begin(), host_cfg.device_ml_dsa_public_key->end());
  identity.sign = signer;
  device_signer_ = std::move(signer);
  device_public_key_ = *host_cfg.device_ml_dsa_public_key;

  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(identity.ml_dsa_public_key);
  if (!peer_id) {
    return peer_id.error();
  }

  // Always dual-stack (`::`): the socket then serves IPv4 and IPv6 for the
  // whole run, so moving from an IPv4-only network to IPv6-only cellular (NAT64) needs no rebind.
  // pp-cpp-amp clears IPV6_V6ONLY and maps IPv4 peers both ways; advertise / probe targets come
  // from the interfaces, not the bind family. IPv4 only when the OS has no IPv6 socket support.
  // A host others connect to (seed / relay / DHT / directory) needs a link per client, and buffers for its bursts.
  // The role is said, never inferred (v12): serving others asks for a ServingNode's table, budgets and buffers.
  const MeshRole role = config.role;
  const MeshServing& services = config.services;
  if (role != MeshRole::ServingNode &&
      (services.circuit_relay || services.media_relay || services.dht || services.directory)) {
    std::string served;
    for (const auto& [on, name] :
         {std::pair{services.circuit_relay, "circuit_relay"}, std::pair{services.media_relay, "media_relay"},
          std::pair{services.dht, "dht"}, std::pair{services.directory, "directory"}}) {
      if (on) {
        served += (served.empty() ? "" : ", ") + std::string(name);
      }
    }
    return Error("mesh host: role " + std::string(MeshRoleName(role)) + " serves " + served +
                 ": a host serving others is a serving_node (set MeshHostConfig::role)");
  }
  const bool serves_others = role == MeshRole::ServingNode;
  serves_others_ = serves_others;
  punch_introducer_ = config.punch_introducer;
  role_ = role;
  // The role's preset with the configuration's overrides (MeshLimits), checked before the socket is bound: a bad value
  // fails the start instead of running with it.
  limits_ = EffectiveLimits(role, config.limits);
  pp::amp::PeerLinkConfig link_config = MakeMeshLinkConfig(limits_);
  if (auto valid = pp::amp::ValidatePeerLinkConfig(link_config); !valid) {
    return valid.error();
  }
  pp::adp::UdpSocketOptions socket_options;
  if (serves_others) {
    socket_options.receive_buffer_bytes = kServerUdpBufferBytes;
    socket_options.send_buffer_bytes = kServerUdpBufferBytes;
  }
  auto bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V6({}, config.amp_udp_port), socket_options);
  if (!bound) {
    bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V4(0, 0, 0, 0, config.amp_udp_port), socket_options);
  }
  if (!bound) {
    return bound.error();
  }
  // Every send of the stack passes the local network switch (SetLocalNetworkAllowed).
  auto gate = std::make_shared<LocalNetworkGateIo>(std::move(*bound));
  MetricCounter* refused_sends = &metrics_.Counter(
      "pp_local_network_sends_refused", "Sends to the local network refused while it is not allowed, since start");
  gate->SetOnRefused([refused_sends](const pp::adp::IpEndpoint& peer, const bool first) {
    refused_sends->Inc();
    if (first) {
      MeshHostLog().info
          << "local network not allowed: refused sending to " << LogLinkEndpoint(peer)
          << " (each destination logged once; pp_local_network_sends_refused counts every send)"; // log-text: LogLinkEndpoint writes it by LogIpv4 / LogIpv6
    }
  });
  {
    std::lock_guard lock(local_network_mu_); // a SetLocalNetworkAllowed racing the start lands on the gate either way
    gate->SetAllowed(local_network_allowed_);
    local_network_gate_ = gate;
  }
  std::shared_ptr<pp::adp::DatagramIo> io = gate;
  io_ = io;
  amp_clock_ = std::make_shared<pp::adp::WallClock>();

  pp::amp::AmpStack::Config amp_cfg;
  amp_cfg.identity = std::move(identity);
  amp_cfg.local_peer_id = *peer_id;
  amp_cfg.link_config = std::move(link_config);
  max_links_ = amp_cfg.link_config.max_links;

  auto stack = pp::amp::AmpStack::Create(std::move(io), amp_clock_, std::move(amp_cfg));
  if (!stack) {
    return stack.error();
  }

  auto listen = pp::amp::FormatAdpMultiaddr((*stack)->LocalEndpoint(), *peer_id);
  if (!listen) {
    return listen.error();
  }

  (*stack)->Start();
  // Amp UDP accept is always on (Clients need inbound Amp for dial-back / LAN). Amp caps accepted associations from
  // the link config itself (v7.2).
  (*stack)->Runtime().SetAcceptInbound(true);
  SetAmpListenMultiaddr(*listen);
  (*stack)->Runtime().SetLocalListenMultiaddrs({*listen});
  // Every protocol this host serves registers a handler: refuse opens for anything else, so a peer
  // asking for a service we do not run (e.g. broadcast admission on a plain relay or node) fails
  // at once instead of waiting out its request timeout.
  (*stack)->Runtime().SetRefuseUnhandledOpens(true);
  amp_ = std::move(*stack);
  // The role's lane turn budget (a device's 10 ms; a serving node none), and the host's slow-turn observers.
  amp_->Runtime().SetTurnBudget(limits_.turn_budget.value_or(std::chrono::microseconds(0)));
  ApplySlowTurnReporter();
  ApplyLinkStatePublishing();
  WatchSocketChecks();
  ApplyAddressDisclosureToAmp();
  BindAttachedNetworks();
  InstallMeshLinkEventLog(amp_->Runtime(), [this](const pp::adp::IpEndpoint& endpoint) {
    std::lock_guard lock(published_mu_);
    return published_ && published_(endpoint);
  });
  InstallMeshLinkMetrics(amp_->Runtime(), metrics_);
  parties_->Clear(); // from this start
  MeshPartiesLog::Install(parties_, amp_->Runtime());
  {
    // The device's conditions told before Amp ran: its policy holds from the start.
    std::lock_guard lock(device_conditions_mu_);
    device_policy_runtime_ = &amp_->Runtime();
    device_policy_runtime_->SetTrafficPolicy(DecideDeviceTrafficPolicy(device_conditions_));
  }
  chat_links_ = NewAmpChatPeerLinks(amp_->Runtime()); // the earlier links went after the earlier runtime (Start's Stop)
  ApplyAmpAdvertisement(config);
  circuit_capacity_ = config.capacity; // for its circuit relay's server, built with the hosting (MB006)
  EnsureAmpL4Coordinators();
  host_dht_ = services.dht;
  host_directory_ = services.directory;
  StartAmpL4Hosting(services.circuit_relay, services.media_relay, services.dht, services.directory);
  if (amp_media_relay_server_) {
    amp_media_relay_server_->SetVideoPolicy(config.media_relay_video);
    amp_media_relay_server_->SetDataPolicy(config.media_relay_data);
    amp_media_relay_server_->SetMaxSessions(config.capacity.group_calls);
  }
  StartOwnedThreads();
  return Roe<void>();
}

void MeshHost::StartOwnedThreads() {
  if (!amp_) {
    return;
  }
  l4_on_workers_.store(true, std::memory_order_release);
  if (!driver_ || !driver_->IsRunning()) {
    // Amp's driver is the runtime's only driver: a drive from any other thread is refused (and counted). Idle, it
    // waits on the socket until the runtime's next deadline; work another thread puts on the lane wakes it.
    driver_ = std::make_unique<pp::amp::AmpDriver>(amp_->Runtime());
    driver_->Start();
  }
}

void MeshHost::StopOwnedThreads() {
  if (driver_) {
    driver_->Stop(); // releases the runtime and clears its wake handler
    driver_.reset();
  }
  l4_on_workers_.store(false, std::memory_order_release);
}

void MeshHost::WatchSocketChecks() {
  if (amp_) {
    amp_->Runtime().SetSocketCheckObserver([this](const pp::amp::SocketCheck& check) { OnSocketCheck(check); });
  }
}

namespace {

pp::amp::SocketCheckReason ToAmp(const UdpSocketCheckReason reason) {
  switch (reason) {
    case UdpSocketCheckReason::NetworkChange:
      return pp::amp::SocketCheckReason::NetworkChange;
    case UdpSocketCheckReason::ReceiveError:
      return pp::amp::SocketCheckReason::ReceiveError;
    case UdpSocketCheckReason::Requested:
      break;
  }
  return pp::amp::SocketCheckReason::Requested;
}

UdpSocketCheckReason FromAmp(const pp::amp::SocketCheckReason reason) {
  switch (reason) {
    case pp::amp::SocketCheckReason::NetworkChange:
      return UdpSocketCheckReason::NetworkChange;
    case pp::amp::SocketCheckReason::ReceiveError:
      return UdpSocketCheckReason::ReceiveError;
    case pp::amp::SocketCheckReason::Requested:
      break;
  }
  return UdpSocketCheckReason::Requested;
}

} // namespace

void MeshHost::OnSocketCheck(const pp::amp::SocketCheck& amp_check) {
  UdpSocketCheck check;
  check.reason = FromAmp(amp_check.reason);
  check.was_alive = amp_check.was_alive;
  check.reopened = amp_check.reopened;
  check.port_changed = amp_check.port_changed;
  check.alive = amp_check.alive;
  check.error = amp_check.error;
  if (check.reopened && amp_) {
    MeshHostLog().warning << "udp socket was dead (" << check.error << "); reopened on "
                          << (check.port_changed ? "another port " : "port ") << amp_->LocalEndpoint().port;
    if (check.port_changed) {
      OnAmpPortChanged(); // before the observer: a holder of the address reads it again when told
    }
    // Amp probed the links, as after a network change; this host learns its addresses again.
    const uint64_t gen = network_change_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    MakeL4IoAfter()(kReachabilityReprobeAfterNetworkChange, [this, gen]() { ReprobeAfterNetworkChange(gen, 5); });
  } else if (!check.alive) {
    MeshHostLog().warning << "udp socket dead and not reopened: " << check.error;
  }
  if (on_udp_socket_check_) {
    on_udp_socket_check_(check);
  }
}

void MeshHost::OnAmpPortChanged() {
  // The address the host listened on, at the socket's new port: an attached stack's address keeps its host.
  const uint16_t port = amp_->LocalEndpoint().port;
  auto moved = AdpListenAtPort(AmpListenMultiaddr(), port);
  if (!moved) {
    // The check still says port_changed: what the host states of its addresses stays at the old port.
    MeshHostLog().warning << "udp socket reopened on another port (" << port
                          << "); the listen address cannot follow it and keeps the old port";
    return;
  }
  SetAmpListenMultiaddr(std::move(*moved));
  // Amp's own listen addresses and the punch candidates; the DHT record follows at its next check (DhtClient, 1 s).
  RefreshAdvertisedListenAddrs();
  if (on_addresses_moved_) {
    on_addresses_moved_();
  }
}

std::function<void(std::function<void()>)> MeshHost::MakeL4WorkerPost(std::shared_ptr<pp::Executor> executor) const {
  return [this, executor = std::move(executor)](std::function<void()> task) {
    PostOrRun(l4_on_workers_.load(std::memory_order_acquire) ? executor : nullptr, std::move(task));
  };
}

std::shared_ptr<pp::SerialExecutor> MeshHost::IoLane() const {
  return amp_ ? amp_->Runtime().IoExecutor() : nullptr;
}

std::function<void(std::function<void()>)> MeshHost::MakeL4IoPost() const {
  return [self = const_cast<MeshHost*>(this)](std::function<void()> task) {
    if (self->amp_ && task) {
      self->amp_->Runtime().PostToIo(std::move(task));
    }
  };
}

std::function<void(std::chrono::milliseconds, std::function<void()>)> MeshHost::MakeL4IoAfter() const {
  return [self = const_cast<MeshHost*>(this)](std::chrono::milliseconds delay, std::function<void()> task) {
    if (self->amp_ && task) {
      self->amp_->Runtime().PostAfter(delay, std::move(task));
    }
  };
}

void MeshHost::EnsureAmpL4Coordinators() {
  if (!amp_) {
    return;
  }
  if (!amp_circuit_hops_) {
    amp_circuit_hops_ = std::make_unique<AmpCircuitHopRegistry>();
  }
  if (!amp_circuit_client_) {
    amp_circuit_client_ = std::make_unique<CircuitClientCoordinator>(amp_->Runtime());
  }
  if (!amp_media_relay_server_) {
    amp_media_relay_server_ = MeshHostInternal::NewMediaRelayServer(amp_->Runtime(), metrics_); // serving nothing yet
  }
  if (!amp_media_relay_client_) {
    amp_media_relay_client_ =
        std::make_unique<MediaRelayClientCoordinator>(amp_->Runtime(), amp_media_relay_server_.get());
  }
  amp_media_relay_server_->SetLoadMonitor(&own_load_);
  amp_media_relay_server_->SetUnreachable([this]() { return Unreachable(); });
  {
    std::lock_guard lock(relay_terms_mu_);
    amp_media_relay_server_->SetTerms(media_relay_terms_);
    amp_media_relay_server_->SetQuoteHook(media_relay_quote_hook_);
  }
  amp_circuit_client_->SetPeerLoadBook(&peer_loads_);
  amp_media_relay_client_->SetPeerLoadBook(&peer_loads_);
  if (load_tick_ == 0 && max_links_ > 0) {
    // Every service needs a link per client: the table's fill is a pressure on
    // each (sampled once a second). The levels for the operator too:
    // pp_service_load{service} (1 open, 2 busy, 3 full, 4 draining) and the
    // worst pressure behind it.
    struct Gauges {
      MetricGauge* level = nullptr;
      MetricGauge* pressure = nullptr;
    };
    auto gauges = std::make_shared<std::array<Gauges, kMeshServiceCount>>();
    for (const MeshService service : {MeshService::Park, MeshService::Relay, MeshService::MediaRelay}) {
      const MetricLabels labels = {{"service", MeshServiceName(service)}};
      (*gauges)[static_cast<size_t>(service)] = {
          &metrics_.Gauge("pp_service_load",
                          "This node's level per service: 1 open, 2 busy, 3 "
                          "full, 4 draining",
                          labels),
          &metrics_.Gauge("pp_service_pressure", "The worst pressure behind the level (0..1)", labels)};
    }
    // The pump's busy share and the socket's kernel drops: what saturates a node before any count does (a stress
    // lab, 2026-11-06 — a node at 30 s of delay still counted itself open).
    MetricGauge* io_busy =
        &metrics_.Gauge("pp_io_busy_fraction", "Share of the last second the mesh pump worked (0..1)");
    MetricGauge* udp_drops =
        &metrics_.Gauge("pp_udp_receive_drops", "Datagrams the kernel dropped for want of receive buffer, since start");
    MetricGauge* udp_rcvbuf = &metrics_.Gauge("pp_udp_receive_buffer_bytes", "The socket's granted receive buffer");
    MetricGauge* refused_busy =
        &metrics_.Gauge("pp_link_inbound_refused_busy",
                        "New inbound links refused before their handshake while the pump was saturated, since start");
    struct Sample {
      int64_t at_ms = 0;
      uint64_t drops = 0;
      double drop_pressure = 0.0; // smoothed: one burst is not a full node
      ServiceLoad pump_level = ServiceLoad::Open;
    };
    auto sample = std::make_shared<Sample>();
    if (serves_others_) {
      // A saturated pump takes no newcomer: its handshake (an ML-DSA signature and checks) is refused before it
      // starts, and the CPU stays with the links the node has — parked phones' keepalives and renewals. Clients
      // that ignore "full" re-knocking every round saturated a node at the edge of losing them (a stress lab,
      // 2026-11-09). The same lines as a level, with their gap: closed from 0.95 busy, open again below 0.90.
      amp_->Runtime().SetInboundAdmission([this]() { return !pump_saturated_.load(std::memory_order_relaxed); });
    }
    // Once a second (it samples a second's busy share and drops), whether or not anything else is due.
    load_tick_ = amp_->Runtime().AddIoDueTick(
        [this, sample, gauges, io_busy, udp_drops, udp_rcvbuf, refused_busy]() -> std::chrono::milliseconds {
          const int64_t now = PeerLoadBook::NowMs();
          if (now - sample->at_ms < 1000 || !amp_) {
            return std::chrono::milliseconds(std::clamp<int64_t>(1000 - (now - sample->at_ms), 1, 1000));
          }
          const double seconds = sample->at_ms == 0 ? 1.0 : static_cast<double>(now - sample->at_ms) / 1000.0;
          sample->at_ms = now;
          const double links = static_cast<double>(amp_->Runtime().CountLinks()) / static_cast<double>(max_links_);
          const double busy = driver_ && driver_->IsRunning() ? driver_->BusyFraction() : 0.0;
          io_busy->Set(busy);
          sample->pump_level = NextServiceLoad(sample->pump_level, busy, false);
          pump_saturated_.store(serves_others_ && sample->pump_level == ServiceLoad::Full, std::memory_order_relaxed);
          refused_busy->Set(static_cast<double>(amp_->Runtime().InboundRefusedByAdmission()));
          if (const auto stats = io_ ? io_->Stats() : std::nullopt) {
            udp_rcvbuf->Set(static_cast<double>(stats->receive_buffer_bytes));
            if (stats->receive_drops) {
              const uint64_t drops = *stats->receive_drops;
              const double rate = drops >= sample->drops ? static_cast<double>(drops - sample->drops) / seconds : 0.0;
              sample->drops = drops;
              sample->drop_pressure = 0.5 * sample->drop_pressure + 0.5 * DropRatePressure(rate);
              udp_drops->Set(static_cast<double>(drops));
            }
          }
          for (const MeshService service : {MeshService::Park, MeshService::Relay, MeshService::MediaRelay}) {
            own_load_.SetPressure(service, "links", links);
            own_load_.SetPressure(service, "io", busy);
            own_load_.SetPressure(service, "udp_drops", sample->drop_pressure);
            const Gauges& g = (*gauges)[static_cast<size_t>(service)];
            g.level->Set(static_cast<double>(own_load_.Level(service)));
            g.pressure->Set(own_load_.Pressure(service));
          }
          return std::chrono::seconds(1);
        });
  }
  auto post_worker = MakeL4WorkerPost(executors_.work);
  if (!amp_dial_back_server_ && serves_others_) {
    // Probes go to seeds, and a seed is a node: a device answers none (MB006).
    amp_dial_back_server_ = std::make_unique<DialBackServer>(amp_->Runtime());
  }
  if (!amp_dial_back_) {
    amp_dial_back_ = std::make_unique<DialBackClient>(amp_->Runtime());
  }
  if (!amp_punch_) {
    amp_punch_ = std::make_unique<AmpPunchCoordinator>(amp_->Runtime(), metrics_);
    amp_punch_->SetAddressDisclosure(address_disclosure_.load(std::memory_order_acquire));
    amp_punch_->SetIntroducer(punch_introducer_);
  }
  if (!amp_dht_) {
    amp_dht_ = std::make_unique<AmpDhtProtocol>(amp_->Runtime(), post_worker);
    if (device_signer_) {
      amp_dht_->SetDeviceSigner(device_signer_, device_public_key_); // the self record is signed as the handshakes are
    }
    // Self-publish when due, on the lane with the rest of the DHT's state.
    dht_tick_ = amp_->Runtime().AddIoDueTick([dht = amp_dht_.get()]() {
      dht->Tick();
      return dht->TickInterval();
    });
  }
  if (!amp_directory_) {
    amp_directory_ = std::make_unique<AmpDirectoryProtocol>(amp_->Runtime(), post_worker);
  }
}

void MeshHost::StartAmpL4Hosting(const bool host_circuit, const bool host_media, const bool host_dht,
                                 const bool host_directory, const bool refresh_listen_addrs) {
  EnsureAmpL4Coordinators();
  host_dht_ = host_dht;
  host_directory_ = host_directory;
  // Always accept nested Session carriers so NAT call-media (A024) works without hosting circuit.
  if (amp_) {
    amp_->Runtime().EnableNestedCarrierAccept(true);
  }
  // The circuit relay's server only when it is served (MB006); a server already built keeps running, gated below.
  if (host_circuit) {
    (void)EnsureCircuitRelayServer();
  }
  if (amp_circuit_client_ && !amp_circuit_client_->IsStarted()) {
    amp_circuit_client_->Start();
  }
  if (amp_media_relay_server_ && !amp_media_relay_server_->IsStarted()) {
    amp_media_relay_server_->Start();
  }
  if (amp_media_relay_client_ && !amp_media_relay_client_->IsStarted()) {
    amp_media_relay_client_->Start();
  }
  if (amp_dial_back_server_ && !amp_dial_back_server_->IsStarted()) {
    amp_dial_back_server_->Start();
  }
  if (amp_dial_back_ && !amp_dial_back_->IsStarted()) {
    amp_dial_back_->Start();
  }
  if (amp_punch_ && !amp_punch_->IsStarted()) {
    amp_punch_->Start();
  }
  if (refresh_listen_addrs) {
    RefreshAdvertisedListenAddrs();
  }
  // The DHT's and the directory's servers only when they are served (MB006); their clients on every host.
  if (amp_dht_) {
    RunOnLane([this, host_dht]() {
      amp_dht_->SetServing(host_dht);
      if (!amp_dht_->IsStarted()) {
        amp_dht_->Start();
      }
    });
  }
  if (amp_directory_) {
    amp_directory_->SetServing(host_directory);
    if (!amp_directory_->IsStarted()) {
      amp_directory_->Start();
    }
  }
  if (CircuitRelayServer* circuit = CircuitServerNow()) {
    circuit->SetServeInbound(host_circuit);
  }
  if (amp_media_relay_server_) {
    amp_media_relay_server_->SetServeInbound(host_media);
  }
  // What this node's replies say its levels of ("loads"): the services it serves.
  own_load_.SetServed(MeshService::Park, host_circuit);
  own_load_.SetServed(MeshService::Relay, host_circuit);
  own_load_.SetServed(MeshService::MediaRelay, host_media);
  MeshHostConfig hosting;
  hosting.services = MeshServing{
      .circuit_relay = host_circuit, .media_relay = host_media, .dht = host_dht, .directory = host_directory};
  ApplyAmpAdvertisement(hosting);
  // The bootstrap (MB001, MB002): the seeds' and nodes' endpoints, the query peers, this host's own directory row.
  ApplyBootstrap();
  ApplyOwnDirectoryRow();
}

void MeshHost::StopAmp() {
  if (amp_) {
    amp_->Runtime().EnableNestedCarrierAccept(false);
  }
  // 1. Stop L4 while MeshPump still drives: completions they post during Stop still run.
  if (amp_punch_) {
    amp_punch_->Stop();
  }
  if (amp_dial_back_) {
    amp_dial_back_->Stop();
  }
  if (amp_dial_back_server_) {
    amp_dial_back_server_->Stop();
  }
  if (amp_directory_) {
    amp_directory_->Stop();
  }
  if (amp_dht_) {
    amp_dht_->Stop();
  }
  if (amp_media_relay_client_) {
    amp_media_relay_client_->Stop();
  }
  if (amp_media_relay_server_) {
    amp_media_relay_server_->Stop();
  }
  if (amp_circuit_client_) {
    amp_circuit_client_->Stop();
  }
  if (amp_circuit_server_) {
    amp_circuit_server_->Stop();
  }
  if (amp_circuit_hops_) {
    amp_circuit_hops_->ClearAll();
  }
  // 2. Join MeshPump (its Tick reads the L4 objects), 3. then free them, while Amp is still alive.
  StopOwnedThreads();
  amp_punch_.reset();
  amp_dial_back_.reset();
  amp_dial_back_server_.reset();
  amp_directory_.reset();
  if (amp_ && dht_tick_ != 0) {
    amp_->Runtime().RemoveIoTick(std::exchange(dht_tick_, 0)); // nothing drives now: MeshPump joined
  }
  if (amp_ && load_tick_ != 0) {
    amp_->Runtime().RemoveIoTick(std::exchange(load_tick_, 0));
  }
  amp_dht_.reset();
  amp_media_relay_client_.reset();
  amp_media_relay_server_.reset();
  amp_circuit_client_.reset();
  {
    std::lock_guard lock(circuit_server_mu_);
    amp_circuit_server_.reset();
    circuit_admission_.reset(); // per run, as the server's own policy was
  }
  circuit_capacity_ = {};
  amp_circuit_hops_.reset();
  if (amp_) {
    {
      std::lock_guard lock(device_conditions_mu_);
      device_policy_runtime_ = nullptr; // the conditions are kept for the next start
    }
    {
      std::lock_guard lock(attached_mu_);
      attached_runtime_ = nullptr; // a listing ending from here on gives it nothing; one giving it now is waited out
      attached_.networks.clear();  // no Amp holds them
    }
    amp_->Stop();
    amp_.reset();
    io_.reset();
    {
      std::lock_guard lock(local_network_mu_);
      local_network_gate_.reset();
    }
    blocked_listener_amp_ = nullptr; // its listener went with it
  }
  // After the driver is joined (StopOwnedThreads: no turn runs from then on) and the runtime is gone (its stop drops
  // its queue): work the lane held for the links (the dial registry's posts) went with it unrun.
  chat_links_.reset();
  amp_clock_.reset();
  SetAmpListenMultiaddr({});
  amp_last_error_.clear();
}

Roe<void> MeshHost::AttachAmpStack(std::unique_ptr<pp::amp::AmpStack> stack, std::string listen_multiaddr,
                                   const AttachDrive drive) {
  if (!stack) {
    return Error("mesh host: null AmpStack");
  }
  StopAmp();
  amp_ = std::move(stack);
  ApplySlowTurnReporter(); // a harness's stack keeps its own turn budget (no role here)
  ApplyLinkStatePublishing();
  WatchSocketChecks();
  ApplyAddressDisclosureToAmp();
  BindAttachedNetworks();
  amp_->Start();
  SetAmpListenMultiaddr(listen_multiaddr);
  if (!listen_multiaddr.empty()) {
    amp_->Runtime().SetLocalListenMultiaddrs({listen_multiaddr});
  }
  chat_links_ = NewAmpChatPeerLinks(amp_->Runtime()); // the earlier links went after the earlier runtime (StopAmp)
  EnsureAmpL4Coordinators();
  // Tests / AttachAmpStack: start outbound-capable L4 without inbound hosting unless configured.
  // Keep the caller-supplied listen multiaddr — LAN refresh would replace MemoryDatagramIo
  // synthetic addrs (e.g. 10.0.0.1) with real NIC IPs.
  // Manual: no MeshPump — harnesses call Tick() (VirtualClock is not pump-safe).
  StartAmpL4Hosting(false, false, false, false, /*refresh_listen_addrs=*/false);
  InstallMeshLinkMetrics(amp_->Runtime(), metrics_);
  parties_->Clear();
  MeshPartiesLog::Install(parties_, amp_->Runtime());
  if (drive == AttachDrive::MeshPump) {
    InstallMeshLinkEventLog(amp_->Runtime(), [this](const pp::adp::IpEndpoint& endpoint) {
      std::lock_guard lock(published_mu_);
      return published_ && published_(endpoint);
    });
    StartOwnedThreads();
    return Roe<void>();
  }
  return Roe<void>();
}

void MeshHost::ApplyAmpAdvertisement(const MeshHostConfig& config) {
  if (!amp_) {
    return;
  }
  // The app's protocols (AdvertiseProtocols), then the mesh's own.
  std::vector<std::string> protocols = AppProtocols();
  if (amp_dial_back_server_) {
    protocols.push_back(kDialBackProtocolId);
  }
  protocols.push_back(kAmpPunchProtocolId);
  if (config.services.circuit_relay) {
    protocols.push_back(kCircuitRelayProtocolId);
  }
  if (config.services.media_relay) {
    protocols.push_back(kMediaRelayProtocolId);
  }
  if (config.services.dht) {
    protocols.push_back(kDhtProtocolId);
  }
  if (config.services.directory) {
    protocols.push_back(kDirectoryProtocolId);
  }
  amp_->Runtime().SetAdvertisedProtocols(std::move(protocols));
}

void MeshHost::Stop() {
  HostNetIfHolds().Drop(this); // no listing posted through this host's worker from here on
  // The scrape-time metrics read what goes below: removed first (waiting out a scrape under way), the stopped mesh's
  // written once, and the collector back at Start.
  operator_metrics_.Reset();
  WriteStoppedOperatorMetrics();
  climb_gen_.fetch_add(1, std::memory_order_acq_rel); // no more periodic climbs
  // The router mapping goes with the host (HR001): deleted, not left to its lease. Then retire the probe (its
  // destructor waits for a step running on the lane), so no `on_updated` runs while the Amp stack below goes away.
  // Reachability() stays valid (a fresh engine).
  reachability_->ReleaseRouterMapping();
  reachability_ = std::make_unique<ReachabilityEngine>();
  if (amp_circuit_client_) {
    amp_circuit_client_->AbortInflight();
  }
  if (CircuitRelayServer* circuit = CircuitServerNow()) {
    circuit->AbortInflight();
  }
  if (amp_media_relay_client_) {
    amp_media_relay_client_->AbortInflight();
  }
  if (amp_media_relay_server_) {
    amp_media_relay_server_->AbortInflight();
  }
  StopAmp();
  device_signer_ = nullptr;
  device_public_key_.clear();
  {
    std::lock_guard lock(bootstrap_mu_);
    bootstrap_peers_.clear();
    dht_config_.reset();
    directory_config_.reset();
    dht_derives_keys_ = false;
    directory_derives_keys_ = false;
  }
  advertise_multiaddrs_.clear();
  {
    std::lock_guard lock(published_mu_);
    published_ = {};
  }
}

void MeshHost::Tick() {
  if (amp_) {
    // Sole Drive entry for this host. L4 must not call Tick to progress —
    // exclusive Amp Drive (docs/THREADING.md). Nested Drive is refused by AmpRuntime; under MeshPump a
    // drive from another thread is too. The DHT's self-publish is an io tick, inside the drive.
    amp_->Runtime().Drive();
  }
}

void MeshHost::RunOnLane(const std::function<void()>& task) {
  if (auto lane = IoLane()) {
    lane->RunAndWait(task);
  } else {
    task();
  }
}

bool MeshHost::IsRunning() const {
  return static_cast<bool>(amp_);
}

std::string MeshHost::AmpListenMultiaddr() const {
  std::lock_guard lock(listen_mu_);
  return amp_listen_multiaddr_;
}

void MeshHost::SetAmpListenMultiaddr(std::string listen) {
  std::lock_guard lock(listen_mu_);
  amp_listen_multiaddr_ = std::move(listen);
}

std::vector<std::string> MeshHost::AdvertisedListenMultiaddrs() const {
  const std::string listen = AmpListenMultiaddr();
  if (!amp_ || listen.empty()) {
    return {};
  }
  const auto observed = CollectAmpObservedAddrs(listen, amp_->LocalPeerId(), reachability_->Snapshot());
  auto merged = observed.MergedForAdvertise();
  if (merged.empty()) {
    merged.push_back(listen);
  }
  return merged;
}

void MeshHost::RefreshAdvertisedListenAddrs() {
  const std::string listen = AmpListenMultiaddr();
  if (!amp_ || listen.empty()) {
    return;
  }
  const auto observed = CollectAmpObservedAddrs(listen, amp_->LocalPeerId(), reachability_->Snapshot());
  auto merged = observed.MergedForAdvertise();
  if (merged.empty()) {
    merged.push_back(listen);
  }
  amp_->Runtime().SetLocalListenMultiaddrs(std::move(merged));
  if (amp_punch_) {
    amp_punch_->SetLocalCandidateAddrs(observed.MergedForPunch());
  }
}

DialBackClient* MeshHost::AmpDialBack() {
  return amp_dial_back_.get();
}

AmpPunchCoordinator* MeshHost::AmpPunch() {
  return amp_punch_.get();
}

void MeshHost::SetAddressDisclosure(const AddressDisclosureGate* gate) {
  address_disclosure_.store(gate, std::memory_order_release);
  if (amp_punch_) {
    amp_punch_->SetAddressDisclosure(gate);
  }
  ApplyAddressDisclosureToAmp();
}

void MeshHost::BindAttachedNetworks() {
  pp::amp::AmpRuntime* runtime = amp_ ? &amp_->Runtime() : nullptr;
  {
    std::lock_guard lock(attached_mu_);
    attached_runtime_ = runtime;
    attached_.networks.clear(); // a new runtime holds none
    listed_since_bind_ = false;
  }
  if (!runtime) {
    return;
  }
  // Read with no lock held: the reading may be listed here, and a listing tells this host (OnListedNetworks). A listing
  // kept after this bind is given by its own call; this reading is given only when none was since, so an older one
  // never follows a newer.
  const std::vector<std::string> networks = reachability_netif::NetIfSnapshot::Current()->attached_networks;
  std::lock_guard lock(attached_mu_);
  if (attached_runtime_ == runtime && !listed_since_bind_) {
    ApplyAttachedNetworksLocked(networks);
  }
}

void MeshHost::OnListedNetworks(const std::vector<std::string>& networks) {
  std::lock_guard lock(attached_mu_);
  if (!attached_runtime_) {
    return; // no Amp running: the next bind gives it the reading
  }
  listed_since_bind_ = true;
  ApplyAttachedNetworksLocked(networks);
}

void MeshHost::ApplyAttachedNetworksLocked(std::vector<std::string> networks) {
  constexpr size_t kMaxNetworks = 64; // Amp refuses a longer list whole
  const size_t listed = networks.size();
  if (listed > kMaxNetworks) {
    networks.resize(kMaxNetworks);
  }
  if (networks == attached_.networks) {
    return; // the runtime holds them already
  }
  // Each network as the log rule writes an address (common/LogText.h, by LogAddress: a public one by its network part,
  // `203.0.113.x/24`, a local one whole), then its prefix length.
  std::string joined;
  for (const std::string& network : networks) {
    if (!joined.empty()) {
      joined += ',';
    }
    const size_t slash = network.find('/');
    joined += logging::LogAddress(std::string_view(network).substr(0, slash));
    if (slash != std::string::npos) {
      joined += network.substr(slash);
    }
  }
  if (auto set = attached_runtime_->SetAttachedNetworks(networks); !set) {
    ++attached_.sets_refused;
    MeshHostLog().warning << "attached networks refused count=" << networks.size() << " error=" << set.error().message;
    return;
  }
  ++attached_.sets_applied;
  attached_.networks = std::move(networks);
  if (listed > kMaxNetworks) {
    MeshHostLog().info << "attached networks set count=" << attached_.networks.size() << " networks=" << joined
                       << " listed=" << listed;
  } else {
    MeshHostLog().info << "attached networks set count=" << attached_.networks.size() << " networks=" << joined;
  }
}

MeshAttachedNetworks MeshHost::AttachedNetworks() const {
  std::lock_guard lock(attached_mu_);
  return attached_;
}

void MeshHost::ApplyAddressDisclosureToAmp() {
  if (!amp_) {
    return;
  }
  // ch0 capability: our listen multiaddrs go only to peers that may learn our address (privacy Y2).
  pp::amp::ListenAddrDisclosure disclosure;
  if (const AddressDisclosureGate* gate = address_disclosure_.load(std::memory_order_acquire)) {
    disclosure = [gate](const std::string& remote_peer_id) { return gate->AllowsDirect(remote_peer_id); };
  }
  amp_->Runtime().SetListenAddrDisclosure(std::move(disclosure));
  if (blocked_listener_amp_ != amp_.get()) {
    blocked_listener_amp_ = amp_.get();
    // A Blocked peer's link is dropped as soon as it connects (either direction). The drop is scheduled (never inline
    // on the event stack); the listener dies with this Amp stack.
    auto& runtime = amp_->Runtime();
    (void)runtime.AddLinkEventListener([this, &runtime](const pp::amp::LinkEvent& event) {
      const AddressDisclosureGate* gate = address_disclosure_.load(std::memory_order_acquire);
      if (event.kind == pp::amp::LinkEvent::Kind::Connected && gate && gate->IsBlocked(event.peer_id)) {
        MeshHostLog().info << "dropping a Blocked peer's link peer=" << logging::LogId(event.peer_id);
        (void)runtime.RequestDropLink(event.peer_id);
      }
    });
  }
}

AmpDhtProtocol* MeshHost::AmpDht() {
  return amp_dht_.get();
}

AmpDirectoryProtocol* MeshHost::AmpDirectory() {
  return amp_directory_.get();
}

void MeshHost::ConfigureAmpDht(AmpDhtProtocolConfig config) {
  if (!amp_dht_) {
    return;
  }
  // The publish gate and the published addresses follow the network (docs/DHT.md § 4.5).
  if (!config.current_listen_multiaddrs) {
    // The same addresses as the host's directory row (AdvertisedAddresses: configured first, then usable observed,
    // dial-worthy), read at each publish (v13.10; before, the usable observed ones alone).
    config.current_listen_multiaddrs = [this]() { return AdvertisedAddresses(); };
  }
  if (!config.current_relays) {
    config.current_relays = [this]() { return AdvertisedRelays(); }; // HR005: the record names them, signed
  }
  if (!config.may_publish) {
    // Not while Blocked, unless parked: a relayed host is dialable through the relays its record names (HR005).
    config.may_publish = [this]() {
      const ReachabilitySnapshot snap = reachability_->Snapshot();
      return snap.status != ReachabilityStatus::Blocked || snap.verdict.path == ReachPath::Relayed;
    };
  }
  if (config.listen_multiaddrs.empty()) {
    config.listen_multiaddrs = AdvertisedAddresses();
  }
  if (device_signer_) {
    crypto::WipeWhole(config.device_signing_secret); // the host's signer signs: no copy of the config keeps the key
  }
  {
    // No query peers of its own: the mesh's (MB001), kept current as the seeds and the directory change.
    std::lock_guard lock(bootstrap_mu_);
    dht_derives_keys_ = !config.query_peer_keys.has_value();
    dht_config_ = config;
  }
  if (!config.query_peer_keys) {
    config.query_peer_keys = QueryPeerKeys();
  }
  RunOnLane([&]() { amp_dht_->Configure(std::move(config)); }); // its tick reads the config there
}

MeshHostConfig MeshHost::CurrentHosting() const {
  MeshHostConfig hosting;
  const CircuitRelayServer* circuit = CircuitServerNow();
  hosting.services.circuit_relay = circuit && circuit->ServeInbound();
  hosting.services.media_relay = amp_media_relay_server_ && amp_media_relay_server_->ServeInbound();
  hosting.services.dht = host_dht_;
  hosting.services.directory = host_directory_;
  return hosting;
}

std::vector<std::string> MeshHost::AppProtocols() const {
  return owner_lists_->List(MeshOwnerLists::Kind::AppProtocols); // registration order, each once
}

void MeshHost::RefreshAmpDhtHosting(const bool host_dht) {
  host_dht_ = host_dht;
  if (!amp_) {
    return;
  }
  if (amp_dht_) {
    RunOnLane([this, host_dht]() {
      amp_dht_->SetServing(host_dht);
      if (host_dht) {
        amp_dht_->Tick();
      }
    });
  }
  ApplyAmpAdvertisement(CurrentHosting());
}

void MeshHost::ConfigureAmpDirectory(AmpDirectoryProtocolConfig config) {
  if (!amp_directory_) {
    return;
  }
  {
    // No query peers of its own: the mesh's (MB001), kept current as the seeds and the directory change.
    std::lock_guard lock(bootstrap_mu_);
    directory_derives_keys_ = !config.query_peer_keys.has_value();
    directory_config_ = config;
  }
  if (!config.query_peer_keys) {
    config.query_peer_keys = DirectoryQueryPeerKeys();
  }
  amp_directory_->Configure(std::move(config));
}

void MeshHost::RefreshAmpDirectoryHosting(const bool host_directory) {
  host_directory_ = host_directory;
  if (!amp_) {
    return;
  }
  if (amp_directory_) {
    amp_directory_->SetServing(host_directory);
  }
  ApplyAmpAdvertisement(CurrentHosting());
}

AmpReachabilityProbeDeps MeshHost::MakeReachabilityDeps(bool try_upnp_first) const {
  AmpReachabilityProbeDeps deps;
  if (!amp_ || !amp_dial_back_) {
    return deps;
  }
  deps.links = &amp_->Runtime();
  deps.dial_back = amp_dial_back_.get();
  deps.amp_listen_multiaddr = AmpListenMultiaddr();
  deps.local_peer_id = amp_->LocalPeerId();
  deps.bootstrap_peers = bootstrap_peers_;
  deps.advertised_multiaddrs = advertise_multiaddrs_;
  deps.post_worker = MakeL4WorkerPost(executors_.blocking); // UPnP discovery blocks (~2 s)
  deps.post_io = MakeL4IoPost();
  deps.post_after = MakeL4IoAfter();
  deps.lane = IoLane();
  deps.router_mapping = try_upnp_first;
  return deps;
}

void MeshHost::StartReachabilityProbe(bool try_upnp_first) {
  if (!amp_ || !amp_dial_back_) {
    return;
  }
  reachability_->StartProbe(MakeReachabilityDeps(try_upnp_first || router_mapping_));
}

void MeshHost::ScheduleClimb(const std::chrono::seconds after) {
  const uint64_t gen = climb_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
  MakeL4IoAfter()(std::chrono::duration_cast<std::chrono::milliseconds>(after), [this, gen]() {
    if (gen != climb_gen_.load(std::memory_order_acquire) || !amp_) {
      return; // superseded, or stopped
    }
    StartReachabilityProbe(router_mapping_);
  });
}

void MeshHost::OnLocalNetworkChanged(const LocalNetworkChange& change) {
  const LocalNetworkReaction reaction = DecideLocalNetworkReaction(change);
  const uint64_t gen = network_change_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
  MeshHostLog().info << "local network changed online=" << (change.was_online ? 1 : 0) << "->"
                     << (change.online ? 1 : 0) << " attachment_changed=" << (change.attachment_changed ? 1 : 0)
                     << " probe_links=" << (reaction.probe_links ? 1 : 0);
  reachability_netif::NetIfSnapshot::RefreshSoon(); // listed again before the reprobe reads it
  if (!amp_) {
    return;
  }
  if (reaction.probe_links) {
    amp_->Runtime().NotifyNetworkChanged();
    EnsureUdpSocketAlive(UdpSocketCheckReason::NetworkChange); // iOS can kill the socket on a path change
  }
  if (reaction.reprobe_reachability) {
    MakeL4IoAfter()(kReachabilityReprobeAfterNetworkChange, [this, gen]() { ReprobeAfterNetworkChange(gen, 5); });
  }
}

void MeshHost::ReprobeAfterNetworkChange(const uint64_t gen, const int attempts_left) {
  if (gen != network_change_gen_.load(std::memory_order_acquire) || !amp_) {
    return; // superseded by a newer change (it schedules its own)
  }
  const bool probing = reachability_->IsProbing();
  if (probing || reachability_netif::NetIfSnapshot::ListingUnderWay()) {
    // A probe from the old network is still out (its answer would be stale), or the interfaces are still being listed
    // since the change (a probe now would read the old ones): probe after it.
    if (attempts_left > 0) {
      MakeL4IoAfter()(std::chrono::seconds(1),
                      [this, gen, attempts_left]() { ReprobeAfterNetworkChange(gen, attempts_left - 1); });
      return;
    }
    if (probing) {
      return;
    }
    // Still listing after the waits: probe with the reading there is rather than not at all.
  }
  StartReachabilityProbe(false);
}

void MeshHost::SetOnUdpSocketCheck(std::function<void(const UdpSocketCheck&)> on_check) {
  on_udp_socket_check_ = std::move(on_check);
}

void MeshHost::SetLocalNetworkAllowed(const bool allowed) {
  bool changed = false;
  {
    std::lock_guard lock(local_network_mu_);
    changed = local_network_allowed_ != allowed;
    local_network_allowed_ = allowed;
    if (local_network_gate_) {
      local_network_gate_->SetAllowed(allowed);
    }
  }
  if (changed) {
    MeshHostLog().info << "local network " << (allowed ? "allowed" : "not allowed");
  }
}

void MeshHost::SetDeviceConditions(const MeshDeviceConditions& conditions) {
  std::lock_guard lock(device_conditions_mu_);
  if (conditions == device_conditions_) {
    return;
  }
  device_conditions_ = conditions;
  MeshHostLog().info << "device conditions: " << DescribeDeviceConditions(conditions);
  if (device_policy_runtime_) {
    device_policy_runtime_->SetTrafficPolicy(DecideDeviceTrafficPolicy(conditions));
  }
}

MeshDeviceConditions MeshHost::DeviceConditions() const {
  std::lock_guard lock(device_conditions_mu_);
  return device_conditions_;
}

bool MeshHost::LocalNetworkAllowed() const {
  std::lock_guard lock(local_network_mu_);
  return local_network_allowed_;
}

void MeshHost::EnsureUdpSocketAlive(const UdpSocketCheckReason reason) {
  if (amp_) {
    amp_->Runtime().CheckSocket(ToAmp(reason)); // one at a time: a request while one runs joins it
  }
}

void MeshHost::RunReachabilityProbeBlocking(bool try_upnp_first) {
  if (!amp_ || !amp_dial_back_) {
    return;
  }
  reachability_->RunProbeBlocking(MakeReachabilityDeps(try_upnp_first));
}

std::optional<pp::amp::AmpGuest> MeshHost::AmpGuest() {
  if (!amp_) {
    return std::nullopt;
  }
  return amp_->Runtime().Guest();
}

std::string MeshHost::LocalPeerId() const {
  return amp_ ? amp_->LocalPeerId() : std::string{};
}

Roe<void> MeshHost::RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  if (!amp_) {
    return Error("mesh host: Amp is down");
  }
  return amp_->Runtime().RegisterEndpoint(peer_key, multiaddr);
}

void MeshHost::SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features) {
  if (amp_) {
    amp_->Runtime().SetAdvertisedNodeInfo(std::move(node_version), std::move(features));
  }
}

std::optional<pp::amp::CapabilityPayload> MeshHost::RemoteCapability(const std::string& peer_id) const {
  return amp_ ? amp_->Runtime().RemoteCapability(peer_id) : std::nullopt;
}

pp::amp::LinkEventListenerId MeshHost::AddLinkEventListener(pp::amp::LinkEventListener listener) {
  return amp_ ? amp_->Runtime().AddLinkEventListener(std::move(listener)) : pp::amp::LinkEventListenerId{};
}

void MeshHost::RemoveLinkEventListener(const pp::amp::LinkEventListenerId id) {
  if (amp_) {
    amp_->Runtime().RemoveLinkEventListener(id);
  }
}

MeshWireVersions MeshHost::WireVersions() {
  MeshWireVersions v;
  v.amp_wire = pp::adp::kWireVersion;
  v.msh = pp::adp::kMshWireVersion;
  v.dht = kDhtWireVersion;
  v.directory = kDirectoryWireVersion;
  v.circuit_relay = kCircuitWireVersion;
  v.media_relay = kMediaRelayWireVersion;
  v.dial_back = kDialBackWireVersion;
  v.punch = kPunchWireVersion;
  return v;
}

MeshLimits MeshHost::Limits() const {
  return limits_;
}

MeshServing MeshHost::Serving() const {
  MeshServing serving;
  if (!amp_) {
    return serving;
  }
  const CircuitRelayServer* circuit = CircuitServerNow();
  serving.circuit_relay = circuit && circuit->IsStarted() && circuit->ServeInbound();
  serving.media_relay =
      amp_media_relay_server_ && amp_media_relay_server_->IsStarted() && amp_media_relay_server_->ServeInbound();
  serving.dht = amp_dht_ && amp_dht_->IsStarted() && amp_dht_->IsServing();
  serving.directory = amp_directory_ && amp_directory_->IsStarted() && amp_directory_->IsServing();
  return serving;
}

bool MeshHost::SetCircuitRelayServeInbound(const bool serve) {
  if (!amp_) {
    return false;
  }
  CircuitRelayServer* circuit = serve ? EnsureCircuitRelayServer() : CircuitServerNow();
  if (circuit) {
    circuit->SetServeInbound(serve);
  }
  return true;
}

bool MeshHost::SetMediaRelayServeInbound(const bool serve) {
  if (!amp_media_relay_server_) {
    return false;
  }
  amp_media_relay_server_->SetServeInbound(serve);
  return true;
}

bool MeshHost::SetCircuitRelayAdmission(CircuitRelayAdmissionPolicy policy) {
  CircuitRelayServer* circuit = nullptr;
  {
    std::lock_guard lock(circuit_server_mu_);
    circuit_admission_ = policy; // a server built later in the run takes it
    circuit = amp_circuit_server_.get();
  }
  if (!circuit) {
    return false;
  }
  circuit->SetAdmissionPolicy(std::move(policy));
  return true;
}

CircuitRelayServer* MeshHost::CircuitServerNow() const {
  std::lock_guard lock(circuit_server_mu_);
  return amp_circuit_server_.get();
}

CircuitRelayServer* MeshHost::EnsureCircuitRelayServer() {
  if (!amp_) {
    return nullptr;
  }
  // Built and published on the control thread (Start, SetCircuitRelayServeInbound); the lock is only for readers on
  // other threads, and is not held while the server registers with the runtime.
  std::optional<CircuitRelayAdmissionPolicy> admission;
  {
    std::lock_guard lock(circuit_server_mu_);
    if (amp_circuit_server_) {
      return amp_circuit_server_.get();
    }
    admission = circuit_admission_;
  }
  auto server = std::make_unique<CircuitRelayServer>(amp_->Runtime(), metrics_);
  server->SetLoadMonitor(&own_load_);
  // The strangers rule (RelayStrangers::UnlessUnreachable) reads this node's reachability at each admission.
  server->SetUnreachable([this]() { return Unreachable(); });
  server->SetCapacity(circuit_capacity_.reservations, circuit_capacity_.bridges);
  if (admission) {
    server->SetAdmissionPolicy(std::move(*admission));
  }
  server->SetServeInbound(false); // its caller says whether it takes work
  server->Start();
  std::lock_guard lock(circuit_server_mu_);
  amp_circuit_server_ = std::move(server);
  return amp_circuit_server_.get();
}

bool MeshHost::Unreachable() const {
  const ReachabilityStatus status = reachability_->Snapshot().status;
  return status == ReachabilityStatus::OutboundOnly || status == ReachabilityStatus::Blocked;
}

void MeshHost::SetMediaRelayTerms(MediaRelayTerms terms) {
  std::lock_guard lock(relay_terms_mu_);
  media_relay_terms_ = terms;
  if (amp_media_relay_server_) {
    amp_media_relay_server_->SetTerms(terms);
  }
}

void MeshHost::SetMediaRelayQuoteHook(MediaRelayQuoteHook hook) {
  std::lock_guard lock(relay_terms_mu_);
  media_relay_quote_hook_ = std::move(hook);
  if (amp_media_relay_server_) {
    amp_media_relay_server_->SetQuoteHook(media_relay_quote_hook_);
  }
}

bool MeshHost::SetMediaRelayAdmission(MediaRelayAdmissionPolicy policy) {
  if (!amp_media_relay_server_) {
    return false;
  }
  amp_media_relay_server_->SetAdmissionPolicy(std::move(policy));
  return true;
}

bool MeshHost::SetDirectoryNodes(std::vector<MeshNodeHit> nodes) {
  if (!amp_directory_) {
    return false;
  }
  amp_directory_->SetNodesSnapshot(std::move(nodes));
  return true;
}

Roe<void> MeshHost::RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
  if (!amp_) {
    return Error("mesh host: Amp is down");
  }
  return amp_->Runtime().RegisterEndpoints(peer_key, multiaddrs);
}

void MeshHost::PublishLinkState() {
  publish_link_state_.store(true, std::memory_order_release);
  ApplyLinkStatePublishing();
}

void MeshHost::ApplyLinkStatePublishing() {
  if (amp_ && publish_link_state_.load(std::memory_order_acquire)) {
    amp_->Runtime().PublishLinkState(); // idempotent; its first views come on the lane's next turn
  }
}

void MeshHost::FindPeerRecord(const std::string& peer_id, std::function<void(PeerRecordRoe)> done) {
  if (!done) {
    return;
  }
  if (!amp_ || !amp_dht_ || !amp_dht_->IsStarted()) {
    done(PeerRecordRoe::error(
        AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::NotStarted, "mesh host: the DHT is down")));
    return;
  }
  amp_dht_->FindPeer(peer_id, std::move(done));
}

void MeshHost::ListDirectoryNodes(std::function<void(DirectoryNodesRoe)> done) {
  if (!done) {
    return;
  }
  if (!amp_ || !amp_directory_ || !amp_directory_->IsStarted()) {
    done(DirectoryNodesRoe::error(
        AmpDirectoryProtocol::Failure::Of(AmpDirectoryProtocol::Err::NotStarted, "mesh host: the directory is down")));
    return;
  }
  amp_directory_->ListMeshNodesAsync(std::move(done));
}

std::vector<PeerRoutingRecord> MeshHost::DhtNodes() const {
  return amp_dht_ ? amp_dht_->SnapshotRecords() : std::vector<PeerRoutingRecord>{};
}

MeshHost::SlowTurnObserverId MeshHost::AddSlowTurnObserver(const std::chrono::milliseconds threshold,
                                                           std::function<void(const SlowTurn&)> observer) {
  SlowTurnObserverId id = 0;
  {
    std::lock_guard lock(slow_turns_->mu);
    id = slow_turns_->next_id++;
    slow_turns_->observers.emplace(id, std::make_pair(threshold, std::move(observer)));
  }
  ApplySlowTurnReporter();
  return id;
}

void MeshHost::RemoveSlowTurnObserver(const SlowTurnObserverId id) {
  {
    std::lock_guard lock(slow_turns_->mu);
    if (slow_turns_->observers.erase(id) == 0) {
      return;
    }
  }
  ApplySlowTurnReporter();
}

void MeshHost::ApplySlowTurnReporter() {
  if (!amp_) {
    return; // Start applies them
  }
  std::optional<std::chrono::milliseconds> lowest;
  {
    std::lock_guard lock(slow_turns_->mu);
    for (const auto& [id, observer] : slow_turns_->observers) {
      lowest = lowest ? std::min(*lowest, observer.first) : observer.first;
    }
  }
  if (!lowest) {
    amp_->Runtime().SetSlowTurnReporter(std::chrono::milliseconds(0), {});
    return;
  }
  // Amp's one reporter, at the lowest threshold: each observer is told the turns that reached its own.
  amp_->Runtime().SetSlowTurnReporter(*lowest, [observers = slow_turns_](const SlowTurn& turn) {
    std::vector<std::function<void(const SlowTurn&)>> tell;
    {
      std::lock_guard lock(observers->mu);
      for (const auto& [id, observer] : observers->observers) {
        if (turn.total >= observer.first && observer.second) {
          tell.push_back(observer.second);
        }
      }
    }
    for (const auto& observer : tell) {
      observer(turn);
    }
  });
}

std::string MeshHost::DhtOpsStatusJson() const {
  return amp_dht_ ? amp_dht_->FormatOpsStatusJson() : std::string("{}");
}

std::string MeshHost::ReachabilityOpsStatusJson() const {
  return reachability_ ? reachability_->FormatOpsStatusJson() : std::string("{}");
}

MeshOperatorSnapshot MeshHost::OperatorSnapshot() {
  MeshOperatorSnapshot snap;
  if (!amp_) {
    return snap;
  }
  auto& runtime = amp_->Runtime();
  snap.running = true;
  snap.local_peer_id = amp_->LocalPeerId();
  snap.role = role_;
  snap.limits = limits_;
  snap.serving = Serving();
  if (reachability_) {
    snap.reachability = reachability_->Snapshot();
  }
  snap.links = runtime.CountLinks();
  // Counted on the lane, which this does not wait for: the snapshot carries the last count, and asks for the next (a
  // task the runtime runs only while it lives, as a node's metrics did), through Amp v7.2's
  // AmpRuntime::CountOpenChannelsByProtocol.
  runtime.PostToIo([&runtime, counts = lane_counts_]() {
    auto open = runtime.CountOpenChannelsByProtocol(); // on the lane: no wait
    std::lock_guard lock(counts->mu);
    counts->open_channels = std::move(open);
  });
  {
    std::lock_guard lock(lane_counts_->mu);
    snap.open_channels_by_protocol = lane_counts_->open_channels;
  }
  snap.datagrams = runtime.DatagramStats();
  snap.budgets = runtime.BudgetStats();
  snap.traffic = runtime.TrafficByClass();
  if (amp_circuit_client_) {
    snap.parked_relays = amp_circuit_client_->ParkedRelayCount();
  }
  if (const CircuitRelayServer* circuit = CircuitServerNow()) {
    snap.circuit_relay = circuit->RuntimeStats();
  }
  if (amp_media_relay_server_) {
    snap.media_relay = amp_media_relay_server_->RuntimeStats();
  }
  if (amp_dht_) {
    snap.dht = amp_dht_->Stats();
  }
  snap.pump_busy_fraction = driver_ && driver_->IsRunning() ? driver_->BusyFraction() : 0.0;
  return snap;
}

ReachabilityEngine& MeshHost::Reachability() {
  return *reachability_;
}

std::optional<MeshChatDeps> MeshHost::ChatDeps() {
  if (!amp_ || !chat_links_) {
    return std::nullopt;
  }
  MeshIoContext io;
  io.post_worker = MakeL4WorkerPost(executors_.work);
  io.post_io = MakeL4IoPost();
  io.post_after = MakeL4IoAfter();
  io.local_peer_id = amp_->LocalPeerId();
  // Keep raw bind here (hot path). Dialable advertise lives in AdvertisedListenMultiaddrs().
  io.listen_multiaddr = AmpListenMultiaddr();
  return MeshChatDeps{std::move(io), *chat_links_};
}

std::optional<MeshCircuitDeps> MeshHost::CircuitDeps() {
  if (!amp_ || !chat_links_ || !amp_circuit_client_ || !amp_circuit_hops_) {
    return std::nullopt;
  }
  return MeshCircuitDeps{*amp_circuit_client_, *amp_circuit_hops_, *chat_links_};
}

pp::amp::AmpStack* MeshHost::Amp() {
  return amp_.get();
}

const pp::amp::AmpStack* MeshHost::Amp() const {
  return amp_.get();
}

CircuitRelayServer* MeshHost::AmpCircuitServer() {
  return CircuitServerNow();
}
CircuitClientCoordinator* MeshHost::AmpCircuitClient() {
  return amp_circuit_client_.get();
}

MediaRelayServer* MeshHost::AmpMediaRelayServer() {
  return amp_media_relay_server_.get();
}
MediaRelayClientCoordinator* MeshHost::AmpMediaRelayClientCoord() {
  return amp_media_relay_client_.get();
}

AmpCircuitHopRegistry* MeshHost::AmpCircuitHops() {
  return amp_circuit_hops_.get();
}

void MeshHost::AbortInflightCircuitRequests() {
  if (amp_circuit_client_) {
    amp_circuit_client_->AbortInflight();
  }
  if (amp_circuit_hops_) {
    amp_circuit_hops_->ClearAll();
  }
}

} // namespace pp::mesh
