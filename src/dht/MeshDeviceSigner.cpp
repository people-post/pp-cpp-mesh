#include "mesh/dht/MeshDeviceSigner.h"

#include "mesh/dht/DhtRecordCodec.h"

#include "crypto/MlDsa.h"

#include <algorithm>
#include <memory>
#include <utility>

namespace pp::mesh {

bool IsMeshDeviceSignMessage(const std::span<const uint8_t> message) {
  if (pp::amp::IsMshIdentitySignMessage(message)) {
    return true;
  }
  // The record's domain, its zero byte, then its version byte (BuildPeerRoutingSignBytes).
  const size_t head = kPeerRoutingRecordDomain.size() + 2;
  return message.size() > head &&
         std::equal(kPeerRoutingRecordDomain.begin(), kPeerRoutingRecordDomain.end(), message.begin()) &&
         message[kPeerRoutingRecordDomain.size()] == 0x00 &&
         message[kPeerRoutingRecordDomain.size() + 1] == static_cast<uint8_t>(kPeerRoutingRecordVersion);
}

Roe<MeshDeviceSigner> MeshDeviceSignerFromSecretKey(crypto::SecretBytes secret_key) {
  if (secret_key.size() != crypto::kMlDsa65SecretKeyBytes) {
    return Error("mesh: a device secret key is not ML-DSA-65 size");
  }
  // One holder for every copy of the signer: wiped when the last copy goes.
  auto held = std::make_shared<const crypto::SecretBytes>(std::move(secret_key));
  return MeshDeviceSigner([held = std::move(held)](const std::span<const uint8_t> message) -> Roe<crypto::ByteVector> {
    if (!IsMeshDeviceSignMessage(message)) {
      return Error("mesh: the device signer signs amp's identity message and DHT records only");
    }
    return crypto::MlDsa::Sign(held->View(), message);
  });
}

} // namespace pp::mesh
