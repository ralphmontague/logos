// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC Call — the client side of one RPC (Session::call_async's handle).
//
// Channels (protocol version 2 windows, Memoria docs/hrpc-quic.md "On TCP since
// step 1"):
//   - push(msg, k) sends on the call's output channel k (the handler's input k). It
//     waits while the bytes in flight on k (sent less the peer's credit) are at least
//     the session's window; a closed channel or session fails it (ErrCode::closed).
//     A null message closes the channel. The call's output channels close when its
//     response arrives.
//   - pop(msg, k) takes the next message of the call's input channel k (the
//     handler's output k): false at its end. What it takes is credited to the peer.
#pragma once

#include <logos/hrpc/common.hpp>
#include <logos/hrpc/schema.hpp>
#include <logos/reactor/channel.hpp>
#include <logos/reactor/mutex.hpp>
#include <logos/reactor/condition_variable.hpp>

#include <optional>
#include <vector>
#include <memory>

namespace logos::hrpc {

class Session;

// A channel this side sends on: the framed bytes sent and the peer's credit (the
// total it has consumed). `closed`: by this side's close, the peer's close of its
// input, the call's response, or the session's end.
struct OutWindow {
    uint64_t sent     = 0;
    uint64_t credited = 0;
    bool     closed   = false;
};

// A channel this side receives on: the framed bytes received, consumed (popped) and
// last reported to the peer as credit.
struct InWindow {
    uint64_t received = 0;
    uint64_t consumed = 0;
    uint64_t reported = 0;
};

// Shared state between Session (feeds the response and the input channels) and
// Call (waits on them).
struct PendingCall {
    std::optional<Response> response;
    logos::reactor::Mutex             mutex;
    logos::reactor::ConditionVariable cv;
    // The call's input channels (the handler's outputs), fed by the session.
    std::vector<std::unique_ptr<logos::reactor::Channel<StreamMessage>>> output_channels;
    std::vector<InWindow>  in_win;    // per output_channels
    std::vector<OutWindow> out_win;   // per channel this call pushes on
    CallID call_id = 0;
};

// The session's side of a popped message: credit for it (session.cpp).
void session_consumed_call(Session* s, PendingCall& pc, ChannelCode code, uint32_t size) noexcept;

class Call {
public:
    Call(std::shared_ptr<PendingCall> state, Session* session) noexcept
        : state_(std::move(state))
        , session_(session)
    {}

    Call(const Call&)            = delete;
    Call& operator=(const Call&) = delete;

    // Block until the response arrives (an error response if the session ends).
    Response wait() {
        auto& s = *state_;
        s.mutex.lock();
        s.cv.wait(s.mutex, [&] { return s.response.has_value(); });
        Response rs = std::move(*s.response);
        s.mutex.unlock();
        return rs;
    }

    bool is_done() const noexcept {
        return state_->response.has_value();
    }

    logos::expected<void> push(StreamMessage msg, ChannelCode code = 0) noexcept;

    bool pop(StreamMessage& msg, ChannelCode code = 0) {
        if (code >= state_->output_channels.size()) return false;
        msg = state_->output_channels[code]->recv();
        if (msg.doc.is_null()) return false;
        if (session_) session_consumed_call(session_, *state_, code, msg.wire_size);
        return true;
    }

    std::shared_ptr<PendingCall> state() const noexcept { return state_; }
    Session* session() const noexcept { return session_; }

private:
    std::shared_ptr<PendingCall> state_;
    Session* session_;  // raw pointer, must not outlive Session
};

} // namespace logos::hrpc
