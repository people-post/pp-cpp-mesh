#pragma once

#include "amp/link/AmpRuntime.h"
#include "common/ValueJson.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/live/LivePathPort.h"
#include "mesh/live/LivePaths.h"

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pp::mesh::test {

/** The protocol the mesh's own tests run the live paths on (the mesh names no product protocol, v12). */
inline constexpr const char* kLiveTestProtocolId = "/pp-mesh-test/live/1";
/** kLiveTestProtocolId with a call's policies by class (LivePathPolicies). */
inline LivePathProtocol LiveTestProtocol() {
  return LivePathProtocol{kLiveTestProtocolId, LivePathPolicies()};
}
/** `options` with the test protocol when it names none. */
inline LivePaths::Options WithTestProtocol(LivePaths::Options options) {
  if (options.protocol.protocol_id.empty()) {
    options.protocol = LiveTestProtocol();
  }
  return options;
}

/** The call's own control messages, as comms' LiveControlCodec writes them (the live paths pass them up unread). */
inline std::string LiveHello(const std::string& tag, const bool offerer) {
  return R"({"v":1,"type":"hello","call_id":")" + tag + R"(","media_epoch":1,"role":")" +
         (offerer ? "offerer" : "answerer") + R"("})";
}
inline const std::string kLiveHelloAck = R"({"v":1,"type":"hello_ack","ok":true})";

/** A media frame (MediaFrame.h) on `channel` with `seq`; the payload unsealed (the live paths never open it). */
inline std::vector<uint8_t> LiveTestFrame(const uint8_t channel, const uint32_t seq,
                                          const std::vector<uint8_t>& payload = {0x11, 0x22}) {
  MediaDataFrame frame;
  frame.channel_id = channel;
  frame.channel_type = MediaChannelTypeFor(channel);
  frame.seq = seq;
  frame.instance = 1;
  frame.payload = payload;
  return EncodeMediaDataFrame(frame);
}

/** What one call saw. Its events run on the Amp lane; read from the test thread: atomics, or under `mu`. */
struct LiveCallLog {
  std::atomic<bool> control_open{false};
  std::atomic<bool> ready{false};
  std::atomic<int> lost{0};
  std::atomic<int> gone{0};
  std::atomic<LivePathsGone> gone_why{LivePathsGone::Closed};
  std::atomic<PeerLinkKind> path{PeerLinkKind::Unknown};
  std::atomic<uint32_t> path_gen{0};
  std::atomic<int> path_changes{0};
  std::atomic<int> byes{0};
  std::atomic<int> direct_available{0};
  std::atomic<LivePathErr> open_err{LivePathErr::Ok};
  std::mutex mu;
  /** Channel 0's seqs, in arrival order. */
  std::vector<uint32_t> seqs;
  std::vector<uint8_t> last_payload;
  std::vector<std::string> control;

  size_t Frames() {
    std::lock_guard lock(mu);
    return seqs.size();
  }
  std::vector<uint32_t> Seqs() {
    std::lock_guard lock(mu);
    return seqs;
  }
};

/**
 * A live paths' port that writes down every channel it hands over, opened or served: its link, its id and its class —
 * what a test reads of a path's channels (v12: instead of Amp's mux, `Mux()->Class`). Callbacks on the Amp lane;
 * `Channels` from any thread.
 */
class RecordingLivePathPort : public LivePathPort {
public:
  struct Seen {
    pp::amp::LinkHandle link;
    uint32_t channel_id = 0;
    pp::amp::ChannelClass cls = pp::amp::ChannelClass::Control;
    bool inbound = false;
  };

  explicit RecordingLivePathPort(std::shared_ptr<LivePathPort> inner)
      : inner_(std::move(inner)), log_(std::make_shared<Log>()) {}

  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override {
    return inner_->Serve([log = log_, on_inbound = std::move(on_inbound)](pp::amp::PortChannel channel) {
      log->Add(channel, true);
      on_inbound(std::move(channel));
    });
  }
  void StopServing() override { inner_->StopServing(); }
  void Open(const pp::amp::LinkHandle link, const pp::amp::ChannelClass cls, const std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    inner_->Open(link, cls, within, std::move(handlers), Recorded(std::move(done)));
  }
  void Open(const std::string& peer_id, const PeerReachRequest& request, const pp::amp::ChannelClass cls,
            const std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    inner_->Open(peer_id, request, cls, within, std::move(handlers), Recorded(std::move(done)));
  }

