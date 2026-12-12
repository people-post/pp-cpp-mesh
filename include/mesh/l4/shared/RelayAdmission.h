#pragma once

#include "mesh/types/RelayScope.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>

namespace pp::mesh {

/**
 * Whom a relay serves beyond its contacts (pp-specs mesh-node-boundary MB005; v13.11): a rule the host pushes once, which
 * the mesh evaluates against its own state at each admission — the host no longer re-pushes on every reachability change.
 */
enum class RelayStrangers : uint8_t {
  /** Strangers are served. */
  Always,
  /** Strangers are served unless this node is unreachable from outside (reachability OutboundOnly or Blocked);
   *  Unknown and Checking serve them, as Reachable does (a fresh node serves before its first probe ends). */
  UnlessUnreachable,
  /** Only contacts are served (and, on the media relay, the joiners of a call it already hosts). */
  Never,
};

/**
 * Whether a relay admits `dialer`. A contact always. A stranger as `strangers` says, given whether this node is
 * `unreachable` now; with no rule (before v13.11), as RelayAdmissionAllowsDialer: an empty contact list admits all, else
 * the Public bit of `serve_mask` decides.
 */
inline bool RelayAdmitsDialer(const RelayScopeMask serve_mask, const std::optional<RelayStrangers> strangers,
                              const bool unreachable, const std::string& dialer,
                              const std::unordered_set<std::string>& contacts) {
  if (!strangers) {
    return RelayAdmissionAllowsDialer(serve_mask, dialer, contacts);
  }
  if (dialer.empty()) {
    return false;
  }
  if (contacts.contains(dialer)) {
    return true;
  }
  switch (*strangers) {
    case RelayStrangers::Always:
      return true;
    case RelayStrangers::UnlessUnreachable:
      return !unreachable;
    case RelayStrangers::Never:
      return false;
  }
  return false;
}

} // namespace pp::mesh
