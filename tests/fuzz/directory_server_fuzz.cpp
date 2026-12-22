// /pp-mesh/directory/1.0.0 as a node serves it to anyone who opens the channel (DirectoryServer::HandleInboundOnLink):
// each record is a frame a stranger sends — ping, list_mesh_nodes — through common::TryParseObject.
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServeDirectory({data, size});
  return 0;
}
