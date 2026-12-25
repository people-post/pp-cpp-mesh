#include "mesh/host/MeshIdentityConfig.h"

#include "crypto/MlDsa.h"

#include <utility>

namespace pp::mesh {

Roe<MeshIdentityConfig> MeshIdentityConfig::FromSecretKey(crypto::SecretBytes secret_key,
                                                          std::vector<uint8_t> public_key) {
  if (public_key.size() != crypto::kMlDsa65PublicKeyBytes) {
    return Error("mesh: a device public key is not ML-DSA-65 size");
  }
  auto signer = MeshDeviceSignerFromSecretKey(std::move(secret_key));
  if (!signer) {
    return signer.error();
  }
  MeshIdentityConfig identity;
  identity.device_ml_dsa_public_key = std::move(public_key);
  identity.device_signer = std::move(*signer);
  return identity;
}

} // namespace pp::mesh
