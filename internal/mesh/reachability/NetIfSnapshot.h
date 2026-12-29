#pragma once

#include "mesh/reachability/ReachabilityNetIf.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh::reachability_netif {

/** The machine's interface addresses, as one listing found them. */
struct NetIfLists {
  std::vector<std::string> global_ipv6;
  std::vector<std::string> public_ipv4;
  std::vector<LanIpv4If> lan_ipv4;
  /** The networks the interfaces are attached to (AttachedNetworks). */
  std::vector<std::string> attached_networks;
};

/**
 * The interface addresses as last listed, for this process. Listing them (getifaddrs, GetAdaptersAddresses) can wait
 * on the system: hundreds of milliseconds while network namespaces are taken down, longer on some platforms. So the
 * code that reads them, much of it on an io lane, reads this instead, and the listing runs where waiting is allowed.
 *
 * While a host is registered (Register), a reading older than kRefreshAfter is answered as it is, and a new listing is
 * posted to the host's blocking worker: one at a time. With none registered, a stale or missing reading is listed on
 * the caller, as before the snapshot.
 */
class NetIfSnapshot {
public:
  using Post = std::function<void(std::function<void()>)>;
  /** A listing whose attached networks differ from the reading it replaced: the new ones. */
  using OnNetworks = std::function<void(const std::vector<std::string>& attached_networks)>;
  static constexpr std::chrono::milliseconds kRefreshAfter{5000};

  /** The last listing (listed here first when there is none, or none registered to refresh it). Any thread. */
  static std::shared_ptr<const NetIfLists> Current();
  /** List now on the caller and keep it: a host before its lane runs, so the lane's first reading is a listing. */
  static void Prime();
  /**
   * A new listing on a registered host's worker even if the last is fresh (a network change). With one under way, that
   * one lists once more when it ends: it may have read the interfaces before the change.
   */
  static void RefreshSoon();
  /** A listing posted to a host's worker has not ended (one never run counts until it is given up, after 30 s). */
  static bool ListingUnderWay();

  /**
   * Registered while it lives: refreshes go through `post`, and `on_networks` hears each listing whose attached
   * networks changed, on the thread that listed. Dropping it waits out a post, and a call of `on_networks`, under way.
   */
  class Registration {
  public:
    Registration() = default;
    ~Registration();
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&& other) noexcept : id_(std::exchange(other.id_, 0)) {}
    Registration& operator=(Registration&& other) noexcept;

  private:
    friend class NetIfSnapshot;
    explicit Registration(uint64_t id) : id_(id) {}
    uint64_t id_ = 0;
  };
  [[nodiscard]] static Registration Register(Post post, OnNetworks on_networks = {});

  /** Tests: the listing to run (empty: the system's), and no reading kept. */
  static void ResetForTest(std::function<NetIfLists()> list = {});
  /** Tests: the kept reading counts as stale. */
  static void AgeForTest();
};

} // namespace pp::mesh::reachability_netif
