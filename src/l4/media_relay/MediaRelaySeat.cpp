#include "mesh/l4/media_relay/MediaRelaySeat.h"

#include "crypto/Hkdf.h"
#include "crypto/Sha256.h"
#include "crypto/SodiumUtil.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

constexpr std::string_view kNameSalt = "pp-mesh media-relay name v2";
constexpr std::string_view kKeyIdPrefix = "pp-mesh media-relay key id v2";

std::span<const uint8_t> Bytes(const std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

/** lp(peer): its length as a u16 big-endian, then its bytes. None for an empty PeerId or one over 65535 bytes. */
std::optional<std::vector<uint8_t>> LengthPrefixed(const std::string_view peer) {
  if (peer.empty() || peer.size() > std::numeric_limits<uint16_t>::max()) {
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(2 + peer.size());
  out.push_back(static_cast<uint8_t>(peer.size() >> 8));
  out.push_back(static_cast<uint8_t>(peer.size() & 0xff));
  out.insert(out.end(), peer.begin(), peer.end());
  return out;
}

} // namespace

Roe<MediaRelayName> MediaRelayNameAt(const std::string_view session_id, const std::string_view relay_peer_id) {
  if (session_id.empty()) {
    return Error("media relay: a session id is empty");
  }
  const auto info = LengthPrefixed(relay_peer_id);
  if (!info) {
    return Error("media relay: a relay PeerId is empty or too long");
  }
  MediaRelayName name{};
  if (!crypto::HkdfSha256(Bytes(kNameSalt), Bytes(session_id), *info, name)) {
    return Error("media relay: the session name was not derived");
  }
  return name;
}

MediaRelayKeyId MediaRelayKeyIdOf(const MediaRelaySeatKey& seat_key) {
  crypto::Sha256 hash;
  hash.Update(Bytes(kKeyIdPrefix));
  hash.Update(seat_key.View());
  const crypto::Sha256::Digest digest = hash.Final();
  MediaRelayKeyId id{};
  std::copy_n(digest.begin(), id.size(), id.begin());
  return id;
}

std::string MediaRelayNameText(const MediaRelayName& name) {
  return crypto::Base64UrlEncode(crypto::ByteVector(name.begin(), name.end()));
}

Roe<MediaRelayName> MediaRelayNameFromText(const std::string& text) {
  auto bytes = crypto::Base64UrlDecode(text);
  if (!bytes || bytes->size() != kMediaRelayNameBytes) {
    return Error("media relay: a name is not base64url of 16 bytes");
  }
  MediaRelayName name{};
  std::copy(bytes->begin(), bytes->end(), name.begin());
  return name;
}

std::string MediaRelaySeatKeyText(const MediaRelaySeatKey& seat_key) {
  const auto view = seat_key.View();
  crypto::ByteVector bytes(view.begin(), view.end());
  std::string text = crypto::Base64UrlEncode(bytes);
  crypto::WipeWhole(bytes);
  return text;
}

Roe<MediaRelaySeatKey> MediaRelaySeatKeyFromText(const std::string& text) {
  auto bytes = crypto::Base64UrlDecode(text);
  if (!bytes) {
    return Error("media relay: a seat key is not base64url of 32 bytes");
  }
  auto key = MediaRelaySeatKey::CopyOf(*bytes);
  crypto::WipeWhole(*bytes);
  if (!key) {
    return Error("media relay: a seat key is not base64url of 32 bytes");
  }
  return std::move(*key);
}

} // namespace pp::mesh
