#include "mesh/l4/media_relay/MediaRelayBundleLogic.h"

#include "mesh/l4/media_relay/MediaRelayLogic.h"

#include <algorithm>
#include <atomic>
#include <sstream>

namespace pp::mesh {
namespace {

constexpr int64_t kDefaultUserUpBps = 500'000;
constexpr int64_t kDefaultUserDownBps = 2'000'000;
constexpr int64_t kDefaultSessionUpBps = 4'000'000;
constexpr int64_t kDefaultSessionDownBps = 8'000'000;
constexpr int64_t kDefaultCeilingBytes = 50'000'000;

std::string MakeQuoteId() {
  static std::atomic<uint64_t> seq{1};
  std::ostringstream oss;
  oss << "q" << seq.fetch_add(1, std::memory_order_relaxed);
  return oss.str();
}

} // namespace

MediaRelayOpAdmitDecision DecideMediaRelayOpAdmit(const MediaRelayOpAdmitContext& ctx) {
  if (!ctx.service_started || ctx.stopping) {
    return MediaRelayOpAdmitDecision::RefuseNotReady;
  }
  if (ctx.op != "quote" && ctx.op != "accept" && ctx.op != "attach") {
    return MediaRelayOpAdmitDecision::RefuseBadOp;
  }
  const bool contact_ok =
      RelayAdmitsDialer(ctx.serve_scope_mask, ctx.strangers, ctx.unreachable, ctx.dialer_peer_id, ctx.contact_peer_ids);
  if (!MediaRelayCallScopedAdmit(ctx.session_exists_for_call, contact_ok)) {
    return MediaRelayOpAdmitDecision::RefuseStranger;
  }
  return MediaRelayOpAdmitDecision::Allow;
}

MediaRelayQuoteAckDecision DecideMediaRelayQuoteAck(const MediaRelayQuoteAckContext& ctx) {
  if (ctx.phase != MediaRelayBundlePhase::WaitQuote) {
    return MediaRelayQuoteAckDecision::IgnoreStale;
  }
  return ctx.ack_ok ? MediaRelayQuoteAckDecision::Succeed : MediaRelayQuoteAckDecision::Fail;
}

MediaRelayAttachAckDecision DecideMediaRelayAttachAck(const MediaRelayAttachAckContext& ctx) {
  if (ctx.phase != MediaRelayBundlePhase::WaitAttachAck) {
    return MediaRelayAttachAckDecision::IgnoreStale;
  }
  return ctx.ack_ok ? MediaRelayAttachAckDecision::EnterAttached : MediaRelayAttachAckDecision::Fail;
}

MediaRelayBundleCloseDecision DecideMediaRelayBundleClose(const MediaRelayBundleCloseContext& ctx) {
  if (ctx.finished || ctx.phase == MediaRelayBundlePhase::Idle || ctx.phase == MediaRelayBundlePhase::Closing) {
    return MediaRelayBundleCloseDecision::Ignore;
  }
  if (ctx.local_cancel) {
    return MediaRelayBundleCloseDecision::SuppressNotify;
  }
  if (ctx.remote_terminal || MediaRelayBundlePhaseIsActive(ctx.phase)) {
    return MediaRelayBundleCloseDecision::FailSession;
  }
  return MediaRelayBundleCloseDecision::Ignore;
}

bool MediaRelayBundlePhaseIsActive(const MediaRelayBundlePhase phase) {
  switch (phase) {
    case MediaRelayBundlePhase::OutboundQuote:
    case MediaRelayBundlePhase::WaitQuote:
    case MediaRelayBundlePhase::OutboundAccept:
    case MediaRelayBundlePhase::WaitAccept:
    case MediaRelayBundlePhase::OutboundAttach:
    case MediaRelayBundlePhase::WaitAttachAck:
    case MediaRelayBundlePhase::Attached:
    case MediaRelayBundlePhase::HostServe:
      return true;
    case MediaRelayBundlePhase::Idle:
    case MediaRelayBundlePhase::Closing:
      return false;
  }
  return false;
}

MediaRelayQuote BuildMediaRelayQuote(const MediaRelayQuoteRequest& req, const MediaRelayTerms& terms) {
  MediaRelayQuote q;
  q.ok = true;
  q.quote_id = MakeQuoteId();
  q.a_up_bps = terms.user_up_bps;
  q.a_down_bps = terms.user_down_bps;
  q.b_up_bps = terms.session_up_bps;
  q.b_down_bps = terms.session_down_bps;
  if (req.want_up_bps > 0) {
    q.a_up_bps = std::min(q.a_up_bps, req.want_up_bps);
  }
  if (req.want_down_bps > 0) {
    q.a_down_bps = std::min(q.a_down_bps, req.want_down_bps);
  }
  q.rate = terms.rate > 0.0 ? terms.rate : 0.0;
  q.pricing_mode = q.rate > 0.0 ? "paid" : "volunteer";
  q.ceiling_bytes = terms.ceiling_bytes;
  q.ceiling_amount = terms.ceiling_amount;
  return q;
}

MediaRelayQuote BuildDefaultMediaRelayQuote(const MediaRelayQuoteRequest& req, const double rate,
                                            const std::string& mode) {
  MediaRelayQuote q;
  q.ok = true;
  q.quote_id = MakeQuoteId();
  q.a_up_bps = kDefaultUserUpBps;
  q.a_down_bps = kDefaultUserDownBps;
  q.b_up_bps = kDefaultSessionUpBps;
  q.b_down_bps = kDefaultSessionDownBps;
  if (req.want_up_bps > 0) {
    q.a_up_bps = std::min(q.a_up_bps, req.want_up_bps);
  }
  if (req.want_down_bps > 0) {
    q.a_down_bps = std::min(q.a_down_bps, req.want_down_bps);
  }
  q.rate = (mode == "volunteer") ? 0.0 : rate;
  q.pricing_mode = (q.rate <= 0.0) ? "volunteer" : (mode.empty() ? "paid" : mode);
  q.ceiling_bytes = kDefaultCeilingBytes;
  q.ceiling_amount = 0.0;
  return q;
}

bool MediaRelayQuoteBook::Add(const MediaRelayQuote& quote, const std::string& call_id, const std::string& requester,
                              Clock::time_point now) {
  Expire(now);
  if (entries_.size() >= capacity_) {
    return false;
  }
  if (auto held = per_requester_.find(requester); held != per_requester_.end() && held->second >= per_peer_capacity_) {
    return false;
  }
  if (auto existing = entries_.find(quote.quote_id); existing != entries_.end()) {
    Erase(existing);
  }
  ++per_requester_[requester];
  entries_[quote.quote_id] = Entry{quote, call_id, requester, now};
  return true;
}

const MediaRelayQuoteBook::Entry* MediaRelayQuoteBook::Find(const std::string& quote_id, Clock::time_point now) const {
  auto it = entries_.find(quote_id);
  if (it == entries_.end() || Expired(it->second, now)) {
    return nullptr;
  }
  return &it->second;
}

std::optional<MediaRelayQuoteBook::Entry> MediaRelayQuoteBook::Take(const std::string& quote_id,
                                                                    Clock::time_point now) {
  auto it = entries_.find(quote_id);
  if (it == entries_.end()) {
    return std::nullopt;
  }
  Entry entry = it->second;
  Erase(it);
  if (Expired(entry, now)) {
    return std::nullopt;
  }
  return entry;
}

void MediaRelayQuoteBook::Expire(Clock::time_point now) {
  for (auto it = entries_.begin(); it != entries_.end();) {
    it = Expired(it->second, now) ? Erase(it) : std::next(it);
  }
}

MediaRelayQuoteBook::Entries::iterator MediaRelayQuoteBook::Erase(Entries::iterator it) {
  if (auto held = per_requester_.find(it->second.requester); held != per_requester_.end()) {
    if (--held->second == 0) {
      per_requester_.erase(held);
    }
  }
  return entries_.erase(it);
}

} // namespace pp::mesh
