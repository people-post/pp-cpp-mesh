#pragma once

// Internal to the mesh (v12; not installed): the dial registry MeshConnectivity wires over the chat port.

#include "mesh/host/ChatPeerLinks.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/reach/DialCut.h"
#include "mesh/reach/MeshReachPorts.h"
#include "mesh/reachability/AmpObservedAddrs.h"

#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {

/**
 * Amp-only dial registry (IChatPeerLinks + AmpCircuitHopRegistry). What it posts to the io lane holds what it acts on
 * (the links, the audience), not the registry: it runs as asked though the registry goes first (ResetDialRegistry,
 * Clear). The host frees the links only after the runtime whose lane runs it, which drops what it has not run.
 */
class PeerSessionDialRegistry final : public IDialRegistry {
public:
  PeerSessionDialRegistry() = default;
  PeerSessionDialRegistry(const PeerSessionDialRegistry&) = delete;
  PeerSessionDialRegistry& operator=(const PeerSessionDialRegistry&) = delete;

  void SetAmpLinks(IChatPeerLinks* amp_links) {
    amp_links_ = amp_links;
    std::lock_guard lock(behind_->mu);
    behind_->links = amp_links;
  }
  void SetAmpCircuitHops(AmpCircuitHopRegistry* hops) { amp_hops_ = hops; }
  /** The host's audience, read on each ask (AllowsDirect); none: every peer may be reached directly. */
  void SetAllowsDirect(std::function<bool(const std::string&)> allows) { allows_direct_ = std::move(allows); }
  bool AllowsDirect(const std::string& peer_key) const override { return Allows(allows_direct_, peer_key); }
  /** AmpRuntime::PostToIo — mutations must run on the Amp IO strand (MeshPump). */
  void SetPostIo(std::function<void(std::function<void()>)> post_io) {
    post_io_ = post_io;
    std::lock_guard lock(behind_->mu);
    behind_->post_io = std::move(post_io);
  }
  /** AmpRuntime::PostAfter — a booking's time (BookBehind) runs out on the Amp clock, on the io lane. */
  void SetPostAfter(std::function<void(std::chrono::milliseconds, std::function<void()>)> post_after) {
    post_after_ = std::move(post_after);
  }

  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    if (!amp_links_) {
      return Error("dial registry not available");
    }
    if (!IsAdpMultiaddr(multiaddr)) {
      return Error("dial registry not available");
    }
    auto run = [links = amp_links_, peer_key, multiaddr]() {
      (void)links->RegisterEndpoint(peer_key, multiaddr);
      if (auto peer_id = PeerIdFromAdpMultiaddr(multiaddr); peer_id && *peer_id != peer_key) {
        (void)links->RegisterEndpoint(*peer_id, multiaddr);
      }
    };
    PostAmpIo(std::move(run));
    return {};
  }

  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    return Register(peer_key, multiaddrs, pp::amp::AddressProof::Proved);
  }
  /** As RegisterEndpoints, for addresses nobody proved for the peer (another peer's word; Amp's AddressProof). */
  Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key,
                                      const std::vector<std::string>& multiaddrs) override {
    return Register(peer_key, multiaddrs, pp::amp::AddressProof::Unproven);
  }

private:
  Roe<void> Register(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                     const pp::amp::AddressProof proof) {
    if (!amp_links_) {
      return Error("dial registry not available");
    }
    std::vector<std::string> adp;
    adp.reserve(multiaddrs.size());
    for (const std::string& ma : multiaddrs) {
      if (IsAdpMultiaddr(ma)) {
        adp.push_back(ma);
      }
    }
    if (adp.empty()) {
      return Error("dial registry not available");
    }
    auto run = [links = amp_links_, peer_key, adp, proof]() {
      const auto put = [links, &adp, proof](const std::string& key) {
        (void)(proof == pp::amp::AddressProof::Unproven ? links->RegisterUnprovenEndpoints(key, adp)
                                                        : links->RegisterEndpoints(key, adp));
      };
      put(peer_key);
      if (auto peer_id = PeerIdFromAdpMultiaddr(adp.front()); peer_id && *peer_id != peer_key) {
        put(*peer_id);
      }
    };
    PostAmpIo(std::move(run));
    return {};
  }

