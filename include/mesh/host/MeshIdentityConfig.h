#pragma once

#include "mesh/dht/MeshDeviceSigner.h"

#include "common/Error.h"
#include "crypto/Secret.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace pp::mesh {

/**
 * The device's ML-DSA-65 identity: its public key names the host's PeerId; its signer proves it in each amp handshake
 * and signs the DHT self record. Give it a signer (`device_signer`, for instance FromSecretKey) so the mesh never holds
 * the private key.
 */
struct MeshIdentityConfig {
  /**
   * Deprecated since v16.1.0: set `device_signer` (FromSecretKey holds the key once, wiped). Goes at the next major
   * (docs/NEXT_MAJOR.md). Not read when `device_signer` is set.
   */
  std::optional<std::vector<uint8_t>> device_ml_dsa_private_key;
  std::optional<std::vector<uint8_t>> device_ml_dsa_public_key;
  /**
   * Signs for this device, in place of device_ml_dsa_private_key: amp's identity message and the DHT self record only
   * (IsMeshDeviceSignMessage). The host checks each DHT signature against device_ml_dsa_public_key before it goes out;
   * amp's peers check the handshake's. Copies of the config share it.
   */
  MeshDeviceSigner device_signer;

  /**
   * An identity whose signer holds `secret_key` in one place, shared by every copy and wiped when the last copy goes
   * (MeshDeviceSignerFromSecretKey). Refused unless both keys are ML-DSA-65 size.
   */
  static Roe<MeshIdentityConfig> FromSecretKey(crypto::SecretBytes secret_key, std::vector<uint8_t> public_key);
};

} // namespace pp::mesh
