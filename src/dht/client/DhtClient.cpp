#include "mesh/dht/client/DhtClient.h"
#include "mesh/shared/ChannelEnds.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/PeerId.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtNetwork.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/client/DhtRecordWays.h"
#include "mesh/dht/client/DhtTableSeeds.h"
#include "common/LogText.h"
#include "common/Logger.h"
#include "common/Utilities.h"
#include "crypto/AlgId.h"
#include "crypto/MlDsa.h"
#include "crypto/SodiumUtil.h"
#include "mesh/l4/shared/WireVersion.h"
#include "mesh/shared/AmpChannelOpen.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace pp::mesh {
namespace {

/** What the not-served hold answers in place of the peer (Rpc): nothing was sent. */
constexpr std::string_view kNotServedHeld = "dht: peer does not serve the dht (held)";

// Every address the DHT registers comes from another peer's word (a hint, a record, a table entry learned from an
// answer), or puts back one the dial book held: none proves an address. Only this host's own completed dial, or
// configuration, does (docs/DHT.md § 6; Amp's AddressProof). An Unproven registration keeps a proof already held.
constexpr pp::amp::AddressProof kNotProved = pp::amp::AddressProof::Unproven;

logging::Logger& DhtLog() {
  static logging::Logger logger = logging::getLogger("MeshDht");
  return logger;
}

/** `a` and `b` name the same address: the same text, or the same peer at the same IP endpoint. */
bool SameAddress(const std::string& a, const std::string& b) {
  if (a == b) {
    return true;
  }
  const auto pa = pp::amp::ParseAdpMultiaddr(a);
  const auto pb = pp::amp::ParseAdpMultiaddr(b);
  return pa && pb && !pa->IsHostname() && !pb->IsHostname() && pa->peer_id == pb->peer_id &&
         pa->endpoint.family == pb->endpoint.family && pa->endpoint.addr == pb->endpoint.addr &&
         pa->endpoint.port == pb->endpoint.port;
}

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

std::chrono::milliseconds ControlTimeout(const MeshDhtConfig& tunables) {
  const int ms = tunables.find_peer_timeout_ms > 0 ? tunables.find_peer_timeout_ms : 5000;
  return std::chrono::milliseconds(ms);
}

/**
 * `record` signed by the host's device signer. Not published unless the signature is ML-DSA-65 size and `public_key`
 * verifies it: a signer of the host's own is checked before its signature goes out.
 */
Roe<PeerRoutingRecord> SignWithDeviceSigner(PeerRoutingRecord record, const MeshDeviceSigner& sign,
                                            const std::vector<uint8_t>& public_key) {
  const std::vector<uint8_t> sign_bytes = BuildPeerRoutingSignBytes(record);
  auto signature = sign(std::span<const uint8_t>(sign_bytes));
  if (!signature) {
    return signature.error();
  }
  if (signature->size() != crypto::kMlDsa65SignatureBytes) {
    return Error("dht: the device signer gave a signature of the wrong size");
  }
  if (auto verified = crypto::MlDsa::Verify(public_key, sign_bytes, *signature); !verified || !*verified) {
    return Error("dht: the device signer's signature does not verify with the device public key");
  }
  auto typed = crypto::EncodeTypedBlob(crypto::BlobKind::kSignature, crypto::kSignatureAlgMlDsa65, *signature);
  if (!typed) {
    return typed.error();
  }
  record.signature_b64 = crypto::Base64Encode(*typed);
  return record;
}

} // namespace

DhtClient::Failure DhtClient::WrapLinkFailure(const pp::amp::LinkFailure& child) {
  switch (child.GetCode()) {
    case pp::amp::LinkErr::EndpointNotRegistered:
      return Failure::Of(Err::EndpointNotRegistered,
                         detail::AppendFrom("dht: endpoint not registered", "link", child.message));
    case pp::amp::LinkErr::DialTimeout:
      return Failure::Of(Err::Timeout, detail::AppendFrom("dht: dial timed out", "link", child.message));
    case pp::amp::LinkErr::ChannelOpenFailed:
      return Failure::Of(Err::ChannelFailed, detail::AppendFrom("dht: channel open failed", "link", child.message));
    case pp::amp::LinkErr::TooManyConcurrentDials:
    case pp::amp::LinkErr::MaxLinksReached:
    case pp::amp::LinkErr::Yielded: // a yielding dial's headroom, or it gave way to the host's own
      // This host's own caps refused the dial: nothing reached the peer (IsLocalRefusal).
      return Failure::Of(Err::ConcurrencyLimit,
                         detail::AppendFrom("dht: this host's link caps refused the dial", "link", child.message));
    case pp::amp::LinkErr::DialInBackoff:
    case pp::amp::LinkErr::AssociationNotReady:
    case pp::amp::LinkErr::LinkNotFound:
    case pp::amp::LinkErr::NestedCarrierIncomplete:
    case pp::amp::LinkErr::HandshakeFailed:
    case pp::amp::LinkErr::TransportFailed:
    case pp::amp::LinkErr::DualDialLost:
      return Failure::Of(Err::LinkFailed, detail::AppendFrom("dht: link failed", "link", child.message));
    case pp::amp::LinkErr::VersionMismatch:
      return Failure::Of(
          Err::VersionMismatch,
          detail::AppendFrom("dht: the peer speaks another link version, update needed", "link", child.message));
    case pp::amp::LinkErr::Ok:
    case pp::amp::LinkErr::Generic:
      break;
  }
  return Failure::Of(Err::Generic, detail::AppendFrom("dht: link error", "link", child.message));
}

DhtClient::Failure DhtClient::FailureFromErrorReply(const common::Object& reply, const std::string& context) {
  const std::string code = reply.getString("code").value_or("");
  if (code == kBadVersionCode) {
    const std::string versions = SupportedVersionsText(reply);
    return Failure::Of(Err::VersionMismatch,
                       context + ": peer does not read dht version " + std::to_string(kDhtWireVersion) +
                           (versions.empty() ? std::string() : " (it reads " + versions + ")") + ", update needed");
  }
  return Failure::Of(
      Err::ProtocolError,
      context + ": " + (code.empty() ? std::string("unexpected answer") : logging::LogOutsideText(code)));
}

int64_t DhtClient::NextPublishBackoffSeconds(const int64_t previous_seconds, const int ttl_seconds) {
  const int64_t cap = std::max<int64_t>(kPublishRetrySeconds, std::max(30, ttl_seconds / 2));
  return previous_seconds <= 0 ? kPublishRetrySeconds : std::min(previous_seconds * 2, cap);
}

int64_t DhtClient::NextPublishSettleSeconds(const int64_t previous_seconds, const int ttl_seconds) {
  const int64_t cap = std::max(30, ttl_seconds / 2);
  return std::min<int64_t>(previous_seconds <= 0 ? kPublishSettleFirstSeconds : previous_seconds * 2, cap);
}

int64_t DhtClient::NextSelfSeq(const int64_t last_seq, const int64_t wall_ms) {
  return std::max(last_seq + 1, wall_ms);
}

DhtClient::DhtClient(pp::amp::AmpRuntime& runtime, DhtRecordStore& store, DhtFoundRecords& found,
                     DhtRoutingTable& table, DhtClocks clocks)
    : runtime_(runtime), store_(store), found_(found), table_(table), clocks_(std::move(clocks)), helpers_(clocks_) {}

void DhtClient::Configure(const AmpDhtProtocolConfig& config) {
  config_ = config;
  DhtLookupMode mode = config.lookup.value_or(config.participate ? DhtLookupMode::Walk : DhtLookupMode::QueryPeers);
  if (mode == DhtLookupMode::Walk && !config.participate) {
    // Walking needs taking part (D2): today's behaviour stays, and the mode in force says so (docs/DHT.md § 8.4).
    DhtLog().error << "dht: lookup Walk needs participate; looking up through the query peers";
    mode = DhtLookupMode::QueryPeers;
  }
  lookup_.store(mode, std::memory_order_release);
  const DhtHelperOrder order = helpers_.Configure(config.helper_order, config.helper_order_secret);
  if (order != config.helper_order) {
    DhtLog().error << "dht: helper_order_secret is shorter than " << kHelperOrderSecretLeastBytes
                   << " bytes; helpers are asked in turn";
  }
}

void DhtClient::SetDeviceSigner(MeshDeviceSigner sign, std::vector<uint8_t> public_key) {
  device_signer_ = std::move(sign);
  device_public_ = std::move(public_key);
}

void DhtClient::Start() {
  started_.store(true, std::memory_order_release);
}

void DhtClient::Stop() {
  started_.store(false, std::memory_order_release);
}

void DhtClient::NoteSoftReputationBad(const std::string& peer_key) {
  if (peer_key.empty()) {
    return;
  }
  const int threshold =
      config_.tunables.soft_reputation_penalty_threshold > 0 ? config_.tunables.soft_reputation_penalty_threshold : 3;
  const int cooldown_s =
      config_.tunables.soft_reputation_cooldown_seconds > 0 ? config_.tunables.soft_reputation_cooldown_seconds : 300;
  std::lock_guard lock(reputation_mutex_);
  SoftRep& rep = soft_reputation_[peer_key];
  ++rep.bad_count;
  if (rep.bad_count >= threshold) {
    rep.cooldown_until_ms = clocks_.SteadyMs() + int64_t{cooldown_s} * 1000;
    rep.bad_count = 0;
  }
}

bool DhtClient::SoftReputationAllows(const std::string& peer_key) const {
  if (peer_key.empty()) {
    return true;
  }
  std::lock_guard lock(reputation_mutex_);
  const auto it = soft_reputation_.find(peer_key);
  if (it == soft_reputation_.end()) {
    return true;
  }
  return clocks_.SteadyMs() >= it->second.cooldown_until_ms;
}

std::vector<std::string> DhtClient::FilteredQueryPeerKeys() {
  std::vector<std::string> keys;
  const std::vector<std::string> configured = config_.query_peer_keys.value_or(std::vector<std::string>{});
  keys.reserve(configured.size());
  for (const std::string& peer_key : configured) {
    if (SoftReputationAllows(peer_key)) {
      keys.push_back(peer_key);
    } else {
      std::lock_guard lock(stats_mutex_);
      ++soft_reputation_skips_;
    }
  }
  return keys;
}

DhtRoutingTable::Heard DhtClient::NoteHeard(const std::string& peer_id, const std::string& dial_addr) {
  if (peer_id.empty() || dial_addr.empty()) {
    return DhtRoutingTable::Heard::Rejected;
  }
  const int64_t now_ms = clocks_.SteadyMs();
  return AfterHeard(table_.NoteHeard(peer_id, dial_addr, now_ms), now_ms);
}

DhtRoutingTable::Heard DhtClient::NoteHeard(const std::string& peer_id, const pp::amp::LinkHandle link,
                                            const std::optional<PeerRoutingRecord>& record) {
  // The link its word came over: its network is what the entry counts under, and its IP where the entry dials it
  // (docs/DHT.md § 4.2). A link gone, or another peer's, says nothing.
  const std::optional<pp::amp::LinkSnapshotEx> on = link.valid() ? runtime_.SnapshotOf(link) : std::nullopt;
  if (peer_id.empty() || !on || on->peer_id != peer_id) {
    return DhtRoutingTable::Heard::Rejected;
  }
  const std::vector<std::string>* its_own = record && record->peer_id == peer_id ? &record->multiaddrs : nullptr;
  const int64_t now_ms = clocks_.SteadyMs();
  return AfterHeard(table_.NoteHeard(peer_id, AddressOnLink(peer_id, *on, its_own), NetworkOfLink(*on), now_ms),
                    now_ms);
}

