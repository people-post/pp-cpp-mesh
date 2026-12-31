#pragma once

// Internal to the mesh (not installed): a cold punch asked of its introducer over a link the caller took, for the
// mesh's own introducer walk. The punch coordinators' installed forms ask their introducer by key.

#include "amp/link/AmpRuntime.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/client/PunchClientCoordinator.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {

class PunchOnLinkInternal {
public:
  /**
   * A cold punch asked of the introducer `introducer_peer_key` over `introducer_link`, a link to it the caller took
   * while it was up: the channel opens, waits and binds on that link, and nothing dials. A link that went answers
   * LinkFailed, so a walk asks another introducer.
   */
  static void TryColdPunchOnLinkAsync(PunchClientCoordinator& client, const std::string& introducer_peer_key,
                                      const pp::amp::LinkHandle introducer_link, const std::string& target_peer_id,
                                      const std::vector<std::string>& my_addrs,
                                      std::function<void(PunchClientCoordinator::PunchRoe)> on_done,
                                      const int window_ms = 2000) {
    client.TryColdPunchOnLinkAsync(introducer_peer_key, introducer_link, target_peer_id, my_addrs, std::move(on_done),
                                   window_ms);
  }

  /** The same, counted as a cold punch (pp_punch_attempts_total{kind="cold"}). */
  static void TryColdPunchOnLinkAsync(AmpPunchCoordinator& punch, const std::string& introducer_peer_key,
                                      const pp::amp::LinkHandle introducer_link, const std::string& target_peer_id,
                                      const std::vector<std::string>& my_addrs,
                                      std::function<void(AmpPunchCoordinator::PunchRoe)> on_done,
                                      const int window_ms = 2000) {
    punch.client_.TryColdPunchOnLinkAsync(introducer_peer_key, introducer_link, target_peer_id, my_addrs,
                                          punch.Counted("cold", std::move(on_done)), window_ms);
  }
};

} // namespace pp::mesh
