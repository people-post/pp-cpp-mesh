#include "mesh/dht/serve/DhtServer.h"

#include "amp/link/InboundReply.h"
#include "amp/link/NamedTask.h"
#include "mesh/l4/shared/WireVersion.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/serve/DhtHelpLimiter.h"
#include "common/ValueJson.h"
#include "crypto/AlgId.h"
#include "crypto/SodiumUtil.h"
#include "common/Lifetime.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
namespace pp::mesh {
namespace {

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

void RunWorker(const DhtServer::WorkerPost& post_worker, std::function<void()> task) {
  if (post_worker) {
    post_worker(std::move(task));
  } else {
    task();
  }
}

common::Object MakeErrorResponse(const std::string& req_id, const std::string& code, const std::string& message) {
  common::Object object;
  object.set("op", "error");
  object.set("req_id", req_id);
  object.set("version", int64_t{kDhtWireVersion});
  object.set("code", code);
  object.set("message", message);
  return object;
}

/** A record's `public_key_b64` names the sender's key: the same typed blob, whatever its base64 spelling. */
bool SameTypedKey(const std::string& record_key_b64, const std::string& own_key_b64) {
  auto record_key = crypto::Base64Decode(record_key_b64);
  auto own_key = crypto::Base64Decode(own_key_b64);
  return record_key && own_key && *record_key == *own_key;
}

/** `signature_algs` on a record's `bad_version`: the names of the signature algorithms this build verifies. */
common::Value SignatureAlgNames() {
  const crypto::AlgInfo* alg = crypto::FindAlg(crypto::AlgKind::kSignature, crypto::kSignatureAlgMlDsa65);
  return common::makeArray({common::Value(std::string(alg ? alg->name : "ml-dsa-65"))});
}

common::Value RecordsToJsonArray(const std::vector<PeerRoutingRecord>& records) {
  std::vector<common::Value> elements;
  elements.reserve(records.size());
  for (const PeerRoutingRecord& record : records) {
    elements.emplace_back(std::make_shared<common::Object>(PeerRoutingRecordToObject(record)));
  }
  return common::makeArray(std::move(elements));
}

} // namespace

struct DhtServer::Impl {
  explicit Impl(DhtClocks handed) : clocks(std::move(handed)), limiter(60, 60, clocks), help_limiter({}, clocks) {}

  DhtClocks clocks;
  pp::amp::AmpRuntime* runtime = nullptr;
  DhtRecordStore* store = nullptr;
  const DhtRoutingTable* table = nullptr;
  NoteHeard note_heard;
  WorkerPost post_worker;
  /** Answers say whether we take part (a peer is admitted from its answers only if it does). */
  std::atomic<bool> participate{false};
  std::atomic<bool> stopped{false};
  /** Guards protocol-handler raw Impl* past Stop (docs/LIFETIME.md; cpp-source-layout § 12 rule 7). */
  pp::Lifetime deferred;
  std::string local_peer_id;
  DhtRateLimiter limiter; // after clocks: built from them
  /** Walking for askers (§ 8.2): `help` set and taking part. */
  std::atomic<bool> help{false};
  DhtHelpLimiter help_limiter; // after clocks too
  HelpWalks help_walks;        // set before Start
  /** The helped asks waiting for their walk, by slot: answered once, or closed by Stop. */
  std::mutex helped_mutex;
  std::unordered_map<uint64_t, std::shared_ptr<pp::amp::InboundReply>> helped;

  /** Stop: the helped asks still open are closed now, so their links go as they would have; nothing answers them. */
  void CloseHelped() {
    std::unordered_map<uint64_t, std::shared_ptr<pp::amp::InboundReply>> open;
    {
      std::lock_guard lock(helped_mutex);
      open.swap(helped);
    }
    for (auto& [slot, reply] : open) {
      reply->Close();
    }
  }
  mutable std::mutex priority_mutex;
  std::function<DhtHelpPriority(const std::string&)> help_priority;
  mutable std::mutex stats_mutex;
  Stats stats;

