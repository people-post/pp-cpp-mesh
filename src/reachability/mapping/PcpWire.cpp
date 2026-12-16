#include "mesh/reachability/PcpWire.h"

#include <cstdio>

namespace pp::mesh::pcp {

namespace {

void Put16(std::vector<uint8_t>& out, size_t at, uint16_t v) {
  out[at] = static_cast<uint8_t>(v >> 8);
  out[at + 1] = static_cast<uint8_t>(v);
}

void Put32(std::vector<uint8_t>& out, size_t at, uint32_t v) {
  for (size_t i = 0; i < 4; ++i) {
    out[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
  }
}

uint16_t Get16(const std::vector<uint8_t>& in, size_t at) {
  return static_cast<uint16_t>((in[at] << 8) | in[at + 1]);
}

uint32_t Get32(const std::vector<uint8_t>& in, size_t at) {
  return (static_cast<uint32_t>(in[at]) << 24) | (static_cast<uint32_t>(in[at + 1]) << 16) |
         (static_cast<uint32_t>(in[at + 2]) << 8) | static_cast<uint32_t>(in[at + 3]);
}

bool ParseIpv4(const std::string& ip, std::array<uint8_t, 4>& out) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  char tail = 0;
  if (std::sscanf(ip.c_str(), "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 ||
      d > 255) {
    return false;
  }
  out = {static_cast<uint8_t>(a), static_cast<uint8_t>(b), static_cast<uint8_t>(c), static_cast<uint8_t>(d)};
  return true;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

/** RFC 4291 text (with `::`; an embedded IPv4 tail too); no zone. */
bool ParseIpv6(const std::string& ip, Address& out) {
  std::vector<uint16_t> head;
  std::vector<uint16_t> tail;
  bool gap = false;
  size_t i = 0;
  const size_t n = ip.size();
  if (n >= 2 && ip[0] == ':' && ip[1] == ':') {
    gap = true;
    i = 2;
  } else if (n >= 1 && ip[0] == ':') {
    return false;
  }
  while (i < n) {
    std::vector<uint16_t>& groups = gap ? tail : head;
    const size_t start = i;
    while (i < n && ip[i] != ':') {
      ++i;
    }
    const std::string group = ip.substr(start, i - start);
    if (group.find('.') != std::string::npos) {
      std::array<uint8_t, 4> v4{};
      if (i != n || !ParseIpv4(group, v4)) {
        return false;
      }
      groups.push_back(static_cast<uint16_t>((v4[0] << 8) | v4[1]));
      groups.push_back(static_cast<uint16_t>((v4[2] << 8) | v4[3]));
      break;
    }
    if (group.empty() || group.size() > 4) {
      return false;
    }
    uint16_t value = 0;
    for (const char c : group) {
      const int digit = HexDigit(c);
      if (digit < 0) {
        return false;
      }
      value = static_cast<uint16_t>((value << 4) | digit);
    }
    groups.push_back(value);
    if (i < n) {
      ++i; // ':'
      if (i < n && ip[i] == ':') {
        if (gap) {
          return false;
        }
        gap = true;
        ++i;
      } else if (i == n) {
        return false;
      }
    }
  }
  const size_t count = head.size() + tail.size();
  if ((gap && count > 7) || (!gap && count != 8)) {
    return false;
  }
  out.fill(0);
  for (size_t g = 0; g < head.size(); ++g) {
    out[2 * g] = static_cast<uint8_t>(head[g] >> 8);
    out[2 * g + 1] = static_cast<uint8_t>(head[g]);
  }
  for (size_t g = 0; g < tail.size(); ++g) {
    const size_t at = 16 - 2 * (tail.size() - g);
    out[at] = static_cast<uint8_t>(tail[g] >> 8);
    out[at + 1] = static_cast<uint8_t>(tail[g]);
  }
  return true;
}

} // namespace

bool IsIpv4Mapped(const Address& address) {
  for (size_t i = 0; i < 10; ++i) {
    if (address[i] != 0) {
      return false;
    }
  }
  return address[10] == 0xff && address[11] == 0xff;
}

std::optional<Address> AddressFromString(const std::string& ip) {
  Address out{};
  std::array<uint8_t, 4> v4{};
  if (ParseIpv4(ip, v4)) {
    out[10] = 0xff;
    out[11] = 0xff;
    for (size_t i = 0; i < 4; ++i) {
      out[12 + i] = v4[i];
    }
    return out;
  }
  if (ParseIpv6(ip, out)) {
    return out;
  }
  return std::nullopt;
}

std::string AddressToString(const Address& address) {
  char buf[64] = {};
  if (IsIpv4Mapped(address)) {
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", address[12], address[13], address[14], address[15]);
    return buf;
  }
  // RFC 5952: lower case, the longest run of two or more zero groups as `::`.
  uint16_t groups[8];
  for (size_t g = 0; g < 8; ++g) {
    groups[g] = static_cast<uint16_t>((address[2 * g] << 8) | address[2 * g + 1]);
  }
  int best = -1, best_len = 0;
  for (int g = 0; g < 8;) {
    int len = 0;
    while (g + len < 8 && groups[g + len] == 0) {
      ++len;
    }
    if (len > best_len && len >= 2) {
      best = g;
      best_len = len;
    }
    g += len > 0 ? len : 1;
  }
  std::string out;
  for (int g = 0; g < 8; ++g) {
    if (g == best) {
      out += "::";
      g += best_len - 1;
      continue;
    }
    if (!out.empty() && out.back() != ':') {
      out += ':';
    }
    std::snprintf(buf, sizeof(buf), "%x", groups[g]);
    out += buf;
  }
  return out;
}

std::vector<uint8_t> EncodeMap(const MapRequest& request) {
  std::vector<uint8_t> out(kMapSize, 0);
  out[0] = kVersion;
  out[1] = kOpMap;
  Put32(out, 4, request.lifetime_s);
  for (size_t i = 0; i < 16; ++i) {
    out[8 + i] = request.client[i];
  }
  for (size_t i = 0; i < 12; ++i) {
    out[24 + i] = request.nonce[i];
  }
  out[36] = kProtocolUdp;
  Put16(out, 40, request.internal_port);
  Put16(out, 42, request.suggested_external_port);
  for (size_t i = 0; i < 16; ++i) {
    out[44 + i] = request.suggested_external[i];
  }
  return out;
}

std::optional<MapResponse> DecodeMapResponse(const std::vector<uint8_t>& bytes) {
  if (bytes.size() < kMapSize || bytes[0] != kVersion || bytes[1] != (0x80 | kOpMap)) {
    return std::nullopt;
  }
  MapResponse r;
  r.result = bytes[3];
  r.lifetime_s = Get32(bytes, 4);
  r.epoch = Get32(bytes, 8);
  for (size_t i = 0; i < 12; ++i) {
    r.nonce[i] = bytes[24 + i];
  }
  r.protocol = bytes[36];
  r.internal_port = Get16(bytes, 40);
  r.external_port = Get16(bytes, 42);
  for (size_t i = 0; i < 16; ++i) {
    r.external[i] = bytes[44 + i];
  }
  return r;
}

bool IsNatPmpVersionAnswer(const std::vector<uint8_t>& bytes) {
  // RFC 6887 § 9: a NAT-PMP server answers version 0 with result code UNSUPP_VERSION (1), in NAT-PMP's layout.
  return bytes.size() >= 4 && bytes[0] == 0 && (bytes[1] & 0x80) != 0 && Get16(bytes, 2) == 1;
}

namespace natpmp {

std::vector<uint8_t> EncodeExternalAddress() {
  return {0, 0};
}

std::vector<uint8_t> EncodeMapUdp(uint16_t internal_port, uint16_t suggested_external_port, uint32_t lifetime_s) {
  std::vector<uint8_t> out(12, 0);
  out[1] = 1; // map UDP
  Put16(out, 4, internal_port);
  Put16(out, 6, suggested_external_port);
  Put32(out, 8, lifetime_s);
  return out;
}

std::optional<ExternalAddress> DecodeExternalAddress(const std::vector<uint8_t>& bytes) {
  if (bytes.size() < 12 || bytes[0] != 0 || bytes[1] != 128) {
    return std::nullopt;
  }
  ExternalAddress r;
  r.result = Get16(bytes, 2);
  r.epoch = Get32(bytes, 4);
  char buf[16] = {};
  std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", bytes[8], bytes[9], bytes[10], bytes[11]);
  r.ip = buf;
  return r;
}

std::optional<MapUdp> DecodeMapUdp(const std::vector<uint8_t>& bytes) {
  if (bytes.size() < 16 || bytes[0] != 0 || bytes[1] != 129) {
    return std::nullopt;
  }
  MapUdp r;
  r.result = Get16(bytes, 2);
  r.epoch = Get32(bytes, 4);
  r.internal_port = Get16(bytes, 8);
  r.external_port = Get16(bytes, 10);
  r.lifetime_s = Get32(bytes, 12);
  return r;
}

} // namespace natpmp

} // namespace pp::mesh::pcp
