#include "mesh/reachability/AmpObservedAddrs.h"

#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_set>

namespace pp::mesh {
namespace {

void AppendUnique(std::vector<std::string>& out, std::unordered_set<std::string>& seen, const std::string& ma) {
  if (ma.empty() || !seen.insert(ma).second) {
    return;
  }
  out.push_back(ma);
}

} // namespace

bool IsUsableAdpListen(const std::string& ma) {
  if (ma.empty()) {
    return false;
  }
  const auto parsed = pp::amp::ParseAdpMultiaddr(ma);
  if (!parsed || parsed->IsHostname()) {
    return false;
  }
  // Judged by the address the parser reads, so every spelling of one address is judged alike.
  const auto& a = parsed->endpoint.addr;
  const bool v6 = parsed->endpoint.family == pp::adp::IpEndpoint::Family::V6;
  const bool mapped =
      v6 && std::all_of(a.begin(), a.begin() + 10, [](uint8_t b) { return b == 0; }) && a[10] == 0xff && a[11] == 0xff;
  if (v6 && !mapped) {
    const bool zero_to_15 = std::all_of(a.begin(), a.begin() + 15, [](uint8_t b) { return b == 0; });
    if (zero_to_15 && (a[15] == 0 || a[15] == 1)) {
      return false; // :: and ::1
    }
    return !(a[0] == 0xfe && (a[1] & 0xc0) == 0x80); // fe80::/10
  }
  // IPv4, or IPv4 carried in IPv6 (::ffff:a.b.c.d) read as that IPv4 address.
  const std::size_t at = mapped ? 12 : 0;
  const uint8_t b0 = a[at];
  const uint8_t b1 = a[at + 1];
  const uint8_t b2 = a[at + 2];
  const uint8_t b3 = a[at + 3];
  if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0) {
    return false; // 0.0.0.0
  }
  if (b0 == 127) {
    return false; // 127.0.0.0/8
  }
  if (b0 == 169 && b1 == 254) {
    return false; // link-local 169.254.0.0/16
  }
  return !(b0 == 192 && b1 == 168 && b2 == 122); // the virtual bridge network 192.168.122.0/24
}

namespace {

std::vector<std::string> MergeAll(const AmpObservedAddrSet& set, const bool with_reflexive = true) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  if (with_reflexive) {
    for (const std::string& ma : set.reflexive) {
      if (IsUsableAdpListen(ma)) {
        AppendUnique(out, seen, ma);
      }
    }
  }
  for (const std::string& ma : set.listen) {
    if (IsUsableAdpListen(ma)) {
      AppendUnique(out, seen, ma);
    }
  }
  for (const std::string& ma : set.upnp) {
    if (IsUsableAdpListen(ma)) {
      AppendUnique(out, seen, ma);
    }
  }
  for (const std::string& ma : set.dial_back) {
    if (IsUsableAdpListen(ma)) {
      AppendUnique(out, seen, ma);
    }
  }
  return out;
}

} // namespace

std::vector<std::string> AmpObservedAddrSet::MergedForAdvertise() const {
  return RankAmpDialMultiaddrs(MergeAll(*this));
}

std::vector<std::string> AmpObservedAddrSet::MergedForPunch() const {
  return RankAmpDialMultiaddrs(MergeAll(*this));
}

std::vector<std::string> AmpObservedAddrSet::MergedVerified() const {
  return RankAmpDialMultiaddrs(MergeAll(*this, /*with_reflexive=*/false));
}

AmpObservedAddrSet CollectAmpObservedAddrs(const std::string& amp_listen_multiaddr, const std::string& local_peer_id,
                                           const ReachabilitySnapshot& snapshot) {
  AmpObservedAddrSet out;
  // Prefer global /ip6 first (H002); LAN private /ip4 follows for PreferLocal.
  out.listen = BuildAmpGlobalIpv6AdvertisedAddrs(amp_listen_multiaddr, local_peer_id);
  for (const std::string& ma : BuildAmpLanAdvertisedAddrs(amp_listen_multiaddr, local_peer_id)) {
    if (std::find(out.listen.begin(), out.listen.end(), ma) == out.listen.end()) {
      out.listen.push_back(ma);
    }
  }
  if (out.listen.empty() && IsUsableAdpListen(amp_listen_multiaddr)) {
    out.listen.push_back(amp_listen_multiaddr);
  }

  // A router mapping is a claim, not reach (projects/home-reach HR002): only the mapped address a dial-back reached.
  if (snapshot.verdict.path == ReachPath::Mapped && !snapshot.verdict.address.empty() &&
      IsUsableAdpListen(snapshot.verdict.address)) {
    out.upnp.push_back(snapshot.verdict.address);
  }

  if (snapshot.signals.dial_back_ok && !snapshot.signals.dial_back_dialed.empty() &&
      IsUsableAdpListen(snapshot.signals.dial_back_dialed)) {
    out.dial_back.push_back(snapshot.signals.dial_back_dialed);
  }
  // Seed-observed reflexive endpoint is required for cross-net IPv4 when UPnP/global listen are absent. Prefer it even
  // when the seed could not dial our LAN advertise targets.
  if (!snapshot.signals.dial_back_observed.empty() && IsUsableAdpListen(snapshot.signals.dial_back_observed)) {
    const std::string host = IpHostFromMultiaddrPrefix(snapshot.signals.dial_back_observed);
    const bool usable_public_v4 = snapshot.signals.dial_back_observed.rfind("/ip4/", 0) == 0 && IsPublicIpv4(host);
    const bool usable_global_v6 = snapshot.signals.dial_back_observed.rfind("/ip6/", 0) == 0 && IsGlobalIpv6(host);
    if (usable_public_v4 || usable_global_v6) {
      if (std::find(out.dial_back.begin(), out.dial_back.end(), snapshot.signals.dial_back_observed) ==
          out.dial_back.end()) {
        out.reflexive.push_back(snapshot.signals.dial_back_observed);
      }
    }
  }
  return out;
}

} // namespace pp::mesh
