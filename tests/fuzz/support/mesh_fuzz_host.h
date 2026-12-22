// What the mesh's fuzz targets stand on: a random stream that repeats, and two Amp nodes on in-memory I/O and a
// virtual clock (test::AmpMeshHarness), A a stranger that speaks to what B serves or answers what A asks.
#pragma once

#include "fuzz_records.h"

#include "amp/L3/ChannelPolicy.h"
#include "mesh/dht/DhtClocks.h"
#include "mesh/testing/mesh_test_harness.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh::fuzz {

/**
 * Every random byte the mesh, Amp and the crypto draw comes from libsodium's randombytes; this replaces it with a
 * stream that starts again here, so one input runs the same every time (keys, nonces, ids alike). Call first, for
 * every input.
 */
void FuzzResetRandom();

/**
 * A fresh pair for one input, after FuzzResetRandom: A knows B as "server", B knows A as "client". A has not dialed.
 * Aborts when the harness cannot be built (not the decoder's fault: the target cannot run).
 */
std::unique_ptr<test::AmpMeshHarness> MakeFuzzPair();

/** The wall time every input starts at (UTC Unix ms, 2027-01-15): make_seeds signs the seeds' records at it. */
inline constexpr int64_t kFuzzWallMs = 1'800'000'000'000;

/**
 * The DHT's clocks for one pair (CS028): steady is the pair's virtual clock, wall is kFuzzWallMs plus the virtual time
 * passed, so an input runs the same every time and a wait in it ages records.
 */
inline DhtClocks FuzzDhtClocks(const test::AmpMeshHarness& pair) {
  return DhtClocks{.wall_ms = [clock = pair.clock] { return kFuzzWallMs + clock->NowMs(); },
                   .steady_ms = [clock = pair.clock] { return clock->NowMs(); }};
}

/** Runs the pair `rounds` times (each 1 ms of virtual time). */
void Pump(test::AmpMeshHarness& pair, size_t rounds);

/** The flags of a record a stranger speaks (SpeakRecords). */
enum SpeakFlags : uint8_t {
  /** Close this lane's channel and open another before this record. */
  kSpeakNewChannel = 0x01,
  /** Let time pass before this record: ((flags >> 2) & 0x0f) + 1 seconds. */
  kSpeakWait = 0x02,
  /** Send this record on the second lane (when there is one). */
  kSpeakSecondLane = 0x80,
};

/** A protocol A speaks to B, and the channel policy it opens it with. */
struct SpeakLane {
  std::string protocol_id;
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
};

/**
 * A speaks to B ("server") as a stranger would: dials, opens a channel on a lane when it first needs one, and sends
 * each record's bytes as one frame on the first lane (or the second, kSpeakSecondLane), running the pair
 * `rounds_per_frame` times after each. A lane whose channel B ended opens again for its next record. Returns how many
 * frames B sent back, and adds them to `heard` when given (the seed maker reads them; a target reads none: it is B's
 * decoder that is fuzzed).
 */
size_t SpeakRecords(test::AmpMeshHarness& pair, const std::vector<SpeakLane>& lanes,
                    const std::vector<FuzzRecord>& records, std::vector<std::string>* heard = nullptr,
                    size_t rounds_per_frame = 20);

} // namespace pp::mesh::fuzz
