#pragma once

#include "amp/L3/ChannelSession.h"

#include <memory>

namespace pp::mesh {

/**
 * Parent-owned ChannelSession slot teardown ([A027]).
 * Moves the slot out, then CloseQuiet + ReleaseHandlers. Both are the session's own: a session
 * whose link dropped (or whose channel ended) has already been told, forgot its mux and closed,
 * so on it they only drop the handlers — nothing reaches a mux that is gone.
 */
inline void CloseQuietSlot(std::shared_ptr<pp::amp::ChannelSession>& slot) {
  auto session = std::move(slot);
  if (!session) {
    return;
  }
  session->CloseQuiet();
  session->ReleaseHandlers();
}

} // namespace pp::mesh
