#pragma once

#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "common/Error.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"

#include <functional>
#include <memory>

namespace pp::mesh {

/**
 * Makes the node one probe dials from (v14.4): a socket of its own and a throwaway identity, not started. The server
 * starts it, drives it on the runtime's IO lane, and drops it when the probe ends.
 */
using DialBackProbeNodeFactory = std::function<Roe<std::unique_ptr<pp::amp::AmpStack>>()>;

/**
 * The default probe node: a UDP socket on an ephemeral port (`::`, else 0.0.0.0), a fresh ML-DSA identity, Amp's
 * PeerId derivation and default link config.
 */
Roe<std::unique_ptr<pp::amp::AmpStack>> MakeOsDialBackProbeNode();

/**
 * Serving side of Amp dial-back (`/pp-mesh/reach/1.0.0`): a seed answers `op=probe` by dialing the asker's advertised
 * ADP multiaddrs (all at once since v14.4) and replying ok / dialed / error, plus the asker's reflexive address as this seed sees it.
 * Registered whenever Amp is up.
 *
 * Each probe dials from a node of its own (DialBackProbeNodeFactory; v14.4), not from `runtime`: the asker is linked to
 * this seed already, and a dial from the seed's own node was answered by that link without leaving the host (every
 * asker behind a NAT was told it was reached). The probe node is a stranger to the asker, so its link neither reuses
 * nor displaces the asker's link to the seed, and only what the asker's NAT lets in from another port reaches it.
 */
class DialBackServer {
public:
  /** Probes dial from MakeOsDialBackProbeNode's nodes. */
  explicit DialBackServer(pp::amp::AmpRuntime& runtime);
  DialBackServer(pp::amp::AmpRuntime& runtime, DialBackProbeNodeFactory probe_node);
  ~DialBackServer();

  DialBackServer(const DialBackServer&) = delete;
  DialBackServer& operator=(const DialBackServer&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const { return started_; }

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
  bool started_ = false;
};

} // namespace pp::mesh
