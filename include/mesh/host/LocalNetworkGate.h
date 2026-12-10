#pragma once

#include "amp/L1/DatagramIo.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_set>

namespace pp::mesh {

/**
 * An address on the local network as Apple's local network privacy counts it, so sending to it raises the "Local
 * Network" alert on iOS and macOS the first time: private IPv4 (10/8, 172.16/12, 192.168/16), link-local (169.254/16,
 * fe80::/10), multicast (224/4, ff00::/8), the limited broadcast 255.255.255.255, unique-local IPv6 (fc00::/7), and
 * each IPv4 form inside an IPv4-mapped IPv6 address (::ffff:a.b.c.d, what a dual-stack socket sends to). Loopback is not
 * one (it never leaves the device).
 */
bool IsLocalNetworkDestination(const pp::adp::IpEndpoint& peer);

/**
 * The mesh's UDP socket with a switch on the local network (MeshHost::SetLocalNetworkAllowed): while it is off, a send to
 * a local network destination is refused with `kDatagramSendUnreachable` before it reaches the socket, so nothing raises
 * the system's alert, and the Amp link drops that association at once (no route) instead of waiting out its window.
 * Everything else, receiving included, passes through. On by default: no behaviour changes until the app turns it off.
 * Thread-safe.
 */
class LocalNetworkGateIo final : public pp::adp::DatagramIo {
public:
  /** Every refused send: its destination, and whether it is that destination's first refusal since the switch-off. */
  using RefusedFn = std::function<void(const pp::adp::IpEndpoint& peer, bool first)>;

  explicit LocalNetworkGateIo(std::shared_ptr<pp::adp::DatagramIo> inner);

  void SetAllowed(bool allowed);
  bool Allowed() const { return allowed_.load(std::memory_order_acquire); }
  /** Sends refused since the socket opened. */
  uint64_t Refused() const { return refused_.load(std::memory_order_relaxed); }
  /** Called outside any lock of this class, on the sending thread. Set it before the socket is used. */
  void SetOnRefused(RefusedFn on_refused) { on_refused_ = std::move(on_refused); }

  std::optional<pp::adp::DatagramIoStats> Stats() const override { return inner_->Stats(); }
  Roe<void> SendTo(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override;
  Roe<void> SendWithTtl(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram, int ttl) override;
  Roe<void> SendSegments(const pp::adp::IpEndpoint& peer, std::span<const std::span<const uint8_t>> parts,
                         size_t segment) override;
  Roe<std::optional<std::pair<pp::adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    return inner_->RecvFrom();
  }
  Roe<size_t> RecvBatch(size_t max, const DatagramVisitor& visit) override { return inner_->RecvBatch(max, visit); }
  pp::adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  bool WaitReadable(std::chrono::milliseconds timeout) override { return inner_->WaitReadable(timeout); }
  void WakeWaiter() override { inner_->WakeWaiter(); }
  Roe<void> Reopen() override { return inner_->Reopen(); }

private:
  /** Empty: the send may go. Otherwise the refusal (and the count, and the first-time report). */
  std::optional<Error> Gate(const pp::adp::IpEndpoint& peer);

  const std::shared_ptr<pp::adp::DatagramIo> inner_;
  std::atomic<bool> allowed_{true};
  std::atomic<uint64_t> refused_{0};
  RefusedFn on_refused_;
  std::mutex reported_mu_;
  std::unordered_set<pp::adp::IpEndpoint, pp::adp::IpEndpointHash> reported_; // reported_mu_
};

} // namespace pp::mesh
