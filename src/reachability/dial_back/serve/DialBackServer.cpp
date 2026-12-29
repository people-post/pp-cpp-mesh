#include "mesh/reachability/dial_back/serve/DialBackServer.h"

#include "amp/link/InboundReply.h"
#include "mesh/l4/shared/WireVersion.h"

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/PeerId.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/Lifetime.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "crypto/Secret.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <set>
namespace pp::mesh {

namespace {

using Clock = std::chrono::steady_clock;

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

/** Any peer can ask us to dial `target_multiaddrs` — bound the blast radius. */
constexpr size_t kMaxDialBackTargets = 4;
/** A request's target list is read this far, no further. */
constexpr size_t kMaxDialBackTargetsScanned = 32;
constexpr int kMaxDialBackTimeoutMs = 15000;
constexpr int kMinDialBackTimeoutMs = 1000;
/**
 * The request channel waits while the targets are dialed (at once since v14.4, up to the requested timeout): it must
 * outlast that or the reply is lost. Sized for the one-after-another walk before, which a margin does no harm.
 */
constexpr auto kDialBackServeReadTimeout =
    std::chrono::milliseconds(static_cast<int64_t>(kMaxDialBackTargets) * kMaxDialBackTimeoutMs + 5000);

/** Dial key for the requester's `index`-th probe target (registered for one probe only). */
std::string DialBackProbeKey(const std::string& remote_peer_id, const size_t index) {
  return "dialback:probe:" + remote_peer_id + ":" + std::to_string(index);
}

/** How often the IO lane drives a probe node (it has no driver of its own). */
constexpr auto kProbeNodePumpEvery = std::chrono::milliseconds(5);
/** Probe nodes alive at once on one server (a socket each): past it, a probe is refused Busy. */
constexpr int kMaxProbeNodes = 8;

/** One of the server's kMaxProbeNodes, given back when its holder (a walk) lets it go. */
struct ProbeNodeSlot {
  explicit ProbeNodeSlot(std::shared_ptr<std::atomic<int>> taken) : count(std::move(taken)) {}
  ~ProbeNodeSlot() { count->fetch_sub(1); }
  ProbeNodeSlot(const ProbeNodeSlot&) = delete;
  ProbeNodeSlot& operator=(const ProbeNodeSlot&) = delete;
  std::shared_ptr<std::atomic<int>> count;
};

/** Null: all kMaxProbeNodes taken. */
std::shared_ptr<ProbeNodeSlot> TakeProbeNodeSlot(const std::shared_ptr<std::atomic<int>>& count) {
  if (count->fetch_add(1) >= kMaxProbeNodes) {
    count->fetch_sub(1);
    return nullptr;
  }
  return std::make_shared<ProbeNodeSlot>(count);
}

/**
 * One inbound probe's walk over its targets (IO strand only). Held by the seed's lane only: the probe node's pump task
 * and the walk's deadline while it runs, then the task that drops its node. The probe node's own callbacks hold it
 * weakly, so a seed whose lane goes mid-probe frees the walk, its probe node and its slot with that lane's tasks.
 */
struct DialTargetsWalk {
  /** The seed's runtime: its IO lane runs the walk, its timers drive the probe node. */
  pp::amp::AmpRuntime* runtime = nullptr;
  /** The node the targets are dialed from (a socket and identity of its own); null once dropped. */
  std::unique_ptr<pp::amp::AmpStack> node;
  std::shared_ptr<ProbeNodeSlot> slot;
  bool finished = false;
  std::vector<std::string> targets;
  std::chrono::milliseconds timeout{8000};
  DialBackProbeResult result;
  std::function<void(DialBackProbeResult)> done;
  /** The requesting peer: names the probe node's dial keys (one per target slot). */
  std::string remote_peer_id;
  /**
   * The requester's own authenticated reflexive endpoint (from the link, not attacker-suppliable).
   * Empty only when the link exposes no usable endpoint; in that case targets cannot be checked
   * and are rejected — dial-back must not become an open "dial anywhere for anyone" relay.
   */
  std::optional<pp::adp::IpEndpoint> observed_host;
};

/** The walk ends: the answer goes, and the probe node is dropped from a task of its own (not under its Pump). */
void FinishWalk(const std::shared_ptr<DialTargetsWalk>& walk) {
  if (std::exchange(walk->finished, true)) {
    return;
  }
  walk->runtime->PostToIo([walk] {
    if (walk->node) {
      walk->node->Stop();
      walk->node.reset();
    }
    walk->slot.reset();
  });
  auto done = std::move(walk->done);
  done(std::move(walk->result));
}

/** The probe node's driver: the seed's IO lane, every kProbeNodePumpEvery, until the walk ends. */
void PumpProbeNode(const std::shared_ptr<DialTargetsWalk>& walk) {
  if (walk->finished || !walk->node) {
    return;
  }
  walk->node->Pump();
  walk->node->Tick();
  if (!walk->finished) {
    walk->runtime->PostAfter(kProbeNodePumpEvery, [walk] { PumpProbeNode(walk); });
  }
}

/**
 * Per-peer in-flight probe tracking, held via shared_ptr and independent of Impl's lifetime: a
 * queued IO callback keeps this alive and can always clear its own entry, even if Impl itself
 * was freed (deferred.Bind made the rest of the callback a no-op) before the callback ran.
 */
struct InflightProbes {
  std::mutex mutex;
  std::set<std::string> peers;
};

/** True if `remote_peer_id` had no probe already in flight (and it is now marked in-flight). */
bool TryMarkProbeInflight(InflightProbes& state, const std::string& remote_peer_id) {
  std::lock_guard lock(state.mutex);
  return state.peers.insert(remote_peer_id).second;
}

void ClearProbeInflight(InflightProbes& state, const std::string& remote_peer_id) {
  std::lock_guard lock(state.mutex);
  state.peers.erase(remote_peer_id);
}

/**
 * Dial every usable target from the probe node at once: the first association that lands answers the probe; all failed,
 * or the deadline, ends it not reached. At once, not one after another: a home host's global IPv6 addresses come first
 * and a firewall drops what reaches them, so one by one their timeouts used the whole wait before its IPv4 address was
 * tried. Callbacks on the IO strand; nothing waits on a thread.
 */
void DialAllTargets(const std::shared_ptr<DialTargetsWalk>& walk) {
  DialBackProbeResult& out = walk->result;
  pp::amp::AmpRuntime& probe = walk->node->Runtime();
  auto pending = std::make_shared<size_t>(0);             // IO strand only
  std::vector<std::pair<std::string, std::string>> dials; // (key, target)
  for (size_t i = 0; i < walk->targets.size(); ++i) {
    const std::string& ma = walk->targets[i];
    auto parsed_target = pp::amp::ParseAdpMultiaddr(ma);
    if (ma.empty() || !parsed_target) {
      out.error = "target is not an ADP multiaddr";
      out.dialed = ma;
      continue;
    }
    // Only dial the requester's own host (see DialBackTargetAllowed): otherwise any peer could
    // turn this node into an open probe/relay against arbitrary third-party addresses.
    if (!walk->observed_host || !DialBackTargetAllowed(parsed_target->endpoint, *walk->observed_host)) {
      out.error = "target is not the requester's observed host";
      out.dialed = ma;
      continue;
    }
    const std::string key = DialBackProbeKey(walk->remote_peer_id, i);
    if (auto registered = probe.RegisterEndpoint(key, ma, pp::amp::AddressProof::Unproven);
        !registered) { // the requester's word
      out.error = registered.error().message;
      out.dialed = ma;
      continue;
    }
    dials.emplace_back(key, ma);
  }
  if (dials.empty()) {
    FinishWalk(walk);
    return;
  }
  *pending = dials.size();
  for (const auto& [key, ma] : dials) {
    // The probe node holds its callbacks, and the walk holds the node: weakly here, or the two keep each other alive
    // past a seed whose lane stopped before the walk ended (its pump and deadline tasks were the walk's other holders).
    probe.EnsureAssociation(key,
                            [weak = std::weak_ptr<DialTargetsWalk>(walk), pending, ma = ma](pp::amp::LinkRoe linked) {
                              const auto walk = weak.lock();
                              if (!walk || walk->finished) {
                                return; // the walk is gone (its seed stopped) or answered
                              }
                              walk->result.dialed = ma;
                              if (linked) {
                                walk->result.ok = true;
                                walk->result.error.clear();
                                FinishWalk(walk);
                                return;
                              }
                              walk->result.error = WrapDialBackLinkFailure(linked.error()).message;
                              if (--*pending == 0) {
                                FinishWalk(walk);
                              }
                            });
    if (walk->finished) {
      return; // answered at once
    }
  }
  walk->runtime->PostAfter(walk->timeout, [walk, last = dials.back().second] {
    if (!walk->finished) {
      walk->result.dialed = last;
      walk->result.error = "dial-back timed out";
      FinishWalk(walk);
    }
  });
}

/**
 * IO strand: dial `targets` (already capped/host-filtered by the caller) at once from a node `make_node` makes, holding
 * `slot`; `done` runs once, on IO.
 */
void DialAmpTargetsAsync(pp::amp::AmpRuntime& runtime, const DialBackProbeNodeFactory& make_node,
                         std::shared_ptr<ProbeNodeSlot> slot, std::vector<std::string> targets, const int timeout_ms,
                         std::string remote_peer_id, std::optional<pp::adp::IpEndpoint> observed_host,
                         std::function<void(DialBackProbeResult)> done) {
  auto walk = std::make_shared<DialTargetsWalk>();
  walk->runtime = &runtime;
  walk->slot = std::move(slot);
  walk->targets = std::move(targets);
  const int clamped_timeout =
      std::clamp(timeout_ms > 0 ? timeout_ms : 8000, kMinDialBackTimeoutMs, kMaxDialBackTimeoutMs);
  walk->timeout = std::chrono::milliseconds(clamped_timeout);
  walk->remote_peer_id = std::move(remote_peer_id);
  walk->observed_host = observed_host;
  walk->done = std::move(done);
  if (walk->targets.empty()) {
    walk->result.error = "no target_multiaddrs";
    FinishWalk(walk);
    return;
  }
  auto node = make_node ? make_node() : Roe<std::unique_ptr<pp::amp::AmpStack>>(Error("no probe node factory"));
  if (!node || !*node) {
    walk->result.error = "dial-back: no probe node: " + (node ? std::string("empty") : node.error().message);
    FinishWalk(walk);
    return;
  }
  walk->node = std::move(*node);
  walk->node->Start();
  walk->node->Runtime().SetAcceptInbound(false); // it only dials
  walk->result.from_other_socket = true;
  PumpProbeNode(walk);
  DialAllTargets(walk);
}

} // namespace

struct DialBackServer::Impl {
  pp::amp::AmpRuntime* runtime = nullptr;
  DialBackProbeNodeFactory probe_node;
  /** Probe nodes alive now (ProbeNodeSlot). */
  std::shared_ptr<std::atomic<int>> probe_nodes = std::make_shared<std::atomic<int>>(0);
  std::atomic<bool> stopped{false};
  /** Guards protocol-handler raw Impl* past Stop (docs/LIFETIME.md; cpp-source-layout § 12 rule 7). */
  pp::Lifetime deferred;

