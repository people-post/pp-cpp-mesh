#include "mesh/reach/relays/CircuitHopList.h"

#include "mesh/reach/relays/CircuitHopParts.h"

#include "amp/link/PeerId.h"
#include "mesh/types/DialWorthyMultiaddrs.h"
#include "mesh/types/MeshHopDial.h"

#include <unordered_set>

namespace pp::mesh {
namespace {

std::string FirstMultiaddrForPeer(const ContactHopRow& row) {
  std::vector<std::string> matching;
  for (const std::string& ma : row.second) {
    if (amp::PeerIdFromMultiaddr(ma) == row.first) {
      matching.push_back(ma);
    }
  }
  if (!matching.empty()) {
    return PreferredDialMultiaddr(matching);
  }
  return PreferredDialMultiaddr(row.second);
}

} // namespace

RelayScopeMask ProviderServeScopeMask(MeshReachabilityClass reachability, bool node_enabled) {
  if (!node_enabled) {
    return 0;
  }
  switch (reachability) {
    case MeshReachabilityClass::Blocked:
    case MeshReachabilityClass::OutboundOnly:
    case MeshReachabilityClass::Reachable:
    case MeshReachabilityClass::Unknown:
    default:
      return kRelayScopeVolunteerServe;
  }
}

std::vector<MeshHopCandidate> CollectContactHopCandidates(const ContactHopRows& rows) {
  std::vector<MeshHopCandidate> out;
  std::unordered_set<std::string> seen;
  for (const ContactHopRow& row : rows) {
    if (row.first.empty() || !seen.insert(row.first).second) {
      continue;
    }
    MeshHopCandidate c;
    c.peer_id = row.first;
    c.multiaddr = FirstMultiaddrForPeer(row);
    c.affinity = MeshHopAffinity::Contact;
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<MeshHopCandidate> CollectSeedHopCandidates(const std::vector<std::string>& bootstrap_peers) {
  std::vector<MeshHopCandidate> out;
  std::unordered_set<std::string> seen;
  for (const std::string& ma : bootstrap_peers) {
    const std::string peer_id = amp::PeerIdFromMultiaddr(ma);
    if (peer_id.empty() || !seen.insert(peer_id).second) {
      continue;
    }
    MeshHopCandidate c;
    c.peer_id = peer_id;
    c.multiaddr = ma;
    c.affinity = MeshHopAffinity::OrgSeed;
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<MeshHopCandidate> CollectDirectoryHopCandidates(const std::vector<MeshDirectoryNode>& nodes) {
  std::vector<MeshHopCandidate> out;
  std::unordered_set<std::string> seen;
  for (const MeshDirectoryNode& node : nodes) {
    if (node.peer_id.empty() || !seen.insert(node.peer_id).second) {
      continue;
    }
    MeshHopCandidate c;
    c.peer_id = node.peer_id;
    c.multiaddr = PreferredDialMultiaddr(node.multiaddrs);
    c.affinity = MeshHopAffinity::DirectoryNode;
    c.advertises_media_relay = node.media_relay;
    c.advertises_circuit_relay = node.circuit_relay;
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<MeshHopCandidate> CollectDhtHopCandidates(const std::vector<MeshDirectoryNode>& nodes) {
  auto out = CollectDirectoryHopCandidates(nodes);
  for (MeshHopCandidate& c : out) {
    c.affinity = MeshHopAffinity::DhtDiscovered;
  }
  return out;
}

std::vector<MeshHopCandidate> OrderCircuitHops(std::vector<MeshHopCandidate> contacts,
                                               std::vector<MeshHopCandidate> directory,
                                               std::vector<MeshHopCandidate> dht, std::vector<MeshHopCandidate> seeds,
                                               bool prefer_contacts) {
  std::vector<MeshHopCandidate> out;
  std::unordered_set<std::string> seen;
  auto append = [&](std::vector<MeshHopCandidate>& list) {
    for (MeshHopCandidate& c : list) {
      if (c.peer_id.empty() || !seen.insert(c.peer_id).second) {
        continue;
      }
      out.push_back(std::move(c));
    }
  };
  if (prefer_contacts) {
    append(contacts);
    append(directory);
    append(dht);
    append(seeds);
  } else {
    append(directory);
    append(dht);
    append(seeds);
    append(contacts);
  }
  return out;
}

std::vector<MeshHopCandidate> BuildCircuitHopList(const ContactHopRows& contacts,
                                                  const std::vector<MeshDirectoryNode>& directory_nodes,
                                                  const std::vector<MeshDirectoryNode>& dht_nodes,
                                                  const std::vector<std::string>& bootstrap_peers,
                                                  const bool prefer_contacts, const bool include_seeds) {
  auto contact_hops = CollectContactHopCandidates(contacts);
  auto directory_hops = CollectDirectoryHopCandidates(directory_nodes);
  auto dht_hops = CollectDhtHopCandidates(dht_nodes);
  auto seed_hops = include_seeds ? CollectSeedHopCandidates(bootstrap_peers) : std::vector<MeshHopCandidate>{};
  return OrderCircuitHops(std::move(contact_hops), std::move(directory_hops), std::move(dht_hops), std::move(seed_hops),
                          prefer_contacts);
}

std::vector<MeshDirectoryNode> DirectoryNodesForDial(std::vector<MeshDirectoryNode> nodes) {
  for (MeshDirectoryNode& node : nodes) {
    node.multiaddrs = DialWorthyMultiaddrs(std::move(node.multiaddrs));
  }
  return nodes;
}

std::vector<MeshHopCandidate> KeepCircuitRelays(std::vector<MeshHopCandidate> hops,
                                                const std::vector<MeshDirectoryNode>& directory_nodes,
                                                const std::vector<MeshDirectoryNode>& dht_nodes,
                                                const std::vector<std::string>& org_seeds) {
  std::unordered_set<std::string> relays;
  for (const auto* nodes : {&directory_nodes, &dht_nodes}) {
    for (const MeshDirectoryNode& node : *nodes) {
      if (node.circuit_relay && !node.peer_id.empty()) {
        relays.insert(node.peer_id);
      }
    }
  }
  for (const std::string& ma : org_seeds) {
    if (std::string peer_id = amp::PeerIdFromMultiaddr(ma); !peer_id.empty()) {
      relays.insert(std::move(peer_id));
    }
  }
  std::erase_if(hops, [&relays](const MeshHopCandidate& hop) { return !relays.contains(hop.peer_id); });
  return hops;
}

std::unordered_set<std::string> TrustedRelayPeerIds(const std::unordered_set<std::string>& friendly_peer_ids,
                                                    const std::vector<std::string>& org_seed_multiaddrs) {
  std::unordered_set<std::string> trusted = friendly_peer_ids;
  for (const MeshHopCandidate& seed : CollectSeedHopCandidates(org_seed_multiaddrs)) {
    trusted.insert(seed.peer_id);
  }
  trusted.erase("");
  return trusted;
}

std::vector<MeshHopCandidate> KeepTrustedRelays(std::vector<MeshHopCandidate> hops,
                                                const std::unordered_set<std::string>& trusted) {
  std::erase_if(hops, [&trusted](const MeshHopCandidate& hop) { return !trusted.contains(hop.peer_id); });
  return hops;
}

} // namespace pp::mesh
