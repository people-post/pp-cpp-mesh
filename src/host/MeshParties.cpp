#include "mesh/host/MeshParties.h"

#include "mesh/dht/DhtTypes.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/host/MeshLinkEventLog.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/reachability/punch/PunchTypes.h"

#include <algorithm>
#include <chrono>

namespace pp::mesh {
namespace {

constexpr int64_t kHourMs = 60 * 60 * 1000;

int64_t WallMsNow() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

} // namespace

std::string MeshPartyPurpose(const std::string& protocol_id) {
  if (protocol_id == kDhtProtocolId) {
    return "lookup";
  }
  if (protocol_id == kDirectoryProtocolId) {
    return "directory";
  }
  if (protocol_id == kDialBackProtocolId) {
    return "reach_probe";
  }
  if (protocol_id == kAmpPunchProtocolId) {
    return "punch";
  }
  if (protocol_id == kCircuitProtocolId) {
    return "relay";
  }
  if (protocol_id == kMediaRelayProtocolId || protocol_id == kMediaRelayDataProtocolId) {
    return "media_relay";
  }
  return protocol_id;
}

void MeshPartiesLog::Hourly::Add(const int64_t now_hour) {
  const auto slot = static_cast<size_t>(now_hour % kWindowHours);
  if (hour[slot] != now_hour) {
    hour[slot] = now_hour;
    count[slot] = 0;
  }
  ++count[slot];
}

uint32_t MeshPartiesLog::Hourly::Sum(const int64_t now_hour) const {
  uint32_t sum = 0;
  for (size_t i = 0; i < hour.size(); ++i) {
    if (count[i] > 0 && hour[i] > now_hour - kWindowHours && hour[i] <= now_hour) {
      sum += count[i];
    }
  }
  return sum;
}

void MeshPartiesLog::Install(const std::shared_ptr<MeshPartiesLog>& log, pp::amp::AmpRuntime& runtime) {
  (void)runtime.AddLinkEventListener([log](const pp::amp::LinkEvent& event) { log->OnLink(event, WallMsNow()); });
  (void)runtime.AddChannelOpenListener(
      [log](const pp::amp::ChannelOpenEvent& event) { log->OnChannel(event, WallMsNow()); });
}

MeshPartiesLog::Entry& MeshPartiesLog::Touch(const std::string& peer_id, const int64_t now_ms) {
  if (auto it = peers_.find(peer_id); it != peers_.end()) {
    it->second.last_ms = now_ms;
    return it->second;
  }
  if (peers_.size() >= kMaxPeers) {
    const auto oldest = std::ranges::min_element(peers_, {}, [](const auto& entry) { return entry.second.last_ms; });
    peers_.erase(oldest);
  }
  Entry& entry = peers_[peer_id];
  entry.last_ms = now_ms;
  return entry;
}

void MeshPartiesLog::OnLink(const pp::amp::LinkEvent& event, const int64_t now_ms) {
  if (event.kind != pp::amp::LinkEvent::Kind::Connected || event.peer_id.empty()) {
    return;
  }
  const int64_t now_hour = now_ms / kHourMs;
  std::lock_guard lock(mu_);
  Entry& entry = Touch(event.peer_id, now_ms);
  if (event.remote) {
    entry.address = FormatLinkEndpointForLog(*event.remote);
  }
  (event.outbound ? entry.by_us : entry.by_them).Add(now_hour);
  entry.total.Add(now_hour);
}

void MeshPartiesLog::OnChannel(const pp::amp::ChannelOpenEvent& event, const int64_t now_ms) {
  if (event.peer_id.empty()) {
    return;
  }
  const int64_t now_hour = now_ms / kHourMs;
  std::lock_guard lock(mu_);
  Entry& entry = Touch(event.peer_id, now_ms);
  if (event.outbound) {
    entry.asked[MeshPartyPurpose(event.protocol_id)].Add(now_hour);
  } else {
    entry.opened[event.protocol_id].Add(now_hour);
  }
  entry.total.Add(now_hour);
}

std::vector<MeshParty> MeshPartiesLog::Snapshot(const std::unordered_set<std::string>& configured_seeds,
                                                const int64_t now_ms, const size_t max) const {
  const int64_t now_hour = now_ms / kHourMs;
  std::vector<MeshParty> out;
  {
    std::lock_guard lock(mu_);
    for (const auto& [peer_id, entry] : peers_) {
      MeshParty party;
      party.count = entry.total.Sum(now_hour);
      if (party.count == 0) {
        continue; // nothing in the window
      }
      party.peer_id = peer_id;
      party.address = entry.address;
      party.links_opened_by_us = entry.by_us.Sum(now_hour);
      party.links_opened_by_them = entry.by_them.Sum(now_hour);
      for (const auto& [purpose, hourly] : entry.asked) {
        if (const uint32_t n = hourly.Sum(now_hour); n > 0) {
          party.asked[purpose] = n;
        }
      }
      for (const auto& [protocol, hourly] : entry.opened) {
        if (const uint32_t n = hourly.Sum(now_hour); n > 0) {
          party.opened[protocol] = n;
        }
      }
      party.last_at_ms = entry.last_ms;
      party.configured_seed = configured_seeds.contains(peer_id);
      out.push_back(std::move(party));
    }
  }
  std::ranges::sort(out, [](const MeshParty& a, const MeshParty& b) {
    return a.count != b.count ? a.count > b.count : a.last_at_ms > b.last_at_ms;
  });
  if (out.size() > max) {
    out.resize(max);
  }
  return out;
}

void MeshPartiesLog::Clear() {
  std::lock_guard lock(mu_);
  peers_.clear();
}

} // namespace pp::mesh
