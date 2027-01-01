#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "mesh/reachability/punch/PunchBurst.h"
#include "common/CodedFailure.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace pp::mesh {

/**
 * Pieces both ends of Amp coordinated punch share: the error type, the punch JSON channel policy,
 * and how a finished burst becomes a published winner address.
 * Errors follow docs/ERRORS.md — link failures are wrapped at this layer.
 */
enum class PunchErr : int32_t {
  Ok = 0,
  NotStarted,
  EndpointNotRegistered,
  InvalidRequest,
  LinkFailed,
  Timeout,
  ChannelFailed,
  ProtocolError,
  /** The burst ran and no path won. */
  PunchFailed,
  /** The target declines this initiator. */
  Declined,
  /** The introducer does not know, or cannot reach, the target. */
  TargetUnknown,
  /** The introducer does not read our punch version (`bad_version`): it needs an update; another may not. */
  VersionMismatch,
  Generic,
  /**
   * The target is outside this host's direct-connections audience (MeshHost::SetAddressDisclosure): no punch toward
   * it starts, and no other introducer is asked (relay only).
   */
  OutsideAudience,
};

using PunchFailure = CodedFailure<PunchErr>;

PunchFailure WrapPunchLinkFailure(const pp::amp::LinkFailure& child);

/** Control JSON that stays open across connect / offer → sync. */
pp::amp::ChannelPolicy PunchJsonChannelPolicy(std::chrono::milliseconds read_timeout);

/** Time left until `deadline`, at least 1 ms. */
std::chrono::milliseconds PunchRemainingTimeout(std::chrono::steady_clock::time_point deadline);

PunchBurstResult ToPunchBurst(pp::amp::BurstDialResult r);

/**
 * After a burst: count an already-direct link to the peer as success, naming no address (the last one dialled is not
 * where it stands), and publish the burst's `dialed` for the peer: the given address its direct link stands at (Amp's
 * BurstDialResult::dialed). The peer is `known_peer_id`, else the PeerId in `dialed`. A burst that names none
 * publishes none and `dialed` stays empty, with or without a PeerId; the link itself is left as it is.
 */
void PublishIfPunchConnected(pp::amp::AmpRuntime& runtime, const std::string& known_peer_id, PunchBurstResult& burst);

/**
 * The dial key of the Connected link to `peer_id` (the peer's ADP link if Connected, else its carrier
 * link if Connected, else any Connected link to it); none when nothing to it is Connected.
 */
std::optional<std::string> ConnectedLinkKeyOfPeer(const pp::amp::AmpRuntime& runtime, const std::string& peer_id);

} // namespace pp::mesh