  /** Every channel handed over so far, in order. */
  std::vector<Seen> Channels() const {
    std::lock_guard lock(log_->mu);
    return log_->seen;
  }

private:
  struct Log {
    mutable std::mutex mu;
    std::vector<Seen> seen;
    void Add(const pp::amp::PortChannel& channel, const bool inbound) {
      if (!channel.session) {
        return;
      }
      std::lock_guard lock(mu);
      seen.push_back(Seen{channel.link, channel.session->ChannelId(), channel.cls, inbound});
    }
  };

  MeshPortOpenCb Recorded(MeshPortOpenCb done) const {
    return [log = log_, done = std::move(done)](MeshPortOpenRoe opened) {
      if (opened) {
        log->Add(opened->channel, false);
      }
      if (done) {
        done(std::move(opened));
      }
    };
  }

  std::shared_ptr<LivePathPort> inner_;
  std::shared_ptr<Log> log_;
};

/**
 * One end of calls on the live paths: a `LivePaths` on a runtime (through Amp's port) and comms' part, as small as a
 * test needs — the hello / hello_ack exchange on the control channel, media opened after the answer, `bye` ends the
 * call. Calls are kept by tag.
 */
class LiveCallEnd {
public:
  struct Call {
    std::shared_ptr<LivePathSet> set;
    std::shared_ptr<LiveCallLog> log;
    explicit operator bool() const { return set != nullptr; }
  };

  /** On Amp's port of `options.protocol` (the test protocol when it names none). */
  explicit LiveCallEnd(pp::amp::AmpRuntime& runtime, LivePaths::Options options = {})
      : paths(LivePaths::Create(runtime, AmpLivePathPort(runtime, WithTestProtocol(options).protocol),
                                WithTestProtocol(options))) {}
  /** The same on `port` (a RecordingLivePathPort over AmpLivePathPort, say). */
  LiveCallEnd(pp::amp::AmpRuntime& runtime, std::shared_ptr<LivePathPort> port, LivePaths::Options options = {})
      : paths(LivePaths::Create(runtime, std::move(port), options)) {}

  ~LiveCallEnd() { Stop(); }

  void Stop() {
    if (paths) {
      paths->Stop();
    }
  }

  /** Answer every call's hello (accept, then hello_ack); `accept` false: refuse it as busy. */
  bool Serve() {
    return paths->Serve(
        [this](std::shared_ptr<LivePathSet> set, const std::string&, const std::vector<uint8_t>& first) {
          const auto hello = pp::common::TryParseObject(std::string(first.begin(), first.end()));
          if (!hello || hello->getString("type").value_or("") != "hello") {
            set->Close(false);
            return;
          }
          ++inbound_hellos;
          if (!accept.load()) {
            const std::string busy = R"({"v":1,"type":"hello_ack","ok":false,"error":"busy"})";
            set->SendControl(std::vector<uint8_t>(busy.begin(), busy.end()));
            set->Close(false);
            return;
          }
          const std::string tag = hello->getString("call_id").value_or("");
          auto log = std::make_shared<LiveCallLog>();
          LivePathSetOptions options;
          options.tag = tag;
          options.offerer = hello->getString("role").value_or("") != "offerer";
          options.media_epoch = 1;
          options.relay_only = answer_relay_only.load();
          options.reconnect_window = reconnect_window;
          set->Accept(options, Events(log, set));
          set->SendControl(std::vector<uint8_t>(kLiveHelloAck.begin(), kLiveHelloAck.end()));
          std::lock_guard lock(mu_);
          calls_[tag] = Call{set, log};
        });
  }

