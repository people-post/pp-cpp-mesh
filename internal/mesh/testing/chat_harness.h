#pragma once

// Internal to the mesh (v12; not installed): the two-peer harness with the chat port on each runtime, for the mesh's
// own tests of the port (it is internal since v12, so the installed harness no longer carries it).

#include "common/Error.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/testing/mesh_test_harness.h"

#include <memory>
#include <utility>

namespace pp::mesh::test {

struct ChatHarness : AmpMeshHarness {
  /** The chat port on runtime_a / runtime_b (declared after the runtimes' owners: they go first). */
  std::unique_ptr<IChatPeerLinks> chat_links_a;
  std::unique_ptr<IChatPeerLinks> chat_links_b;

  IChatPeerLinks& chat_a() { return *chat_links_a; }
  IChatPeerLinks& chat_b() { return *chat_links_b; }

  static pp::Roe<std::unique_ptr<ChatHarness>> Create() {
    auto base = AmpMeshHarness::Create();
    if (!base) {
      return base.error();
    }
    auto harness = std::make_unique<ChatHarness>();
    static_cast<AmpMeshHarness&>(*harness) = std::move(**base);
    harness->chat_links_a = NewAmpChatPeerLinks(*harness->runtime_a);
    harness->chat_links_b = NewAmpChatPeerLinks(*harness->runtime_b);
    return harness;
  }
};

} // namespace pp::mesh::test
