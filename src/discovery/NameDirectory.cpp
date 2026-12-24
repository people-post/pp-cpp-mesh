#include "mesh/discovery/NameDirectory.h"

#include "mesh/types/MeshConfigTypes.h"

namespace pp::mesh {
namespace {

/** What a node says it runs, carried from its record into each of its directory nodes. */
void CopyClaims(const NameRecord& record, MeshDirectoryNode& node) {
  node.amp_wire = record.amp_wire;
  node.node_version = record.node_version;
  node.features = record.features;
}

} // namespace

NameCapabilities NameCapabilitiesFromAd(const MeshCapabilitiesAd& ad) {
  NameCapabilities caps;
  caps.circuit_relay = ad.circuit_relay;
  caps.media_relay = ad.media_relay;
  caps.dht = ad.dht;
  caps.ledger_gateway = ad.ledger_gateway;
  return caps;
}

MeshCapabilitiesAd MeshCapabilitiesAdFromName(const NameCapabilities& caps) {
  MeshCapabilitiesAd ad;
  ad.circuit_relay = caps.circuit_relay;
  ad.media_relay = caps.media_relay;
  ad.dht = caps.dht;
  ad.ledger_gateway = caps.ledger_gateway;
  return ad;
}

NameRecord NameRecordFromMeshNodeHit(const MeshNodeHit& hit) {
  NameRecord record;
  record.account_id = hit.account_id;
  record.name = hit.account_id;
  record.nickname = hit.nickname.value_or("");
  record.entity_kind = hit.entity_kind.empty() ? "mesh_node" : hit.entity_kind;
  record.capabilities = NameCapabilitiesFromAd(hit.capabilities);
  record.seq = hit.seq;
  record.expires_at = hit.expires_at;
  record.endpoints = hit.endpoints;
  if (!hit.endpoints.empty()) {
    record.peer_id = hit.endpoints.front().peer_id;
    record.multiaddrs = hit.endpoints.front().multiaddrs;
  }
  record.amp_wire = hit.amp_wire;
  record.node_version = hit.node_version;
  record.features = hit.features;
  return record;
}

std::vector<NameRecord> NameRecordsFromMeshNodeHits(const std::vector<MeshNodeHit>& hits) {
  std::vector<NameRecord> out;
  out.reserve(hits.size());
  for (const MeshNodeHit& hit : hits) {
    out.push_back(NameRecordFromMeshNodeHit(hit));
  }
  return out;
}

std::vector<MeshDirectoryNode> MeshDirectoryNodesFromNameRecords(const std::vector<NameRecord>& records) {
  std::vector<MeshDirectoryNode> out;
  for (const NameRecord& record : records) {
    if (!record.endpoints.empty()) {
      for (const DirectoryEndpoint& ep : record.endpoints) {
        if (ep.peer_id.empty()) {
          continue;
        }
        MeshDirectoryNode node;
        node.peer_id = ep.peer_id;
        node.multiaddrs = ep.multiaddrs;
        node.relays = ep.relays;
        node.circuit_relay = record.capabilities.circuit_relay;
        node.media_relay = record.capabilities.media_relay;
        node.dht = record.capabilities.dht;
        node.ledger_gateway = record.capabilities.ledger_gateway;
        node.account_id = record.account_id;
        node.entity_kind = record.entity_kind;
        node.seq = record.seq;
        node.expires_at = record.expires_at;
        node.nickname = record.nickname;
        CopyClaims(record, node);
        out.push_back(std::move(node));
      }
      continue;
    }
    if (record.peer_id.empty()) {
      continue;
    }
    MeshDirectoryNode node;
    node.peer_id = record.peer_id;
    node.multiaddrs = record.multiaddrs;
    node.circuit_relay = record.capabilities.circuit_relay;
    node.media_relay = record.capabilities.media_relay;
    node.dht = record.capabilities.dht;
    node.ledger_gateway = record.capabilities.ledger_gateway;
    node.account_id = record.account_id;
    node.entity_kind = record.entity_kind;
    node.seq = record.seq;
    node.expires_at = record.expires_at;
    node.nickname = record.nickname;
    CopyClaims(record, node);
    out.push_back(std::move(node));
  }
  return out;
}

DirectoryClientNameDirectory::DirectoryClientNameDirectory(IDirectoryClient& directory) : directory_(directory) {}

Roe<std::vector<NameRecord>> DirectoryClientNameDirectory::ListService(const std::string& kind) {
  const std::string service = kind.empty() ? "mesh_node" : kind;
  if (service != "mesh_node") {
    return std::vector<NameRecord>{};
  }
  auto hits = directory_.ListMeshNodes();
  if (!hits) {
    return hits.error();
  }
  return NameRecordsFromMeshNodeHits(*hits);
}

} // namespace pp::mesh