  bool Helps() const {
    return help.load(std::memory_order_acquire) && participate.load(std::memory_order_acquire) && help_walks.held &&
           help_walks.walk;
  }

  DhtHelpPriority PriorityOf(const std::string& asker) const {
    std::function<DhtHelpPriority(const std::string&)> hook;
    {
      std::lock_guard lock(priority_mutex);
      hook = help_priority;
    }
    return hook ? hook(asker) : DhtHelpPriority::Stranger;
  }

  template <typename Field>
  void Count(Field field) {
    std::lock_guard lock(stats_mutex);
    ++(stats.*field);
  }

  /** A `find_peer_result` that a walk for this asker answers: no hints, the asker that set `walk` follows none. */
  common::Object WalkAnswer(const std::string& req_id, const std::string& target,
                            const std::optional<PeerRoutingRecord>& record, const bool walked) const {
    common::Object answer;
    answer.set("op", "find_peer_result");
    answer.set("req_id", req_id);
    answer.set("version", int64_t{kDhtWireVersion});
    answer.set("peer_id", target);
    answer.set("records",
               RecordsToJsonArray(record ? std::vector<PeerRoutingRecord>{*record} : std::vector<PeerRoutingRecord>{}));
    answer.set("closer_peers", DhtCloserPeersToArray({}));
    answer.set("participant", participate.load(std::memory_order_acquire));
    answer.set("helps", true);
    answer.set("walked", walked);
    return answer;
  }

  /**
   * A `walk` ask the store could not answer (§ 8.2 steps 2–4): what a walk for this asker found or missed, else the
   * help limits, else a walk for it. Returns the answer to send now, or nullopt when a walk answers later.
   */
  std::optional<common::Object> Help(const std::shared_ptr<pp::amp::InboundReply>& reply,
                                     const std::shared_ptr<pp::amp::ChannelSession>& session, const std::string& req_id,
                                     const std::string& target, const std::string& asker,
                                     const pp::amp::LinkHandle handle, const int64_t arrival_ms) {
    if (auto held = help_walks.held(asker, target)) {
      Count(&Stats::help_answered_held);
      return WalkAnswer(req_id, target, held->record, !held->record.has_value());
    }
    const int64_t left_ms = kHelpWalkDeadlineMs - (runtime->NowMs() - arrival_ms);
    DhtHelpLimiter::Admission admission;
    if (left_ms <= 0) { // it waited out its deadline in the worker's queue: no walk fits
      admission.retry_after_ms = 1000;
      admission.refused_by = DhtHelpLimiter::Limit::Helper;
    } else {
      const std::optional<pp::amp::LinkSnapshotEx> link = runtime->SnapshotOf(handle);
      const DhtHelpPriority priority = PriorityOf(asker);
      admission = help_limiter.Admit({asker, link ? NetworkOfLink(*link) : std::string(), priority});
      if (admission.admitted) {
        Count(priority == DhtHelpPriority::Known ? &Stats::help_walks_known : &Stats::help_walks_strangers);
      }
    }
    if (!admission.admitted) {
      switch (admission.refused_by) {
        case DhtHelpLimiter::Limit::Helper:
          Count(&Stats::help_refused_helper);
          break;
        case DhtHelpLimiter::Limit::Strangers:
          Count(&Stats::help_refused_strangers);
          break;
        case DhtHelpLimiter::Limit::Network:
          Count(&Stats::help_refused_network);
          break;
        case DhtHelpLimiter::Limit::Asker:
          Count(&Stats::help_refused_asker);
          break;
      }
      common::Object refused = MakeErrorResponse(req_id, "rate_limited", "dht help limited");
      refused.set("retry_after_ms", admission.retry_after_ms);
      return refused;
    }

    // Nothing crosses the link while the walk runs, and a link neither end keeps a cadence on is let go after 5 s
    // silent (Amp's cold window): the channel holds its link warm while it waits. Only an admitted ask holds; every
    // way out closes the channel, which lets the link go: the answer, the deadline, the asker closing it, its read
    // timeout, and Stop (which closes the helped asks still open).
    runtime->PostToIo(pp::amp::Named("hold a helped ask's link",
                                     [session] { (void)session->SetKeepaliveTier(pp::amp::KeepaliveTier::Warm); }));
    {
      std::lock_guard lock(helped_mutex);
      helped.emplace(admission.slot, reply);
    }
    // Answered once: by the walk's end or by the deadline, whichever comes first; the slot is held until then.
    auto answer = deferred.Bind([this, reply, req_id, target, slot = admission.slot](
                                    std::optional<PeerRoutingRecord> record, const bool at_deadline) {
      {
        std::lock_guard lock(helped_mutex);
        if (helped.erase(slot) == 0) {
          return; // answered already, or closed by Stop
        }
      }
      help_limiter.Release(slot);
      if (at_deadline) {
        Count(&Stats::help_deadline_answers);
      }
      reply->Send(JsonToBody(common::DumpJson(WalkAnswer(req_id, target, record, true))));
      reply->Close();
    });
    runtime->PostAfter(std::chrono::milliseconds(left_ms), [answer] { answer(std::nullopt, true); });
    help_walks.walk(asker, target, std::chrono::milliseconds(left_ms),
                    [answer](std::optional<PeerRoutingRecord> record) { answer(std::move(record), false); });
    return std::nullopt;
  }

