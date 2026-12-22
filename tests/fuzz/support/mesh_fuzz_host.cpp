#include "mesh_fuzz_host.h"

#include "amp/L3/ChannelSession.h"

#include <sodium/core.h>
#include <sodium/randombytes.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace pp::mesh::fuzz {

namespace {

// splitmix64: not for keys anyone relies on, only a stream that repeats.
uint64_t g_random_state = 0;

uint64_t NextRandom() {
  uint64_t z = (g_random_state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

const char* RandomName() {
  return "pp-mesh-fuzz";
}
uint32_t RandomWord() {
  return static_cast<uint32_t>(NextRandom());
}
void RandomBuf(void* const out, const size_t size) {
  auto* bytes = static_cast<uint8_t*>(out);
  for (size_t at = 0; at < size; at += 8) {
    const uint64_t word = NextRandom();
    std::memcpy(bytes + at, &word, size - at < 8 ? size - at : 8);
  }
}

randombytes_implementation g_random = {RandomName, RandomWord, nullptr, nullptr, RandomBuf, nullptr};

constexpr size_t kOpenRounds = 400;

/** A's channel to B, and B's frames on it. */
struct Speaker {
  std::optional<uint32_t> channel_id;
  bool failed = false;
  std::optional<bool> open;
  size_t frames = 0;
  bool closed = false;
  std::vector<std::string>* heard = nullptr;
};

std::shared_ptr<pp::amp::ChannelSession> OpenChannel(test::AmpMeshHarness& pair, const std::string& protocol_id,
                                                     const pp::amp::ChannelPolicy& policy,
                                                     const std::shared_ptr<Speaker>& speaker) {
  pp::amp::AmpRuntime& a = *pair.runtime_a;
  std::vector<std::string>* heard = speaker->heard;
  *speaker = Speaker{};
  speaker->heard = heard;
  a.EnsureAssociation("server", [&a, speaker, protocol_id, policy](pp::amp::LinkRoe link) {
    if (!link) {
      speaker->failed = true;
      return;
    }
    a.OpenChannel("server", protocol_id, policy, [speaker](const pp::amp::ChannelRoe& channel) {
      if (channel) {
        speaker->channel_id = *channel;
      } else {
        speaker->failed = true;
      }
    });
  });
  for (size_t round = 0; round < kOpenRounds && !speaker->channel_id && !speaker->failed; ++round) {
    pair.PumpBoth();
  }
  if (!speaker->channel_id) {
    return nullptr;
  }
  a.AwaitChannelOpen("server", *speaker->channel_id, std::chrono::milliseconds(5000),
                     [speaker](const pp::amp::ChannelOpenRoe& opened) { speaker->open = static_cast<bool>(opened); });
  for (size_t round = 0; round < kOpenRounds && !speaker->open; ++round) {
    pair.PumpBoth();
  }
  if (!speaker->open.value_or(false)) {
    return nullptr;
  }
  return a.BindChannel(
      "server", *speaker->channel_id, policy,
      [speaker](Roe<std::vector<uint8_t>> frame) {
        if (!frame) {
          speaker->closed = true;
          return false;
        }
        ++speaker->frames;
        if (speaker->heard) {
          speaker->heard->emplace_back(frame->begin(), frame->end());
        }
        return true;
      },
      [speaker](const auto&) { speaker->closed = true; });
}

} // namespace

void FuzzResetRandom() {
  static const bool installed = [] {
    randombytes_set_implementation(&g_random);
    // sodium_init draws from the stream once (its guarded memory's canary): before the stream starts, or the first
    // input in a process would get other keys than every later one.
    return sodium_init() >= 0;
  }();
  (void)installed;
  g_random_state = 0x5eed;
}

std::unique_ptr<test::AmpMeshHarness> MakeFuzzPair() {
  FuzzResetRandom();
  auto created = test::AmpMeshHarness::Create();
  if (!created) {
    std::abort();
  }
  auto pair = std::move(*created);
  if (!pair->runtime_a->RegisterEndpoint("server", pair->ma_b) ||
      !pair->runtime_b->RegisterEndpoint("client", pair->ma_a)) {
    std::abort();
  }
  return pair;
}

void Pump(test::AmpMeshHarness& pair, const size_t rounds) {
  for (size_t round = 0; round < rounds; ++round) {
    pair.PumpBoth();
  }
}

size_t SpeakRecords(test::AmpMeshHarness& pair, const std::vector<SpeakLane>& lanes,
                    const std::vector<FuzzRecord>& records, std::vector<std::string>* heard,
                    const size_t rounds_per_frame) {
  struct Open {
    std::shared_ptr<Speaker> speaker = std::make_shared<Speaker>();
    std::shared_ptr<pp::amp::ChannelSession> session;
  };
  std::vector<Open> open(lanes.size());
  for (Open& lane : open) {
    lane.speaker->heard = heard;
  }
  size_t answers = 0;
  const auto close = [&](Open& lane) {
    if (lane.session) {
      answers += lane.speaker->frames;
      lane.session->Close();
      lane.session.reset();
      Pump(pair, 2);
    }
  };
  for (const FuzzRecord& record : records) {
    if (record.flags & kSpeakWait) {
      pair.clock->Advance(1000 * (1 + ((record.flags >> 2) & 0x0f)));
    }
    const size_t at = (record.flags & kSpeakSecondLane) && lanes.size() > 1 ? 1 : 0;
    Open& lane = open[at];
    if (lane.session && (lane.speaker->closed || (record.flags & kSpeakNewChannel))) {
      close(lane);
    }
    if (!lane.session) {
      pp::amp::ChannelPolicy policy = lanes[at].policy;
      policy.read_once = false;
      lane.session = OpenChannel(pair, lanes[at].protocol_id, policy, lane.speaker);
      if (!lane.session) {
        continue; // B refused the channel (or the link): the next record may try again
      }
    }
    (void)lane.session->Send(std::vector<uint8_t>(record.bytes.begin(), record.bytes.end()));
    Pump(pair, rounds_per_frame);
  }
  for (Open& lane : open) {
    close(lane);
  }
  return answers;
}

} // namespace pp::mesh::fuzz
