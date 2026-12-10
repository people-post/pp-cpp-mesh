#include "mesh/testing/host_testing.h"
#include "mesh/host/MeshHostInternal.h"

#include "mesh/reachability/punch/AmpPunchCoordinator.h"

namespace pp::mesh::test {

Roe<void> AttachAmpStack(MeshHost& host, std::unique_ptr<pp::amp::AmpStack> stack, std::string listen_multiaddr,
                         const AttachDrive drive) {
  return MeshHostInternal::AttachAmpStack(host, std::move(stack), std::move(listen_multiaddr),
                                          drive == AttachDrive::MeshPump);
}

void EnsureAssociation(MeshHost& host, const std::string& peer_key, pp::amp::LinkCb done) {
  pp::amp::AmpStack* amp = MeshHostInternal::Amp(host);
  if (!amp) {
    if (done) {
      done(pp::amp::LinkFailure::Of(pp::amp::LinkErr::Generic, "mesh host: Amp is down"));
    }
    return;
  }
  amp->Runtime().EnsureAssociation(peer_key, std::move(done));
}

void AbortInflightDial(MeshHost& host, const std::string& peer_key) {
  if (pp::amp::AmpStack* amp = MeshHostInternal::Amp(host)) {
    amp->Runtime().AbortInflightDial(peer_key);
  }
}

void MarkHot(MeshHost& host, const std::string& peer_key) {
  if (pp::amp::AmpStack* amp = MeshHostInternal::Amp(host)) {
    amp->Runtime().MarkHot(peer_key);
  }
}

bool SetPunchLocalCandidateAddrs(MeshHost& host, std::vector<std::string> addrs) {
  AmpPunchCoordinator* punch = MeshHostInternal::AmpPunch(host);
  if (!punch) {
    return false;
  }
  punch->SetLocalCandidateAddrs(std::move(addrs));
  return true;
}

} // namespace pp::mesh::test