DhtRoutingTable::Heard DhtClient::AfterHeard(const DhtRoutingTable::HeardResult& heard, const int64_t now_ms) {
  if (heard.heard == DhtRoutingTable::Heard::Pending && heard.ping &&
      now_ms - heard.ping->last_heard_ms >= kQuietBeforePingMs) {
    PingContact(*heard.ping);
  }
  return heard.heard;
}

void DhtClient::NoteAnswered(const common::Object& response, const std::optional<PeerRoutingRecord>& its_record,
                             const pp::amp::LinkHandle link) {
  if (!response.getIf<bool>("participant").value_or(false)) {
    return;
  }
  // The peer the link proved, by the link the answer came over (a peer can have two up a while).
  const std::optional<pp::amp::LinkSnapshotEx> on = link.valid() ? runtime_.SnapshotOf(link) : std::nullopt;
  if (!on || on->peer_id.empty()) {
    return;
  }
  const std::string& peer_id = on->peer_id;
  // Its own record, as it answered or as held: an address it names on the link's IP, else where it was dialled there.
  NoteHeard(peer_id, link, its_record && its_record->peer_id == peer_id ? its_record : Held(peer_id));
}

std::optional<PeerRoutingRecord> DhtClient::Held(const std::string& peer_id) const {
  std::optional<PeerRoutingRecord> stored = store_.Get(peer_id);
  std::optional<PeerRoutingRecord> found = found_.Get(DhtFoundRecords::kSelf, peer_id);
  if (found && (!stored || found->seq > stored->seq)) {
    return found;
  }
  return stored;
}

bool DhtClient::HeldNames(const std::string& peer_id, const std::string& address) const {
  const std::optional<PeerRoutingRecord> held = Held(peer_id);
  return held && std::any_of(held->multiaddrs.begin(), held->multiaddrs.end(),
                             [&](const std::string& at) { return SameAddress(at, address); });
}

DhtClient::PingHeard DhtClient::PingHeardOf(const RpcRoe& answer, const std::string& peer_id) {
  if (!answer) {
    const Err code = answer.error().GetCode();
    return code == Err::NotStarted || IsLocalRefusal(code) ? PingHeard::NotSent : PingHeard::Gone;
  }
  if (answer->getString("op").value_or("") != "pong" || answer->getString("peer_id").value_or("") != peer_id) {
    return PingHeard::Gone;
  }
  return answer->getIf<bool>("participant").value_or(false) ? PingHeard::Participant : PingHeard::NotAParticipant;
}

void DhtClient::PingContact(const DhtContact& contact) {
  // The record already knows: no ping needed. Gone, it leaves for a replacement; held down after one failure, it is
  // passed over and stays, the newcomer waiting as a replacement (docs/DHT.md § 4.2).
  if (Gone(contact.peer_id)) {
    RemoveGone(contact);
    return;
  }
  if (HeldDown(contact.peer_id)) {
    NoteMarkActedOn(contact.peer_id, contact.multiaddr, /*gone=*/false);
    return;
  }
  // Where this host reaches it: an address its dial book holds, else a link up, else the entry's own address (taken
  // on the IP of a link it was heard over, AddressOnLink), registered unproven as a walk registers a contact it asks
  // at. If nobody answers there, the book is put back as it was: the entry leaves (docs/DHT.md § 4.2 Full bucket).
  auto on = std::make_shared<pp::amp::LinkHandle>();
  RpcOptions options{.link_out = on};
  bool registered = false;
  {
    std::lock_guard lock(ping_mutex_);
    if (!pinging_.insert(contact.peer_id).second) {
      return;
    }
  }
  if (!runtime_.GetLinkSnapshot(contact.peer_id).has_endpoint) {
    options.on_link = runtime_.ConnectedLinkFor(contact.peer_id);
    if (!options.on_link) {
      registered = runtime_.RegisterEndpoint(contact.peer_id, contact.multiaddr, kNotProved).isOk();
      if (!registered) {
        std::lock_guard lock(ping_mutex_);
        pinging_.erase(contact.peer_id);
        return;
      }
    }
  }
  common::Object request;
  request.set("op", "ping");
  request.set("req_id", util::GenerateUuid());
  request.set("version", int64_t{kDhtWireVersion});
  Rpc(
      contact.peer_id, request,
      [this, contact, on, registered](RpcRoe resp) {
        {
          std::lock_guard lock(ping_mutex_);
          pinging_.erase(contact.peer_id);
        }
        // Nobody answered at the address it registered: it does not stay in the book, unless another came since.
        if (!resp && registered && !runtime_.IsConnected(contact.peer_id) &&
            runtime_.PreferredMultiaddr(contact.peer_id).value_or("") == contact.multiaddr) {
          runtime_.UnregisterEndpoint(contact.peer_id);
        }
        switch (PingHeardOf(resp, contact.peer_id)) {
          case PingHeard::Participant:
          case PingHeard::NotAParticipant:
            // Heard from, over the link the pong came on: counted under its network now (it may leave for that).
            NoteHeard(contact.peer_id, *on, Held(contact.peer_id));
            break;
          case PingHeard::NotSent:
            break; // refused here or stopped: no word on the contact, it stays
          case PingHeard::Gone:
            table_.Remove(contact.peer_id); // a replacement moves in
            break;
        }
      },
      std::move(options));
}

void DhtClient::PingFailedAsks(const std::vector<std::string>& failed) {
  for (const DhtContact& contact : table_.TakeFailedAskPings(failed, clocks_.SteadyMs())) {
    {
      std::lock_guard lock(stats_mutex_);
      ++failed_ask_pings_;
    }
    PingContact(contact);
  }
}

void DhtClient::NoteCandidates(const std::string& peer_key, const std::vector<DhtCloserPeer>& closer) {
  if (closer.empty() || !config_.participate) {
    return;
  }
  // The server whose answer named them, by the PeerId its session proved: one candidate a bucket from each.
  const std::string hinted_by = runtime_.SnapshotByDialKey(peer_key).peer_id;
  if (hinted_by.empty()) {
    return;
  }
  const int64_t now_ms = clocks_.SteadyMs();
  for (const DhtCloserPeer& peer : closer) {
    if (peer.peer_id == config_.local_peer_id || pp::amp::PeerIdFromMultiaddr(peer.multiaddr) != peer.peer_id ||
        HeldDown(peer.peer_id) || !SoftReputationAllows(peer.peer_id)) {
      continue;
    }
    (void)table_.NoteCandidate(peer.peer_id, peer.multiaddr, hinted_by, now_ms);
  }
}

void DhtClient::PingCandidatesIfDue() {
  if (!IsStarted() || !config_.participate) {
    return;
  }
  const int64_t now_ms = clocks_.SteadyMs();
  while (std::optional<DhtCandidate> candidate = table_.TakeCandidateToPing(now_ms, candidate_random_())) {
    PingCandidate(*candidate);
  }
}

void DhtClient::PingCandidate(const DhtCandidate& candidate) {
  const std::string& peer_id = candidate.peer_id;
  if (HeldDown(peer_id) || !SoftReputationAllows(peer_id)) {
    table_.CandidatePinged(peer_id, /*keep=*/false); // never a candidate (§ 4.2a)
    return;
  }
  // A hint's address, by the walk's rule for one: dialled when none is known for the peer, never in place of one.
  const bool registered = !runtime_.GetLinkSnapshot(peer_id).has_endpoint;
  if (registered) {
    (void)runtime_.RegisterEndpoint(peer_id, candidate.multiaddr, kNotProved);
  }
  common::Object request;
  request.set("op", "ping");
  request.set("req_id", util::GenerateUuid());
  request.set("version", int64_t{kDhtWireVersion});
  auto on = std::make_shared<pp::amp::LinkHandle>();
  Rpc(
      peer_id, request,
      [this, candidate, registered, on](RpcRoe resp) {
        const std::string& peer_id = candidate.peer_id;
        const PingHeard heard = PingHeardOf(resp, peer_id);
        // One ping each: a failed or refused one is not tried again. One this host did not send says nothing of the
        // peer: it waits for another turn (its age and the minute's cap bound it).
        table_.CandidatePinged(peer_id, /*keep=*/heard == PingHeard::NotSent);
        if (heard != PingHeard::NotSent) {
          std::lock_guard lock(stats_mutex_);
          ++candidate_pings_;
        }
        DhtRoutingTable::Heard admitted = DhtRoutingTable::Heard::Rejected;
        if (heard == PingHeard::Participant) {
          // As any participant heard from, over the link the pong came on: counted under its network, at an address
          // on its IP (its held record's there, else where it was dialled). A bucket that filled since the take holds
          // it as a replacement and pings its oldest.
          admitted = NoteHeard(peer_id, *on, Held(peer_id));
          if (admitted == DhtRoutingTable::Heard::Added) {
            std::lock_guard lock(stats_mutex_);
            ++candidates_admitted_;
          }
        }
        // Not taken in: the dial book is put back as the ping found it, as a helped ask's is (a link it made stays),
        // unless another address was registered for the peer meanwhile. An unsigned hint is no peer's address.
        if (registered && admitted == DhtRoutingTable::Heard::Rejected &&
            runtime_.PreferredMultiaddr(peer_id) == candidate.multiaddr) {
          runtime_.UnregisterEndpoint(peer_id);
        }
      },
      // Upkeep, as a helped walk's ask is: its dial and link give way to the host's own, and a dial that fails at a
      // hint's address holds nobody down in the reach record (docs/DHT.md § 4.2a, § 8.2).
      RpcOptions{.work = pp::amp::LinkWork::Yielding, .link_out = on});
}

