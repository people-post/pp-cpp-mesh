#include "mesh/testing/mesh_harness_support.h"

#include "mesh/host/AmpLinkConfig.h"
#include "crypto/PeerId.h"

namespace pp::mesh::test {

pp::Roe<std::string> DeriveTestPeerId(const pp::amp::ByteVector& identity_public_key) {
  return crypto::PeerIdFromMlDsaPublicKey(identity_public_key);
}

pp::amp::PeerLinkConfig AmpMeshTestLinkConfig() {
  // Same tuning as product (keepalive cadence vs liveness matters for link survival tests), budgets on as a desktop's.
  return MakeMeshLinkConfig(MeshRole::Desktop);
}

pp::Roe<std::unique_ptr<pp::amp::AmpStack>> MakeHarnessStack(std::shared_ptr<pp::adp::DatagramIo> io,
                                                             std::shared_ptr<pp::adp::Clock> clock,
                                                             const pp::amp::MshIdentity& identity,
                                                             const std::string& peer_id) {
  pp::amp::AmpStack::Config config;
  config.identity = identity;
  config.local_peer_id = peer_id;
  config.link_config = AmpMeshTestLinkConfig();
  return pp::amp::AmpStack::Create(std::move(io), std::move(clock), std::move(config));
}

} // namespace pp::mesh::test
