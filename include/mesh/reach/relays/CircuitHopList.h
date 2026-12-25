#pragma once

#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/MeshHopTypes.h"
#include "mesh/types/RelayScope.h"

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pp::mesh {

/**
 * The circuit hop list: which peers a circuit or a media hop may be tried through, in which order, from what the caller
 * knows (its contacts, the directory, the DHT, the org seeds). It picks nothing on its own: the reach walks the list.
 */

/** One contact as the hop list reads it: its PeerId, and its addresses (those naming that PeerId, else all of them). */
using ContactHopRow = std::pair<std::string, std::vector<std::string>>;
/** The caller's contacts that may relay, in its order (none it blocked). */
using ContactHopRows = std::vector<ContactHopRow>;

/** The contacts' candidates (the introducers): one per PeerId, at its preferred address. An empty PeerId is skipped. */
std::vector<MeshHopCandidate> CollectContactHopCandidates(const ContactHopRows& rows);

/** The org seeds' candidates, from their configured multiaddrs. */
std::vector<MeshHopCandidate> CollectSeedHopCandidates(const std::vector<std::string>& bootstrap_peers);

/** Collect + order circuit/media hop candidates. Omits seeds when `include_seeds` is false. */
std::vector<MeshHopCandidate> BuildCircuitHopList(const ContactHopRows& contacts,
                                                  const std::vector<MeshDirectoryNode>& directory_nodes,
                                                  const std::vector<MeshDirectoryNode>& dht_nodes,
                                                  const std::vector<std::string>& bootstrap_peers, bool prefer_contacts,
                                                  bool include_seeds = true);

/** Each node's addresses as DialWorthyMultiaddrs keeps them: a directory is read off the node's LAN. */
std::vector<MeshDirectoryNode> DirectoryNodesForDial(std::vector<MeshDirectoryNode> nodes);

/**
 * Circuit relays among `hops`: the configured org seeds, and peers the directory or the DHT lists with `circuit_relay`.
 * A contact's phone or a peer the DHT merely knows is no relay — it refuses a circuit — so it is not offered as one.
 */
std::vector<MeshHopCandidate> KeepCircuitRelays(std::vector<MeshHopCandidate> hops,
                                                const std::vector<MeshDirectoryNode>& directory_nodes,
                                                const std::vector<MeshDirectoryNode>& dht_nodes,
                                                const std::vector<std::string>& org_seeds);

/**
 * Relays trusted with both ends' addresses: the configured org seeds (`org_seed_multiaddrs`, not directory-merged ones)
 * and the nodes of the contacts the caller trusts most (`friendly_peer_ids`).
 */
std::unordered_set<std::string> TrustedRelayPeerIds(const std::unordered_set<std::string>& friendly_peer_ids,
                                                    const std::vector<std::string>& org_seed_multiaddrs);
/** `hops` without the ones outside `trusted` (order kept). */
std::vector<MeshHopCandidate> KeepTrustedRelays(std::vector<MeshHopCandidate> hops,
                                                const std::unordered_set<std::string>& trusted);

/** Provider advertisement cap from reachability. */
RelayScopeMask ProviderServeScopeMask(MeshReachabilityClass reachability, bool node_enabled);

} // namespace pp::mesh
