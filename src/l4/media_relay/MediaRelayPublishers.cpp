#include "mesh/l4/media_relay/MediaRelayPublishers.h"

#include "mesh/l4/media_relay/MediaRelayErr.h"

namespace pp::mesh {
namespace {

common::Value IdsToJson(const std::vector<uint32_t>& ids) {
  std::vector<common::Value> out;
  for (size_t i = 0; i < ids.size() && i < kMediaRelayMaxPublishersListed; ++i) {
    out.emplace_back(int64_t{ids[i]});
  }
  return common::makeArray(std::move(out));
}

std::vector<uint32_t> IdsFromJson(const common::Object& json, const char* key) {
  std::vector<uint32_t> out;
  const common::Array* arr = json.getArray(key);
  if (!arr) {
    return out;
  }
  for (const common::Value& row : arr->elements) {
    if (out.size() >= kMediaRelayMaxPublishersListed) {
      break;
    }
    if (const auto* id = std::get_if<int64_t>(&row); id && *id >= 0 && *id <= int64_t{UINT32_MAX}) {
      out.push_back(static_cast<uint32_t>(*id));
    }
  }
  return out;
}

} // namespace

common::Object MediaRelayPublishersToJson(const MediaRelayPublishers& publishers, const int version) {
  common::Object json;
  json.set("v", int64_t{version});
  json.set("op", "publishers");
  if (!publishers.joined.empty() || publishers.all) {
    json.set("joined", IdsToJson(publishers.joined));
  }
  if (!publishers.left.empty()) {
    json.set("left", IdsToJson(publishers.left));
  }
  if (publishers.all) {
    json.set("all", true);
  }
  return json;
}

MediaRelayPublishers MediaRelayPublishersFromJson(const common::Object& json) {
  MediaRelayPublishers out;
  out.joined = IdsFromJson(json, "joined");
  out.left = IdsFromJson(json, "left");
  out.all = json.getIf<bool>("all").value_or(false);
  return out;
}

std::vector<MediaRelayPublisherEvent> ApplyMediaRelayPublishers(std::unordered_set<uint32_t>& held,
                                                                const MediaRelayPublishers& publishers) {
  std::vector<MediaRelayPublisherEvent> events;
  if (publishers.all) {
    const std::unordered_set<uint32_t> now(publishers.joined.begin(), publishers.joined.end());
    for (auto it = held.begin(); it != held.end();) {
      if (!now.contains(*it)) {
        events.push_back({*it, false});
        it = held.erase(it);
      } else {
        ++it;
      }
    }
    for (const uint32_t id : publishers.joined) {
      if (held.insert(id).second) {
        events.push_back({id, true});
      }
    }
    return events;
  }
  for (const uint32_t id : publishers.left) {
    if (held.erase(id) > 0) {
      events.push_back({id, false});
    }
  }
  for (const uint32_t id : publishers.joined) {
    if (held.insert(id).second) {
      events.push_back({id, true});
    }
  }
  return events;
}

} // namespace pp::mesh