void DhtClient::Rpc(const std::string& peer_key, common::Object request, std::function<void(RpcRoe)> on_response,
                    RpcOptions options) {
  if (!IsStarted()) {
    on_response(RpcRoe::error(Failure::Of(Err::NotStarted, "dht service stopped")));
    return;
  }
  if (!options.on_link && !runtime_.GetLinkSnapshot(peer_key).has_endpoint) {
    on_response(RpcRoe::error(Failure::Of(Err::EndpointNotRegistered, "dht peer endpoint not registered")));
    return;
  }
  if (NotServedHeld(peer_key)) { // it said it serves no DHT: not dialed again before its hold ends
    on_response(RpcRoe::error(Failure::Of(Err::NotServed, std::string(kNotServedHeld))));
    return;
  }
  const pp::amp::LinkWork work = options.work;
  const bool hold_link = options.hold_link;
  const std::optional<pp::amp::LinkHandle> on_link = options.on_link;
  const std::shared_ptr<pp::amp::LinkHandle> link_out = options.link_out;
  const auto timeout = options.timeout.value_or(ControlTimeout(config_.tunables));
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy(timeout);
  policy.yielding = work == pp::amp::LinkWork::Yielding; // the open and the bind both: it claims no link
  // Amp's own time: AmpAwaitChannelOpen takes a deadline on the runtime's steady clock.
  const auto deadline = std::chrono::steady_clock::now() + timeout + std::chrono::milliseconds(2000);
  const std::string request_json = common::DumpJson(request);
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  auto settled = std::make_shared<std::atomic<bool>>(false);

  auto finish = [settled, session_holder, on_response = std::move(on_response)](RpcRoe value) {
    if (settled->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (*session_holder) {
      (*session_holder)->Close();
    }
    on_response(std::move(value));
  };
  if (options.let_go) {
    // Let go: answered now, and its channel (if bound) closed, which ends the ask at the far side too.
    *options.let_go = [finish] { finish(RpcRoe::error(Failure::Of(Err::Timeout, "dht ask let go"))); };
  }

  // On the key's link (dialled if none is up), or on the one link `on_link` names, never dialled. Once a link is up,
  // the ask goes on the one link an open by the key would use then (Amp's rule), named by its handle from there on: a
  // peer can have two links up a while (a dual dial), and the answer is told which one it came over (`link_out`).
  auto open_channel = [this, peer_key, request_json, finish, session_holder, deadline, policy, settled, hold_link,
                       on_link, link_out]() mutable {
    const std::optional<pp::amp::LinkHandle> link = on_link ? on_link : runtime_.ConnectedLinkFor(peer_key);
    if (link && link_out) {
      *link_out = *link;
    }
    auto opened_channel = [this, peer_key, request_json, finish, session_holder, deadline, policy, settled, hold_link,
                           link](pp::amp::ChannelRoe channel) mutable {
      if (!channel) {
        finish(RpcRoe::error(WrapLinkFailure(channel.error())));
        return;
      }
      if (!IsStarted()) {
        finish(RpcRoe::error(Failure::Of(Err::NotStarted, "dht service stopped")));
        return;
      }
      const uint32_t channel_id = *channel;
      const auto bind = [this, peer_key, link](const uint32_t id, const pp::amp::ChannelPolicy& bound_policy,
                                               pp::amp::ChannelSession::FrameHandler on_frame,
                                               pp::amp::ChannelSession::ClosedCallback on_closed) {
        return link ? runtime_.BindChannel(*link, id, bound_policy, std::move(on_frame), std::move(on_closed))
                    : runtime_.BindChannel(peer_key, id, bound_policy, std::move(on_frame), std::move(on_closed));
      };
      // The peer's answer to the open: a peer that serves no DHT says so (OpenAck "no handler"), which is a
      // refusal, not silence.
      auto on_opened = [this, peer_key, channel_id, request_json, finish, session_holder, policy, settled, hold_link,
                        bind](const pp::amp::ChannelOpenRoe opened) mutable {
        if (settled->load(std::memory_order_acquire)) {
          // Let go before the open settled: the request is never sent, and a channel the peer opened is
          // closed now (bound only to close it), so its end goes too, not at its read timeout.
          if (opened) {
            if (auto late = bind(channel_id, policy, [](Roe<std::vector<uint8_t>>) { return false; }, {})) {
              late->Close();
            }
          }
          return;
        }
        if (!IsStarted()) {
          finish(RpcRoe::error(Failure::Of(Err::NotStarted, "dht service stopped")));
          return;
        }
        if (!opened) {
          const bool not_served = opened.error().GetCode() == pp::amp::ChannelOpenErr::RefusedNoHandler;
          if (not_served) {
            NoteNotServed(peer_key);
          }
          finish(RpcRoe::error(not_served ? Failure::Of(Err::NotServed, "dht: peer does not serve the dht")
                                          : Failure::Of(Err::ChannelFailed, "dht channel open failed")));
          return;
        }
        NoteServed(peer_key);
        *session_holder = bind(
            channel_id, policy,
            [finish](Roe<std::vector<uint8_t>> frame) {
              if (!frame) {
                finish(RpcRoe::error(Failure::Of(Err::ChannelFailed, "dht response read failed")));
                return false;
              }
              auto root = common::TryParseObject(std::string(frame->begin(), frame->end()));
              if (!root) {
                finish(RpcRoe::error(Failure::Of(Err::ProtocolError, "invalid dht response json")));
                return false;
              }
              finish(std::move(*root));
              return false;
            },
            // The reply channel can end with no frame (read timeout, link
            // dropped, server stopping): settle, or the request never does.
            [finish](const auto& reason) {
              finish(RpcRoe::error(Failure::Of(
                  Err::ChannelFailed, std::string("dht channel closed: ") + ChannelEndName(AsChannelEnd(reason)))));
            });
        if (!*session_holder) {
          finish(RpcRoe::error(Failure::Of(Err::ChannelFailed, "dht channel open failed")));
          return;
        }
        if (!(*session_holder)->Send(JsonToBody(request_json))) {
          finish(RpcRoe::error(Failure::Of(Err::ChannelFailed, "dht request send failed")));
          return;
        }
        if (hold_link) {
          // Nothing crosses the link while the helper walks: this end holds it warm too, not leaning on
          // the helper's (docs/DHT.md § 8.4). Closing the channel, on any way out, lets it go.
          (void)(*session_holder)->SetKeepaliveTier(pp::amp::KeepaliveTier::Warm);
        }
      };
      if (link) {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        runtime_.AwaitChannelOpen(*link, channel_id, std::max(remaining, std::chrono::milliseconds(0)),
                                  std::move(on_opened));
      } else {
        AmpAwaitChannelOpen(runtime_, peer_key, channel_id, deadline, std::move(on_opened));
      }
    };
    if (link) {
      runtime_.OpenChannel(*link, kDhtProtocolId, policy, std::move(opened_channel));
    } else {
      runtime_.OpenChannel(peer_key, kDhtProtocolId, policy, std::move(opened_channel));
    }
  };
  if (on_link) {
    open_channel(); // no dial: the link is up, or the open fails LinkNotFound
    return;
  }
  runtime_.EnsureAssociation(peer_key, work, [settled, finish, open_channel](pp::amp::LinkRoe assoc) mutable {
    if (settled->load(std::memory_order_acquire)) {
      return; // let go while the link came up: no channel is opened for it
    }
    if (!assoc) {
      finish(RpcRoe::error(WrapLinkFailure(assoc.error())));
      return;
    }
    open_channel();
  });
}

std::vector<std::string> DhtClient::PublishableAddrs() const {
  std::vector<std::string> addrs =
      config_.current_listen_multiaddrs ? config_.current_listen_multiaddrs() : config_.listen_multiaddrs;
  // An address that names no PeerId (one configured without `/p2p/`) is ours: it goes out under our PeerId.
  for (std::string& ma : addrs) {
    if (ma.find("/p2p/") == std::string::npos && !config_.local_peer_id.empty()) {
      ma += (!ma.empty() && ma.back() == '/' ? "p2p/" : "/p2p/") + config_.local_peer_id;
    }
  }
  // Only addresses others can dial us at, under our own PeerId; each once.
  std::erase_if(addrs, [&](const std::string& ma) {
    return ma.find("/adp/") == std::string::npos || pp::amp::PeerIdFromMultiaddr(ma) != config_.local_peer_id;
  });
  std::vector<std::string> unique;
  for (std::string& ma : addrs) {
    if (std::find(unique.begin(), unique.end(), ma) == unique.end()) {
      unique.push_back(std::move(ma));
    }
  }
  return unique;
}

void DhtClient::PublishSelfIfDue() {
  if (!IsStarted() || !config_.participate || config_.local_peer_id.empty()) {
    return;
  }
  const int64_t now = clocks_.SteadyMs();
  if (now < next_gate_check_ms_) {
    return;
  }
  next_gate_check_ms_ = now + kGateCheckMs;
  WarmQueryPeersIfDue(now);
  if (retry_publish_.exchange(false, std::memory_order_acq_rel)) {
    next_self_publish_ms_ =
        std::min(next_self_publish_ms_, now + publish_retry_seconds_.load(std::memory_order_acquire) * 1000);
  }
  std::vector<std::string> addrs = PublishableAddrs();
  std::vector<std::string> relays = config_.current_relays ? config_.current_relays() : std::vector<std::string>{};
  // A network change, or other relays named.
  const bool moved = !published_addrs_.empty() && (addrs != published_addrs_ || relays != published_relays_);
  if (now < next_self_publish_ms_ && !moved) {
    return;
  }
  // The gate (docs/DHT.md § 4.5): something dialable, and not Blocked. Closed: look at the next check.
  if (addrs.empty() || (config_.may_publish && !config_.may_publish())) {
    return;
  }
  if (publishing_.exchange(true, std::memory_order_acq_rel)) {
    return; // the last one is still walking
  }
  const int ttl = config_.tunables.record_ttl_seconds > 0 ? config_.tunables.record_ttl_seconds : 3600;
  next_self_publish_ms_ = now + int64_t{std::max(30, ttl / 2)} * 1000;
  published_addrs_ = addrs;
  published_relays_ = relays;

  PeerRoutingRecord record;
  record.peer_id = config_.local_peer_id;
  self_seq_ = NextSelfSeq(self_seq_, clocks_.WallMs());
  record.seq = self_seq_;
  record.ttl_seconds = ttl;
  record.issued_at = clocks_.WallSeconds();
  record.multiaddrs = std::move(addrs);
  if (config_.publish_circuit_relay || config_.publish_media_relay) {
    PeerRoutingCapabilities caps;
    caps.circuit_relay = config_.publish_circuit_relay;
    caps.media_relay = config_.publish_media_relay;
    record.capabilities = caps;
  }
  SetPeerRoutingRecordRelays(record, relays);
  auto signed_record = device_signer_ ? SignWithDeviceSigner(std::move(record), device_signer_, device_public_)
                                      : SignPeerRoutingRecord(std::move(record), config_.device_signing_secret);
  if (!signed_record) {
    // In the mesh's own words: a signer's text stays with the host. Seen here first: a mismatched key pair.
    DhtLog().warning << (device_signer_ ? "self record not published: the device signer refused, or its signature is "
                                          "the wrong size or does not verify with the device public key"
                                        : "self record not published: device_signing_secret did not sign it")
                     << "; tried again at the next publish";
    publishing_.store(false, std::memory_order_release);
    return;
  }
  const std::vector<uint8_t>& public_key = device_signer_ ? device_public_ : config_.device_signing_public;
  if (!public_key.empty()) {
    if (auto key = PeerRoutingPublicKeyB64(public_key)) {
      signed_record->public_key_b64 = std::move(*key); // checkable by anyone
    }
  }
  store_.Put(*signed_record);

  common::Object store_req;
  store_req.set("op", "store");
  store_req.set("req_id", util::GenerateUuid());
  store_req.set("version", int64_t{kDhtWireVersion});
  store_req.set("record", PeerRoutingRecordToObject(*signed_record));

  // At the k closest to our key that answered a walk to it, and at the query peers (where a
  // Client, which does not walk, asks).
  Walk(config_.local_peer_id, DhtLookup::Limits::WalkToClosest(table_.K()),
       [this, store_req, ttl](WalkOutcome outcome) {
         if (outcome.answered == 0) {
           // Nobody heard us: soon, not at ttl / 2 — unless every peer refused: then later each time.
           int64_t backoff = 0;
           if (outcome.asked > 0 && outcome.refused >= outcome.asked) {
             backoff = NextPublishBackoffSeconds(publish_backoff_seconds_.load(std::memory_order_acquire), ttl);
           }
           publish_backoff_seconds_.store(backoff, std::memory_order_release);
           publish_retry_seconds_.store(backoff > 0 ? backoff : kPublishRetrySeconds, std::memory_order_release);
           retry_publish_.store(true, std::memory_order_release);
         } else {
           publish_backoff_seconds_.store(0, std::memory_order_release);
           // The closest moved (or this was the first): again soon, so the record reaches those that joined.
           std::vector<std::string> closest = outcome.closest;
           std::sort(closest.begin(), closest.end());
           if (closest != published_closest_) {
             published_closest_ = std::move(closest);
             const int64_t settle =
                 NextPublishSettleSeconds(publish_settle_seconds_.load(std::memory_order_acquire), ttl);
             publish_settle_seconds_.store(settle, std::memory_order_release);
             publish_retry_seconds_.store(settle, std::memory_order_release);
             retry_publish_.store(true, std::memory_order_release);
           } else {
             publish_settle_seconds_.store(0, std::memory_order_release);
           }
         }
         std::vector<std::string> targets = std::move(outcome.closest);
         for (const std::string& peer_key : config_.query_peer_keys.value_or(std::vector<std::string>{})) {
           if (std::find(targets.begin(), targets.end(), peer_key) == targets.end()) {
             targets.push_back(peer_key);
           }
         }
         for (const std::string& peer_key : targets) {
           if (peer_key != config_.local_peer_id && !HeldDown(peer_key)) {
             Rpc(peer_key, store_req, [](RpcRoe) {}, RpcOptions{});
           }
         }
         {
           std::lock_guard lock(stats_mutex_);
           ++self_publishes_;
           last_publish_targets_ = targets.size();
         }
         publishing_.store(false, std::memory_order_release);
       });
}

void DhtClient::WarmQueryPeersIfDue(const int64_t now) {
  if (now < next_warm_ms_) {
    return;
  }
  next_warm_ms_ = now + int64_t{kWarmSeconds} * 1000;
  // The query peers' own records in the local store: their addresses for the table, dial
  // warm-up. Looked for again until found — a startup miss must not wait for the next publish.
  const int64_t now_sec = clocks_.WallSeconds();
  const int64_t now_ms = clocks_.SteadyMs();
  for (const std::string& peer_key : FilteredQueryPeerKeys()) {
    // A query peer is never held down: in this host's own outage it is what brings the host back.
    if (peer_key.empty() || peer_key == config_.local_peer_id) {
      continue;
    }
    if (auto hit = Held(peer_key); hit && !PeerRoutingRecordExpired(*hit, now_sec)) {
      continue;
    }
    // Each ask dials the query peers. One whose own record nobody has (a seed that serves without publishing itself)
    // was asked about every minute — and its idle link died 20 s later, every time: back off after each miss.
    {
      std::lock_guard lock(warm_mutex_);
      if (auto it = warm_misses_.find(peer_key); it != warm_misses_.end() && now_ms < it->second.next_ms) {
        continue;
      }
    }
    // A query peer's own record is looked for in any mode (docs/DHT.md § 8.4): taking part, by a walk.
    FindPeerIn(config_.participate ? DhtLookupMode::Walk : DhtLookupMode::QueryPeers, peer_key,
               [this, peer_key](FindPeerRoe found) {
                 // Refused here (the lookups in flight at their cap): no miss, so no back-off; asked at the next turn.
                 if (!found && IsLocalRefusal(found.error().GetCode())) {
                   return;
                 }
                 NoteWarmResult(peer_key, static_cast<bool>(found));
               });
  }
}

int64_t DhtClient::NextWarmMissDelayMs(const int64_t previous_ms) {
  return previous_ms <= 0 ? kWarmMissFirstMs : std::min(previous_ms * 2, kWarmMissMaxMs);
}

void DhtClient::NoteWarmResult(const std::string& peer_key, const bool found) {
  std::lock_guard lock(warm_mutex_);
  if (found) {
    warm_misses_.erase(peer_key);
    return;
  }
  WarmMiss& miss = warm_misses_[peer_key];
  miss.delay_ms = NextWarmMissDelayMs(miss.delay_ms);
  miss.next_ms = clocks_.SteadyMs() + miss.delay_ms;
}

int64_t DhtClient::NextNotServedHoldMs(const int64_t previous_ms) {
  return previous_ms <= 0 ? kNotServedFirstMs : std::min(previous_ms * 2, kNotServedMaxMs);
}

void DhtClient::NoteNotServed(const std::string& peer_id) {
  std::lock_guard lock(not_served_mutex_);
  NotServedHold& hold = not_served_[peer_id];
  hold.hold_ms = NextNotServedHoldMs(hold.hold_ms);
  hold.until_ms = clocks_.SteadyMs() + hold.hold_ms;
}

void DhtClient::NoteServed(const std::string& peer_id) {
  std::lock_guard lock(not_served_mutex_);
  not_served_.erase(peer_id);
}

void DhtClient::ForgetNotServed(const std::string& peer_id) {
  NoteServed(peer_id);
}

bool DhtClient::EndedHere(const Failure& failure) {
  switch (failure.GetCode()) {
    case Err::NotStarted:
    case Err::EndpointNotRegistered:
      return true;
    case Err::NotServed:
      return failure.message == kNotServedHeld;
    default:
      return false;
  }
}

bool DhtClient::NotServedHeld(const std::string& peer_id) const {
  std::lock_guard lock(not_served_mutex_);
  const auto it = not_served_.find(peer_id);
  return it != not_served_.end() && clocks_.SteadyMs() < it->second.until_ms;
}

bool DhtClient::IsQueryPeer(const std::string& peer_id) const {
  if (peer_id.empty() || !config_.query_peer_keys) {
    return false;
  }
  for (const std::string& key : *config_.query_peer_keys) {
    // An alias key (it carries a scheme) names its peer by the PeerId its link proved.
    if (key == peer_id || (key.find(':') != std::string::npos && runtime_.SnapshotByDialKey(key).peer_id == peer_id)) {
      return true;
    }
  }
  return false;
}

bool DhtClient::HeldDown(const std::string& peer_id) const {
  return config_.reach_held_down && config_.reach_held_down(peer_id) && !runtime_.IsConnected(peer_id) &&
         !IsQueryPeer(peer_id);
}

std::optional<DhtReachMark> DhtClient::MarkOf(const std::string& peer_id) const {
  if (!HeldDown(peer_id)) {
    return std::nullopt;
  }
  return config_.reach_mark ? config_.reach_mark(peer_id) : DhtReachMark{};
}

bool DhtClient::HoldsAt(const DhtReachMark& mark, const std::string& address) {
  return mark.failed_at.empty() || std::any_of(mark.failed_at.begin(), mark.failed_at.end(),
                                               [&](const std::string& at) { return SameAddress(at, address); });
}

bool DhtClient::HeldDownAt(const std::string& peer_id, const std::string& address) const {
  const std::optional<DhtReachMark> mark = MarkOf(peer_id);
  return mark && HoldsAt(*mark, address);
}

bool DhtClient::NoWayHere(const PeerRoutingRecord& record) const {
  return DhtRecordNoWayHere(record, [this](const std::string& peer_id, const std::string& address) {
    const std::optional<DhtReachMark> mark = MarkOf(peer_id);
    return mark && (address.empty() || HoldsAt(*mark, address));
  });
}

bool DhtClient::NoWayHere(const PeerRoutingRecord& record, const DhtTriedHere& tried) const {
  return DhtRecordNoWayHere(record, [this, &record, &tried](const std::string& peer_id, const std::string& address) {
    if (const std::optional<DhtReachMark> mark = MarkOf(peer_id);
        mark && (address.empty() || HoldsAt(*mark, address))) {
      return true;
    }
    if (peer_id == record.peer_id) {
      return address.empty() || std::any_of(tried.addresses.begin(), tried.addresses.end(),
                                            [&](const std::string& at) { return SameAddress(at, address); });
    }
    return std::find(tried.relays.begin(), tried.relays.end(), peer_id) != tried.relays.end();
  });
}

bool DhtClient::Gone(const std::string& peer_id) const {
  const auto& gone = config_.reach_gone ? config_.reach_gone : config_.reach_held_down;
  return gone && gone(peer_id) && !runtime_.IsConnected(peer_id);
}

void DhtClient::NoteMarkActedOn(const std::string& peer_id, const std::string& address, const bool gone) {
  const int fails_in_row = config_.reach_mark ? config_.reach_mark(peer_id).fails_in_row : 0;
  if (!gone) {
    // Passed over: once a mark, not at every walk that meets it.
    const int64_t now_ms = clocks_.SteadyMs();
    std::lock_guard lock(mark_log_mutex_);
    if (const auto it = marks_logged_.find(peer_id); it != marks_logged_.end() &&
                                                     it->second.fails_in_row == fails_in_row &&
                                                     now_ms - it->second.at_ms < kMarkLogAgainMs) {
      return;
    }
    if (marks_logged_.size() >= kMarksLoggedMax) {
      std::erase_if(marks_logged_, [&](const auto& entry) { return now_ms - entry.second.at_ms >= kMarkLogAgainMs; });
      if (marks_logged_.size() >= kMarksLoggedMax) {
        marks_logged_.clear();
      }
    }
    marks_logged_[peer_id] = MarkLogged{fails_in_row, now_ms};
  }
  {
    std::lock_guard lock(stats_mutex_);
    ++reach_marks_acted_on_;
    reach_gone_removed_ += gone ? 1 : 0;
  }
  DhtLog().info << "dht: acted on a reach mark peer=" << logging::LogId(peer_id)
                << " at=" << logging::LogAddress(address) << " fails_in_row=" << fails_in_row
                << " outcome=" << (gone ? "gone" : "held_down");
}

void DhtClient::RemoveGone(const DhtContact& contact) {
  if (table_.Contains(contact.peer_id)) {
    table_.Remove(contact.peer_id);
    NoteMarkActedOn(contact.peer_id, contact.multiaddr, /*gone=*/true);
  }
}

void DhtClient::OnLinkEvent(const pp::amp::LinkEvent& event) {
  const std::string& peer_id = event.peer_id;
  // A link in: the peer came to this host, from where it is now. A link this host dialled carries an ask of its own,
  // whose answer moves the entry (NoteAnswered).
  if (event.kind != pp::amp::LinkEvent::Kind::Connected || event.outbound || !IsStarted() || !config_.participate ||
      peer_id.empty() || peer_id == config_.local_peer_id || !event.remote) {
    return;
  }
  // An entry or a replacement only: a peer the table does not know is nothing to follow.
  const std::optional<DhtContact> entry = table_.FindKnown(peer_id);
  if (!entry) {
    return;
  }
  // Up at another address than the entry's: where the entry dials it may be where it was, not where it is. An address
  // that cannot be compared (a relayed link, a hostname) differs from nothing.
  const auto at = pp::amp::ParseAdpMultiaddr(entry->multiaddr);
  if (!at || at->IsHostname() ||
      (at->endpoint.family == event.remote->family && at->endpoint.addr == event.remote->addr &&
       at->endpoint.port == event.remote->port)) {
    return;
  }
  // Once a peer in its hold: a peer linking in again and again, from wherever, takes one ask of the ceiling a hold.
  const int64_t now = clocks_.SteadyMs();
  if (follow_holds_.Held(peer_id, now)) {
    return;
  }
  if (!upkeep_asks_.Take(now)) {
    std::lock_guard lock(stats_mutex_);
    ++follow_dropped_; // dropped, not queued, and the peer not held: the next link in asks again
    return;
  }
  follow_holds_.Asked(peer_id, now);
  {
    std::lock_guard lock(stats_mutex_);
    ++follow_asks_;
  }
  AskToFollow(peer_id, event.handle);
}

void DhtClient::AskToFollow(const std::string& peer_id, const pp::amp::LinkHandle link) {
  // find_peer for itself, sent to itself: its server answers its own record (no new wire). Over that link alone, never
  // dialled, and holding nothing: the channel closes with the answer, or at the one timeout, and the link idles out as
  // it would (docs/DHT.md § 4.2b). The host's own work, not yielding.
  common::Object request;
  request.set("op", "find_peer");
  request.set("req_id", util::GenerateUuid());
  request.set("version", int64_t{kDhtWireVersion});
  request.set("peer_id", peer_id);
  Rpc(
      peer_id, request,
      [this, peer_id, link](RpcRoe resp) {
        if (!resp) {
          return; // no answer: its hold stays as it is (a silent peer is not taken for one that answered)
        }
        // An answer that moved nothing doubles the peer's hold; one that moved its entry puts it back to the first.
        if (TakeFollowAnswer(peer_id, link, *resp)) {
          follow_holds_.Moved(peer_id);
        } else {
          follow_holds_.MovedNothing(peer_id);
        }
      },
      RpcOptions{.on_link = link});
}

bool DhtClient::TakeFollowAnswer(const std::string& peer_id, const pp::amp::LinkHandle link,
                                 const common::Object& response) {
  if (response.getString("op").value_or("") != "find_peer_result") {
    return false;
  }
  bool saw_bad = false;
  std::optional<PeerRoutingRecord> self_answer;
  const DhtLookupAnswer answer = ReadRecords(peer_id, response, peer_id, saw_bad, self_answer);
  if (saw_bad) {
    NoteSoftReputationBad(peer_id);
  }
  // Its own signed record only: verified under the key its session proved, and naming it.
  if (!answer.record || !answer.self_answer) {
    return false;
  }
  const PeerRoutingRecord& record = *answer.record;
  const std::optional<PeerRoutingRecord> held = Held(peer_id);
  if (held && record.seq < held->seq) {
    std::lock_guard lock(stats_mutex_);
    ++follow_not_newer_; // an older record: nothing changes
    return false;
  }
  // One at the seq held (its STORE here, or a lookup's find, came first) is not kept again; it moves the entry by the
  // same rule as a newer one.
  if (!held || record.seq > held->seq) {
    found_.Put(DhtFoundRecords::kSelf, record);
    // Its word, not a proof: only this host's own completed dial proves the address.
    if (const std::string dial = PeerRoutingRecordDialAddr(record); !dial.empty()) {
      (void)runtime_.RegisterEndpoint(peer_id, dial, kNotProved);
    }
  }
  // The entry moves only to an address on the IP of the link the answer came over (AddressOnLink): where the peer was
  // just seen, whatever else its record names.
  const std::optional<pp::amp::LinkSnapshotEx> on = runtime_.SnapshotOf(link);
  const std::string to = on ? AddressOnLink(peer_id, *on, &record.multiaddrs) : std::string();
  if (to.empty()) {
    std::lock_guard lock(stats_mutex_);
    ++follow_not_there_;
    return false;
  }
  const std::optional<DhtContact> entry = table_.FindKnown(peer_id);
  // Counted from now on under that link's network, as any entry heard from (DhtRoutingTable::Readdress).
  if (!entry || SameAddress(entry->multiaddr, to) || !table_.Readdress(peer_id, to, NetworkOfLink(*on))) {
    return false;
  }
  {
    std::lock_guard lock(stats_mutex_);
    ++follow_moved_;
  }
  DhtLog().info << "dht: an entry follows its peer peer=" << logging::LogId(peer_id)
                << " from=" << logging::LogAddress(entry->multiaddr) << " to=" << logging::LogAddress(to)
                << " seq=" << record.seq;
  return true;
}

void DhtClient::SweepIfDue() {
  const int64_t now = clocks_.SteadyMs();
  if (!IsStarted() || (!config_.reach_held_down && !config_.reach_gone) || now < next_sweep_ms_) {
    return;
  }
  next_sweep_ms_ = now + int64_t{kSweepSeconds} * 1000;
  SweepHeldDown();
}

void DhtClient::SweepHeldDown() {
  if (!config_.reach_held_down && !config_.reach_gone) {
    return;
  }
  // Entries the reach record says are gone leave the table (a replacement moves in) — D5. One held down and not gone
  // stays, passed over by the walks until the record lets it be dialled again (docs/DHT.md § 4.2).
  for (const DhtContact& contact : table_.Closest(table_.SelfKey(), table_.Size())) {
    if (Gone(contact.peer_id)) {
      RemoveGone(contact);
    }
  }
}

void DhtClient::RefreshIfDue() {
  if (!IsStarted() || !config_.participate) {
    return;
  }
  const int64_t now = clocks_.SteadyMs();
  if (now < next_refresh_check_ms_) {
    return;
  }
  next_refresh_check_ms_ = now + int64_t{kRefreshCheckSeconds} * 1000;
  if (now >= refresh_window_end_ms_) {
    refresh_window_end_ms_ = now + int64_t{3600} * 1000;
    refreshes_in_window_ = 0;
  }
  // A bucket nobody in it was heard from for an hour: walk to one of its contacts — its key is
  // in the bucket's range, so the walk meets that part of the space (and checks the contact).
  const int64_t now_ms = clocks_.SteadyMs();
  for (const int bucket : table_.StaleBuckets(now_ms - kStaleBucketMs)) {
    if (refreshes_in_window_ >= kMaxRefreshesPerHour) {
      return;
    }
    const auto in_bucket = table_.InBucket(bucket);
    if (in_bucket.empty()) {
      continue;
    }
    ++refreshes_in_window_;
    Walk(in_bucket[static_cast<size_t>(now_ms) % in_bucket.size()].peer_id,
         DhtLookup::Limits::WalkToClosest(table_.K()), [](DhtLookup::Outcome) {});
  }
}

void DhtClient::FindPeer(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done) {
  FindPeerIn(Lookup(), target_peer_id, std::move(on_done));
}

void DhtClient::FindPeerAfterMiss(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done) {
  const std::optional<PeerRoutingRecord> held = IsStarted() ? Held(target_peer_id) : std::nullopt;
  if (!held) {
    FindPeerIn(Lookup(), target_peer_id, std::move(on_done)); // nothing held: nothing to look past
    return;
  }
  const auto nothing_newer = [this, target_peer_id](PeerRoutingRecord record) {
    {
      std::lock_guard lock(stats_mutex_);
      ++after_miss_nothing_newer_;
    }
    DhtFindPeerResult result;
    result.peer_id = target_peer_id;
    result.record = std::move(record);
    result.from_cache = true;
    result.nothing_newer = true;
    return FindPeerRoe(std::move(result));
  };
  {
    // One a target a minute: a peer that is gone costs one walk a minute however often it is dialled.
    const int64_t now_ms = clocks_.SteadyMs();
    std::lock_guard lock(not_found_mutex_);
    std::erase_if(after_miss_until_ms_, [&](const auto& entry) { return entry.second <= now_ms; });
    if (!after_miss_until_ms_.emplace(target_peer_id, now_ms + kNotFoundCacheMs).second) {
      on_done(nothing_newer(*held));
      return;
    }
  }
  {
    std::lock_guard lock(stats_mutex_);
    ++after_miss_lookups_;
  }
  const int64_t floor = held->seq;
  FindPeerIn(
      Lookup(), target_peer_id,
      [this, target_peer_id, floor, nothing_newer, on_done = std::move(on_done)](FindPeerRoe found) {
        if (!found && found.error().GetCode() != Err::NotFound) {
          // No word on the target (refused here, nobody to ask, nobody answered, a helper's walk unfinished): the
          // minute's turn is not spent. NotFound is a full answer: a walk's or a helper's, or a helper's record at the
          // floor.
          std::lock_guard lock(not_found_mutex_);
          after_miss_until_ms_.erase(target_peer_id);
          on_done(std::move(found));
          return;
        }
        if (!found && found.error().GetCode() == Err::NotFound) {
          // Nobody had one newer: the record held (the newest this host knows of) is the answer, and says so.
          std::optional<PeerRoutingRecord> now = Held(target_peer_id);
          if (now && now->seq <= floor) {
            on_done(nothing_newer(std::move(*now)));
            return;
          }
          if (now) { // a newer one reached this host meanwhile (a STORE, another lookup)
            DhtFindPeerResult result;
            result.peer_id = target_peer_id;
            result.record = std::move(*now);
            result.from_cache = true;
            on_done(std::move(result));
            return;
          }
        }
        on_done(std::move(found));
      },
      floor);
}

void DhtClient::FindPeerIn(const DhtLookupMode mode, const std::string& target_peer_id,
                           std::function<void(FindPeerRoe)> on_done, const std::optional<int64_t> seq_floor) {
  if (!IsStarted()) {
    on_done(FindPeerRoe::error(Failure::Of(Err::NotStarted, "dht service not started")));
    return;
  }
  if (target_peer_id.empty()) {
    on_done(FindPeerRoe::error(Failure::Of(Err::InvalidRequest, "missing target peer_id")));
    return;
  }
  // After a miss (`seq_floor`), what is held is what failed: it does not answer (docs/DHT.md § 4.4).
  if (auto local = seq_floor ? std::nullopt : Held(target_peer_id)) {
    DhtFindPeerResult result;
    result.peer_id = target_peer_id;
    result.record = *local;
    result.from_cache = true;
    on_done(std::move(result));
    return;
  }

  const int max_inflight = config_.tunables.max_concurrent_lookups > 0 ? config_.tunables.max_concurrent_lookups : 4;
  int expected = inflight_lookups_.load(std::memory_order_relaxed);
  while (true) {
    if (expected >= max_inflight) {
      on_done(FindPeerRoe::error(Failure::Of(Err::ConcurrencyLimit, "dht find_peer concurrency limit")));
      return;
    }
    if (inflight_lookups_.compare_exchange_weak(expected, expected + 1, std::memory_order_acq_rel)) {
      break;
    }
  }

  const int64_t now_ms = clocks_.SteadyMs();
  {
    std::lock_guard lock(not_found_mutex_);
    std::erase_if(not_found_until_ms_, [&](const auto& entry) { return entry.second <= now_ms; });
    if (!seq_floor && not_found_until_ms_.contains(target_peer_id)) {
      inflight_lookups_.fetch_sub(1, std::memory_order_acq_rel);
      on_done(FindPeerRoe::error(Failure::Of(Err::NotFound, "find_peer: not found lately")));
      return;
    }
  }

  {
    std::lock_guard lock(stats_mutex_);
    ++find_peer_issued_;
  }
  if (mode == DhtLookupMode::Helped) {
    FindPeerHelped(target_peer_id, std::move(on_done), seq_floor);
    return;
  }
  // QueryPeers asks the query peers alone and follows no hints, as a host that does not take part does (§ 4.4).
  const bool wide = mode == DhtLookupMode::Walk;
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(table_.K());
  limits.seq_floor = seq_floor;
  Walk(
      target_peer_id, limits,
      [this, target_peer_id, on_done, seq_floor](WalkOutcome outcome) {
        inflight_lookups_.fetch_sub(1, std::memory_order_acq_rel);
        if (outcome.record) {
          found_.Put(DhtFoundRecords::kSelf, *outcome.record);
          if (outcome.no_way_here && !seq_floor) {
            // Its every way held down here, the walk asked on past it to its end, as a lookup after a miss does: the
            // one after the dial to it misses answers at once, with no second walk inside the minute (§ 4.4).
            std::lock_guard lock(not_found_mutex_);
            after_miss_until_ms_.insert_or_assign(target_peer_id, clocks_.SteadyMs() + kNotFoundCacheMs);
          }
          DhtFindPeerResult result;
          result.peer_id = target_peer_id;
          result.record = std::move(*outcome.record);
          on_done(std::move(result));
          return;
        }
        // Someone answered and nobody had it — not just our link down, nor one of the closest refused here (§ 4.4).
        // After a miss, nobody had one newer than the record held: not a miss to keep (a record is held).
        if (outcome.answered > 0 && !outcome.not_looked) {
          if (!seq_floor) {
            std::lock_guard lock(not_found_mutex_);
            not_found_until_ms_[target_peer_id] = clocks_.SteadyMs() + kNotFoundCacheMs;
          }
          on_done(FindPeerRoe::error(Failure::Of(Err::NotFound, "find_peer not found")));
          return;
        }
        on_done(FindPeerRoe::error(
            outcome.asked == 0 ? Failure::Of(Err::InvalidRequest, "no dht query peers configured")
            : outcome.answered == 0 && outcome.said == 0 && outcome.asked > outcome.not_asked + outcome.ended_here
                ? Failure::Of(Err::NobodyAnswered, outcome.last_failure.message)
                : outcome.last_failure));
      },
      DhtFoundRecords::kSelf, std::chrono::milliseconds(kLookupBudgetMs), wide);
}

struct DhtClient::HelpedLookup {
  explicit HelpedLookup(std::vector<std::string> order) : round(std::move(order)) {}
  std::string target;
  /** Its way down the order of the helpers: who is asked now, and who counted as asked. */
  DhtHelpedRound round;
  /** Answered (io lane): nothing after it is told. */
  bool settled = false;
  /** Why no helper had it: what the last one asked answered, or that none could be asked. */
  Failure last = Failure::Of(Err::NoHelpers, "dht: no helper to ask");
  /** A helper replied, whatever it said (io lane): without one, a lookup whose asks left fails `NobodyAnswered`. */
  bool replied = false;
  std::function<void(FindPeerRoe)> done;
  /** Lets go of the ask in flight (RpcOptions::let_go). */
  std::shared_ptr<std::function<void()>> let_go;
  /** After a miss: a helper's record at or below it is none found, and the next helper is asked (§ 8.4). */
  std::optional<int64_t> seq_floor;
};

void DhtClient::FindPeerHelped(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done,
                               const std::optional<int64_t> seq_floor) {
  auto lookup = std::make_shared<HelpedLookup>(helpers_.OrderFor(target_peer_id, config_.helpers));
  lookup->target = target_peer_id;
  lookup->done = std::move(on_done);
  lookup->seq_floor = seq_floor;
  if (lookup->round.Empty()) {
    // The consumer chose whom its lookups go to: no falling back to the query peers (docs/DHT.md § 8.4).
    FinishHelped(lookup, FindPeerRoe::error(Failure::Of(Err::NoHelpers, "dht: no helpers listed")));
    return;
  }
  // The whole lookup ends by its budget: the ask still in flight is let go, so the helper's slot frees (its walk,
  // if it settles, answers this asker's next lookup from what it kept).
  runtime_.PostAfter(std::chrono::milliseconds(kHelpedLookupBudgetMs), timers_.Bind([this, lookup] {
    if (lookup->settled) {
      return;
    }
    const std::shared_ptr<std::function<void()>> let_go = std::move(lookup->let_go);
    {
      std::lock_guard lock(stats_mutex_);
      ++helped_lookups_out_of_time_;
      if (let_go) {
        ++helped_asks_; // the ask in flight, let go: it may have reached its helper
      }
    }
    // Asks left (one reached, or the one let go) and no helper replied: nobody answered (Err::NobodyAnswered).
    const bool nobody = !lookup->replied && (lookup->round.Asked() > 0 || let_go);
    FinishHelped(lookup, FindPeerRoe::error(Failure::Of(nobody ? Err::NobodyAnswered : Err::Timeout,
                                                        "dht: helped lookup out of time")));
    if (let_go && *let_go) {
      (*let_go)();
    }
  }));
  // Its state is the io lane's, where its answers and its budget run: it starts there too.
  if (runtime_.OnDriverThread()) {
    AskNextHelper(lookup);
    return;
  }
  runtime_.PostToIo(pp::amp::Named("ask a DHT helper", timers_.Bind([this, lookup] { AskNextHelper(lookup); })));
}

void DhtClient::AskNextHelper(const std::shared_ptr<HelpedLookup>& lookup) {
  if (lookup->settled) {
    return;
  }
  // A held helper is skipped, not asked: the bound on places looked at caps the skipping.
  if (const std::optional<std::string> helper =
          lookup->round.Next([this](const std::string& h) { return helpers_.Held(h) || NotServedHeld(h); })) {
    AskHelper(lookup, *helper);
    return;
  }
  FinishHelped(lookup, FindPeerRoe::error(lookup->round.Asked() == 0
                                              ? Failure::Of(Err::NoHelpers, "dht: no helper could be asked now")
                                          : lookup->replied ? lookup->last
                                                            : Failure::Of(Err::NobodyAnswered, lookup->last.message)));
}

void DhtClient::AskHelper(const std::shared_ptr<HelpedLookup>& lookup, const std::string& helper) {
  common::Object request;
  request.set("op", "find_peer");
  request.set("req_id", util::GenerateUuid());
  request.set("version", int64_t{kDhtWireVersion});
  request.set("peer_id", lookup->target);
  request.set("walk", true);
  lookup->let_go = std::make_shared<std::function<void()>>();
  Rpc(
      helper, std::move(request),
      [this, lookup, helper](RpcRoe answer) { OnHelperAnswer(lookup, helper, std::move(answer)); },
      RpcOptions{
          .timeout = std::chrono::milliseconds(kHelpedAskTimeoutMs), .hold_link = true, .let_go = lookup->let_go});
}

void DhtClient::OnHelperAnswer(const std::shared_ptr<HelpedLookup>& lookup, const std::string& helper, RpcRoe answer) {
  if (lookup->settled) {
    return;
  }
  lookup->let_go.reset();
  const auto pass_on = [this, &lookup](Failure why) {
    lookup->last = std::move(why);
    lookup->round.PassOn();
    AskNextHelper(lookup);
  };
  if (!answer && (IsLocalRefusal(answer.error().GetCode()) || EndedHere(answer.error()))) {
    // Refused here, or ended here (a helper listed with no address known, or held as serving no DHT): nothing reached
    // it, so the ask counts it as asked nowhere.
    pass_on(answer.error());
    return;
  }
  {
    std::lock_guard lock(stats_mutex_);
    ++helped_asks_;
  }
  lookup->round.Reached();
  if (!answer) {
    lookup->replied = lookup->replied || IsPeersWord(answer.error().GetCode()); // a refusal or a reply it cannot use
    pass_on(answer.error());
    return;
  }
  lookup->replied = true;
  const common::Object& response = *answer;
  if (response.getString("op").value_or("") != "find_peer_result") {
    if (response.getString("code").value_or("") == "rate_limited") {
      // Asked nothing for as long as it says, within the bounds; another type reads as absent (§ 8.1, § 8.4).
      helpers_.Hold(helper, response.getIf<int64_t>("retry_after_ms"));
    }
    pass_on(FailureFromErrorReply(response, "find_peer"));
    return;
  }
  bool saw_bad = false;
  std::optional<PeerRoutingRecord> self_answer;
  DhtLookupAnswer found = ReadRecords(helper, response, lookup->target, saw_bad, self_answer);
  if (saw_bad) {
    NoteSoftReputationBad(helper);
  }
  if (found.record && lookup->seq_floor && found.record->seq <= *lookup->seq_floor) {
    // No newer than the one held, which a dial already failed at: none found here, whatever the helper meant by it.
    pass_on(Failure::Of(Err::NotFound, "dht: the helper's record is no newer than the one held"));
    return;
  }
  if (found.record) {
    found_.Put(DhtFoundRecords::kSelf, *found.record);
    DhtFindPeerResult result;
    result.peer_id = lookup->target;
    result.record = std::move(*found.record);
    result.helper = helper;
    FinishHelped(lookup, std::move(result));
    return;
  }
  // Fields of another type read as absent (§ 8.1).
  const bool unfinished = response.getIf<bool>("unfinished").value_or(false);
  const bool walked = response.getIf<bool>("walked").value_or(false);
  if (walked && !unfinished && !saw_bad) {
    // One helper's word that nobody has it: a miss as any NotFound is, kept 60 s; ByTarget moves on (§ 8.4). After a
    // miss a record is held: nothing newer, not a miss to keep.
    if (!lookup->seq_floor) {
      std::lock_guard lock(not_found_mutex_);
      not_found_until_ms_[lookup->target] = clocks_.SteadyMs() + kNotFoundCacheMs;
    }
    helpers_.NoteNotFound(lookup->target);
    FinishHelped(lookup, FindPeerRoe::error(Failure::Of(Err::NotFound, "find_peer not found (helped)")));
    return;
  }
  if (unfinished && lookup->round.AskAgain()) {
    // Its walk still settles: asked once more at once, the ask waits for it (§ 8.2), rather than one more helper
    // learning the target.
    AskHelper(lookup, helper);
    return;
  }
  pass_on(saw_bad      ? Failure::Of(Err::ProtocolError, "dht: the helper answered a bad record")
          : unfinished ? Failure::Of(Err::Timeout, "dht: the helper's walk had not ended")
                       : Failure::Of(Err::Generic, "dht: the helper did not walk"));
}

void DhtClient::FinishHelped(const std::shared_ptr<HelpedLookup>& lookup, FindPeerRoe result) {
  if (lookup->settled) {
    return;
  }
  lookup->settled = true;
  inflight_lookups_.fetch_sub(1, std::memory_order_acq_rel);
  auto done = std::move(lookup->done);
  done(std::move(result));
}

std::optional<DhtClient::HelpHeld> DhtClient::HeldForAsker(const std::string& asker,
                                                           const std::string& target_peer_id) {
  const int64_t now_ms = clocks_.SteadyMs();
  // From memory for as long as a miss is (§ 8.2): an asker's own memory answers its repeats, so one after that is its
  // lookup after a miss, and it is walked again.
  if (auto found = found_.GetFoundSince(asker, target_peer_id, now_ms - kNotFoundCacheMs + 1)) {
    return HelpHeld{std::move(found)};
  }
  std::lock_guard lock(not_found_mutex_);
  std::erase_if(asker_not_found_until_ms_, [&](const auto& entry) { return entry.second <= now_ms; });
  if (asker_not_found_until_ms_.contains(AskerMissKey(asker, target_peer_id))) {
    return HelpHeld{};
  }
  return std::nullopt;
}

void DhtClient::WalkForAsker(const std::string& asker, const std::string& target_peer_id,
                             const std::chrono::milliseconds budget, std::function<void(HelpWalked)> done) {
  if (!IsStarted() || !config_.participate || asker.empty() || target_peer_id.empty()) {
    done({});
    return;
  }
  {
    std::lock_guard lock(stats_mutex_);
    ++help_walks_;
  }
  // A record found for this asker before: the walk looks past it for a newer one, as the asker's own does after a miss.
  std::optional<PeerRoutingRecord> held = found_.Get(asker, target_peer_id);
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(table_.K());
  if (held) {
    limits.seq_floor = held->seq;
  }
  Walk(
      target_peer_id, limits,
      [this, asker, target_peer_id, held, done = std::move(done)](WalkOutcome outcome) {
        if (outcome.record) {
          found_.Put(asker, *outcome.record);
          done({std::move(outcome.record), true});
          return;
        }
        if (held && outcome.answered > 0 && !outcome.not_looked) {
          // Nobody had one newer: the one held for it, the newest known, answers it (and its repeats for a minute).
          found_.Put(asker, *held);
          done({held, true});
          return;
        }
        if (outcome.answered == 0) {
          done({}); // nobody answered: not walked, and nothing kept
          return;
        }
        if (outcome.not_looked) {
          // One of the closest was refused here, never asked: no miss, and nothing kept (docs/DHT.md § 8.2).
          {
            std::lock_guard lock(stats_mutex_);
            ++help_walks_not_looked_;
          }
          done({});
          return;
        }
        { // someone answered and nobody had it: this asker's miss, for this asker only
          std::lock_guard lock(not_found_mutex_);
          asker_not_found_until_ms_[AskerMissKey(asker, target_peer_id)] = clocks_.SteadyMs() + kNotFoundCacheMs;
        }
        done({std::nullopt, true});
      },
      asker, budget);
}

bool DhtClient::TakeHelpDial(const std::string& network) {
  constexpr int64_t kMinuteMs = 60 * 1000;
  const int64_t now_ms = clocks_.SteadyMs();
  std::lock_guard lock(help_dials_mutex_);
  // Dials older than a minute go, and a network with none left with them. A loop, not erase_if: its predicate must not
  // change what it looks at (and some standard libraries hand it the element as const).
  for (auto it = help_dials_.begin(); it != help_dials_.end();) {
    std::deque<int64_t>& begun = it->second;
    while (!begun.empty() && now_ms - begun.front() >= kMinuteMs) {
      begun.pop_front();
    }
    it = begun.empty() ? help_dials_.erase(it) : std::next(it);
  }
  std::deque<int64_t>& begun = help_dials_[network];
  if (begun.size() >= kHelpDialsPerNetworkPerMinute) {
    std::lock_guard stats_lock(stats_mutex_);
    ++help_dials_paced_;
    return false;
  }
  begun.push_back(now_ms);
  return true;
}

std::string DhtClient::AskerMissKey(const std::string& asker, const std::string& target_peer_id) {
  return asker + '\n' + target_peer_id;
}

void DhtClient::Walk(const std::string& target_peer_id, DhtLookup::Limits limits, std::function<void(WalkOutcome)> done,
                     const std::string& walked_for, const std::chrono::milliseconds budget, const bool wide) {
  const bool from_table = wide && config_.participate;
  // Only the host's own walks teach its table: an asker chooses a helped walk's target, so it would choose what the
  // table learns (docs/DHT.md § 8.2).
  const bool note_table = walked_for == DhtFoundRecords::kSelf;
  // Seeds: the query peers, never held down (in this host's own outage they bring it back), and (taking part) the
  // routing table's k closest to the target that are not passed over: one passed over leaves its place to the next
  // closest, so a target whose closest are all held down still walks from k entries (docs/DHT.md § 4.4). A query peer's
  // own table entry takes no place, and goes with the seeds: the lookup keeps its address there as one to ask the
  // query peer again at. Beyond them, a walk for a record keeps up to alpha more as its
  // reserve, drawn for the near peers that give it no answer.
  std::vector<DhtLookupCandidate> seeds;
  std::unordered_set<std::string> query_peer_ids;
  for (const std::string& peer_key : FilteredQueryPeerKeys()) {
    // An alias key (it carries a scheme) names its peer by the PeerId its link proved, as IsQueryPeer reads it.
    query_peer_ids.insert(peer_key.find(':') == std::string::npos ? peer_key
                                                                  : runtime_.SnapshotByDialKey(peer_key).peer_id);
    seeds.push_back({peer_key, std::nullopt, {}});
  }
  DhtLookupReserve reserve;
  if (from_table) {
    if (const auto target_key = DhtKeyOfPeerId(target_peer_id)) {
      DhtTableSeeds from = DhtSeedFromTable(
          table_.Closest(*target_key, table_.Size()), query_peer_ids, table_.K(),
          limits.stop_at_record ? limits.alpha : 0, [this, note_table](DhtContact& contact) {
            if (!SoftReputationAllows(contact.peer_id)) {
              return DhtTableSeat::Skip;
            }
            if (const std::optional<DhtReachMark> mark = MarkOf(contact.peer_id);
                mark && (!note_table || HoldsAt(*mark, contact.multiaddr))) {
              // Held down. A helped walk passes it over wherever it is. The host's own walk passes it over where its
              // mark holds it, and asks it where a signed record it holds names it, if that is elsewhere (a peer that
              // moved) (docs/DHT.md § 4.2).
              std::string elsewhere;
              if (const std::optional<PeerRoutingRecord> held = note_table ? Held(contact.peer_id) : std::nullopt) {
                for (const std::string& at : held->multiaddrs) {
                  if (pp::amp::PeerIdFromMultiaddr(at) == contact.peer_id && !HoldsAt(*mark, at)) {
                    elsewhere = at;
                    break;
                  }
                }
              }
              if (elsewhere.empty()) {
                NoteMarkActedOn(contact.peer_id, contact.multiaddr, /*gone=*/false);
                return DhtTableSeat::HeldDown;
              }
              contact.multiaddr = std::move(elsewhere);
            }
            return DhtTableSeat::Ask;
          });
      for (DhtLookupCandidate& seed : from.seeds) {
        seeds.push_back(std::move(seed));
      }
      reserve = std::move(from.reserve);
    }
  }
  auto last_failure = std::make_shared<std::pair<std::mutex, Failure>>();
  // NotFound is only a full answer's (FindPeerIn's own): a walk none of whose asks ended says no more than that.
  last_failure->second = Failure::Of(Err::Generic, "find_peer: no ask ended");
  auto refused = std::make_shared<std::atomic<size_t>>(0);
  auto said = std::make_shared<std::atomic<size_t>>(0);
  auto ended_here = std::make_shared<std::atomic<size_t>>(0);
  // A record whose every way this host holds down does not end the host's own walk: it is kept and the walk asks on
  // (docs/DHT.md § 4.4). A helped walk's record is for its asker, who dials it from its own place, and this host's
  // marks say only that this host cannot reach those ways: a helped walk ends on the first valid record. With the
  // reach record unwired nothing is held down.
  const bool judge_ways = note_table && limits.stop_at_record && static_cast<bool>(config_.reach_held_down);
  limits.follow_hints = limits.follow_hints && from_table;
  limits.budget = budget;
  limits.clocks = clocks_;
  // The lookup looks again when its asks turn slow (DhtLookup::kSlowAskMs), on the io lane where its answers come.
  limits.post_after = [this](const std::chrono::milliseconds delay, std::function<void()> wake) {
    (void)runtime_.PostAfter(delay, timers_.Bind(std::move(wake)));
  };
  DhtLookup::RunSkippingAt(
      target_peer_id, std::move(seeds), limits,
      [this, target_peer_id, last_failure, refused, said, ended_here, note_table, judge_ways](
          const DhtLookupCandidate& candidate, DhtLookup::AnswerCb answer) {
        if (!note_table) {
          std::lock_guard lock(stats_mutex_);
          ++help_asks_;
        }
        AskForPeer(candidate, target_peer_id, note_table,
                   [this, last_failure, refused, said, ended_here, answer, note_table,
                    judge_ways](CodedRoe<DhtLookupAnswer, Err> asked) {
                     if (asked) {
                       asked->no_way_here = judge_ways && asked->record && NoWayHere(*asked->record);
                       answer(std::move(*asked));
                       return;
                     }
                     if (IsRefusal(asked.error().GetCode())) {
                       refused->fetch_add(1, std::memory_order_acq_rel);
                     }
                     if (EndedHere(asked.error())) {
                       ended_here->fetch_add(1, std::memory_order_acq_rel); // no word of the peer's: nothing was sent
                     } else if (IsPeersWord(asked.error().GetCode())) {
                       said->fetch_add(1, std::memory_order_acq_rel);
                     }
                     {
                       std::lock_guard lock(last_failure->first);
                       last_failure->second = asked.error();
                     }
                     if (IsLocalRefusal(asked.error().GetCode())) {
                       // Refused here, before anything reached the peer: no fact about it (docs/DHT.md § 8.2).
                       {
                         std::lock_guard lock(stats_mutex_);
                         ++asks_refused_here_;
                         help_asks_refused_here_ += note_table ? 0 : 1;
                       }
                       answer(DhtLookupReply::NotAsked());
                       return;
                     }
                     answer(std::nullopt);
                   });
      },
      // A held-down peer named at an address it did not fail at is asked there by the host's own walks (a peer that
      // moved); a helped walk passes it over wherever it is named (docs/DHT.md § 4.2).
      [this, note_table](const std::string& peer_id, const std::string& address) {
        if (peer_id == config_.local_peer_id || !SoftReputationAllows(peer_id)) {
          return true;
        }
        const std::optional<DhtReachMark> mark = MarkOf(peer_id);
        if (!mark || (note_table && !HoldsAt(*mark, address))) {
          return false;
        }
        NoteMarkActedOn(peer_id, address, /*gone=*/false);
        return true;
      },
      [this, note_table, last_failure, refused, said, ended_here, done = std::move(done)](DhtLookup::Outcome outcome) {
        // A walk of this host's own: an entry whose every ask failed is asked once more, by a ping, before it leaves
        // (docs/DHT.md § 4.2). At the walk's end, not at the failure (the walk may still ask it at an address a hint
        // gives), and only when someone answered: a host whose own network went must not empty its table.
        if (note_table && outcome.answered > 0 && !outcome.failed.empty()) {
          PingFailedAsks(outcome.failed);
        }
        WalkOutcome out;
        static_cast<DhtLookup::Outcome&>(out) = std::move(outcome);
        {
          std::lock_guard lock(last_failure->first);
          out.last_failure = last_failure->second;
        }
        out.refused = refused->load(std::memory_order_acquire);
        out.said = said->load(std::memory_order_acquire);
        out.ended_here = ended_here->load(std::memory_order_acquire);
        done(std::move(out));
      },
      std::move(reserve));
}

DhtLookupAnswer DhtClient::ReadRecords(const std::string& peer_key, const common::Object& response,
                                       const std::string& target_peer_id, bool& saw_bad,
                                       std::optional<PeerRoutingRecord>& self_answer) {
  DhtLookupAnswer answer;
  const pp::amp::LinkSnapshotEx answering_link = runtime_.SnapshotByDialKey(peer_key);
  const std::string responder = answering_link.peer_id;
  const int64_t now_sec = clocks_.WallSeconds();
  if (const common::Array* records = response.getArray("records")) {
    for (const common::Value& item : records->elements) {
      const common::Object* obj = common::asObject(item);
      if (!obj) {
        saw_bad = true;
        continue;
      }
      auto parsed = PeerRoutingRecordFromObject(*obj);
      if (!parsed && parsed.error().GetCode() != PeerRoutingRecordErr::Malformed) {
        // A newer record or algorithm (update needed), or a v1 one (older): skipped, and not counted against
        // the peer — a version, not misbehaviour.
        std::lock_guard lock(stats_mutex_);
        ++(parsed.error().GetCode() == PeerRoutingRecordErr::Older ? records_older_ : records_update_needed_);
        continue;
      }
      if (!parsed || parsed->peer_id != target_peer_id) {
        saw_bad = true;
        continue;
      }
      if (PeerRoutingRecordExpired(*parsed, now_sec)) {
        continue; // stale, or our clocks differ — not misbehaviour
      }
      bool from_subject = false;
      if (!responder.empty() && responder == target_peer_id) {
        // Its subject answered: the session proved the key; the signature must hold.
        const pp::amp::ByteVector key = runtime_.RemoteIdentity(answering_link.handle);
        auto own_key = PeerRoutingPublicKeyB64(key);
        if (!own_key || !VerifyPeerRoutingRecord(*parsed, key)) {
          saw_bad = true;
          continue;
        }
        parsed->public_key_b64 = std::move(*own_key);
        from_subject = true;
      } else if (parsed->public_key_b64.empty()) {
        saw_bad = true; // every node serves a record with its key: one without is malformed
        continue;
      } else if (!VerifyPeerRoutingRecordStandalone(*parsed)) {
        saw_bad = true; // carries a key, and does not check out
        continue;
      }
      if (PeerRoutingRecordHasUnknownCritical(*parsed)) {
        // It verifies, and says we must understand something we do not: update needed, not used.
        std::lock_guard lock(stats_mutex_);
        ++records_update_needed_;
        continue;
      }
      if (from_subject) {
        self_answer = *parsed;
      }
      // A self answer always wins over another's, whatever the seq: a third party cannot
      // suppress a legitimate self answer by racing it with a higher seq.
      if (!answer.record || (from_subject && !answer.self_answer) ||
          (from_subject == answer.self_answer && parsed->seq > answer.record->seq)) {
        answer.record = std::move(*parsed);
        answer.self_answer = from_subject;
      }
    }
  }
  return answer;
}

void DhtClient::AskForPeer(const DhtLookupCandidate& candidate, const std::string& target_peer_id,
                           const bool note_table, std::function<void(CodedRoe<DhtLookupAnswer, Err>)> done) {
  const std::string& peer_key = candidate.peer_key;
  // Where a hint's address is dialled, the session proves the PeerId: at a wrong address nobody answers as it.
  std::string preferred_before; // a retry's: put back first if nobody answered at the hint's address
  bool registered = false;      // none was known for the peer
  // A held-down peer the host's own walk asks at an address it did not fail at (a hint's, or a record's: a peer that
  // moved): dialled there alone, unproven, so a failure there tries no address the mark stands on and the record takes
  // nothing from it, while a handshake completed there makes it Live. If nobody answers, the dial book is put back as
  // it was known: the address dialled first before, then those the mark failed at (docs/DHT.md § 4.2).
  std::optional<std::vector<std::string>> put_back;
  if (note_table && !candidate.hint_addr.empty()) {
    if (const std::optional<DhtReachMark> mark = MarkOf(peer_key); mark && !HoldsAt(*mark, candidate.hint_addr)) {
      put_back.emplace();
      if (std::optional<std::string> before = runtime_.PreferredMultiaddr(peer_key)) {
        put_back->push_back(std::move(*before));
      }
      for (const std::string& at : mark->failed_at) {
        if (std::find(put_back->begin(), put_back->end(), at) == put_back->end()) {
          put_back->push_back(at);
        }
      }
      std::erase(*put_back, candidate.hint_addr);
      (void)runtime_.RegisterEndpoints(peer_key, {candidate.hint_addr}, kNotProved);
      std::lock_guard lock(stats_mutex_);
      ++reach_held_asked_elsewhere_;
    }
  }
  if (!candidate.hint_addr.empty() && !put_back) {
    const pp::amp::PeerLinkSnapshot link = runtime_.GetLinkSnapshot(peer_key);
    if (!link.has_endpoint) {
      (void)runtime_.RegisterEndpoint(peer_key, candidate.hint_addr, kNotProved);
      registered = true;
    } else if (candidate.after_failure && link.phase != pp::amp::PeerLinkPhase::Connected &&
               link.multiaddr != candidate.hint_addr) {
      // Asked again after a failure (it may have moved): the hint's address is dialled first. A hint is not signed,
      // so if nobody answers there, the address dialled first before is again (the hint's stays a later candidate).
      preferred_before = link.multiaddr;
      (void)runtime_.RegisterEndpoint(peer_key, candidate.hint_addr, kNotProved);
    }
  }
  if (!note_table && (registered || !preferred_before.empty())) {
    // A helped walk's asker chose its target, so it chose which hints are dialled: when the ask ends, answered or
    // not, the dial book is put back as the walk found it (a link it made stays, as Amp's rule is), unless another
    // address was registered for the peer meanwhile (docs/DHT.md § 8.2).
    done = [this, peer_key, hint = candidate.hint_addr, preferred_before,
            done = std::move(done)](CodedRoe<DhtLookupAnswer, Err> asked) {
      // A record held for the peer that names the hint's address keeps it: the subject's own word made it first.
      if (runtime_.PreferredMultiaddr(peer_key) == hint && !HeldNames(peer_key, hint)) {
        if (preferred_before.empty()) {
          runtime_.UnregisterEndpoint(peer_key);
        } else {
          (void)runtime_.RegisterEndpoint(peer_key, preferred_before, kNotProved);
        }
      }
      done(std::move(asked));
    };
  }
  if (!note_table && !runtime_.IsConnected(peer_key) &&
      !TakeHelpDial(NetworkOfAddress(runtime_.PreferredMultiaddr(peer_key).value_or("")))) {
    // An asker chose the target, so it steers which networks the walk dials: paced per network (docs/DHT.md § 6).
    done(CodedRoe<DhtLookupAnswer, Err>::error(Failure::Of(Err::ConcurrencyLimit, "dht help dials to it paced")));
    return;
  }
  common::Object request;
  request.set("op", "find_peer");
  request.set("req_id", util::GenerateUuid());
  request.set("version", int64_t{kDhtWireVersion});
  request.set("peer_id", target_peer_id);
  auto on = std::make_shared<pp::amp::LinkHandle>();
  Rpc(
      peer_key, request,
      [this, peer_key, target_peer_id, note_table, hint = candidate.hint_addr, preferred_before, registered, put_back,
       on, done = std::move(done)](RpcRoe resp) {
        if (!resp) {
          // Nobody answered at the hint's address: it does not stay the peer's first for the host's other jobs. Only
          // while it is still first: an address registered since (a record found) stays. A helped walk's ask puts the
          // book back on any end (above).
          const bool hint_first =
              !runtime_.IsConnected(peer_key) && runtime_.PreferredMultiaddr(peer_key).value_or("") == hint;
          // A record held for the peer that names the hint's address keeps it: the subject's own word made it first.
          if (hint_first && !HeldNames(peer_key, hint)) {
            if (put_back) {
              if (put_back->empty()) {
                runtime_.UnregisterEndpoint(peer_key);
              } else {
                (void)runtime_.RegisterEndpoints(peer_key, *put_back, kNotProved);
              }
            } else if (!preferred_before.empty()) {
              (void)runtime_.RegisterEndpoint(peer_key, preferred_before, kNotProved);
            } else if (registered && note_table) {
              runtime_.UnregisterEndpoint(peer_key);
            }
          }
          done(CodedRoe<DhtLookupAnswer, Err>::error(resp.error()));
          return;
        }
        if (resp->getString("op").value_or("") != "find_peer_result") {
          done(CodedRoe<DhtLookupAnswer, Err>::error(FailureFromErrorReply(*resp, "find_peer")));
          return;
        }
        bool saw_bad = false;
        std::optional<PeerRoutingRecord> self_answer; // the responder's own, verified
        DhtLookupAnswer answer = ReadRecords(peer_key, *resp, target_peer_id, saw_bad, self_answer);
        answer.closer = DhtCloserPeersFromResponse(*resp);
        if (saw_bad) {
          NoteSoftReputationBad(peer_key); // the server's own act, whoever the walk was for
        } else if (note_table) {
          NoteAnswered(*resp, self_answer, *on);
          NoteCandidates(peer_key, answer.closer); // the host's own walks only (§ 4.2a, § 8.2)
        }
        done(std::move(answer));
      },
      // A helped walk's ask is yielding work: its dial and link give way to the host's own (docs/DHT.md § 8.2).
      RpcOptions{.work = note_table ? pp::amp::LinkWork::Own : pp::amp::LinkWork::Yielding, .link_out = on});
}

DhtClient::Stats DhtClient::OutboundStats() const {
  Stats stats;
  {
    std::lock_guard lock(stats_mutex_);
    stats.find_peer_issued = find_peer_issued_;
    stats.after_miss_lookups = after_miss_lookups_;
    stats.after_miss_nothing_newer = after_miss_nothing_newer_;
    stats.soft_reputation_skips = soft_reputation_skips_;
    stats.asks_refused_here = asks_refused_here_;
    stats.self_publishes = self_publishes_;
    stats.last_publish_targets = last_publish_targets_;
    stats.records_update_needed = records_update_needed_;
    stats.records_older = records_older_;
    stats.help_walks = help_walks_;
    stats.help_dials_paced = help_dials_paced_;
    stats.candidate_pings = candidate_pings_;
    stats.candidates_admitted = candidates_admitted_;
    stats.failed_ask_pings = failed_ask_pings_;
    stats.help_walks_not_looked = help_walks_not_looked_;
    stats.help_asks = help_asks_;
    stats.help_asks_refused_here = help_asks_refused_here_;
    stats.helped_asks = helped_asks_;
    stats.helped_lookups_out_of_time = helped_lookups_out_of_time_;
    stats.reach_marks_acted_on = reach_marks_acted_on_;
    stats.reach_gone_removed = reach_gone_removed_;
    stats.reach_held_asked_elsewhere = reach_held_asked_elsewhere_;
    stats.follow_asks = follow_asks_;
    stats.follow_moved = follow_moved_;
    stats.follow_dropped = follow_dropped_;
    stats.follow_not_newer = follow_not_newer_;
    stats.follow_not_there = follow_not_there_;
  }
  stats.lookup = Lookup();
  stats.helper_order = HelperOrder();
  stats.helpers_held = helpers_.HeldCount();
  stats.publish_backoff_seconds = publish_backoff_seconds_.load(std::memory_order_acquire);
  stats.publish_settle_seconds = publish_settle_seconds_.load(std::memory_order_acquire);
  std::lock_guard lock(reputation_mutex_);
  const int64_t now = clocks_.SteadyMs();
  for (const auto& [peer, rep] : soft_reputation_) {
    (void)peer;
    if (now < rep.cooldown_until_ms) {
      ++stats.soft_reputation_penalized_peers;
    }
  }
  return stats;
}

} // namespace pp::mesh
