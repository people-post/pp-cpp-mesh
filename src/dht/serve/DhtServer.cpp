#include "mesh/dht/serve/DhtServer.h"

#include "amp/link/InboundReply.h"
#include "amp/link/NamedTask.h"
#include "mesh/l4/shared/WireVersion.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordAhead.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/serve/DhtHelpLimiter.h"
#include "common/ValueJson.h"
#include "crypto/AlgId.h"
#include "crypto/SodiumUtil.h"
#include "common/Lifetime.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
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
  NoteHeardOnLink note_heard_on_link;
  NoteHeard note_heard; // the address-only form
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
  /** The one ask waiting for a walk that settles. */
  struct Waiter {
    uint64_t id = 0;
    std::shared_ptr<pp::amp::InboundReply> reply;
    std::string req_id;
  };
  /**
   * A walk answered at its deadline, settling (§ 8.2), by its asker and target: since when, and the ask that waits for
   * it. Dropped when the walk ends, which it always does; kSettlingBoundMs after its deadline otherwise, so what it
   * holds is bounded by the walks the limits let start in that time.
   */
  struct Settling {
    int64_t since_ms = 0;
    std::optional<Waiter> waiter;
  };
  std::unordered_map<std::string, Settling> settling; // under helped_mutex
  uint64_t next_waiter = 1;                           // under helped_mutex
  static constexpr int64_t kSettlingBoundMs = 60 * 1000;

  static std::string SettlingKey(const std::string& asker, const std::string& target) { return asker + '\n' + target; }

  /** Settling walks past their bound go (helped_mutex held). */
  void SweepSettlingLocked(const int64_t now_ms) {
    std::erase_if(settling, [now_ms](const auto& entry) {
      return now_ms - entry.second.since_ms >= kSettlingBoundMs && !entry.second.waiter;
    });
  }

  /** Stop: the helped asks still open are closed now, so their links go as they would have; nothing answers them. */
  void CloseHelped() {
    std::unordered_map<uint64_t, std::shared_ptr<pp::amp::InboundReply>> open;
    std::unordered_map<std::string, Settling> settled;
    {
      std::lock_guard lock(helped_mutex);
      open.swap(helped);
      settled.swap(settling);
    }
    for (auto& [slot, reply] : open) {
      reply->Close();
    }
    for (auto& [key, walk] : settled) {
      if (walk.waiter) {
        walk.waiter->reply->Close();
      }
    }
  }

  /** The ask's link held warm while it waits (Amp drops a link silent for 5 s on both ends). */
  void HoldLink(const std::shared_ptr<pp::amp::ChannelSession>& session) {
    runtime->PostToIo(pp::amp::Named("hold a helped ask's link",
                                     [session] { (void)session->SetKeepaliveTier(pp::amp::KeepaliveTier::Warm); }));
  }

  void SendWalkAnswer(const std::shared_ptr<pp::amp::InboundReply>& reply, const common::Object& answer) {
    reply->Send(JsonToBody(common::DumpJson(answer)));
    reply->Close();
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

  /**
   * A `find_peer_result` that a walk for this asker answers: no hints, the asker that set `walk` follows none.
   * `unfinished`: answered before the walk ended (§ 8.1), which says nothing of the target.
   */
  common::Object WalkAnswer(const std::string& req_id, const std::string& target,
                            const std::optional<PeerRoutingRecord>& record, const bool walked,
                            const bool unfinished = false) const {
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
    if (unfinished) {
      answer.set("unfinished", true);
    }
    return answer;
  }

  /**
   * A `walk` ask the store could not answer (§ 8.2 steps 2–5): what a walk for this asker found or missed, else the
   * walk for it still settling, else the help limits, else a walk for it. Returns the answer to send now, or nullopt
   * when a walk answers later.
   */
  std::optional<common::Object> Help(const std::shared_ptr<pp::amp::InboundReply>& reply,
                                     const std::shared_ptr<pp::amp::ChannelSession>& session, const std::string& req_id,
                                     const std::string& target, const std::string& asker,
                                     const pp::amp::LinkHandle handle, const int64_t arrival_ms) {
    if (auto held = help_walks.held(asker, target)) {
      Count(&Stats::help_answered_held);
      return WalkAnswer(req_id, target, held->record, !held->record.has_value());
    }
    const int64_t now_ms = runtime->NowMs();
    const int64_t left_ms = kHelpWalkDeadlineMs - (now_ms - arrival_ms);
    const std::string key = SettlingKey(asker, target);
    {
      std::unique_lock lock(helped_mutex);
      SweepSettlingLocked(now_ms);
      if (auto it = settling.find(key); it != settling.end()) {
        // Its walk is settling: this ask waits for it rather than starting another, and only one does.
        if (it->second.waiter || left_ms <= 0) {
          lock.unlock();
          Count(left_ms <= 0 ? &Stats::help_deadline_answers : &Stats::help_busy);
          return WalkAnswer(req_id, target, std::nullopt, false, true);
        }
        const uint64_t id = next_waiter++;
        it->second.waiter = Waiter{id, reply, req_id};
        lock.unlock();
        Count(&Stats::help_waited);
        HoldLink(session);
        runtime->PostAfter(std::chrono::milliseconds(left_ms), deferred.Bind([this, key, id, target] {
          std::optional<Waiter> waiter;
          {
            std::lock_guard held_lock(helped_mutex);
            auto at = settling.find(key);
            if (at == settling.end() || !at->second.waiter || at->second.waiter->id != id) {
              return; // answered by the walk, or closed by Stop
            }
            waiter = std::move(at->second.waiter);
            at->second.waiter.reset(); // the walk still settles: another ask may wait for it
          }
          Count(&Stats::help_deadline_answers);
          SendWalkAnswer(waiter->reply, WalkAnswer(waiter->req_id, target, std::nullopt, false, true));
        }));
        return std::nullopt;
      }
    }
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
    HoldLink(session);
    {
      std::lock_guard lock(helped_mutex);
      helped.emplace(admission.slot, reply);
    }
    // Answered once: by the walk's end or by the deadline, whichever comes first; the slot is held until then. A walk
    // that ends after its deadline answers the ask that waits for it, if one does.
    const uint64_t slot = admission.slot;
    auto at_deadline = deferred.Bind([this, reply, req_id, target, key, slot] {
      {
        std::lock_guard lock(helped_mutex);
        if (helped.erase(slot) == 0) {
          return; // answered already, or closed by Stop
        }
        settling.try_emplace(key, Settling{runtime->NowMs(), std::nullopt});
      }
      help_limiter.Release(slot);
      Count(&Stats::help_deadline_answers);
      SendWalkAnswer(reply, WalkAnswer(req_id, target, std::nullopt, false, true));
    });
    auto ended = deferred.Bind([this, reply, req_id, target, key, slot](HelpWalked walked) {
      std::optional<Waiter> waiter;
      bool open = false;
      {
        std::lock_guard lock(helped_mutex);
        open = helped.erase(slot) > 0;
        if (!open) {
          if (auto it = settling.find(key); it != settling.end()) {
            waiter = std::move(it->second.waiter);
            settling.erase(it);
          }
        }
      }
      if (open) {
        help_limiter.Release(slot);
        SendWalkAnswer(reply, WalkAnswer(req_id, target, walked.record, walked.walked));
      } else if (waiter) {
        SendWalkAnswer(waiter->reply, WalkAnswer(waiter->req_id, target, walked.record, walked.walked));
      }
    });
    runtime->PostAfter(std::chrono::milliseconds(left_ms), [at_deadline] { at_deadline(); });
    help_walks.walk(asker, target, std::chrono::milliseconds(left_ms),
                    [ended](HelpWalked walked) { ended(std::move(walked)); });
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
                } else if (DhtRecordAhead(*parsed, clocks.WallSeconds())) {
                  reject_code = "ahead";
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
                } else if (auto existing = store->Get(parsed->peer_id);
                           existing && existing->seq > parsed->seq &&
                           !DhtRecordAhead(*existing, clocks.WallSeconds())) {
                  reject_code = "seq_regression";
                } else if (parsed->public_key_b64 = *own_key; !store->Put(*parsed)) { // served checkable to anyone
                  reject_code = "store_failed";
                } else {
                  ok = true;
                }
                if (!ok) {
                  std::lock_guard lock(stats_mutex);
                  ++stats.store_rejected;
                } else if (note_heard_on_link || note_heard) {
                  // It publishes, so it takes part: heard over the link its store came on.
                  if (auto stored = store->Get(remote_peer); stored && note_heard_on_link) {
                    note_heard_on_link(remote_peer, handle, *stored);
                  } else if (stored) {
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
                     NoteHeardOnLink note_heard, WorkerPost post_worker, DhtClocks clocks)
    : impl_(std::make_unique<Impl>(std::move(clocks))), runtime_(runtime) {
  impl_->runtime = &runtime_;
  impl_->store = &store;
  impl_->table = &table;
  impl_->note_heard_on_link = std::move(note_heard);
  impl_->post_worker = std::move(post_worker);
}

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
