#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::mesh {

/**
 * Lists several owners add to and take back their own part of (pp-specs mesh-node-boundary MB001, MB003): each owner
 * holds a MeshRegistration for what it added, and the list is every live registration's entries, in the order they were
 * registered, each once. Two owners may name the same entry: it stays while either holds it. Any thread.
 */
class MeshOwnerLists {
public:
  enum class Kind : uint8_t {
    /** The protocols the host's services serve on this mesh's links (MeshHost::AdvertiseProtocols). */
    AppProtocols,
    /** Query peers a host's features put before the derived ones (MeshHost::AddQueryPeers, BeforeDerived). */
    QueryPeersBefore,
    /** Query peers a host's features put after the derived ones (MeshHost::AddQueryPeers, AfterDerived). */
    QueryPeersAfter,
  };

  /** Told on the thread that changed a list, after the change, with no lock held. */
  void SetOnChanged(std::function<void(Kind)> on_changed);
  /** Every live registration's entries of `kind`: registration order, each once. */
  std::vector<std::string> List(Kind kind) const;

  /** Internal (MeshRegistration): add an owner's entries; its id. */
  uint64_t Add(Kind kind, std::vector<std::string> entries);
  /** Internal (MeshRegistration): take an owner's entries back. */
  void Remove(Kind kind, uint64_t id);

private:
  mutable std::mutex mu_;
  uint64_t next_id_ = 1;
  /** By kind: id → entries; ids rise, so iterating in id order is registration order. */
  std::unordered_map<uint8_t, std::vector<std::pair<uint64_t, std::vector<std::string>>>> lists_;
  std::shared_ptr<std::function<void(Kind)>> on_changed_;
};

/**
 * One owner's entries in a MeshOwnerLists list, there while this lasts: destroying it (or Release) takes them back.
 * Move-only. Outliving the host is harmless: it holds the lists weakly.
 */
class MeshRegistration {
public:
  MeshRegistration() = default;
  MeshRegistration(std::weak_ptr<MeshOwnerLists> lists, MeshOwnerLists::Kind kind, uint64_t id);
  ~MeshRegistration();
  MeshRegistration(MeshRegistration&& other) noexcept;
  MeshRegistration& operator=(MeshRegistration&& other) noexcept;
  MeshRegistration(const MeshRegistration&) = delete;
  MeshRegistration& operator=(const MeshRegistration&) = delete;

  /** Take the entries back now. */
  void Release();
  /** Holds entries (not released, not default). */
  explicit operator bool() const { return id_ != 0; }

private:
  std::weak_ptr<MeshOwnerLists> lists_;
  MeshOwnerLists::Kind kind_ = MeshOwnerLists::Kind::AppProtocols;
  uint64_t id_ = 0;
};

} // namespace pp::mesh