public:
  // The reads below are what the io lane published (the live reads on the lane): a call plans its paths with them from
  // its owner, after every task, and must not wait for the lane's turn.
  bool IsDialable(const std::string& peer_key) const override {
    if (amp_links_) {
      if (amp_links_->PublishedLinkSnapshot(peer_key).has_endpoint) {
        return true;
      }
      // L3.25b: successful punch may leave a Connected PeerLink under PeerId before/without
      // a separate endpoint row — soft migration should still treat that as direct-dialable.
      // A hop reached through a circuit is Connected too: by a link nested through it.
      if (amp_links_->PublishedIsConnected(peer_key)) {
        return true;
      }
    }
    return false;
  }

  bool IsDialableByOwnAddress(const std::string& peer_key) const override {
    return amp_links_ &&
           (amp_links_->PublishedLinkSnapshot(peer_key).has_own_endpoint || amp_links_->PublishedIsConnected(peer_key));
  }

  bool IsConnected(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnected(peer_key);
  }

  bool IsConnectedRelayed(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnectedRelayed(peer_key);
  }

  bool IsConnectedDirect(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnectedDirect(peer_key);
  }

  bool IsConnectedPunched(const std::string& peer_key) const override {
    if (!amp_links_) {
      return false;
    }
    const pp::amp::LinkSnapshotEx link = amp_links_->SnapshotByPeerId(peer_key);
    return link.base.phase == pp::amp::PeerLinkPhase::Connected && link.path_kind == pp::amp::LinkPathKind::Punched;
  }

  /** As a Peer: one outside the host's audience is refused (DialErr::OutsideAudience), and nothing is dialled. */
  void EnsureAssociation(const std::string& peer_key, DialCb on_done) override {
    EnsureAssociation(peer_key, PeerReachRole::Peer, std::move(on_done));
  }

  void EnsureAssociation(const std::string& peer_key, const PeerReachRole role, DialCb on_done) override {
    auto run = [links = amp_links_, allows = allows_direct_, peer_key, role, on_done = std::move(on_done)]() mutable {
      if (!links) {
        if (on_done) {
          on_done(DialFailure::Of(DialErr::Generic, "dial registry not available"));
        }
        return;
      }
      if (role == PeerReachRole::Peer && !Allows(allows, peer_key)) {
        if (on_done) {
          on_done(DialFailure::Of(DialErr::OutsideAudience,
                                  "dial registry: the peer is outside the direct-connections audience"));
        }
        return;
      }
      // An adapter: the link's codes, as they are.
      links->EnsureAssociation(peer_key, on_done ? std::move(on_done) : DialCb([](DialRoe) {}));
    };
    PostAmpIo(std::move(run));
  }

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const override {
    if (amp_links_) {
      if (auto amp_ma = amp_links_->PublishedPreferredMultiaddr(peer_key)) {
        return amp_ma;
      }
    }
    return std::nullopt;
  }

  std::optional<std::string> HeldMultiaddr(const std::string& peer_key) const override {
    return amp_links_ ? amp_links_->PublishedHeldMultiaddr(peer_key) : std::nullopt;
  }

  void ClearDialBackoff(const std::string& peer_key) override {
    PostAmpIo([links = amp_links_, peer_key]() {
      if (links) {
        links->ClearDialBackoff(peer_key);
      }
    });
  }

  void AbortInflightDial(const std::string& peer_key) override {
    PostAmpIo([links = amp_links_, peer_key]() {
      if (links) {
        links->AbortInflightDial(peer_key);
      }
    });
  }

  void CutDialNotNamed(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    // Posted as the registration was: it runs after it, on the io lane, under the same keys (Register's).
    PostAmpIo([links = amp_links_, peer_key, multiaddrs]() {
      if (!links) {
        return;
      }
      (void)mesh::CutDialNotNamed(*links, peer_key, multiaddrs);
      const auto first = std::find_if(multiaddrs.begin(), multiaddrs.end(), IsAdpMultiaddr);
      if (auto peer_id = first == multiaddrs.end() ? std::nullopt : PeerIdFromAdpMultiaddr(*first);
          peer_id && *peer_id != peer_key) {
        (void)mesh::CutDialNotNamed(*links, *peer_id, multiaddrs);
      }
    });
  }

  void DropLink(const std::string& peer_key) override {
    PostAmpIo([links = amp_links_, peer_key]() {
      if (links) {
        links->DropLink(peer_key);
      }
    });
  }

  Roe<DialBooking> BookBehind(const std::string& peer_id, const std::string& multiaddr,
                              std::chrono::milliseconds most) override {
    if (most <= std::chrono::milliseconds::zero()) {
      return Error("dial registry: book behind: a time of 0 or less");
    }
    // A hostname, and what no peer is reached at from here, are not usable (the punch paths' rule, on the parsed
    // address: every spelling alike, an IPv4-mapped address read as its IPv4 one).
    if (!IsUsableAdpListen(multiaddr)) {
      return Error("dial registry: book behind: the address is not usable from here");
    }
    const auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr);
    if (!parsed || parsed->peer_id.empty() || parsed->peer_id != peer_id) {
      return Error("dial registry: book behind: the address does not name the peer");
    }
    const pp::adp::IpEndpoint at = Unmapped(parsed->endpoint);
    if (!amp_links_ || !post_after_) {
      return Error("dial registry not available");
    }
    most = std::min(most, kBookBehindMost);
    auto booked = std::make_shared<Booked>(Booked{peer_id, multiaddr, at, amp_links_});
    {
      std::lock_guard lock(behind_->mu);
      if (behind_->open.size() >= kBookBehindOpen) {
        return Error("dial registry: book behind: too many bookings open");
      }
      const auto of_peer =
          std::count_if(behind_->open.begin(), behind_->open.end(),
                        [&peer_id](const std::shared_ptr<Booked>& open) { return open->peer_id == peer_id; });
      if (static_cast<std::size_t>(of_peer) >= kBookBehindPerPeer) {
        return Error("dial registry: book behind: too many bookings open for the peer");
      }
      behind_->open.push_back(booked);
    }
    const std::weak_ptr<Behind> weak = behind_;
    PostAmpIo([weak, booked, most, post_after = post_after_]() {
      const auto behind = weak.lock();
      if (!behind || !behind->Serves(*booked)) {
        return;
      }
      const Roe<bool> added = booked->links->AppendEndpoint(booked->peer_id, booked->multiaddr);
      booked->added = added && *added; // PassOn takes only an appended booking: none has passed this one anything yet
      booked->appended = true;
      post_after(most, [weak, booked]() {
        if (const auto behind = weak.lock()) {
          behind->End(booked);
        }
      });
    });
    return DialBooking([weak, booked]() {
      const auto behind = weak.lock();
      if (!behind) {
        return;
      }
      std::function<void(std::function<void()>)> post;
      {
        // The counting stops here, whatever the links; only the taking back needs them and the lane.
        std::lock_guard lock(behind->mu);
        if (!behind->StopLocked(booked)) {
          return;
        }
        post = behind->post_io;
      }
      auto take_back = [weak, booked]() {
        if (const auto held = weak.lock(); held && held->IsCurrent(*booked)) {
          TakeBack(held.get(), *booked);
        }
      };
      if (post) {
        post(std::move(take_back));
      } else {
        take_back();
      }
    });
  }

  /**
   * End every open booking now (a reset with the transport running, while the links are set): on the lane, what each
   * added goes unless the peer's direct link stands at it, as at any end.
   */
  void EndBookings() {
    std::vector<std::shared_ptr<Booked>> ending;
    IChatPeerLinks* links = nullptr;
    std::function<void(std::function<void()>)> post;
    {
      std::lock_guard lock(behind_->mu);
      for (const auto& open : behind_->open) {
        open->ended = true;
      }
      ending.swap(behind_->open);
      links = behind_->links;
      post = behind_->post_io;
    }
    if (links == nullptr || ending.empty()) {
      return;
    }
    // A booking made since is open: what these added passes on to it as at any end.
    auto take_back = [weak = std::weak_ptr<Behind>(behind_), links, ending = std::move(ending)]() {
      const auto behind = weak.lock();
      for (const auto& booked : ending) {
        if (booked->links == links) {
          TakeBack(behind.get(), *booked);
        }
      }
    };
    if (post) {
      post(std::move(take_back));
    } else {
      take_back();
    }
  }

  void ClearPeerCircuitHop(const std::string& peer_key) override {
    if (amp_hops_) {
      amp_hops_->Clear(peer_key, pp::amp::kAmpCircuitCarrierProtocolId);
    }
  }

  bool HasPeerCircuitHop(const std::string& peer_key) const override {
    return amp_hops_ && (static_cast<bool>(amp_hops_->Find(peer_key, pp::amp::kAmpCircuitCarrierProtocolId)) ||
                         amp_hops_->HasAny(peer_key));
  }

