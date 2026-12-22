#include "served.h"

#include "mesh_fuzz_host.h"

#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/discovery/AmpDirectoryProtocol.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/reachability/dial_back/serve/DialBackServer.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/PunchTypes.h"

namespace pp::mesh::fuzz {

namespace {

std::vector<FuzzRecord> Records(const std::span<const uint8_t> input, const size_t max_records = 16) {
  return SplitRecords(input.data(), input.size(), max_records);
}

} // namespace

size_t ServeDht(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  AmpDhtProtocol server(*pair->runtime_b, {}, FuzzDhtClocks(*pair));
  AmpDhtProtocolConfig config;
  config.local_peer_id = pair->peer_id_b;
  config.listen_multiaddrs = {pair->ma_b};
  config.device_signing_secret = pair->bob.ml_dsa_secret_key;
  config.device_signing_public = pair->bob.ml_dsa_public_key;
  config.participate = true;
  server.Configure(config);
  server.Start();
  const size_t answers = SpeakRecords(*pair, {SpeakLane{kDhtProtocolId}}, Records(input), heard);
  server.Stop();
  return answers;
}

size_t ServeDirectory(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  AmpDirectoryProtocol server(*pair->runtime_b);
  server.SetServing(true);
  AmpDirectoryProtocolConfig config;
  config.local_peer_id = pair->peer_id_b;
  server.Configure(config);
  MeshNodeHit row;
  row.account_id = "account:seed";
  row.entity_kind = "mesh_node";
  row.capabilities.dht = true;
  server.SetNodesSnapshot({row});
  server.Start();
  const size_t answers = SpeakRecords(*pair, {SpeakLane{kDirectoryProtocolId}}, Records(input), heard);
  server.Stop();
  return answers;
}

size_t ServeCircuitRelay(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  CircuitRelayServer relay(*pair->runtime_b);
  relay.Start();
  const SpeakLane lane{kCircuitRelayProtocolId, pp::amp::CircuitTunnelChannelPolicy()};
  const size_t answers = SpeakRecords(*pair, {lane, lane}, Records(input), heard);
  relay.Stop();
  return answers;
}

size_t ServeMediaRelay(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  MediaRelayServer hop(*pair->runtime_b);
  hop.Start();
  const size_t answers = SpeakRecords(*pair,
                                      {SpeakLane{kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy()},
                                       SpeakLane{kMediaRelayDataProtocolId, pp::amp::MediaRelayDataChannelPolicy()}},
                                      Records(input, 24), heard);
  hop.Stop();
  return answers;
}

size_t ServePunch(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  AmpPunchCoordinator punch(*pair->runtime_b);
  punch.SetLocalCandidateAddrs({pair->ma_b});
  punch.Start();
  const size_t answers = SpeakRecords(*pair, {SpeakLane{kAmpPunchProtocolId}}, Records(input), heard);
  punch.Stop();
  return answers;
}

size_t ServeDialBack(const std::span<const uint8_t> input, Heard* heard) {
  auto pair = MakeFuzzPair();
  DialBackServer seed(*pair->runtime_b, pair->ProbeNodesOnB());
  seed.Start();
  const size_t answers = SpeakRecords(*pair, {SpeakLane{kDialBackProtocolId}}, Records(input), heard);
  // A probe still walking ends by its timeout (at most 15 s), as on a running seed; then the seed stops. (A seed
  // stopped mid-walk whose runtime then goes keeps the walk's probe node: a shutdown-only cycle, outside this target.)
  for (int second = 0; second < 16; ++second) {
    pair->clock->Advance(1000);
    Pump(*pair, 5);
  }
  seed.Stop();
  return answers;
}

} // namespace pp::mesh::fuzz
