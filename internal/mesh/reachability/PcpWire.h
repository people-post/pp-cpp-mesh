#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
 * The router mapping protocols' messages (projects/home-reach HR001): PCP's MAP (RFC 6887) and NAT-PMP's
 * external-address and UDP-mapping requests (RFC 6886). Encoding and decoding only; the exchange is
 * RouterPortMapper's. Both are served on the router's UDP port 5351; a NAT-PMP-only router answers a PCP request
 * with version 0 (UNSUPP_VERSION), which says to ask again in NAT-PMP.
 */
namespace pp::mesh::pcp {

inline constexpr uint16_t kServerPort = 5351;
inline constexpr uint8_t kVersion = 2;
inline constexpr uint8_t kOpMap = 1;
inline constexpr uint8_t kProtocolUdp = 17;
inline constexpr size_t kMapSize = 60;

/** PCP result codes this client acts on (RFC 6887 § 7.4). */
enum class Result : uint8_t {
  Success = 0,
  UnsuppVersion = 1,
  NotAuthorized = 2,
  MalformedRequest = 3,
  UnsuppOpcode = 4,
  NetworkFailure = 7,
  NoResources = 8,
  UnsuppProtocol = 9,
  CannotProvideExternal = 11,
  AddressMismatch = 12,
};

using Nonce = std::array<uint8_t, 12>;
/** An address as PCP carries it: IPv6, or IPv4 mapped (::ffff:a.b.c.d). */
using Address = std::array<uint8_t, 16>;

/** `ip` (dotted quad or IPv6 text) as PCP carries it; none when it is neither. */
std::optional<Address> AddressFromString(const std::string& ip);
/** The text of `address`: a dotted quad when IPv4-mapped. */
std::string AddressToString(const Address& address);
bool IsIpv4Mapped(const Address& address);

struct MapRequest {
  Nonce nonce{};
  /** The client's own address, as the router sees it (the source of the request). */
  Address client{};
  uint16_t internal_port = 0;
  uint16_t suggested_external_port = 0;
  /** All zeros (or ::ffff:0.0.0.0 for IPv4) lets the router choose. */
  Address suggested_external{};
  /** 0 deletes the mapping. */
  uint32_t lifetime_s = 0;
};

std::vector<uint8_t> EncodeMap(const MapRequest& request);

struct MapResponse {
  uint8_t result = 0;
  uint32_t lifetime_s = 0;
  uint32_t epoch = 0;
  Nonce nonce{};
  uint8_t protocol = 0;
  uint16_t internal_port = 0;
  uint16_t external_port = 0;
  Address external{};
};

/** A PCP MAP response; none when `bytes` is not one (a NAT-PMP version answer is not). */
std::optional<MapResponse> DecodeMapResponse(const std::vector<uint8_t>& bytes);

/** True for a NAT-PMP router's answer to a PCP request: version 0, UNSUPP_VERSION. */
bool IsNatPmpVersionAnswer(const std::vector<uint8_t>& bytes);

namespace natpmp {

std::vector<uint8_t> EncodeExternalAddress();
/** A UDP mapping; lifetime 0 with suggested port 0 deletes it. */
std::vector<uint8_t> EncodeMapUdp(uint16_t internal_port, uint16_t suggested_external_port, uint32_t lifetime_s);

struct ExternalAddress {
  uint16_t result = 0;
  uint32_t epoch = 0;
  std::string ip;
};
std::optional<ExternalAddress> DecodeExternalAddress(const std::vector<uint8_t>& bytes);

struct MapUdp {
  uint16_t result = 0;
  uint32_t epoch = 0;
  uint16_t internal_port = 0;
  uint16_t external_port = 0;
  uint32_t lifetime_s = 0;
};
std::optional<MapUdp> DecodeMapUdp(const std::vector<uint8_t>& bytes);

} // namespace natpmp

} // namespace pp::mesh::pcp
