// Whether a found record gives this host a way to its subject (docs/DHT.md § 4.4): each direct address, and each
// relay way, against what the reach record holds down here.
#include "mesh/dht/client/DhtRecordWays.h"

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

const std::string kSubject = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
const std::string kRelay = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";
const std::string kOther = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";

std::string At(const int host, const std::string& peer_id) {
  std::string ma = "/ip4/10.8.0." + std::to_string(host) + "/udp/1/adp/2/p2p/";
  ma += peer_id;
  return ma;
}

/** What the reach record holds here: each peer held down, at the addresses listed (none listed: at every one). */
struct Holds {
  std::map<std::string, std::set<std::string>> held;

  bool operator()(const std::string& peer_id, const std::string& address) const {
    const auto it = held.find(peer_id);
    return it != held.end() && (address.empty() || it->second.empty() || it->second.contains(address));
  }
};

PeerRoutingRecord RecordAt(std::vector<std::string> multiaddrs) {
  PeerRoutingRecord record;
  record.peer_id = kSubject;
  record.seq = 1;
  record.multiaddrs = std::move(multiaddrs);
  return record;
}

TEST(DhtRecordWaysTest, ARecordHasNoWayHereOnlyWhenEveryWayIsHeldDown) {
  const std::string old_addr = At(1, kSubject);
  const std::string new_addr = At(2, kSubject);
  const std::string relay_addr = At(3, kRelay);
  const std::string circuit = relay_addr + "/p2p-circuit/p2p/" + kSubject;

  Holds none;
  EXPECT_FALSE(DhtRecordNoWayHere(RecordAt({old_addr}), none)) << "no mark on its subject: a way";

  Holds subject_at_old{{{kSubject, {old_addr}}}};
  EXPECT_TRUE(DhtRecordNoWayHere(RecordAt({old_addr}), subject_at_old)) << "its one address, held";
  EXPECT_FALSE(DhtRecordNoWayHere(RecordAt({old_addr, new_addr}), subject_at_old)) << "one address not held";
  EXPECT_TRUE(DhtRecordNoWayHere(RecordAt({old_addr, At(4, kOther)}), subject_at_old))
      << "an address naming another peer is no way to the subject";

  Holds subject_anywhere{{{kSubject, {}}}};
  EXPECT_TRUE(DhtRecordNoWayHere(RecordAt({old_addr, new_addr}), subject_anywhere)) << "held at every address";

  // A relayed address: a way through its relay unless the relay is held down there.
  EXPECT_FALSE(DhtRecordNoWayHere(RecordAt({old_addr, circuit}), subject_at_old)) << "its relay is not held";
  Holds relay_held{{{kSubject, {old_addr}}, {kRelay, {relay_addr}}}};
  EXPECT_TRUE(DhtRecordNoWayHere(RecordAt({old_addr, circuit}), relay_held));

  // The relays entry: a way through each relay it names unless that relay is held down.
  PeerRoutingRecord parked = RecordAt({old_addr});
  SetPeerRoutingRecordRelays(parked, {kRelay});
  ASSERT_EQ(PeerRoutingRecordRelays(parked), std::vector<std::string>{kRelay});
  EXPECT_FALSE(DhtRecordNoWayHere(parked, subject_at_old)) << "a named relay not held";
  EXPECT_TRUE(DhtRecordNoWayHere(parked, relay_held));
  PeerRoutingRecord relays_only = RecordAt({});
  SetPeerRoutingRecordRelays(relays_only, {kRelay});
  EXPECT_FALSE(DhtRecordNoWayHere(relays_only, subject_at_old));
  EXPECT_TRUE(DhtRecordNoWayHere(relays_only, relay_held));
}

} // namespace
} // namespace pp::mesh