  /** Place a call to `peer`: open the set, say hello, open media on the answer. */
  Call Place(const std::string& peer, const std::string& tag, const bool offerer, const LivePathSpec& spec = {},
             const std::chrono::milliseconds within = std::chrono::milliseconds(8000)) {
    auto log = std::make_shared<LiveCallLog>();
    auto holder = std::make_shared<Holder>();
    LivePathSetOptions options;
    options.tag = tag;
    options.offerer = offerer;
    options.media_epoch = 1;
    options.reconnect_window = reconnect_window;
    auto set = paths->Open(peer, spec, options, within, Events(log, holder),
                           [log, holder, hello = LiveHello(tag, offerer)](LivePathRoe opened) {
                             if (!opened) {
                               log->open_err = opened.error().GetCode();
                               return;
                             }
                             log->control_open = true;
                             if (auto set = holder->Get()) {
                               set->SendControl(std::vector<uint8_t>(hello.begin(), hello.end()));
                             }
                           });
    holder->Set(set);
    Call call{set, log};
    std::lock_guard lock(mu_);
    calls_[tag] = call;
    return call;
  }

  /** The call kept under `tag`; none yet: no set, and a log that saw nothing (never null). */
  Call Get(const std::string& tag) {
    std::lock_guard lock(mu_);
    const auto it = calls_.find(tag);
    return it == calls_.end() ? Call{nullptr, std::make_shared<LiveCallLog>()} : it->second;
  }

  std::shared_ptr<LivePaths> paths;
  std::atomic<bool> accept{true};
  std::atomic<bool> answer_relay_only{false};
  std::atomic<int> inbound_hellos{0};
  std::chrono::milliseconds reconnect_window{kLivePathReconnectWindowMs};

private:
  /** The set an outbound call's events need (its handle comes back from Open, after the events are made). */
  struct Holder {
    std::mutex mu;
    std::shared_ptr<LivePathSet> set;
    void Set(std::shared_ptr<LivePathSet> s) {
      std::lock_guard lock(mu);
      set = std::move(s);
    }
    std::shared_ptr<LivePathSet> Get() {
      std::lock_guard lock(mu);
      return set;
    }
  };

  static LivePathEvents Events(const std::shared_ptr<LiveCallLog>& log, std::shared_ptr<LivePathSet> set) {
    auto holder = std::make_shared<Holder>();
    holder->Set(std::move(set));
    return Events(log, holder);
  }

  static LivePathEvents Events(const std::shared_ptr<LiveCallLog>& log, const std::shared_ptr<Holder>& holder) {
    LivePathEvents events;
    events.on_ready = [log]() { log->ready = true; };
    events.on_control = [log, holder](const std::vector<uint8_t>& message) {
      const std::string text(message.begin(), message.end());
      {
        std::lock_guard lock(log->mu);
        log->control.push_back(text);
      }
      const auto parsed = pp::common::TryParseObject(text);
      const std::string type = parsed ? parsed->getString("type").value_or("") : "";
      auto set = holder->Get();
      if (type == "hello_ack" && parsed->getIf<bool>("ok").value_or(false) && set) {
        set->OpenMedia({});
      } else if (type == "bye") {
        ++log->byes; // the peer ended the call (K014): comms ends it here
        if (set) {
          set->Close(false);
        }
      }
    };
    events.on_media = [log](const LiveMediaFrame& frame) {
      std::lock_guard lock(log->mu);
      if (frame.channel == 0) {
        log->seqs.push_back(frame.seq);
      }
      if (auto decoded = DecodeMediaDataFrame(frame.frame)) {
        log->last_payload = decoded->payload;
      }
    };
    events.on_path_changed = [log](PeerLinkKind kind, uint32_t gen) {
      log->path = kind;
      log->path_gen = gen;
      ++log->path_changes;
    };
    events.on_path_lost = [log]() { ++log->lost; };
    events.on_paths_gone = [log](LivePathsGone why) {
      log->gone_why = why;
      ++log->gone;
    };
    events.on_direct_available = [log](pp::amp::LinkHandle, PeerLinkKind) { ++log->direct_available; };
    return events;
  }

  std::mutex mu_;
  std::map<std::string, Call> calls_;
};

} // namespace pp::mesh::test
