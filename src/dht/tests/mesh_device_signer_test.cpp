#include "mesh/dht/MeshDeviceSigner.h"

#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtRecordCodec.h"

#include "common/Logger.h"
#include "crypto/MlDsa.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <algorithm>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pp::mesh {
namespace {

std::vector<uint8_t> AmpIdentityMessage() {
  std::vector<uint8_t> message(pp::amp::kMshIdentitySignMessageBytes, 0x5a);
  std::copy(pp::amp::kMshIdentitySignPrefix.begin(), pp::amp::kMshIdentitySignPrefix.end(), message.begin());
  return message;
}

PeerRoutingRecord SomeRecord(const std::string& peer_id) {
  PeerRoutingRecord record;
  record.peer_id = peer_id;
  record.seq = 7;
  record.ttl_seconds = 3600;
  record.issued_at = 1700000000;
  record.multiaddrs = {"/ip4/203.0.113.5/udp/4001/adp"};
  return record;
}

TEST(MeshDeviceSignerTest, SignsAmpsIdentityMessageAndDhtRecordsOnly) {
  EXPECT_TRUE(IsMeshDeviceSignMessage(AmpIdentityMessage()));
  EXPECT_TRUE(IsMeshDeviceSignMessage(BuildPeerRoutingSignBytes(SomeRecord("12D3KooWPeer"))));

  std::vector<uint8_t> short_amp = AmpIdentityMessage();
  short_amp.pop_back();
  EXPECT_FALSE(IsMeshDeviceSignMessage(short_amp)) << "amp's message is exactly its prefix and one KEM key";

  PeerRoutingRecord relays_only = SomeRecord("QmSeCALxg91P6cB5CT6Tx19gYZSyeP5q6QHHRMhy7AAYsT");
  relays_only.multiaddrs.clear();
  SetPeerRoutingRecordRelays(relays_only, {"QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"});
  const std::vector<uint8_t> v3 = BuildPeerRoutingSignBytes(relays_only);
  ASSERT_EQ(v3[kPeerRoutingRecordDomain.size() + 1], kPeerRoutingRecordRelaysOnlyVersion);
  EXPECT_TRUE(IsMeshDeviceSignMessage(v3)) << "version 3: the record with no address (docs/DHT.md § 8.5)";

  std::vector<uint8_t> record = BuildPeerRoutingSignBytes(SomeRecord("12D3KooWPeer"));
  for (const uint8_t version : {uint8_t{1}, uint8_t{4}}) {
    std::vector<uint8_t> other = record;
    other[kPeerRoutingRecordDomain.size() + 1] = version;
    EXPECT_FALSE(IsMeshDeviceSignMessage(other)) << "record version " << int{version};
  }
  std::vector<uint8_t> no_zero = record;
  no_zero[kPeerRoutingRecordDomain.size()] = ':';
  EXPECT_FALSE(IsMeshDeviceSignMessage(no_zero));
  std::vector<uint8_t> head_only(record.begin(),
                                 record.begin() + static_cast<long>(kPeerRoutingRecordDomain.size() + 2));
  EXPECT_FALSE(IsMeshDeviceSignMessage(head_only)) << "a record has fields after its version byte";

  EXPECT_FALSE(IsMeshDeviceSignMessage({}));
  constexpr std::string_view kOther = "pp-mesh:something-else";
  EXPECT_FALSE(IsMeshDeviceSignMessage(std::vector<uint8_t>(kOther.begin(), kOther.end())));
}

TEST(MeshDeviceSignerTest, FromSecretKeySignsWhatTheKeyVerifiesAndRefusesOtherBytes) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys)) << keys.error().message;
  const std::vector<uint8_t> public_key = keys->public_key;
  auto signer = MeshDeviceSignerFromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)));
  ASSERT_TRUE(static_cast<bool>(signer)) << signer.error().message;

  for (const std::vector<uint8_t>& message : {AmpIdentityMessage(), BuildPeerRoutingSignBytes(SomeRecord("peer"))}) {
    auto signature = (*signer)(message);
    ASSERT_TRUE(static_cast<bool>(signature)) << signature.error().message;
    EXPECT_EQ(signature->size(), crypto::kMlDsa65SignatureBytes);
    auto verified = crypto::MlDsa::Verify(public_key, message, *signature);
    ASSERT_TRUE(static_cast<bool>(verified));
    EXPECT_TRUE(*verified);
  }

  constexpr std::string_view kOther = "a payment to sign";
  EXPECT_FALSE(static_cast<bool>((*signer)(std::vector<uint8_t>(kOther.begin(), kOther.end()))));

  const MeshDeviceSigner copy = *signer; // copies share the one held key
  EXPECT_TRUE(static_cast<bool>(copy(AmpIdentityMessage())));
}

TEST(MeshDeviceSignerTest, FromSecretKeyRefusesAKeyOfTheWrongSize) {
  EXPECT_FALSE(static_cast<bool>(MeshDeviceSignerFromSecretKey(crypto::SecretBytes::Random(32))));
  EXPECT_FALSE(static_cast<bool>(
      MeshDeviceSignerFromSecretKey(crypto::SecretBytes::Random(crypto::kMlDsa65SecretKeyBytes - 1))));
}

