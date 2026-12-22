// What the mesh reads from the peers it asks, one function per client: a fresh pair (MakeFuzzPair), the client on
// A as a node runs it, and B answering each of its requests with the input's next record (AnswerWith). The targets
// call these.
#pragma once

#include "mesh_fuzz_host.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace pp::mesh::fuzz {

/** The flags of a record B answers with (AnswerWith). */
enum AnswerFlags : uint8_t {
  /** Send the next record too, without waiting for another request. */
  kAnswerMore = 0x01,
  /** End the channel after this record. */
  kAnswerClose = 0x02,
  /** Send the record as it is: no `req_id` copied in from the request. */
  kAnswerVerbatim = 0x04,
  /** A record for the second lane, sent as A opens that lane's channel and after each frame on it. */
  kAnswerSecondLane = 0x80,
};

/** B's answers, in order, and the channels they went out on (kept open until the pair goes). */
struct Answers;

/**
 * `at` (B, or A when B asks) serves each lane's protocol by answering: each frame it is sent gets the next record of
 * its lane. A record that is a JSON object gets the request's `req_id`, as a server's answer has it (the client draws a
 * fresh one per request), unless kAnswerVerbatim. When the records run out, B ends the channel.
 */
std::shared_ptr<Answers> AnswerWith(pp::amp::AmpRuntime& at, const std::vector<SpeakLane>& lanes,
                                    const std::vector<FuzzRecord>& records);

/** Runs the pair until `done` or `rounds` ran out. */
void PumpUntil(test::AmpMeshHarness& pair, const bool& done, size_t rounds = 600);

/** A's DHT client looks a peer up through B (DhtClient::Rpc: the answer, its closer peers, their records). */
void AskDht(std::span<const uint8_t> input);
/** A's directory client lists B's nodes (DirectoryClient::Rpc, MeshNodeHitsFromJsonArray). */
void AskDirectory(std::span<const uint8_t> input);
/** A's circuit client reserves at B, or bridges through it (CircuitClientCoordinator: the relay's acks). */
void AskCircuitRelay(std::span<const uint8_t> input);
/** A's media relay client quotes, accepts and attaches at B, then reads B's session frames and media. */
void AskMediaRelay(std::span<const uint8_t> input);
/** A's punch client asks B to introduce it (PunchClient: candidates, sync, result). */
void AskPunch(std::span<const uint8_t> input);
/** B, an introducer, asks the target A (PunchServer::RunIntroducerConnect: DecodePunchCandidates, results). */
void AskPunchTarget(std::span<const uint8_t> input);
/** A's dial-back client asks the seed B to probe it (DialBackClient::ProbeAsync's answer). */
void AskDialBack(std::span<const uint8_t> input);

} // namespace pp::mesh::fuzz
