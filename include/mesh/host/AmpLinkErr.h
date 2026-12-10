#pragma once

#include "amp/link/Types.h"
#include "mesh/host/MeshDialTypes.h"

namespace pp::mesh {

/**
 * Amp's link-error code as the mesh's (DialErr): the code of the same name (docs/ERRORS.md). Exhaustive — an Amp
 * code this does not name fails mesh's build — and the values are asserted equal, so the two cannot drift. A
 * value that is no Amp enumerator reads as `Generic`.
 */
DialErr ToMeshLinkErr(pp::amp::LinkErr code);

/** An Amp link failure as the mesh port's: its code by ToMeshLinkErr, its message as it is (an adapter). */
DialFailure ToMeshLinkFailure(const pp::amp::LinkFailure& failure);

} // namespace pp::mesh
