#pragma once

#include "amp/link/MeshRuntime.h"
#include "amp/link/PeerLinkManager.h"
#include "mesh/reachability/punch/PunchTypes.h"
#include "common/ValueJson.h"

#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>
namespace pp::mesh {

/** Encode/decode Amp Coordinated Punch JSON frames (`v` + `op`). */
std::string EncodePunchConnect(const PunchConnectRequest& req);
std::string EncodePunchOffer(const PunchOffer& msg);
std::string EncodePunchCandidates(const PunchCandidates& msg);
std::string EncodePunchSync(const PunchSync& msg);
std::string EncodePunchResult(const PunchResult& msg);

std::optional<std::string> PunchOp(const common::Object& root);

/** The longest burst window a peer may ask for (PB-019); the product asks for 2 s. */
inline constexpr uint64_t kPunchMaxWindowMs = 10'000;
/** A message's window_ms, 2000 when absent, at most kPunchMaxWindowMs. */
int PunchWindowMs(const common::Object& root);

std::optional<PunchConnectRequest> DecodePunchConnect(const common::Object& root);
std::optional<PunchOffer> DecodePunchOffer(const common::Object& root);
std::optional<PunchCandidates> DecodePunchCandidates(const common::Object& root);
std::optional<PunchSync> DecodePunchSync(const common::Object& root);
std::optional<PunchResult> DecodePunchResult(const common::Object& root);

/** Keep only ADP multiaddrs (de-duplicated); cap list length. */
std::vector<std::string> SanitizePunchAddrs(const std::vector<std::string>& addrs, size_t max_addrs = 8);

/**
 * The candidates worth dialing: SanitizePunchAddrs minus hosts no peer can reach (IsUsableAdpListen —
 * unspecified, loopback, link-local). For burst / endpoint lists only; a self-report may still carry
 * a wildcard host, since the introducer leads the sync list with the address it observes (#235).
 */
std::vector<std::string> DialablePunchAddrs(const std::vector<std::string>& addrs, size_t max_addrs = 8);

/**
 * Introducer side: a peer's candidates, led by the endpoint the introducer itself sees for it (its
 * NAT mapping toward the introducer — on port-preserving NATs the address the other peer must burst
 * to). A peer rarely knows that address itself (only a seed dial-back teaches it).
 */
std::vector<std::string> WithObservedPunchAddr(const std::optional<std::string>& observed,
                                               const std::vector<std::string>& addrs);

/** Epoch still open relative to start + window. */
bool PunchWindowOpen(int64_t start_ms, int window_ms, int64_t now_ms);

/** Upsert punch winner under PeerId (and multiaddr PeerId if different) for SoftMigrate IsDialable. */
void PublishPunchWinnerAddrs(pp::amp::MeshRuntime& runtime, const std::string& known_peer_id,
                             const std::string& winner_multiaddr);
/** The same on a PeerLinkManager (its test's caller). */
void PublishPunchWinnerAddrs(pp::amp::PeerLinkManager& links, const std::string& known_peer_id,
                             const std::string& winner_multiaddr);

/**
 * Prefer a connected contact with an endpoint, else any contact with endpoint,
 * then the same for seeds. Skips exclude_peer_id and any ids in also_exclude (B29).
 */
std::optional<std::string> PickPunchIntroducer(const std::vector<std::string>& contact_peer_ids,
                                               const std::vector<std::string>& seed_peer_ids,
                                               const std::string& exclude_peer_id,
                                               const std::function<bool(const std::string&)>& has_endpoint,
                                               const std::function<bool(const std::string&)>& is_connected,
                                               const std::unordered_set<std::string>& also_exclude = {});

} // namespace pp::mesh
