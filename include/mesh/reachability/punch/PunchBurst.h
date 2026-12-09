#pragma once

#include "amp/link/MeshRuntime.h"

#include <string>

namespace pp::mesh {

/** Adapter from MeshRuntime::BurstDialResult for ACP result publish. */
struct PunchBurstResult {
  bool ok = false;
  std::string dialed;
  std::string error;
};

/** True when Connected ADP exists for peer_id (not carrier). */
bool PeerAlreadyConnectedDirect(const pp::amp::MeshRuntime& runtime, const std::string& peer_id);

} // namespace pp::mesh
