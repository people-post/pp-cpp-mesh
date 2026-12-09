#include "mesh/reachability/punch/PunchLogic.h"

#include "amp/link/AdpMultiaddr.h"
#include "mesh/l4/shared/WireVersion.h"
#include "mesh/reachability/AmpObservedAddrs.h"
#include <algorithm>
#include <unordered_set>

namespace pp::mesh {
namespace {

common::Value AddrsArray(const std::vector<std::string>& addrs) {
  std::vector<common::Value> items;
  items.reserve(addrs.size());
  for (const std::string& ma : addrs) {
    items.emplace_back(ma);
  }
  return common::ArrayValue(std::move(items));
}

std::vector<std::string> ReadAddrs(const common::Object& root, const char* key) {
  std::vector<std::string> out;
  if (const common::Array* arr = root.getArray(key)) {
    for (const auto& item : arr->elements) {
      if (auto s = common::asString(item)) {
        out.push_back(*s);
      }
    }
  }
  return out;
}

} // namespace

std::string EncodePunchConnect(const PunchConnectRequest& req) {
  common::Object o;
  o.set("v", int64_t{kPunchWireVersion});
  o.set("op", "connect");
  o.set("target_peer_id", req.target_peer_id);
  o.set("addrs", AddrsArray(req.addrs));
  o.set("window_ms", int64_t{req.window_ms > 0 ? req.window_ms : 2000});
  o.set("reason", req.reason.empty() ? "cold" : req.reason);
  return common::DumpJson(o);
}

std::string EncodePunchOffer(const PunchOffer& msg) {
  common::Object o;
  o.set("v", int64_t{kPunchWireVersion});
  o.set("op", "offer");
  o.set("initiator_peer_id", msg.initiator_peer_id);
  o.set("addrs", AddrsArray(msg.addrs));
  o.set("epoch_id", msg.epoch_id);
  o.set("window_ms", int64_t{msg.window_ms > 0 ? msg.window_ms : 2000});
  return common::DumpJson(o);
}

std::string EncodePunchCandidates(const PunchCandidates& msg) {
  common::Object o;
  o.set("v", int64_t{kPunchWireVersion});
  o.set("op", "candidates");
  o.set("peer_id", msg.peer_id);
  o.set("addrs", AddrsArray(msg.addrs));
  o.set("nonce", msg.nonce);
  return common::DumpJson(o);
}

std::string EncodePunchSync(const PunchSync& msg) {
  common::Object o;
  o.set("v", int64_t{kPunchWireVersion});
  o.set("op", "sync");
  o.set("epoch_id", msg.epoch_id);
  o.set("peer_addrs", AddrsArray(msg.peer_addrs));
  o.set("window_ms", int64_t{msg.window_ms > 0 ? msg.window_ms : 2000});
  return common::DumpJson(o);
}

std::string EncodePunchResult(const PunchResult& msg) {
  common::Object o;
  o.set("v", int64_t{kPunchWireVersion});
  o.set("op", "result");
  o.set("epoch_id", msg.epoch_id);
  o.set("ok", msg.ok);
  o.set("winner_multiaddr", msg.winner_multiaddr);
  if (const char* code = PunchRefusalWire(msg.refusal); !msg.ok && *code != '\0') {
    o.set("code", std::string(code));
  }
  if (!msg.ok && msg.refusal == PunchRefusal::BadVersion) {
    SetSupportedVersions(o, {kPunchWireVersion});
  }
  o.set("error", msg.error);
  return common::DumpJson(o);
}

std::optional<std::string> PunchOp(const common::Object& root) {
  return root.getString("op");
}

int PunchWindowMs(const common::Object& root) {
  // PB-019: the burst runs for the window the peer names; a peer cannot make it run for hours.
  return static_cast<int>(std::min<uint64_t>(root.getNonNegInt("window_ms").value_or(2000), kPunchMaxWindowMs));
}

std::optional<PunchConnectRequest> DecodePunchConnect(const common::Object& root) {
  if (root.getString("op").value_or("") != "connect") {
    return std::nullopt;
  }
  PunchConnectRequest req;
  req.target_peer_id = root.getString("target_peer_id").value_or("");
  req.addrs = SanitizePunchAddrs(ReadAddrs(root, "addrs"));
  req.window_ms = PunchWindowMs(root);
  req.reason = root.getString("reason").value_or("cold");
  if (req.target_peer_id.empty()) {
    return std::nullopt;
  }
  return req;
}

std::optional<PunchOffer> DecodePunchOffer(const common::Object& root) {
  if (root.getString("op").value_or("") != "offer") {
    return std::nullopt;
  }
  PunchOffer msg;
  msg.initiator_peer_id = root.getString("initiator_peer_id").value_or("");
  msg.addrs = SanitizePunchAddrs(ReadAddrs(root, "addrs"));
  msg.epoch_id = root.getString("epoch_id").value_or("");
  msg.window_ms = PunchWindowMs(root);
  if (msg.initiator_peer_id.empty() || msg.epoch_id.empty()) {
    return std::nullopt;
  }
  return msg;
}

std::optional<PunchCandidates> DecodePunchCandidates(const common::Object& root) {
  if (root.getString("op").value_or("") != "candidates") {
    return std::nullopt;
  }
  PunchCandidates msg;
  msg.peer_id = root.getString("peer_id").value_or("");
  msg.addrs = SanitizePunchAddrs(ReadAddrs(root, "addrs"));
  msg.nonce = root.getString("nonce").value_or("");
  return msg;
}

std::optional<PunchSync> DecodePunchSync(const common::Object& root) {
  if (root.getString("op").value_or("") != "sync") {
    return std::nullopt;
  }
  PunchSync msg;
  msg.epoch_id = root.getString("epoch_id").value_or("");
  msg.peer_addrs = DialablePunchAddrs(ReadAddrs(root, "peer_addrs")); // burst + registered as endpoints
  msg.window_ms = PunchWindowMs(root);
  if (msg.epoch_id.empty()) {
    return std::nullopt;
  }
  return msg;
}

std::optional<PunchResult> DecodePunchResult(const common::Object& root) {
  if (root.getString("op").value_or("") != "result") {
    return std::nullopt;
  }
  PunchResult msg;
  msg.epoch_id = root.getString("epoch_id").value_or("");
  msg.ok = root.getIf<bool>("ok").value_or(false);
  msg.winner_multiaddr = root.getString("winner_multiaddr").value_or("");
  msg.error = root.getString("error").value_or("");
  if (!msg.ok) {
    msg.refusal = PunchRefusalFromResult(root.getString("code").value_or(""));
  }
  return msg;
}

std::vector<std::string> SanitizePunchAddrs(const std::vector<std::string>& addrs, size_t max_addrs) {
  std::vector<std::string> out;
  out.reserve(std::min(addrs.size(), max_addrs));
  for (const std::string& ma : addrs) {
    if (out.size() >= max_addrs) {
      break;
    }
    if (ma.empty() || !pp::amp::ParseAdpMultiaddr(ma)) {
      continue;
    }
    bool dup = false;
    for (const std::string& existing : out) {
      if (existing == ma) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      out.push_back(ma);
    }
  }
  return out;
}

std::vector<std::string> DialablePunchAddrs(const std::vector<std::string>& addrs, const size_t max_addrs) {
  // A stale USB-tether 169.254 address was burst-dialed and registered as a dial candidate (#235).
  // Same rule as the listen addrs the product publishes.
  std::vector<std::string> usable;
  usable.reserve(addrs.size());
  for (const std::string& ma : addrs) {
    if (IsUsableAdpListen(ma)) {
      usable.push_back(ma);
    }
  }
  return SanitizePunchAddrs(usable, max_addrs);
}

std::vector<std::string> WithObservedPunchAddr(const std::optional<std::string>& observed,
                                               const std::vector<std::string>& addrs) {
  std::vector<std::string> merged;
  merged.reserve(addrs.size() + 1);
  if (observed && !observed->empty()) {
    merged.push_back(*observed);
  }
  merged.insert(merged.end(), addrs.begin(), addrs.end());
  return DialablePunchAddrs(merged);
}

bool PunchWindowOpen(int64_t start_ms, int window_ms, int64_t now_ms) {
  if (window_ms <= 0) {
    return false;
  }
  return now_ms >= start_ms && (now_ms - start_ms) <= static_cast<int64_t>(window_ms);
}

namespace {

/** PublishPunchWinnerAddrs on whichever holds the dial book (`links`: MeshRuntime or PeerLinkManager). */
template <typename Links>
void PublishWinnerAddrs(Links& links, const std::string& known_peer_id, const std::string& winner_multiaddr) {
  if (winner_multiaddr.empty()) {
    return;
  }
  std::string ma_peer_id;
  if (auto parsed = pp::amp::ParseAdpMultiaddr(winner_multiaddr)) {
    ma_peer_id = parsed->peer_id;
  }
  // Always upsert under known PeerId first — SoftMigrate IsDialable reads endpoints_ by PeerId key.
  if (!known_peer_id.empty()) {
    (void)links.RegisterEndpoint(known_peer_id, winner_multiaddr);
  }
  if (!ma_peer_id.empty() && ma_peer_id != known_peer_id) {
    (void)links.RegisterEndpoint(ma_peer_id, winner_multiaddr);
  }
  // If the authenticated link already sits under PeerId (A026), mirror its preferred addr too.
  if (!known_peer_id.empty()) {
    if (auto preferred = links.PreferredMultiaddr(known_peer_id)) {
      (void)links.RegisterEndpoint(known_peer_id, *preferred);
    }
  }
}

} // namespace

void PublishPunchWinnerAddrs(pp::amp::MeshRuntime& runtime, const std::string& known_peer_id,
                             const std::string& winner_multiaddr) {
  PublishWinnerAddrs(runtime, known_peer_id, winner_multiaddr);
}

void PublishPunchWinnerAddrs(pp::amp::PeerLinkManager& links, const std::string& known_peer_id,
                             const std::string& winner_multiaddr) {
  PublishWinnerAddrs(links, known_peer_id, winner_multiaddr);
}

std::optional<std::string> PickPunchIntroducer(const std::vector<std::string>& contact_peer_ids,
                                               const std::vector<std::string>& seed_peer_ids,
                                               const std::string& exclude_peer_id,
                                               const std::function<bool(const std::string&)>& has_endpoint,
                                               const std::function<bool(const std::string&)>& is_connected,
                                               const std::unordered_set<std::string>& also_exclude) {
  auto pick = [&](const std::vector<std::string>& ids, bool require_connected) -> std::optional<std::string> {
    for (const std::string& id : ids) {
      if (id.empty() || id == exclude_peer_id || also_exclude.count(id) > 0) {
        continue;
      }
      if (!has_endpoint(id)) {
        continue;
      }
      if (require_connected && !is_connected(id)) {
        continue;
      }
      return id;
    }
    return std::nullopt;
  };
  if (auto id = pick(contact_peer_ids, true)) {
    return id;
  }
  if (auto id = pick(contact_peer_ids, false)) {
    return id;
  }
  if (auto id = pick(seed_peer_ids, true)) {
    return id;
  }
  return pick(seed_peer_ids, false);
}

} // namespace pp::mesh
