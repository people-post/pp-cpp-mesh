#include "mesh/l4/media_relay/MediaRelayDataRepair.h"

#include <algorithm>
#include <variant>

namespace pp::mesh {

common::Value RepairSeqsToJson(const std::vector<uint32_t>& seqs) {
  std::vector<common::Value> out;
  for (size_t i = 0; i < seqs.size() && i < kMediaRelayMaxRepairSeqs; ++i) {
    out.emplace_back(int64_t{seqs[i]});
  }
  return common::makeArray(std::move(out));
}

std::vector<uint32_t> RepairSeqsFromJson(const common::Object& json) {
  std::vector<uint32_t> out;
  const common::Array* arr = json.getArray("seqs");
  if (!arr) {
    return out;
  }
  for (const common::Value& row : arr->elements) {
    if (out.size() >= kMediaRelayMaxRepairSeqs) {
      break;
    }
    if (const auto* seq = std::get_if<int64_t>(&row); seq && *seq > 0 && *seq <= int64_t{UINT32_MAX}) {
      out.push_back(static_cast<uint32_t>(*seq));
    }
  }
  return out;
}

void MediaRelayDataWindow::Add(const uint32_t stream_id, const uint16_t channel_id, const uint32_t seq, Body body,
                               const int64_t now_ms, const MediaRelayDataPolicy& policy) {
  if (!body || policy.window_ms <= 0 || body->size() > policy.window_bytes_per_seat) {
    return;
  }
  if (std::find(streams_.begin(), streams_.end(), stream_id) == streams_.end()) {
    streams_.push_back(stream_id);
  }
  bytes_ += body->size();
  entries_.push_back(Entry{stream_id, channel_id, seq, now_ms, std::move(body)});
  Evict(now_ms, policy);
}

MediaRelayDataWindow::Body MediaRelayDataWindow::Find(const uint32_t stream_id, const uint16_t channel_id,
                                                      const uint32_t seq, const int64_t now_ms,
                                                      const MediaRelayDataPolicy& policy) const {
  // Newest first: a repair asks for what was sent lately.
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    if (it->stream_id == stream_id && it->channel_id == channel_id && it->seq == seq) {
      return now_ms - it->at_ms <= policy.window_ms ? it->body : nullptr;
    }
  }
  return nullptr;
}

bool MediaRelayDataWindow::Publishes(const uint32_t stream_id) const {
  return std::find(streams_.begin(), streams_.end(), stream_id) != streams_.end();
}

void MediaRelayDataWindow::Evict(const int64_t now_ms, const MediaRelayDataPolicy& policy) {
  while (!entries_.empty() &&
         (now_ms - entries_.front().at_ms > policy.window_ms || bytes_ > policy.window_bytes_per_seat)) {
    bytes_ -= entries_.front().body->size();
    entries_.pop_front();
  }
}

} // namespace pp::mesh
