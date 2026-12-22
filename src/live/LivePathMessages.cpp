#include "mesh/live/LivePathMessages.h"

#include "common/LogText.h"
#include "common/ValueJson.h"

namespace pp::mesh {

namespace {

using pp::common::Object;

LivePathMessageType TypeFromWire(const std::string& type) {
  if (type == "hb") {
    return LivePathMessageType::Heartbeat;
  }
  if (type == "migrate") {
    return LivePathMessageType::Migrate;
  }
  if (type == "path_add") {
    return LivePathMessageType::PathAdd;
  }
  if (type == "migrate_ack") {
    return LivePathMessageType::MigrateAck;
  }
  if (type == "path_release") {
    return LivePathMessageType::PathRelease;
  }
  if (type == "path_release_ack") {
    return LivePathMessageType::PathReleaseAck;
  }
  return LivePathMessageType::Other;
}

} // namespace

std::optional<LivePathMessage> DecodeLivePathMessage(const std::string& json) {
  auto root = pp::common::TryParseObject(json);
  if (!root) {
    return std::nullopt;
  }
  LivePathMessage message;
  message.type = TypeFromWire(root->getString("type").value_or(""));
  if (message.type == LivePathMessageType::Other) {
    return message; // the caller's: read no further
  }
  message.call_id = root->getString("call_id").value_or("");
  message.media_epoch = static_cast<uint32_t>(root->getNonNegInt("media_epoch").value_or(0));
  message.path_gen = static_cast<uint32_t>(root->getNonNegInt("path_gen").value_or(0));
  message.ok = root->getIf<bool>("ok").value_or(false);
  message.error = logging::LogOutsideText(root->getString("error").value_or("")); // the peer's words: one safe line
  message.active = root->getIf<bool>("active").value_or(false);
  return message;
}

const std::string& EncodeLivePathHeartbeat(const bool active) {
  static const std::string on_active = R"({"v":1,"type":"hb","active":true})";
  static const std::string on_standby = R"({"v":1,"type":"hb"})";
  return active ? on_active : on_standby;
}

std::string EncodeLivePathMigrate(const std::string& call_id, const uint32_t media_epoch, const uint32_t path_gen,
                                  const bool standby_only) {
  Object o;
  o.set("v", static_cast<int64_t>(1));
  o.set("type", standby_only ? "path_add" : "migrate");
  o.set("call_id", call_id);
  o.set("media_epoch", static_cast<int64_t>(media_epoch));
  o.set("path_gen", static_cast<int64_t>(path_gen));
  return pp::common::DumpJson(o);
}

std::string EncodeLivePathMigrateAck(const bool ok, const uint32_t path_gen, const std::string& error) {
  Object o;
  o.set("v", static_cast<int64_t>(1));
  o.set("type", "migrate_ack");
  o.set("ok", ok);
  o.set("path_gen", static_cast<int64_t>(path_gen));
  if (!error.empty()) {
    o.set("error", error);
  }
  return pp::common::DumpJson(o);
}

std::string EncodeLivePathRelease(const bool ack, const uint32_t path_gen) {
  Object o;
  o.set("v", static_cast<int64_t>(1));
  o.set("type", ack ? "path_release_ack" : "path_release");
  o.set("path_gen", static_cast<int64_t>(path_gen));
  return pp::common::DumpJson(o);
}

const std::string& EncodeLivePathBye() {
  static const std::string bye = R"({"v":1,"type":"bye"})";
  return bye;
}

} // namespace pp::mesh