  /** IO lane for pp::amp::InboundReply. */
  pp::amp::InboundReply::IoPost IoPost() {
    return [rt = runtime](std::function<void()> task) { rt->PostToIo(std::move(task)); };
  }

  void HandleInboundOnLink(pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t channel_id) {
    if (stopped.load(std::memory_order_acquire) || !runtime || remote_peer_id.empty()) {
      return;
    }
    pp::amp::ByteVector remote_pk = runtime->RemoteIdentity(handle);
    auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    *session_holder = runtime->BindChannel(
        handle, channel_id,
        pp::amp::InboundReplyPolicy(
            pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kDhtServeReadTimeoutMs))),
        [this, handle, session_holder, remote_pk = std::move(remote_pk),
         remote_peer = remote_peer_id](Roe<std::vector<uint8_t>> frame) mutable {
          auto session = *session_holder;
          if (!session || !frame || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          auto body = std::move(*frame);
          // A helped walk's deadline counts from here, on the clock its timer runs on.
          const int64_t arrival_ms = runtime->NowMs();
          // Keep the channel open for the worker's reply (pp::amp::InboundReply.h); `reply` closes it.
          auto reply = pp::amp::MakeInboundReply(session, IoPost());
          RunWorker(post_worker, [this, handle, arrival_ms, reply, session, body = std::move(body),
                                  remote_pk = std::move(remote_pk), remote_peer = std::move(remote_peer)]() mutable {
            if (stopped.load(std::memory_order_acquire)) {
              return;
            }
            const std::string json_utf8(body.begin(), body.end());
            auto root = common::TryParseObject(json_utf8);
            if (!root) {
              common::Object resp = MakeErrorResponse("", "invalid_json", "invalid json");
              reply->Send(JsonToBody(common::DumpJson(resp)));
              reply->Close();
              return;
            }
            const std::string req_id = root->getString("req_id").value_or("");
            // Before the op and any crypto. Strict, as in v9.0.0 (a missing version is refused too); the refusal now
            // names the versions this node reads.
            const int version = static_cast<int>(root->getIf<int64_t>("version").value_or(0));
            if (version != kDhtWireVersion) {
              common::Object resp =
                  MakeErrorResponse(req_id, kBadVersionCode, "unsupported dht version " + std::to_string(version));
              SetSupportedVersions(resp, {kDhtWireVersion});
              reply->Send(JsonToBody(common::DumpJson(resp)));
              reply->Close();
              return;
            }
            const std::string op = root->getString("op").value_or("");
            common::Object response;
            if (op == "ping") {
              response.set("op", "pong");
              response.set("req_id", req_id);
              response.set("version", int64_t{kDhtWireVersion});
              response.set("peer_id", local_peer_id);
              response.set("participant", participate.load(std::memory_order_acquire));
              response.set("helps", Helps());
            } else if (op == "find_peer" || op == "store") {
              if (!limiter.Allow(remote_peer)) {
                {
                  std::lock_guard lock(stats_mutex);
                  ++stats.inbound_rate_limited;
                }
                response = MakeErrorResponse(req_id, "rate_limited", "dht rate limited");
              } else if (op == "find_peer") {
                {
                  std::lock_guard lock(stats_mutex);
                  ++stats.inbound_find_peer;
                }
                response.set("op", "find_peer_result");
                response.set("req_id", req_id);
                response.set("version", int64_t{kDhtWireVersion});
                const std::string peer_id = root->getString("peer_id").value_or("");
                const bool helps = Helps();
                // `walk` of another type reads as absent (§ 8.1).
                const bool walk = helps && root->getIf<bool>("walk").value_or(false);
                std::optional<PeerRoutingRecord> stored = store->Get(peer_id);
                if (walk && !stored && DhtKeyOfPeerId(peer_id)) {
                  std::optional<common::Object> now =
                      Help(reply, session, req_id, peer_id, remote_peer, handle, arrival_ms);
                  if (!now) {
                    return; // the walk answers
                  }
                  reply->Send(JsonToBody(common::DumpJson(*now)));
                  reply->Close();
                  return;
                }
                response.set("peer_id", peer_id);
                std::vector<PeerRoutingRecord> records;
                if (stored) {
                  records.push_back(std::move(*stored));
                }
                response.set("records", RecordsToJsonArray(records));
                std::vector<DhtCloserPeer> closer;
                if (const auto target_key = DhtKeyOfPeerId(peer_id)) {
                  const size_t n = std::min(table->K(), kDhtCloserPeers); // k_closer = k
                  for (DhtContact& contact : table->Closest(*target_key, n, remote_peer)) {
                    closer.push_back({std::move(contact.peer_id), std::move(contact.multiaddr)});
                  }
                }
                response.set("closer_peers", DhtCloserPeersToArray(closer));
                response.set("participant", participate.load(std::memory_order_acquire));
                response.set("helps", helps);
                if (walk) {
                  response.set("walked", false); // its subject STOREd it here
                }
              } else {
                {
                  std::lock_guard lock(stats_mutex);
                  ++stats.inbound_store;
                }
                std::string reject_code;
                std::string reject_text;
                bool ok = false;
                const common::Object* record_obj = root->getObject("record");
                if (!record_obj) {
                  reject_code = "missing_record";
                } else if (auto parsed = PeerRoutingRecordFromObject(*record_obj); !parsed) {
                  // A record this build cannot read: a typed refusal, before the signature check — a v1 record
                  // (older, below the floor), a newer version, or an algorithm this build does not know.
                  const PeerRoutingRecordErr err = parsed.error().GetCode();
                  if (err == PeerRoutingRecordErr::Malformed) {
                    reject_code = "invalid_record";
                  } else {
                    reject_code = kBadVersionCode;
                  }
                  reject_text = parsed.error().message;
                } else if (parsed->peer_id != remote_peer) {
                  reject_code = "not_self";
                } else if (PeerRoutingRecordExpired(*parsed, clocks.WallSeconds())) {
                  reject_code = "expired";
                } else if (auto verified = VerifyPeerRoutingRecord(*parsed, remote_pk); !verified) {
                  if (verified.error().GetCode() == PeerRoutingRecordErr::BadSignature) {
                    reject_code = "bad_signature";
                  } else {
                    reject_code = "invalid_record";
                  }
                } else if (PeerRoutingRecordHasUnknownCritical(*parsed)) {
                  // It verifies, but says this node must understand something it does not: update needed.
                  reject_code = kBadVersionCode;
                  reject_text = "unknown critical extension";
                } else if (auto own_key = PeerRoutingPublicKeyB64(remote_pk); !own_key) {
                  reject_code = "bad_key";
                } else if (!parsed->public_key_b64.empty() && !SameTypedKey(parsed->public_key_b64, *own_key)) {
                  reject_code = "bad_key";
                } else if (auto existing = store->Get(parsed->peer_id); existing && existing->seq > parsed->seq) {
                  reject_code = "seq_regression";
                } else if (parsed->public_key_b64 = *own_key; !store->Put(*parsed)) { // served checkable to anyone
                  reject_code = "store_failed";
                } else {
                  ok = true;
                }
                if (!ok) {
                  std::lock_guard lock(stats_mutex);
                  ++stats.store_rejected;
                } else if (note_heard) {
                  // It publishes, so it takes part; its own record says where to dial it.
                  if (auto stored = store->Get(remote_peer)) {
                    note_heard(remote_peer, PeerRoutingRecordDialAddr(*stored));
                  }
                }
                if (!ok && !reject_code.empty()) {
                  response = MakeErrorResponse(req_id, reject_code, reject_text.empty() ? reject_code : reject_text);
                  if (reject_code == kBadVersionCode) {
                    SetSupportedVersions(response, {kPeerRoutingRecordVersion, kPeerRoutingRecordRelaysOnlyVersion},
                                         "record_versions");
                    response.set("signature_algs", SignatureAlgNames());
                  }
                } else {
                  response.set("op", "store_result");
                  response.set("req_id", req_id);
                  response.set("version", int64_t{kDhtWireVersion});
                  response.set("ok", ok);
                }
              }
            } else {
              response = MakeErrorResponse(req_id, "unsupported_op", "unsupported op");
            }
            reply->Send(JsonToBody(common::DumpJson(response)));
            reply->Close();
          });
          return true;
        });
  }
};

