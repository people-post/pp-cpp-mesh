#include "mesh/l4/media_relay/MediaRelayPublishers.h"

#include <cstdio>

int main() {
  pp::mesh::MediaRelayPublishers publishers;
  publishers.joined = {1};
  std::printf("%s\n", pp::common::DumpJson(pp::mesh::MediaRelayPublishersToJson(publishers)).c_str());
  return 0;
}