private:
  /**
   * One address booked behind (BookBehind). `added` and `appended` are the lane's; `ended` is under Behind::mu once
   * booked.
   */
  struct Booked {
    std::string peer_id;
    std::string multiaddr;
    pp::adp::IpEndpoint at;
    IChatPeerLinks* links = nullptr;
    /** The address is this booking's to take back (its append added it, or an ended booking passed it on). */
    bool added = false;
    /** Its append has run on the lane. */
    bool appended = false;
    bool ended = false;
  };

  /**
   * The bookings open. Their handles and timers hold it weakly: once the registry goes, a booking open is left as
   * it is, and its end and its time running out do nothing.
   */
  struct Behind {
    std::mutex mu;
    IChatPeerLinks* links = nullptr;
    std::function<void(std::function<void()>)> post_io;
    std::vector<std::shared_ptr<Booked>> open;

    bool Serves(const Booked& booked) {
      std::lock_guard lock(mu);
      return Current(booked) && !booked.ended;
    }

    /** Whether the booking was made on the links set now. Under mu. */
    bool Current(const Booked& booked) const { return links != nullptr && links == booked.links; }

    bool IsCurrent(const Booked& booked) {
      std::lock_guard lock(mu);
      return Current(booked);
    }

    /** The booking stops counting; false when it had ended. Under mu. */
    bool StopLocked(const std::shared_ptr<Booked>& booked) {
      if (booked->ended) {
        return false;
      }
      booked->ended = true;
      std::erase(open, booked);
      return true;
    }

    /** On the io lane (its time ran out): it stops counting, and what it added goes unless the link stands at it. */
    void End(const std::shared_ptr<Booked>& booked) {
      {
        std::lock_guard lock(mu);
        if (!StopLocked(booked) || !Current(*booked)) {
          return;
        }
      }
      TakeBack(this, *booked);
    }

    /**
     * On the io lane, at the end of a booking that added its address: another open booking of the same peer and
     * address, on the same links, whose append has run on the lane, takes over taking it back at its own end. The
     * lane's order decides, not the order of the calls: a booking whose append has not run yet appends the address
     * again itself, after it is taken back. True: one took it over.
     */
    bool PassOn(const Booked& booked) {
      std::lock_guard lock(mu);
      for (const auto& other : open) {
        if (other->appended && other->links == booked.links && other->peer_id == booked.peer_id &&
            SameAt(other->at, booked.at)) {
          other->added = true;
          return true;
        }
      }
      return false;
    }
  };

  /**
   * On the io lane, after a booking's end, when it added its address: another open booking of it takes it over
   * (Behind::PassOn; `behind`: the bookings, none once the registry went); else the address is kept as the peer's own
   * where the peer's direct link stands at it, and taken back where it does not.
   */
  static void TakeBack(Behind* behind, const Booked& booked) {
    if (!booked.added || (behind != nullptr && behind->PassOn(booked))) {
      return;
    }
    if (StandsAt(booked.links->SnapshotByPeerId(booked.peer_id), booked)) {
      (void)booked.links->KeepEndpoint(booked.peer_id, booked.multiaddr);
      return;
    }
    (void)booked.links->RemoveEndpoint(booked.peer_id, booked.multiaddr);
  }

  /** The same IP address and port (both as Unmapped gives them). */
  static bool SameAt(const pp::adp::IpEndpoint& a, const pp::adp::IpEndpoint& b) {
    const std::size_t bytes = a.family == pp::adp::IpEndpoint::Family::V4 ? 4 : 16;
    return a.family == b.family && a.port == b.port &&
           std::equal(a.addr.begin(), a.addr.begin() + bytes, b.addr.begin());
  }

  /** An IPv4-mapped IPv6 address as its IPv4 one; the scope is not compared. */
  static pp::adp::IpEndpoint Unmapped(const pp::adp::IpEndpoint& endpoint) {
    const auto& a = endpoint.addr;
    const bool mapped = endpoint.family == pp::adp::IpEndpoint::Family::V6 &&
                        std::all_of(a.begin(), a.begin() + 10, [](uint8_t b) { return b == 0; }) && a[10] == 0xff &&
                        a[11] == 0xff;
    if (mapped) {
      return pp::adp::IpEndpoint::V4(a[12], a[13], a[14], a[15], endpoint.port);
    }
    pp::adp::IpEndpoint out = endpoint;
    out.scope_id = 0;
    return out;
  }

  /** The peer's direct link, connected, at the booked address (IP and port). */
  static bool StandsAt(const pp::amp::LinkSnapshotEx& link, const Booked& booked) {
    if (link.peer_id != booked.peer_id || link.base.phase != pp::amp::PeerLinkPhase::Connected ||
        link.path_kind == pp::amp::LinkPathKind::Carrier || !link.remote) {
      return false;
    }
    return SameAt(Unmapped(*link.remote), booked.at);
  }

  /** The host's audience as `allows` reads it (AllowsDirect); none: every peer. */
  static bool Allows(const std::function<bool(const std::string&)>& allows, const std::string& peer_key) {
    return !allows || allows(peer_key);
  }

  void PostAmpIo(std::function<void()> task) {
    if (!task) {
      return;
    }
    if (post_io_) {
      post_io_(std::move(task));
      return;
    }
    task();
  }

  IChatPeerLinks* amp_links_ = nullptr;
  std::function<bool(const std::string&)> allows_direct_;
  AmpCircuitHopRegistry* amp_hops_ = nullptr;
  std::function<void(std::function<void()>)> post_io_;
  std::function<void(std::chrono::milliseconds, std::function<void()>)> post_after_;
  std::shared_ptr<Behind> behind_ = std::make_shared<Behind>();
};

} // namespace pp::mesh