DhtServer::DhtServer(pp::amp::AmpRuntime& runtime, DhtRecordStore& store, const DhtRoutingTable& table,
                     NoteHeard note_heard, WorkerPost post_worker, DhtClocks clocks)
    : impl_(std::make_unique<Impl>(std::move(clocks))), runtime_(runtime) {
  impl_->runtime = &runtime_;
  impl_->store = &store;
  impl_->table = &table;
  impl_->note_heard = std::move(note_heard);
  impl_->post_worker = std::move(post_worker);
}

DhtServer::~DhtServer() {
  Stop();
}

void DhtServer::Configure(const AmpDhtProtocolConfig& config) {
  impl_->local_peer_id = config.local_peer_id;
  impl_->participate.store(config.participate, std::memory_order_release);
  impl_->help.store(config.help, std::memory_order_release);
  impl_->help_limiter.Configure(config.help_limits);
  {
    std::lock_guard lock(impl_->priority_mutex);
    impl_->help_priority = config.help_priority;
  }
  impl_->limiter.Configure(config.tunables.inbound_ops_per_peer_per_window,
                           config.tunables.inbound_rate_window_seconds);
}

void DhtServer::Start() {
  if (started_) {
    return;
  }
  started_ = true;
  impl_->help_limiter.Clear(); // walks from before a Stop answer nobody: their slots go with them
  impl_->stopped.store(false, std::memory_order_release);
  runtime_.SetProtocolHandler(
      kDhtProtocolId,
      impl_->deferred.Bind([impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id,
                                                const uint32_t channel_id) {
        impl->HandleInboundOnLink(handle, remote_peer_id, channel_id);
      }));
}

void DhtServer::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveProtocolHandler(kDhtProtocolId);
  impl_->deferred.Invalidate();
  impl_->CloseHelped();
}

void DhtServer::SetHelpWalks(HelpWalks walks) {
  impl_->help_walks = std::move(walks);
}

bool DhtServer::Helps() const {
  return impl_->Helps();
}

DhtServer::Stats DhtServer::InboundStats() const {
  Stats stats;
  {
    std::lock_guard lock(impl_->stats_mutex);
    stats = impl_->stats;
  }
  stats.help_in_flight = impl_->help_limiter.InFlight();
  return stats;
}

} // namespace pp::mesh
