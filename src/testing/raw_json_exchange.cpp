#include "mesh/testing/raw_json_exchange.h"

#include "amp/L3/ChannelSession.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>

namespace pp::mesh::test {

RawJsonReplies RawJsonExchange(pp::amp::AmpRuntime& links, const std::function<void()>& pump,
                               const std::string& peer_key, const std::string& protocol_id,
                               const std::vector<std::string>& requests, const size_t want_frames,
                               const size_t max_rounds, pp::amp::ChannelPolicy policy) {
  struct State {
    std::optional<uint32_t> channel_id;
    bool open_failed = false;
    std::optional<bool> open;
    RawJsonReplies replies;
  };
  auto state = std::make_shared<State>();
  policy.read_once = false;
  size_t rounds = 0;
  const auto pump_until = [&](const std::function<bool()>& done) {
    for (; rounds < max_rounds && !done(); ++rounds) {
      pump();
    }
  };

  links.EnsureAssociation(peer_key, [&links, state, peer_key, protocol_id, policy](pp::amp::LinkRoe assoc) {
    if (!assoc) {
      state->open_failed = true;
      return;
    }
    links.OpenChannel(peer_key, protocol_id, policy, [state](const pp::amp::ChannelRoe& channel) {
      if (!channel) {
        state->open_failed = true;
        return;
      }
      state->channel_id = *channel;
    });
  });
  pump_until([&] { return state->channel_id.has_value() || state->open_failed; });
  if (!state->channel_id) {
    return state->replies;
  }
  links.AwaitChannelOpen(peer_key, *state->channel_id, std::chrono::milliseconds(10000),
                         [state](const pp::amp::ChannelOpenRoe& opened) { state->open = static_cast<bool>(opened); });
  pump_until([&] { return state->open.has_value(); });
  if (!state->open.value_or(false)) {
    return state->replies;
  }
  state->replies.opened = true;
  auto session = links.BindChannel(
      peer_key, *state->channel_id, policy,
      [state](Roe<std::vector<uint8_t>> frame) {
        if (!frame) {
          state->replies.closed = true;
          return false;
        }
        state->replies.frames.emplace_back(frame->begin(), frame->end());
        return true;
      },
      [state](const auto&) { state->replies.closed = true; });
  if (!session) {
    return state->replies;
  }
  for (const std::string& request : requests) {
    (void)session->Send(std::vector<uint8_t>(request.begin(), request.end()));
  }
  pump_until([&] { return state->replies.frames.size() >= want_frames || state->replies.closed; });
  RawJsonReplies out = state->replies;
  session->Close();
  return out;
}

RawJsonReplies RawJsonExchangeOnLane(pp::amp::AmpRuntime& runtime, const std::string& peer_key,
                                     const std::string& protocol_id, const std::vector<std::string>& requests,
                                     const size_t want_frames, const std::chrono::milliseconds within,
                                     pp::amp::ChannelPolicy policy) {
  // Written on the lane, read here: all under `mu`. The session is the lane's alone (ChannelSession is io-thread
  // affine): made, used and closed there.
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    RawJsonReplies replies;
    bool failed = false;
    /** The caller stopped waiting: a channel that opens after it is not bound. */
    bool done = false;
    bool closed_here = false;
    std::shared_ptr<pp::amp::ChannelSession> session;
  };
  auto state = std::make_shared<State>();
  const auto note = [state](const std::function<void(State&)>& change) {
    std::lock_guard lock(state->mu);
    change(*state);
    state->cv.notify_all();
  };
  policy.read_once = false;
  const auto bind = [&runtime, state, note, peer_key, policy, requests](const uint32_t channel_id) {
    {
      std::lock_guard lock(state->mu);
      if (state->done) {
        return;
      }
    }
    state->session = runtime.BindChannel(
        peer_key, channel_id, policy,
        [note](Roe<std::vector<uint8_t>> frame) {
          if (!frame) {
            note([](State& s) { s.replies.closed = true; });
            return false;
          }
          std::string text(frame->begin(), frame->end());
          note([&text](State& s) { s.replies.frames.push_back(std::move(text)); });
          return true;
        },
        [note](const auto&) { note([](State& s) { s.replies.closed = true; }); });
    if (!state->session) {
      note([](State& s) { s.failed = true; });
      return;
    }
    note([](State& s) { s.replies.opened = true; });
    for (const std::string& request : requests) {
      (void)state->session->Send(std::vector<uint8_t>(request.begin(), request.end()));
    }
  };
  runtime.PostToIo([&runtime, note, bind, peer_key, protocol_id, policy, within] {
    runtime.EnsureAssociation(peer_key, [&runtime, note, bind, peer_key, protocol_id, policy,
                                         within](const pp::amp::LinkRoe& assoc) {
      if (!assoc) {
        note([](State& s) { s.failed = true; });
        return;
      }
      runtime.OpenChannel(
          peer_key, protocol_id, policy, [&runtime, note, bind, peer_key, within](const pp::amp::ChannelRoe& channel) {
            if (!channel) {
              note([](State& s) { s.failed = true; });
              return;
            }
            runtime.AwaitChannelOpen(peer_key, *channel, within,
                                     [note, bind, id = *channel](const pp::amp::ChannelOpenRoe& opened) {
                                       if (!opened) {
                                         note([](State& s) { s.failed = true; });
                                         return;
                                       }
                                       bind(id);
                                     });
          });
    });
  });
  RawJsonReplies out;
  {
    std::unique_lock lock(state->mu);
    state->cv.wait_for(lock, within, [&] {
      return state->failed || state->replies.closed || state->replies.frames.size() >= want_frames;
    });
    out = state->replies;
    state->done = true;
  }
  // Closed and let go on the lane, and waited for: nothing of the exchange outlives this call off the lane.
  runtime.PostToIo([state, note] {
    if (state->session) {
      state->session->Close();
      state->session.reset();
    }
    note([](State& s) { s.closed_here = true; });
  });
  std::unique_lock lock(state->mu);
  state->cv.wait_for(lock, std::chrono::seconds(5), [&] { return state->closed_here; });
  return out;
}

} // namespace pp::mesh::test
