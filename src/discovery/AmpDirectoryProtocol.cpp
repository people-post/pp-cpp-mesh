#include "mesh/discovery/AmpDirectoryProtocol.h"
namespace pp::mesh {

AmpDirectoryProtocol::AmpDirectoryProtocol(pp::amp::AmpRuntime& runtime, WorkerPost post_worker)
    : client_(runtime), runtime_(runtime), post_worker_(std::move(post_worker)) {}

void AmpDirectoryProtocol::Configure(AmpDirectoryProtocolConfig config) {
  DirectoryServer* server = nullptr;
  {
    std::lock_guard lock(mu_);
    config_ = config;
    configured_ = true;
    server = server_.get();
  }
  if (server) {
    server->Configure(config);
  }
  client_.Configure(config);
}

void AmpDirectoryProtocol::SetNodesProvider(AmpDirectoryNodesProvider provider) {
  std::lock_guard lock(mu_);
  provider_ = provider;
  if (server_) {
    server_->SetNodesProvider(std::move(provider));
  }
}

void AmpDirectoryProtocol::SetNodesSnapshot(std::vector<MeshNodeHit> nodes) {
  std::lock_guard lock(mu_);
  snapshot_ = nodes;
  if (server_) {
    server_->SetNodesSnapshot(std::move(nodes));
  }
}

void AmpDirectoryProtocol::SetServing(const bool serve) {
  DirectoryServer* built = nullptr;
  {
    // Built and published under mu_, so a list set meanwhile reaches it; started outside (it registers with the
    // runtime). SetServing, Start and Stop share a thread.
    std::lock_guard lock(mu_);
    if (serve && !server_) {
      server_ = std::make_unique<DirectoryServer>(runtime_, post_worker_);
      if (configured_) {
        server_->Configure(config_);
      }
      if (snapshot_) {
        server_->SetNodesSnapshot(*snapshot_);
      }
      if (provider_) {
        server_->SetNodesProvider(provider_);
      }
      built = server_.get();
    }
    serving_.store(serve && server_ != nullptr, std::memory_order_release);
  }
  if (built && client_.IsStarted()) {
    built->Start();
  }
}

DirectoryServer* AmpDirectoryProtocol::Server() const {
  std::lock_guard lock(mu_);
  return server_.get();
}

namespace {

void RefuseStopped(std::function<void(AmpDirectoryProtocol::ListRoe)>& done) {
  done(AmpDirectoryProtocol::ListRoe::error(
      AmpDirectoryProtocol::Failure::Of(AmpDirectoryProtocol::Err::NotStarted, "directory service stopped")));
}

} // namespace

void AmpDirectoryProtocol::Start() {
  if (DirectoryServer* server = Server()) {
    server->Start();
  }
  client_.Start();
  pending_.Open();
}

void AmpDirectoryProtocol::Stop() {
  lane_calls_.InvalidateAndWait(); // a request still queued is not run; one running finishes first
  client_.Stop();
  // Every request not answered yet — queued, or in flight on links that may never call back — answers NotStarted.
  pending_.CloseAndAnswer(RefuseStopped);
  if (DirectoryServer* server = Server()) {
    server->Stop();
  }
}

void AmpDirectoryProtocol::ListMeshNodesAsync(std::function<void(ListRoe)> on_done) {
  auto pending = pending_.Hold(std::move(on_done), RefuseStopped);
  if (!pending) {
    return; // stopped: answered at once
  }
  auto run = [this, pending]() {
    client_.ListMeshNodesAsync([pending](ListRoe listed) { (void)pending->Answer(std::move(listed)); });
  };
  if (runtime_.OnDriverThread()) {
    run();
    return;
  }
  runtime_.PostToIo(pp::amp::Named("list the directory's mesh nodes", lane_calls_.Bind(std::move(run))));
}

AmpDirectoryClient::AmpDirectoryClient(AmpDirectoryProtocol& service) : service_(service) {}

Roe<std::vector<DirectoryHit>> AmpDirectoryClient::SearchPeople(const std::string& /*query*/) {
  return Error("Amp directory does not support person search (use HTTP failover)");
}

Roe<DirectoryHit> AmpDirectoryClient::LookupByAccount(const std::string& /*account_id*/) {
  return Error("Amp directory does not support account lookup (use HTTP failover)");
}

Roe<std::vector<MeshNodeHit>> AmpDirectoryClient::ListMeshNodes() {
  auto result = service_.ListMeshNodes();
  if (!result) {
    return Error(result.error().message);
  }
  return std::move(*result);
}

} // namespace pp::mesh
