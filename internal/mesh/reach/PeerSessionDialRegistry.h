#pragma once

// Internal to the mesh (v12; not installed): the dial registry MeshConnectivity wires over the chat port.

#include "mesh/host/ChatPeerLinks.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/reach/DialCut.h"
#include "mesh/reach/MeshReachPorts.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {

/** Amp-only dial registry (IChatPeerLinks + AmpCircuitHopRegistry). */
class PeerSessionDialRegistry final : public IDialRegistry {
public:
  PeerSessionDialRegistry() = default;

  void SetAmpLinks(IChatPeerLinks* amp_links) { amp_links_ = amp_links; }
  void SetAmpCircuitHops(AmpCircuitHopRegistry* hops) { amp_hops_ = hops; }
  /** The host's audience, read on each ask (AllowsDirect); none: every peer may be reached directly. */
  void SetAllowsDirect(std::function<bool(const std::string&)> allows) { allows_direct_ = std::move(allows); }
  bool AllowsDirect(const std::string& peer_key) const override { return !allows_direct_ || allows_direct_(peer_key); }
  /** AmpRuntime::PostToIo — mutations must run on the Amp IO strand (MeshPump). */
  void SetPostIo(std::function<void(std::function<void()>)> post_io) { post_io_ = std::move(post_io); }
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
    auto run = [this, peer_key, multiaddr]() {
      if (!amp_links_) {
        return;
      }
      (void)amp_links_->RegisterEndpoint(peer_key, multiaddr);
      if (auto peer_id = PeerIdFromAdpMultiaddr(multiaddr); peer_id && *peer_id != peer_key) {
        (void)amp_links_->RegisterEndpoint(*peer_id, multiaddr);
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
    auto run = [this, peer_key, adp, proof]() {
      if (!amp_links_) {
        return;
      }
      const auto put = [this, &adp, proof](const std::string& key) {
        (void)(proof == pp::amp::AddressProof::Unproven ? amp_links_->RegisterUnprovenEndpoints(key, adp)
                                                        : amp_links_->RegisterEndpoints(key, adp));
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
    auto run = [this, peer_key, role, on_done = std::move(on_done)]() mutable {
      if (!amp_links_) {
        if (on_done) {
          on_done(DialFailure::Of(DialErr::Generic, "dial registry not available"));
        }
        return;
      }
      if (role == PeerReachRole::Peer && !AllowsDirect(peer_key)) {
        if (on_done) {
          on_done(DialFailure::Of(DialErr::OutsideAudience,
                                  "dial registry: the peer is outside the direct-connections audience"));
        }
        return;
      }
      // An adapter: the link's codes, as they are.
      amp_links_->EnsureAssociation(peer_key, on_done ? std::move(on_done) : DialCb([](DialRoe) {}));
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

  void ClearDialBackoff(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->ClearDialBackoff(peer_key);
      }
    });
  }

  void AbortInflightDial(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->AbortInflightDial(peer_key);
      }
    });
  }

  void CutDialNotNamed(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    // Posted as the registration was: it runs after it, on the io lane, under the same keys (Register's).
    PostAmpIo([this, peer_key, multiaddrs]() {
      if (!amp_links_) {
        return;
      }
      (void)mesh::CutDialNotNamed(*amp_links_, peer_key, multiaddrs);
      const auto first = std::find_if(multiaddrs.begin(), multiaddrs.end(), IsAdpMultiaddr);
      if (auto peer_id = first == multiaddrs.end() ? std::nullopt : PeerIdFromAdpMultiaddr(*first);
          peer_id && *peer_id != peer_key) {
        (void)mesh::CutDialNotNamed(*amp_links_, *peer_id, multiaddrs);
      }
    });
  }

  void DropLink(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->DropLink(peer_key);
      }
    });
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
};

} // namespace pp::mesh
