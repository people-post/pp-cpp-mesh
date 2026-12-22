// Internal to pp-cpp-mesh (not installed).
#pragma once

#include "common/LogText.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace pp::mesh {

/**
 * A key or id made of `:`-separated parts, as a log line carries it (pp-specs cpp-source-layout CS029): a dial key (a
 * PeerId, `carrier:<id>:<n>`, `dialback:probe:<id>`, `amp:burst:<i>:<id>`) or a call id (`call:<id>`). A part that
 * names a kind (lower-case letters, `-`, `_`) or counts (digits) stays whole; any other part is an id and goes through
 * logging::LogId. A multiaddr used as a key goes through logging::LogAddress.
 */
inline std::string LogKey(const std::string_view key) {
  if (!key.empty() && key.front() == '/') {
    return logging::LogAddress(key);
  }
  const auto kind_or_count = [](const std::string_view part) {
    const auto lower = [](const char c) { return (c >= 'a' && c <= 'z') || c == '-' || c == '_'; };
    const auto digit = [](const char c) { return c >= '0' && c <= '9'; };
    return !part.empty() &&
           (std::all_of(part.begin(), part.end(), lower) || std::all_of(part.begin(), part.end(), digit));
  };
  std::string out;
  size_t at = 0;
  while (true) {
    const size_t colon = key.find(':', at);
    const std::string_view part = key.substr(at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
    out += kind_or_count(part) ? std::string(part) : logging::LogId(part);
    if (colon == std::string_view::npos) {
      return out;
    }
    out += ':';
    at = colon + 1;
  }
}

} // namespace pp::mesh