  /** IO lane for pp::amp::InboundReply. */
  pp::amp::InboundReply::IoPost IoPost() {
    return [rt = runtime](std::function<void()> task) { rt->PostToIo(std::move(task)); };
  }

  /**
   * The seed's view of the client's Amp UDP endpoint on this association — comes from the
   * authenticated connection, not anything the peer put in the request, so it also doubles as
   * what decides which hosts `target_multiaddrs` may name (see DialBackTargetAllowed). IO strand only (link
   * state is IO-affine).
   */
  std::optional<pp::adp::IpEndpoint> ObservedEndpointOnIo(const std::string& remote_peer_id) {
    if (const auto ep = runtime->SnapshotByDialKey(remote_peer_id).remote) {
      if (ep->port != 0) {
        return ep;
      }
    }
    return std::nullopt;
  }

  std::string ObservedMultiaddrOnIo(const std::string& remote_peer_id) {
    if (auto ep = ObservedEndpointOnIo(remote_peer_id)) {
      if (auto ma = pp::amp::FormatAdpMultiaddr(*ep, remote_peer_id)) {
        return *ma;
      }
    }
    return {};
  }

  /** Coarse per-peer throttle: reject a probe while the same peer's previous one is still running. */
  std::shared_ptr<InflightProbes> inflight = std::make_shared<InflightProbes>();

