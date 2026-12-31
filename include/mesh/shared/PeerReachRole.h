#pragma once

#include <cstdint>

namespace pp::mesh {

/**
 * Whom a reach, open, punch or dial is for, as its caller says (PeerReachRequest::role and the forms that take one).
 *
 * Peer: a person's device. The host's direct-connections audience (MeshHost::SetAddressDisclosure) is the floor for
 * it: toward a peer outside the audience the mesh by itself starts nothing direct.
 *
 * ThirdParty: a relay, store, node, seed or hop the caller dials for its own needs; the audience does not hold it,
 * and it is dialled, punched toward and looked up as any reach. The role is the caller's word: the mesh cannot tell
 * a relay's PeerId from a person's device. A peer that names its own device as its relay or hop is dialled by that
 * role.
 */
enum class PeerReachRole : uint8_t {
  Peer,
  ThirdParty,
};

} // namespace pp::mesh
