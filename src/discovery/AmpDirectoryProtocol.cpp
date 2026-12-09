#include "mesh/discovery/AmpDirectoryProtocol.h"
namespace pp::mesh {

AmpDirectoryProtocol::AmpDirectoryProtocol(pp::amp::AmpRuntime& runtime, IoPump io_pump, WorkerPost post_worker)
    : server_(runtime, std::move(post_worker)), client_(runtime, std::move(io_pump)), runtime_(runtime) {}

void AmpDirectoryProtocol::Configure(AmpDirectoryProtocolConfig config) {
  server_.Configure(config);
  client_.Configure(config);
}

namespace {

void RefuseStopped(std::function<void(AmpDirectoryProtocol::ListRoe)>& done) {
  done(AmpDirectoryProtocol::ListRoe::error(
      AmpDirectoryProtocol::Failure::Of(AmpDirectoryProtocol::Err::NotStarted, "directory service stopped")));
}

} // namespace

void AmpDirectoryProtocol::Start() {
  server_.Start();
  client_.Start();
  pending_.Open();
}

void AmpDirectoryProtocol::Stop() {
  lane_calls_.InvalidateAndWait(); // a request still queued is not run; one running finishes first
  client_.Stop();
  // Every request not answered yet — queued, or in flight on links that may never call back — answers NotStarted.
  pending_.CloseAndAnswer(RefuseStopped);
  server_.Stop();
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