  static void SendProbeResult(const std::shared_ptr<pp::amp::InboundReply>& reply, const DialBackProbeResult& result) {
    common::Object response;
    response.set("v", int64_t{kDialBackWireVersion});
    response.set("ok", result.ok);
    response.set("dialed", result.dialed);
    response.set("observed", result.observed);
    if (result.from_other_socket) {
      response.set("from", std::string("other_socket")); // additive (v14.4)
    }
    // Additive: a v9.0.0 client reads `ok` and the text, and ignores `code`.
    if (const char* code = DialBackRefusalWire(result.refusal); !result.ok && *code != '\0') {
      response.set("code", std::string(code));
    }
    if (!result.ok && result.refusal == DialBackRefusal::BadVersion) {
      SetSupportedVersions(response, {kDialBackWireVersion});
    }
    response.set("error", result.error);
    reply->Send(JsonToBody(common::DumpJson(response)));
  }

  static void Refuse(const std::shared_ptr<pp::amp::InboundReply>& reply, DialBackProbeResult result,
                     const DialBackRefusal refusal, std::string error) {
    result.ok = false;
    result.refusal = refusal;
    result.error = std::move(error);
    SendProbeResult(reply, result);
  }

  /** Frame handler (IO): parse, then walk the targets from a fresh IO task (mux stack unwound). */
  void ServeProbe(std::shared_ptr<pp::amp::InboundReply> reply, const std::string& remote_peer_id,
                  std::vector<uint8_t> body) {
    DialBackProbeResult result;
    result.observed = ObservedMultiaddrOnIo(remote_peer_id);
    const std::string json_utf8(body.begin(), body.end());
    auto root = common::TryParseObject(json_utf8);
    if (!root) {
      Refuse(reply, std::move(result), DialBackRefusal::BadRequest, "invalid dial-back json");
      return;
    }
    // The version first, before the op: a newer probe is named, not misread.
    if (auto newer = NewerWireVersion(*root, "v", kDialBackWireVersion)) {
      Refuse(reply, std::move(result), DialBackRefusal::BadVersion,
             "unsupported dial-back version " + std::to_string(*newer));
      return;
    }
    if (root->getString("op").value_or("") != "probe") {
      Refuse(reply, std::move(result), DialBackRefusal::BadRequest, "unsupported op");
      return;
    }
    // One in-flight probe per requesting peer: a peer that wants to flood dial attempts has to
    // do it serially (each probe already carries its own target-count/timeout caps).
    if (!TryMarkProbeInflight(*inflight, remote_peer_id)) {
      Refuse(reply, std::move(result), DialBackRefusal::Busy, "dial-back probe already in flight for this peer");
      return;
    }
    auto observed_host = ObservedEndpointOnIo(remote_peer_id);
    // Filter to the requester's own observed host first, then cap the count: capping before
    // filtering could let a requester pad the request with kMaxDialBackTargets non-matching
    // decoys ahead of its one real (matching) target and have that legitimate target dropped.
    // The cap takes the families in turn (v14.4): a host lists its global IPv6 addresses first, and a phone or a
    // desktop has four or more of them (temporary ones), which filled the cap and left its IPv4 address untried.
    std::vector<std::string> by_family[2]; // in the asker's order: [0] its first target's family, [1] the other
    std::optional<pp::adp::IpEndpoint::Family> first_family;
    if (const common::Array* addrs = root->getArray("target_multiaddrs")) {
      size_t scanned = 0;
      for (const auto& item : addrs->elements) {
        if (++scanned > kMaxDialBackTargetsScanned) {
          break;
        }
        auto s = common::asString(item);
        if (!s) {
          continue;
        }
        auto parsed_target = pp::amp::ParseAdpMultiaddr(*s);
        if (!parsed_target || !observed_host || !DialBackTargetAllowed(parsed_target->endpoint, *observed_host)) {
          continue;
        }
        const auto family = parsed_target->endpoint.family;
        if (!first_family) {
          first_family = family;
        }
        auto& list = by_family[family == *first_family ? 0 : 1];
        if (list.size() < kMaxDialBackTargets) {
          list.push_back(*s);
        }
      }
    }
    std::vector<std::string> targets;
    for (size_t i = 0; targets.size() < kMaxDialBackTargets && i < kMaxDialBackTargets; ++i) {
      for (const auto& list : by_family) {
        if (i < list.size() && targets.size() < kMaxDialBackTargets) {
          targets.push_back(list[i]);
        }
      }
    }
    const int timeout_ms = static_cast<int>(root->getNonNegInt("timeout_ms").value_or(8000));
    std::shared_ptr<ProbeNodeSlot> slot;
    if (!targets.empty()) {
      slot = TakeProbeNodeSlot(probe_nodes);
      if (!slot) {
        ClearProbeInflight(*inflight, remote_peer_id);
        Refuse(reply, std::move(result), DialBackRefusal::Busy, "dial-back: too many probes at once");
        return;
      }
    }
    // `inflight` is captured by shared_ptr (not through `this`), so its entry can always be
    // cleared below even on the path where `this` (Impl) is no longer safe to touch — a plain
    // deferred.Bind would silently no-op the whole callback on that path and leak the entry.
    const pp::Lifetime::Token life_token = deferred.token();
    const uint64_t life_snap = deferred.Snapshot();
    runtime->PostToIo([this, reply, observed = result.observed, targets = std::move(targets), timeout_ms,
                       remote_peer_id, observed_host, life_token, life_snap, inflight = inflight,
                       slot = std::move(slot)]() mutable {
      if (!pp::Lifetime::Alive(life_token, life_snap) || stopped.load(std::memory_order_acquire) || !runtime) {
        ClearProbeInflight(*inflight, remote_peer_id);
        return;
      }
      DialAmpTargetsAsync(*runtime, probe_node, std::move(slot), std::move(targets), timeout_ms, remote_peer_id,
                          observed_host, [reply, observed, remote_peer_id, inflight](DialBackProbeResult dialed) {
                            ClearProbeInflight(*inflight, remote_peer_id);
                            dialed.observed = observed;
                            dialed.refusal = dialed.ok ? DialBackRefusal::Ok : DialBackRefusal::NotReached;
                            SendProbeResult(reply, dialed);
                          });
    });
  }

