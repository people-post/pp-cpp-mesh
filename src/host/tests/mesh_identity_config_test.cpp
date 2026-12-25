#include "mesh/host/MeshIdentityConfig.h"

#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <span>
#include <utility>
#include <vector>
namespace pp::mesh {
namespace {

TEST(MeshIdentityConfigTest, FromSecretKeyGivesAPublicKeyAndASignerAndNoKeyBytes) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  const std::vector<uint8_t> public_key = keys->public_key;
  auto identity = MeshIdentityConfig::FromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)), public_key);
  ASSERT_TRUE(identity) << identity.error().message;
  EXPECT_FALSE(identity->device_ml_dsa_private_key.has_value());
  ASSERT_TRUE(identity->device_ml_dsa_public_key.has_value());
  EXPECT_EQ(*identity->device_ml_dsa_public_key, public_key);
  ASSERT_TRUE(static_cast<bool>(identity->device_signer));

  std::vector<uint8_t> message(pp::amp::kMshIdentitySignMessageBytes, 0x11);
  std::copy(pp::amp::kMshIdentitySignPrefix.begin(), pp::amp::kMshIdentitySignPrefix.end(), message.begin());
  auto signature = identity->device_signer(message);
  ASSERT_TRUE(signature) << signature.error().message;
  auto verified = crypto::MlDsa::Verify(public_key, message, *signature);
  ASSERT_TRUE(verified);
  EXPECT_TRUE(*verified);
}

TEST(MeshIdentityConfigTest, FromSecretKeyRefusesKeysOfTheWrongSize) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  std::vector<uint8_t> short_public = keys->public_key;
  short_public.pop_back();
  EXPECT_FALSE(MeshIdentityConfig::FromSecretKey(crypto::SecretBytes::CopyOf(keys->secret_key), short_public));
  EXPECT_FALSE(MeshIdentityConfig::FromSecretKey(crypto::SecretBytes::Random(64), keys->public_key));
}

// The host's start: a public key, and a signer or the private key; the public key of ML-DSA-65 size.
TEST(MeshIdentityConfigTest, AHostStartsWithASignerAndRefusesAnIdentityItCannotUse) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  const std::vector<uint8_t> public_key = keys->public_key;
  auto identity = MeshIdentityConfig::FromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)), public_key);
  ASSERT_TRUE(identity);

  const auto starts = [](const MeshIdentityConfig& host_identity) {
    MetricsRegistry metrics;
    MeshHost host{MeshExecutors{}, metrics};
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host = host_identity;
    const bool started = static_cast<bool>(host.Start(config));
    host.Stop();
    return started;
  };

  MeshIdentityConfig no_signer;
  no_signer.device_ml_dsa_public_key = public_key;
  EXPECT_FALSE(starts(no_signer)) << "no signer and no private key";

  MeshIdentityConfig short_public = *identity;
  short_public.device_ml_dsa_public_key->pop_back();
  EXPECT_FALSE(starts(short_public)) << "a public key that is not ML-DSA-65 size";

  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host = *identity;
  ASSERT_TRUE(host.Start(config));
  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(public_key);
  ASSERT_TRUE(peer_id);
  EXPECT_EQ(host.LocalPeerId(), *peer_id) << "the PeerId is the public key's";
  host.Stop();
}

} // namespace
} // namespace pp::mesh