/** Bob's DHT protocol, taking part, with `sign` and Bob's public key and a config that names no usable key. */
struct SignerPublish {
  std::unique_ptr<pp::mesh::test::AmpMeshHarness> harness;
  std::unique_ptr<AmpDhtProtocol> dht;

  SignerPublish() = default;
  SignerPublish(SignerPublish&&) = default;
  static SignerPublish Run(const std::function<MeshDeviceSigner(pp::mesh::test::AmpMeshHarness&)>& make_signer) {
    SignerPublish out;
    auto created = pp::mesh::test::AmpMeshHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created)) << created.error().message;
    out.harness = std::move(*created);
    out.dht = std::make_unique<AmpDhtProtocol>(*out.harness->runtime_b);
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = out.harness->peer_id_b;
    cfg.listen_multiaddrs = {out.harness->ma_b};
    cfg.device_signing_secret = std::vector<uint8_t>(8, 0x01); // not read: the signer signs
    cfg.participate = true;
    out.dht->SetDeviceSigner(make_signer(*out.harness), out.harness->bob.ml_dsa_public_key);
    out.dht->Configure(cfg);
    out.dht->Start();
    out.dht->Tick();
    return out;
  }
  ~SignerPublish() {
    if (dht) {
      dht->Stop();
    }
  }
};

TEST(MeshDeviceSignerTest, TheDhtSignsItsSelfRecordWithTheSigner) {
  std::atomic<int> asked{0};
  auto run = SignerPublish::Run([&asked](pp::mesh::test::AmpMeshHarness& harness) {
    auto signer = MeshDeviceSignerFromSecretKey(crypto::SecretBytes::CopyOf(harness.bob.ml_dsa_secret_key));
    EXPECT_TRUE(static_cast<bool>(signer));
    return MeshDeviceSigner([&asked, sign = *signer](std::span<const uint8_t> message) {
      ++asked;
      return sign(message);
    });
  });
  const auto record = run.dht->LocalRecord(run.harness->peer_id_b);
  ASSERT_TRUE(record.has_value()) << "published, though the config's secret is no key";
  EXPECT_EQ(asked.load(), 1);
  EXPECT_TRUE(VerifyPeerRoutingRecordStandalone(*record)) << "carries the signer's public key: checkable by anyone";
}

/** The DHT's warnings, as its log writes them. */
struct DhtWarnings : logging::Handler {
  void emit(const logging::Level level, const std::string&, const std::string& message) override {
    if (level == logging::Level::WARNING) {
      std::lock_guard lock(mu);
      lines.push_back(message);
    }
  }
  std::vector<std::string> Lines() {
    std::lock_guard lock(mu);
    return lines;
  }
  std::mutex mu;
  std::vector<std::string> lines;
};

TEST(MeshDeviceSignerTest, TheDhtPublishesNothingTheDevicePublicKeyDoesNotVerify) {
  auto warnings = std::make_shared<DhtWarnings>();
  logging::getLogger("MeshDht").addHandler(warnings);
  // Alice's key signs, Bob's public key goes with it: the host's check stops the record.
  auto mismatched = SignerPublish::Run([](pp::mesh::test::AmpMeshHarness& harness) {
    auto signer = MeshDeviceSignerFromSecretKey(crypto::SecretBytes::CopyOf(harness.alice.ml_dsa_secret_key));
    EXPECT_TRUE(static_cast<bool>(signer));
    return *signer;
  });
  EXPECT_FALSE(mismatched.dht->LocalRecord(mismatched.harness->peer_id_b).has_value());

  auto short_signature = SignerPublish::Run([](pp::mesh::test::AmpMeshHarness&) {
    return MeshDeviceSigner([](std::span<const uint8_t>) -> Roe<crypto::ByteVector> {
      return crypto::ByteVector(crypto::kMlDsa65SignatureBytes - 1, 0x00);
    });
  });
  EXPECT_FALSE(short_signature.dht->LocalRecord(short_signature.harness->peer_id_b).has_value());

  auto refusing = SignerPublish::Run([](pp::mesh::test::AmpMeshHarness&) {
    return MeshDeviceSigner(
        [](std::span<const uint8_t>) -> Roe<crypto::ByteVector> { return Error("the key is locked"); });
  });
  EXPECT_FALSE(refusing.dht->LocalRecord(refusing.harness->peer_id_b).has_value());

  // Each refusal is a warning in the mesh's own words (a mismatched key pair shows here first); the signer's text is not.
  const std::vector<std::string> lines = warnings->Lines();
  EXPECT_EQ(std::count_if(lines.begin(), lines.end(),
                          [](const std::string& line) {
                            return line.find("self record not published: the device signer") != std::string::npos;
                          }),
            3);
  for (const std::string& line : lines) {
    EXPECT_EQ(line.find("the key is locked"), std::string::npos) << line;
  }
}

} // namespace
} // namespace pp::mesh
