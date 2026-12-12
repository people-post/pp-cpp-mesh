#include "mesh/host/MeshRegistration.h"

#include <unordered_set>
#include <utility>

namespace pp::mesh {

void MeshOwnerLists::SetOnChanged(std::function<void(Kind)> on_changed) {
  std::lock_guard lock(mu_);
  on_changed_ = on_changed ? std::make_shared<std::function<void(Kind)>>(std::move(on_changed)) : nullptr;
}

std::vector<std::string> MeshOwnerLists::List(const Kind kind) const {
  std::lock_guard lock(mu_);
  std::vector<std::string> out;
  const auto it = lists_.find(static_cast<uint8_t>(kind));
  if (it == lists_.end()) {
    return out;
  }
  std::unordered_set<std::string> seen;
  for (const auto& [id, entries] : it->second) {
    (void)id;
    for (const std::string& entry : entries) {
      if (seen.insert(entry).second) {
        out.push_back(entry);
      }
    }
  }
  return out;
}

uint64_t MeshOwnerLists::Add(const Kind kind, std::vector<std::string> entries) {
  std::shared_ptr<std::function<void(Kind)>> notify;
  uint64_t id = 0;
  {
    std::lock_guard lock(mu_);
    id = next_id_++;
    lists_[static_cast<uint8_t>(kind)].emplace_back(id, std::move(entries));
    notify = on_changed_;
  }
  if (notify) {
    (*notify)(kind);
  }
  return id;
}

void MeshOwnerLists::Remove(const Kind kind, const uint64_t id) {
  std::shared_ptr<std::function<void(Kind)>> notify;
  {
    std::lock_guard lock(mu_);
    auto it = lists_.find(static_cast<uint8_t>(kind));
    if (it == lists_.end()) {
      return;
    }
    auto& owners = it->second;
    const auto before = owners.size();
    std::erase_if(owners, [id](const auto& owner) { return owner.first == id; });
    if (owners.size() == before) {
      return;
    }
    notify = on_changed_;
  }
  if (notify) {
    (*notify)(kind);
  }
}

MeshRegistration::MeshRegistration(std::weak_ptr<MeshOwnerLists> lists, const MeshOwnerLists::Kind kind,
                                   const uint64_t id)
    : lists_(std::move(lists)), kind_(kind), id_(id) {}

MeshRegistration::~MeshRegistration() {
  Release();
}

MeshRegistration::MeshRegistration(MeshRegistration&& other) noexcept
    : lists_(std::move(other.lists_)), kind_(other.kind_), id_(std::exchange(other.id_, 0)) {}

MeshRegistration& MeshRegistration::operator=(MeshRegistration&& other) noexcept {
  if (this != &other) {
    Release();
    lists_ = std::move(other.lists_);
    kind_ = other.kind_;
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void MeshRegistration::Release() {
  if (id_ == 0) {
    return;
  }
  if (auto lists = lists_.lock()) {
    lists->Remove(kind_, id_);
  }
  id_ = 0;
  lists_.reset();
}

} // namespace pp::mesh
