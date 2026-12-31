#pragma once

#include "common/CodedFailure.h"

#include <cstdint>
#include <functional>

namespace pp::mesh {

/**
 * Why a dial (an association) failed, as the mesh says it (v12): Amp's `LinkErr`, code for code — the same names in
 * the same order, so the same values; MeshPorts.cpp asserts each against Amp's and maps them by name
 * (mesh/host/AmpLinkErr.h), so an Amp code without a counterpart here fails the build (docs/ERRORS.md).
 *
 * The mesh's own name for what the chat port's `IChatPeerLinks::Err` was (v12): the dial registry (`IDialRegistry`)
 * speaks it, and a consumer spells it — the chat port is internal to the mesh since v12.
 */
enum class DialErr : int32_t {
  Ok = 0,
  EndpointNotRegistered,
  DialInBackoff,
  TooManyConcurrentDials,
  MaxLinksReached,
  AssociationNotReady,
  LinkNotFound,
  NestedCarrierIncomplete,
  DialTimeout,
  HandshakeFailed,
  TransportFailed,
  DualDialLost,
  ChannelOpenFailed,
  /**
   * The peer speaks another wire or MSH version: it answered, and no dial reaches it until
   * one side updates — not a network failure. `message` says which version and who must update.
   */
  VersionMismatch,
  Generic,
  /**
   * The peer is outside the host's direct-connections audience (MeshHost::SetAddressDisclosure), dialled as a
   * PeerReachRole::Peer: nothing is dialled (IDialRegistry::EnsureAssociation).
   */
  OutsideAudience,
};
using DialFailure = CodedFailure<DialErr>;
/** A dial's outcome: nothing, or why it failed. */
using DialRoe = CodedRoe<void, DialErr>;
/** Told once when a dial ends (IDialRegistry::EnsureAssociation). */
using DialCb = std::function<void(DialRoe)>;

} // namespace pp::mesh
