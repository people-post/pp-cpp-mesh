#pragma once

#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace pp::mesh {

/**
 * The data track through a media relay (pp-specs traffic-classes TC009; contracts/media MEDIA_FRAMES § Data frames):
 * whether the relay carries a participant's data channels, and how much of them it keeps to answer repairs.
 */
struct MediaRelayDataPolicy {
  /** Carry the data channels of a participant whose quote asks (`data: true`). */
  bool carry = true;
  /** The window per seat: frames younger than this, within this many bytes (oldest go first). */
  int64_t window_ms = 3000;
  size_t window_bytes_per_seat = 256 * 1024;
};

/** A repair request names at most this many seqs. */
inline constexpr size_t kMediaRelayMaxRepairSeqs = 64;

/** `seqs` as the `repair` op's array (at most kMediaRelayMaxRepairSeqs; the rest are left out). */
common::Value RepairSeqsToJson(const std::vector<uint32_t>& seqs);
/** The `repair` op's `seqs`: nonzero u32s, at most kMediaRelayMaxRepairSeqs (the rest ignored). */
std::vector<uint32_t> RepairSeqsFromJson(const common::Object& json);

/**
 * One seat's recent data frames, still sealed, by stream, channel and seq (TC009's relay window): kept for the
 * policy's age and within its byte budget. Pure; the caller's clock.
 */
class MediaRelayDataWindow {
public:
  using Body = std::shared_ptr<const std::vector<uint8_t>>;

  /** Keep `body` (a data frame as it came); evicts what is past the age or over the budget. */
  void Add(uint32_t stream_id, uint16_t channel_id, uint32_t seq, Body body, int64_t now_ms,
           const MediaRelayDataPolicy& policy);
  /** The frame, when still held (and young enough); nullptr otherwise. */
  Body Find(uint32_t stream_id, uint16_t channel_id, uint32_t seq, int64_t now_ms,
            const MediaRelayDataPolicy& policy) const;
  /** Whether it ever held a frame of `stream_id` (the publisher a repair for that stream goes to). */
  bool Publishes(uint32_t stream_id) const;

  size_t Frames() const { return entries_.size(); }
  size_t Bytes() const { return bytes_; }

private:
  struct Entry {
    uint32_t stream_id = 0;
    uint16_t channel_id = 0;
    uint32_t seq = 0;
    int64_t at_ms = 0;
    Body body;
  };
  void Evict(int64_t now_ms, const MediaRelayDataPolicy& policy);

  std::deque<Entry> entries_;
  size_t bytes_ = 0;
  std::vector<uint32_t> streams_;
};

} // namespace pp::mesh
