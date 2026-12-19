#pragma once

#include "amp/link/AmpRuntime.h"
#include "amp/link/LinkEvents.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::mesh {

/**
 * One party: a peer this host talked to in the last 24 hours (v14.6.0; pp-specs node-services NS018, "a node says who
 * it talks to"). Counts are over the window.
 */
struct MeshParty {
  std::string peer_id;
  /** Its last ADP address seen (`ip:port`, `[v6]:port`); empty when only relayed links were seen. */
  std::string address;
  /** Links in the window: those this host opened, those the peer opened. */
  uint32_t links_opened_by_us = 0;
  uint32_t links_opened_by_them = 0;
  /** Why this host contacted it: a purpose (MeshPartyPurpose) → channels this host opened to it. */
  std::map<std::string, uint32_t> asked;
  /** What the peer opened here: protocol id → channels a handler of this host's took. */
  std::map<std::string, uint32_t> opened;
  /** Links and channels in the window, both ways. */
  uint32_t count = 0;
  /** Unix ms of the last of them. */
  int64_t last_at_ms = 0;
  /** One of the host's configured seeds (MeshHostConfig::bootstrap_peers): its operator named it. */
  bool configured_seed = false;
};

/**
 * The purpose of a channel this host opened, by protocol: `lookup` (DHT), `directory`, `reach_probe` (dial-back),
 * `punch`, `relay` (circuit: parking or a relayed dial), `media_relay`; any other protocol's id as it is (a product's).
 */
std::string MeshPartyPurpose(const std::string& protocol_id);

/**
 * The parties log: fed by a runtime's link events and channel opens (pp-cpp-amp v9.12), bounded (kMaxPeers, the least
 * recent out first), counted by the hour over kWindowHours. Thread-safe.
 */
class MeshPartiesLog {
public:
  static constexpr int kWindowHours = 24;
  static constexpr size_t kMaxPeers = 1024;

  /** Hear `runtime`'s links and channel opens. The listeners hold this log (keep it in a shared_ptr). */
  static void Install(const std::shared_ptr<MeshPartiesLog>& log, pp::amp::AmpRuntime& runtime);

  void OnLink(const pp::amp::LinkEvent& event, int64_t now_ms);
  void OnChannel(const pp::amp::ChannelOpenEvent& event, int64_t now_ms);

  /** The parties in the window, most frequent first (then the most recent), at most `max`. */
  std::vector<MeshParty> Snapshot(const std::unordered_set<std::string>& configured_seeds, int64_t now_ms,
                                  size_t max) const;
  void Clear();

private:
  /** Counts by the hour over the window: one slot per hour of the day, reset when its hour comes round again. */
  struct Hourly {
    std::array<int64_t, kWindowHours> hour{};
    std::array<uint32_t, kWindowHours> count{};
    void Add(int64_t now_hour);
    uint32_t Sum(int64_t now_hour) const;
  };
  struct Entry {
    std::string address;
    Hourly by_us;
    Hourly by_them;
    Hourly total;
    std::map<std::string, Hourly> asked;
    std::map<std::string, Hourly> opened;
    int64_t last_ms = 0;
  };
  /** The peer's entry, made (evicting the least recent at the cap) if new. Under mu_. */
  Entry& Touch(const std::string& peer_id, int64_t now_ms);

  mutable std::mutex mu_;
  std::unordered_map<std::string, Entry> peers_;
};

} // namespace pp::mesh