  void HandleInboundOnLink(pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t channel_id) {
    if (stopped.load(std::memory_order_acquire) || !runtime || remote_peer_id.empty()) {
      return;
    }
    auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    *session_holder = runtime->BindChannel(
        handle, channel_id, pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(kDialBackServeReadTimeout)),
        [this, session_holder, remote_peer_id](Roe<std::vector<uint8_t>> frame) {
          auto session = *session_holder;
          if (!session || !frame || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          // Keep the channel open for the worker's reply (pp::amp::InboundReply.h); `reply` closes it.
          ServeProbe(pp::amp::MakeInboundReply(session, IoPost()), remote_peer_id, std::move(*frame));
          return true;
        });
  }
};

Roe<std::unique_ptr<pp::amp::AmpStack>> MakeOsDialBackProbeNode() {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    return keys.error();
  }
  auto identity = pp::amp::MshIdentity::FromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)),
                                                      std::move(keys->public_key));
  if (!identity) {
    return identity.error();
  }
  pp::amp::AmpStack::Config config;
  config.identity = std::move(*identity);
  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(config.identity.ml_dsa_public_key);
  if (!peer_id) {
    return peer_id.error();
  }
  config.local_peer_id = *peer_id;
  config.link_config.peer_id_from_identity = pp::amp::PeerIdFromIdentityKey;
  auto bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V6({}, 0));
  if (!bound) {
    bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V4(0, 0, 0, 0, 0));
  }
  if (!bound) {
    return bound.error();
  }
  return pp::amp::AmpStack::Create(std::shared_ptr<pp::adp::DatagramIo>(std::move(*bound)),
                                   std::make_shared<pp::adp::WallClock>(), std::move(config));
}

DialBackServer::DialBackServer(pp::amp::AmpRuntime& runtime)
    : DialBackServer(runtime, [] { return MakeOsDialBackProbeNode(); }) {}

DialBackServer::DialBackServer(pp::amp::AmpRuntime& runtime, DialBackProbeNodeFactory probe_node)
    : impl_(std::make_unique<Impl>()), runtime_(runtime) {
  impl_->runtime = &runtime_;
  impl_->probe_node = std::move(probe_node);
}

DialBackServer::~DialBackServer() {
  Stop();
}

void DialBackServer::Start() {
  if (started_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  runtime_.SetProtocolHandler(
      kDialBackProtocolId,
      impl_->deferred.Bind([impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id,
                                                const uint32_t channel_id) {
        impl->HandleInboundOnLink(handle, remote_peer_id, channel_id);
      }));
}

void DialBackServer::Stop() {
  // Idempotent: the destructor Stops again, possibly after MeshHost::Stop freed the runtime.
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveProtocolHandler(kDialBackProtocolId);
  impl_->deferred.Invalidate();
}

} // namespace pp::mesh
