// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC Session — one TCP connection, full-duplex RPC + streaming.
//
// One Session wraps one TcpSocket. The session must be started (start()) and
// then run() must be called from a dedicated fiber to process incoming messages.

#pragma once

#include <logos/writ/schema_evo.hpp>
#include <logos/hrpc/common.hpp>
#include <mutex>
#include <logos/hrpc/schema.hpp>
#include <logos/hrpc/endpoint.hpp>
#include <logos/hrpc/context.hpp>
#include <logos/hrpc/call.hpp>
#include <logos/reactor/tcp_socket.hpp>
#include <logos/reactor/mutex.hpp>
#include <logos/reactor/condition_variable.hpp>

#include <memory>
#include <optional>
#include <span>
#include <unordered_map>

namespace logos::hrpc {

// ---------------------------------------------------------------------------
// ActiveContext — server-side active call state (owned by Session).
//
// input_channels[i]:  client writes (CallChannelMessage) → server reads via
//                     Context::pop(). Session::handle_call_channel_msg() feeds
//                     these channels.
// No output_channels here: Context::push() sends directly over the wire.
// ---------------------------------------------------------------------------
struct ActiveContext {
    Context ctx;

    // raw_input_ptrs[i]: raw pointers into the channels owned by ctx.
    // Fed by Session::handle_call_channel_msg() when a CallChannelMessage arrives.
    // Context owns the underlying Channel objects (via unique_ptr).
    std::vector<logos::reactor::Channel<StreamMessage>*> raw_input_ptrs;
    std::vector<InWindow>  in_win;    // per raw_input_ptrs
    std::vector<OutWindow> out_win;   // per output channel of the call (the request's count)
};

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------
class Session {
public:
    // Construct a session from a connected (or accepted) socket.
    Session(logos::reactor::TcpSocket sock, SessionSide side);

    ~Session();

    Session(const Session&)            = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&)                 = delete;
    Session& operator=(Session&&)      = delete;

    // --- Configuration ---

    EndpointRegistry& endpoints() noexcept { return endpoints_; }

    // A schema this side reads and writes (ADR 0065 W6): its type document
    // (`<type:S>`, key 11), which must outlive start(). The client sends its
    // schemas in SESSION_START; the server compares each with its own of the same
    // schema code (logos/writ/schema_evo.hpp schema_compat) and refuses the
    // session, with the reasons, if any pair is incompatible. A schema only one
    // side declares is not compared. Call before start() / run().
    logos::expected<void> add_schema(logos::writ::TypeDoc doc, AnyVal root) noexcept;

    // Why the server refused this session's schemas (client: its reasons; server:
    // what it sent); empty when it did not.
    const std::string& refusal() const noexcept { return refusal_; }

    // Protocol version 2 settings, each sent in SESSION_START (call before start()):
    //   - the channel window this side offers (the session's window is the smaller
    //     of the two sides'), DEFAULT_CHANNEL_BUFFER_SIZE;
    //   - the peer's calls this side runs at once (0: no limit; the peer waits in
    //     call() at that many calls without a response, and a CALL past it from a
    //     peer that does not wait stops this side's reading until a handler
    //     finishes), DEFAULT_MAX_CONCURRENT_CALLS;
    //   - the largest message accepted from the peer, header included (at most
    //     MESSAGE_SIZE_LIMIT; past it the session ends), 64 MiB.
    void set_channel_buffer_size(uint64_t bytes) noexcept { our_window_ = bytes ? bytes : 1; }
    void set_max_concurrent_calls(uint64_t n) noexcept    { our_max_calls_ = n; }
    void set_max_message_bytes(uint64_t bytes) noexcept {
        max_message_bytes_ = bytes < MESSAGE_SIZE_LIMIT ? bytes : MESSAGE_SIZE_LIMIT;
    }

    // The session's channel window (valid after the negotiation) and the peer's
    // call limit (0: none).
    uint64_t channel_window() const noexcept { return window_; }
    uint64_t peer_max_concurrent_calls() const noexcept { return peer_max_calls_; }
    // The peer's handlers this side runs now, and its own calls without a response.
    uint64_t running_handlers() const noexcept { return running_; }
    uint64_t calls_in_flight() const noexcept { return calls_out_; }

    // Why the session ended or the negotiation failed (ErrCode::unsupported: the
    // peer's protocol version; ErrCode::parse_error: a malformed or unexpected
    // message; ErrCode::schema_refused); nullopt while it runs or after a close.
    std::optional<ErrCode> failure() const noexcept { return failure_; }

    // --- Session lifecycle ---

    // Start the session.  Client sends SESSION_START and waits for server ack.
    // Server waits for SESSION_START then sends its own.
    // Must be called from within a fiber.
    logos::expected<void> start() noexcept;

    // Run the inbound message loop.  Blocks the calling fiber until the session
    // is closed.  Should be called from a dedicated fiber.
    void run() noexcept;

    // Close the session (sends SESSION_CLOSE, marks closed).
    void close() noexcept;

    bool is_closed() const noexcept { return closed_; }

    // --- RPC: synchronous ---

    // Make a synchronous call.  Blocks the current fiber until the response
    // arrives.  Internally uses call_async() + wait().
    logos::expected<Response> call(const EndpointID& endpoint, Request request,
                                   uint16_t input_channels  = 0,
                                   uint16_t output_channels = 0) noexcept;

    // --- RPC: asynchronous ---

    // Submit a call and return immediately.  The caller must call call->wait()
    // to retrieve the response.
    logos::expected<std::shared_ptr<Call>> call_async(
        const EndpointID& endpoint, Request request,
        uint16_t input_channels  = 0,
        uint16_t output_channels = 0) noexcept;

    // --- Wire send helpers (used by Call::push and Context::push) ---

