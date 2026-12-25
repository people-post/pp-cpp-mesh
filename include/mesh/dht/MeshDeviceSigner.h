#pragma once

#include "amp/link/Types.h"
#include "common/Error.h"
#include "crypto/Secret.h"

#include <cstdint>
#include <span>
#include <vector>

namespace pp::mesh {

/**
 * Signs with the device's ML-DSA-65 key; gives back the signature (3309 bytes). The mesh asks it for two shapes only
 * (IsMeshDeviceSignMessage): amp's identity message, once per handshake, and the DHT self record's sign bytes, at each
 * publish. It has amp's signer rules (pp-cpp-amp's MshIdentitySigner, the same type): safe from any thread, prompt, no
 * throw, no call into amp or the mesh. A signer of the host's own can keep the key outside the process.
 */
using MeshDeviceSigner = pp::amp::MshIdentitySigner;

/**
 * True for the two shapes the mesh asks a device signer for: amp's identity message (pp-cpp-amp's
 * IsMshIdentitySignMessage), and a DHT record's sign bytes, which start with kPeerRoutingRecordDomain, a zero byte and
 * the record version 2 (DhtRecordCodec.h). A signer refuses anything else, so it is no way to have other bytes signed.
 */
bool IsMeshDeviceSignMessage(std::span<const uint8_t> message);

/**
 * A signer that holds `secret_key` in one place, shared by every copy and wiped when the last copy goes. It signs
 * IsMeshDeviceSignMessage's shapes only. Refused unless the key is ML-DSA-65 size.
 */
Roe<MeshDeviceSigner> MeshDeviceSignerFromSecretKey(crypto::SecretBytes secret_key);

} // namespace pp::mesh
