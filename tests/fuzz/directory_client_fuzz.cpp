// What a directory peer answers (DirectoryClient::Rpc as ListMeshNodesAsync runs it): each record is B's answer — a
// node list's rows (MeshNodeHitsFromJsonArray, MeshNodeHitFromObject: keys, the KEM binding, endpoints) or errors.
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskDirectory({data, size});
  return 0;
}