    // Send a channel message over the wire: waits for the window, then writes
    // (under write_mutex_). A null message closes the channel.
    logos::expected<void> send_channel_message(MessageType type, CallID call_id,
                                               ChannelCode code, StreamMessage msg) noexcept;

    // A message of `size` framed bytes was popped from an input channel: credit.
    void consumed(InWindow& w, MessageType credit_type, CallID call_id,
                  ChannelCode code, uint32_t size) noexcept;
    void consumed_ctx(CallID call_id, ChannelCode code, uint32_t size) noexcept;

private:
    // --- Internal message sending ---

    logos::expected<void> send_raw(const uint8_t* data, size_t size) noexcept;

    // A message, framed: its header (with the endpoint and credit fields when given)
    // in front of the payload's compactified image (none for a null payload).
    struct Frame {
        logos::writ::WritCtr packed;                 // the image, with the header's bytes in front
        std::vector<uint8_t> bare;      // a message of only a header
        std::span<const uint8_t> bytes() const noexcept;
    };
    logos::expected<Frame> frame(MessageType type, CallID call_id,
                                 const EndpointID* endpoint, ChannelCode ch_code,
                                 const Writ* payload, const uint64_t* credit = nullptr) noexcept;

    logos::expected<void> send_message(MessageType type, CallID call_id,
                                       const EndpointID* endpoint = nullptr,
                                       ChannelCode ch_code        = 0,
                                       const Writ* payload   = nullptr) noexcept;
    logos::expected<void> send_credit(MessageType type, CallID call_id, ChannelCode code,
                                      uint64_t credit) noexcept;
    logos::expected<void> send_start() noexcept;

    logos::expected<void> send_return(CallID call_id, Response response) noexcept;

    // --- Inbound message handling ---

    // The header's checks (Memoria validate_header); false: the peer's fault.
    bool header_valid(const MessageHeader& hdr, size_t size) const noexcept;

    // `endpoint` / `credit`: the header's optional fields, when present.
    logos::expected<void> handle_message(const MessageHeader& hdr,
                                         const EndpointID& endpoint,
                                         uint64_t credit,
                                         Writ payload) noexcept;
    logos::expected<void> fail(ErrCode code) noexcept;

    logos::expected<void> handle_session_start(const MessageHeader& hdr, Writ payload) noexcept;
    void handle_session_close() noexcept;
    logos::expected<void> handle_call(const MessageHeader& hdr, const EndpointID& endpoint, Writ payload) noexcept;
    void handle_return(const MessageHeader& hdr, Writ payload) noexcept;
    logos::expected<void> handle_call_channel_msg(const MessageHeader& hdr, Writ payload) noexcept;
    logos::expected<void> handle_ctx_channel_msg(const MessageHeader& hdr, Writ payload) noexcept;
    void handle_call_close_output(const MessageHeader& hdr) noexcept;
    void handle_ctx_close_output(const MessageHeader& hdr) noexcept;
    void handle_close_input(const MessageHeader& hdr) noexcept;
    logos::expected<void> handle_credit(const MessageHeader& hdr, uint64_t credit) noexcept;
    void end_session() noexcept;
    void handle_cancel(const MessageHeader& hdr) noexcept;

    // --- State ---

    logos::reactor::TcpSocket sock_;
    SessionSide               side_;

    EndpointRegistry endpoints_;

    // Serializes all writes to sock_. A fiber mutex: a write may suspend the fiber.
    logos::reactor::Mutex write_mutex_;

    // Pending client-side calls (keyed by call_id).
    std::unordered_map<CallID, std::shared_ptr<PendingCall>> pending_calls_;
    std::mutex pending_calls_mutex_;

    // Active server-side contexts (keyed by call_id).
    std::unordered_map<CallID, std::shared_ptr<ActiveContext>> contexts_;
    std::mutex contexts_mutex_;

    // SESSION_START negotiation.
    bool                              negotiated_ = false;
    logos::reactor::Mutex             ngt_mutex_;
    logos::reactor::ConditionVariable ngt_cv_;

    // Call ID counter. Client starts at 2 (even), server at 1 (odd).
    // Incremented by 2 per call to keep client/server IDs disjoint.
    CallID call_id_cnt_;

    bool closed_ = false;

    // Protocol version 2 (see the setters above).
    uint64_t our_window_         = DEFAULT_CHANNEL_BUFFER_SIZE;
    uint64_t window_             = DEFAULT_CHANNEL_BUFFER_SIZE;
    uint64_t our_max_calls_      = DEFAULT_MAX_CONCURRENT_CALLS;
    uint64_t peer_max_calls_     = 0;
    uint64_t max_message_bytes_  = 64u * 1024u * 1024u;
    uint64_t calls_out_          = 0;   // our calls without a RETURN (counted when the peer limits)
    uint64_t running_            = 0;   // the peer's handlers running here
    // Fibers that use the session until they end: run()'s, and each handler's (its
    // RETURN and its context's removal come after running_ goes down). The
    // destructor waits for none to be left.
    bool     reading_            = false;
    uint64_t handler_fibers_     = 0;
    std::optional<ErrCode> failure_;
    // Every flow wait: a channel window, the peer's call limit, this side's handler
    // limit. Fibers re-check their condition on each notify_all.
    logos::reactor::Mutex             flow_mutex_;
    logos::reactor::ConditionVariable flow_cv_;
    void flow_notify() noexcept;

    // ADR 0065 W6: this side's schema documents and their shapes.
    std::vector<AnyVal>                   schema_docs_;
    std::vector<logos::writ::SchemaShape> schema_shapes_;
    std::string                           refusal_;

    logos::expected<void> put_schemas(ConnectionMetadata& meta) noexcept;
};

} // namespace logos::hrpc
