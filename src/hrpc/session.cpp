//
// HRPC Session implementation — Memoria's protocol version 2 over TCP.
//
// Wire framing (common.hpp has the header):
//   1. Read 4 bytes → message_size (total wire bytes for this message). Below a
//      header or above the configured limit ends the session (parse_error).
//   2. Read the rest into one buffer; check the header (header_valid).
//   3. The document, if any, is the compactified image after the header and its
//      optional fields: checked (check_image), then read in place
//      (logos::writ::WritCtr::from_buffer, which takes the buffer).
//
// Session start: each side sends SESSION_START with the protocol version in the call
// ID field and its ConnectionMetadata. The client sends first; the server answers
// with its own, also when it refuses the client's version (then it closes). A side
// refuses another version (ErrCode::unsupported).
//
// Channels (Memoria docs/hrpc-quic.md, "On TCP since step 1"): both sides count each
// channel message's framed size. A sender waits while the bytes in flight on the
// channel (sent less the peer's credit) are at least the window; the receiver
// credits the total it has consumed when the bytes consumed since its last credit
// reach half the window, and refuses a message that starts while the bytes received
// and not yet credited are at least the window. The window is the smaller of the two
// sides' CHAN_BUF_SIZE.
//
// Calls in flight (docs/hrpc-quic.md, "Calls in flight on TCP"): a side whose peer
// sent MAX_CONCURRENT_CALLS waits in call_async() at that many calls without a
// RETURN; the receiver runs at most its own limit of handlers and stops reading while
// a CALL past it waits (one CALL parked: the reader itself).
//
// Streaming design:
//   - Call::push()    → sends CallChannelMessage over the wire (after the window).
//   - Context::push() → sends ContextChannelMessage over the wire (after the window).
//   - Context::pop()  → blocks on a local Channel fed by handle_call_channel_msg().
//   - Call::pop()     → blocks on a local Channel fed by handle_ctx_channel_msg().

#include <logos/hrpc/session.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/image_check.hpp>
#include <logos/reactor/scheduler.hpp>
#include <logos/verification/assert.hpp>

#include <cstring>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

namespace logos::hrpc {

using logos::reactor::Scheduler;

// ---------------------------------------------------------------------------
// Local helper: read exactly 'size' bytes from sock.
// Returns false on connection close or error.
// ---------------------------------------------------------------------------
static bool read_exact(logos::reactor::TcpSocket& sock, void* buf, size_t size) noexcept {
    uint8_t* ptr = static_cast<uint8_t*>(buf);
    size_t remaining = size;
    while (remaining > 0) {
        auto res = sock.read(ptr, remaining);
        if (!res || *res == 0) return false;
        ptr       += static_cast<size_t>(*res);
        remaining -= static_cast<size_t>(*res);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Constructor / Destructor
// ---------------------------------------------------------------------------

Session::Session(logos::reactor::TcpSocket sock, SessionSide side)
    : sock_(std::move(sock))
    , side_(side)
    , call_id_cnt_(side == SessionSide::Client ? 2u : 1u)
{
    // No Nagle: HRPC writes small messages (CALLs, credits, RETURNs) back to back,
    // and with Nagle's algorithm the second waits for the ACK of the first, which a
    // peer with nothing to send delays (pipelined calls stalled for a whole handler).
    int on = 1;
    if (sock_.valid()) (void)::setsockopt(sock_.fd(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

// A session that its reader or a handler still uses waits for them to leave it: a
// caller that closes and returns, or a server whose peer went while a handler waits
// for its channel, would otherwise leave them on freed memory. Run in a fiber when
// either was started (they are fibers of this scheduler). A handler that never
// returns keeps the session, as it keeps its caller waiting.
Session::~Session() {
    if (reading_ || handler_fibers_ > 0) {
        if (!closed_) close();
        else sock_.shutdown_and_close();
        flow_mutex_.lock();
        flow_cv_.wait(flow_mutex_, [this] { return !reading_ && handler_fibers_ == 0; });
        flow_mutex_.unlock();
    }
    closed_ = true;
}

void Session::flow_notify() noexcept {
    logos::reactor::LockGuard lock(flow_mutex_);
    flow_cv_.notify_all();
}

// ---------------------------------------------------------------------------
// start() — session negotiation
// ---------------------------------------------------------------------------

logos::expected<void> Session::send_start() noexcept {
    LOGOS_TRY(auto meta, ConnectionMetadata::make(our_window_, our_max_calls_));
    LOGOS_TRY_VOID(put_schemas(meta));
    if (!refusal_.empty()) {
        LOGOS_TRY(auto s, meta.doc.make_string(refusal_));
        LOGOS_TRY_VOID(meta.map.put(keys::REFUSED, s.to_anyval()));
    }
    return send_message(MessageType::SessionStart, PROTOCOL_VERSION, nullptr, 0, &meta.doc);
}

logos::expected<void> Session::start() noexcept {
    if (side_ == SessionSide::Client) {
        // Send SESSION_START to server, then block until run() receives the ack.
        // The run() fiber must already be spawned before calling start().
        LOGOS_TRY_VOID(send_start());

        ngt_mutex_.lock();
        ngt_cv_.wait(ngt_mutex_, [this] { return negotiated_; });
        ngt_mutex_.unlock();
        if (failure_) return std::unexpected(logos::err(*failure_));
        if (!refusal_.empty()) return std::unexpected(logos::err(ErrCode::schema_refused));
        if (closed_) return std::unexpected(logos::err(ErrCode::closed));
    }
    // Server side: no-op. Negotiation is handled by run() when it receives
    // the client's SESSION_START and sends back the ack automatically.
    // Endpoints should be registered before calling run().
    return {};
}

// ---------------------------------------------------------------------------
// run() — inbound message loop
// ---------------------------------------------------------------------------

bool Session::header_valid(const MessageHeader& hdr, size_t size) const noexcept {
    if (size < MessageHeader::kBaseSize) return false;
    if (hdr.header_size() > size) return false;
    if (hdr.type_code() >= MESSAGE_TYPES) return false;
    // A peer that did not hear SessionFeatures::SessionDrain from us never sends it.
    if (hdr.type() == MessageType::SessionDrain) return false;
    if (hdr.type() == MessageType::Call && !hdr.has_endpoint_id()) return false;
    bool credit_type = hdr.type() == MessageType::CallChannelCredit ||
                       hdr.type() == MessageType::ContextChannelCredit;
    if (credit_type != hdr.has_credit()) return false;
    return true;
}

void Session::run() noexcept {
    reading_ = true;
    while (!closed_) {
        // Step 1: read first 4 bytes (message_size field).
        uint32_t msg_size = 0;
        if (!read_exact(sock_, &msg_size, 4)) {
            break;
        }

        if (msg_size < MessageHeader::kBaseSize || msg_size > max_message_bytes_) {
            (void)fail(ErrCode::parse_error);
            break;
        }

        // Step 2: one buffer for the whole message (new[]: aligned for the header and
        // for the image, which starts at a multiple of 8).
        std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[msg_size]);
        if (!buf) { (void)fail(ErrCode::parse_error); break; }
        std::memcpy(buf.get(), &msg_size, 4);

        // Step 3: read remaining bytes.
        size_t remaining = static_cast<size_t>(msg_size) - 4u;
        if (remaining > 0) {
            if (!read_exact(sock_, buf.get() + 4, remaining)) {
                break;
            }
        }

        // Step 4: the header, and its optional fields, before the buffer goes to the
        // document.
        MessageHeader hdr;
        std::memcpy(&hdr, buf.get(), sizeof(hdr));
        if (!header_valid(hdr, msg_size)) { (void)fail(ErrCode::parse_error); break; }
        EndpointID endpoint{};
        if (hdr.has_endpoint_id()) endpoint = hdr.endpoint_id(buf.get());
        uint64_t credit = hdr.has_credit() ? hdr.credit(buf.get()) : 0;

        // Step 5: the document image, checked, then read in place.
        Writ payload;
        size_t hdr_size = hdr.header_size();
        if (msg_size >= hdr_size + logos::writ::WritCtr::minimum_ctr_size()) {
            std::span<const uint8_t> image(buf.get() + hdr_size, msg_size - hdr_size);
            logos::writ::ImageCheckOpts check;
            check.max_depth = MAX_DOCUMENT_DEPTH;
            check.max_nodes = document_values_limit(image.size());
            if (logos::writ::check_image(image, check)) { (void)fail(ErrCode::parse_error); break; }
            auto doc = logos::writ::WritCtr::from_buffer(std::move(buf), msg_size, hdr_size);
            if (!doc) { (void)fail(ErrCode::parse_error); break; }
            payload = std::move(*doc);
        } else if (msg_size != hdr_size) {
            (void)fail(ErrCode::parse_error);
            break;
        }

        if (!handle_message(hdr, endpoint, credit, std::move(payload))) {
            if (!failure_) failure_ = ErrCode::parse_error;
            break;
        }
    }

    end_session();
    reading_ = false;
    flow_notify();
}

// The session's end: every waiter wakes. Calls without a response get an error
// response; input channels end; windows close.
void Session::end_session() noexcept {
    closed_ = true;

    // Wake any fibers waiting for negotiation (prevent hang on error).
    {
        logos::reactor::LockGuard lock(ngt_mutex_);
        negotiated_ = true;
        ngt_cv_.notify_all();
    }

    std::vector<std::shared_ptr<PendingCall>> calls;
    {
        std::lock_guard lock(pending_calls_mutex_);
        for (auto& kv : pending_calls_) calls.push_back(kv.second);
    }
    for (auto& pc : calls) {
        for (auto& w : pc->out_win) w.closed = true;
        for (auto& ch : pc->output_channels) ch->send(StreamMessage{});
        logos::reactor::LockGuard pc_lock(pc->mutex);
        if (!pc->response.has_value()) {
            auto err_resp = Response::error("Session closed", ErrorType::Hrpc, HrpcErrors::Other);
            pc->response = err_resp ? std::move(*err_resp) : Response{};
            pc->cv.notify_one();
        }
    }

    std::vector<std::shared_ptr<ActiveContext>> ctxs;
    {
        std::lock_guard lock(contexts_mutex_);
        for (auto& kv : contexts_) ctxs.push_back(kv.second);
    }
    for (auto& actx : ctxs) {
        for (auto& w : actx->out_win) w.closed = true;
        for (auto* ch : actx->raw_input_ptrs) ch->send(StreamMessage{});
    }

    flow_notify();
}

logos::expected<void> Session::fail(ErrCode code) noexcept {
    if (!failure_) failure_ = code;
    closed_ = true;
    sock_.shutdown_and_close();
    return std::unexpected(logos::err(code));
}

// ---------------------------------------------------------------------------
// close()
// ---------------------------------------------------------------------------

void Session::close() noexcept {
    if (closed_) return;
    (void)send_message(MessageType::SessionClose, 0);  // best-effort, ignore error
    closed_ = true;
    sock_.shutdown_and_close();
    flow_notify();
}

// ---------------------------------------------------------------------------
// call() and call_async()
// ---------------------------------------------------------------------------

logos::expected<Response> Session::call(const EndpointID& endpoint, Request request,
                                         uint16_t input_channels,
                                         uint16_t output_channels) noexcept {
    LOGOS_TRY(auto pending, call_async(endpoint, std::move(request),
                                       input_channels, output_channels));
    return pending->wait();
}

logos::expected<std::shared_ptr<Call>> Session::call_async(
    const EndpointID& endpoint,
    Request           request,
    uint16_t          input_channels,
    uint16_t          output_channels) noexcept {

    // The peer's call limit is known after the negotiation.
    if (!negotiated_) {
        ngt_mutex_.lock();
        ngt_cv_.wait(ngt_mutex_, [this] { return negotiated_; });
        ngt_mutex_.unlock();
    }
    if (closed_) return std::unexpected(logos::err(ErrCode::closed));

    // At the peer's limit, wait for a RETURN. Counted before anything can suspend.
    if (peer_max_calls_) {
        flow_mutex_.lock();
        flow_cv_.wait(flow_mutex_, [this] { return closed_ || calls_out_ < peer_max_calls_; });
        flow_mutex_.unlock();
        if (closed_) return std::unexpected(logos::err(ErrCode::closed));
        ++calls_out_;
    }

    // Allocate call ID.
    CallID call_id = call_id_cnt_;
    call_id_cnt_ += 2;

    // Set channel counts in the request.
    if (input_channels > 0) {
        LOGOS_TRY_VOID(request.set_input_channels(input_channels));
    }
    if (output_channels > 0) {
        LOGOS_TRY_VOID(request.set_output_channels(output_channels));
    }

    // Build PendingCall state.
    auto pending = std::make_shared<PendingCall>();
    pending->call_id = call_id;

    // output_channels: Context (server) sends → Call (client) receives.
    // These channels are fed by handle_ctx_channel_msg().
    pending->output_channels.reserve(output_channels);
    for (uint16_t i = 0; i < output_channels; ++i) {
        pending->output_channels.push_back(
            std::make_unique<logos::reactor::Channel<StreamMessage>>(0));
    }
    pending->in_win.resize(output_channels);
    pending->out_win.resize(input_channels);

    // Register in pending map before sending (avoid race with fast response).
    {
        std::lock_guard lock(pending_calls_mutex_);
        pending_calls_[call_id] = pending;
    }

    // Send the CALL message. A failed send gives the slot back.
    auto sent = send_message(MessageType::Call, call_id, &endpoint, 0, &request.doc);
    if (!sent) {
        {
            std::lock_guard lock(pending_calls_mutex_);
            pending_calls_.erase(call_id);
        }
        if (peer_max_calls_ && calls_out_ > 0) { --calls_out_; flow_notify(); }
        return std::unexpected(std::move(sent.error()));
    }

    return std::make_shared<Call>(std::move(pending), this);
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

logos::expected<void> Session::send_raw(const uint8_t* data, size_t size) noexcept {
    if (closed_) return std::unexpected(logos::err(ErrCode::closed));
    logos::reactor::LockGuard lock(write_mutex_);
    return sock_.write_all(data, size);
}

std::span<const uint8_t> Session::Frame::bytes() const noexcept {
    if (!bare.empty()) return {bare.data(), bare.size()};
    auto s = packed.framed_span();
    return s ? std::span<const uint8_t>(s->data(), s->size()) : std::span<const uint8_t>{};
}

logos::expected<Session::Frame> Session::frame(MessageType type, CallID call_id,
                                               const EndpointID* endpoint,
                                               ChannelCode ch_code,
                                               const Writ* payload,
                                               const uint64_t* credit) noexcept {
    uint32_t opt = (endpoint ? MessageHeader::kOptEndpointId : 0u) |
                   (credit ? MessageHeader::kOptCredit : 0u);
    size_t hdr_size = MessageHeader::kBaseSize + MessageHeader::optionals_size(opt);

    Frame f;
    uint8_t* msg = nullptr;
    size_t total = 0;
    if (payload && !payload->is_null()) {
        // The image, compactified with the header's bytes reserved in front of it.
        logos::writ::CompactifyOpts o;
        o.front = hdr_size;
        o.max_depth = MAX_DOCUMENT_DEPTH;
        bool reached_twice = false;
        o.reached_twice = &reached_twice;
        LOGOS_TRY(f.packed, logos::writ::compactify(*payload, o));
        auto span = f.packed.framed_span();
        if (!span) return std::unexpected(logos::err(ErrCode::out_of_memory));
        msg   = span->data();
        total = span->size();
        // MAX_DOCUMENT_VALUES: counted only for a copy with a shared object or a cycle,
        // the image as the peer will count it; a tree is within it by its size.
        if (reached_twice) {
            std::span<const uint8_t> image(msg + hdr_size, total - hdr_size);
            logos::writ::ImageCheckOpts check;
            check.max_nodes = document_values_limit(image.size());
            if (logos::writ::check_image(image, check))
                return std::unexpected(logos::err(logos::writ::ErrCode::too_many_values));
        }
    } else {
        f.bare.assign(hdr_size, 0);
        msg   = f.bare.data();
        total = hdr_size;
    }
    if (total > MESSAGE_SIZE_LIMIT) return std::unexpected(logos::err(ErrCode::out_of_memory));

    MessageHeader hdr{};
    hdr.message_size = static_cast<uint32_t>(total);
    hdr.call_id      = call_id;
    hdr.set_type(type);
    hdr.set_channel_code(ch_code);
    hdr.set_optionals(opt);
    std::memcpy(msg, &hdr, sizeof(hdr));
    std::memset(msg + MessageHeader::kBaseSize, 0, hdr_size - MessageHeader::kBaseSize);
    if (endpoint) hdr.set_endpoint_id(msg, *endpoint);
    if (credit)   hdr.set_credit(msg, *credit);
    return f;
}

logos::expected<void> Session::send_message(MessageType type, CallID call_id,
                                             const EndpointID* endpoint,
                                             ChannelCode ch_code,
                                             const Writ* payload) noexcept {
    LOGOS_TRY(auto f, frame(type, call_id, endpoint, ch_code, payload));
    auto b = f.bytes();
    return send_raw(b.data(), b.size());
}

logos::expected<void> Session::send_credit(MessageType type, CallID call_id, ChannelCode code,
                                            uint64_t credit) noexcept {
    LOGOS_TRY(auto f, frame(type, call_id, nullptr, code, nullptr, &credit));
    auto b = f.bytes();
    return send_raw(b.data(), b.size());
}

// ---------------------------------------------------------------------------
// send_return() — send a RETURN message with a Response payload
// ---------------------------------------------------------------------------

logos::expected<void> Session::send_return(CallID call_id, Response response) noexcept {
    auto f = frame(MessageType::Return, call_id, nullptr, 0, &response.doc);
    if (!f || response.doc.is_null()) {
        // The handler ran; only its response cannot go: no document, values nested
        // deeper than Writ copies (too_deep), or larger than a message may be. The
        // caller gets an error in its place, never silence (it would wait for ever):
        // HRPC / OTHER, as Memoria agreed, since the codes that say the call was not
        // run (INVALID_ENDPOINT, REFUSED, LIMIT, DENIED, CHANGED) would let it retry.
        const char* why = response.doc.is_null()
            ? "HRPC: the handler gave no response"
            : f.error().code() == uint64_t(logos::writ::ErrCode::too_deep)
                ? "HRPC: the values of the response are nested too deep"
            : f.error().code() == uint64_t(logos::writ::ErrCode::too_many_values)
                ? "HRPC: the values of the response are too many as a tree, or in a cycle"
                : "HRPC: the response cannot be sent (larger than a message may be)";
        LOGOS_TRY(auto er, Response::error(why, ErrorType::Hrpc, HrpcErrors::Other));
        f = frame(MessageType::Return, call_id, nullptr, 0, &er.doc);
        if (!f) return std::unexpected(std::move(f.error()));
    }
    auto b = f->bytes();
    return send_raw(b.data(), b.size());
}

// ---------------------------------------------------------------------------
// send_channel_message() — public, used by Call::push() and Context::push()
// ---------------------------------------------------------------------------

logos::expected<void> Session::send_channel_message(MessageType type, CallID call_id,
                                                     ChannelCode code,
                                                     StreamMessage msg) noexcept {
    // The channel's window: a call's (the call's side) or a context's.
    std::shared_ptr<PendingCall> pc;
    std::shared_ptr<ActiveContext> actx;
    OutWindow* w = nullptr;
    if (type == MessageType::CallChannelMessage) {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(call_id);
        if (it != pending_calls_.end()) pc = it->second;
        if (pc && code < pc->out_win.size()) w = &pc->out_win[code];
    } else {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(call_id);
        if (it != contexts_.end()) actx = it->second;
        if (actx && code < actx->out_win.size()) w = &actx->out_win[code];
    }
    // No such channel, or a call already answered: the channel is closed.
    if (!w || w->closed || closed_) return std::unexpected(logos::err(ErrCode::closed));

    if (msg.doc.is_null()) {
        // Null doc = end-of-stream sentinel: send close-output message instead.
        w->closed = true;
        MessageType close_type = (type == MessageType::CallChannelMessage)
            ? MessageType::CallCloseOutput
            : MessageType::ContextCloseOutput;
        return send_message(close_type, call_id, nullptr, code, nullptr);
    }

    LOGOS_TRY(auto f, frame(type, call_id, nullptr, code, &msg.doc));
    auto b = f.bytes();

    // Wait while a full window is in flight; then count the bytes before the write
    // (the write may suspend, and the credit for them may be handled first).
    flow_mutex_.lock();
    flow_cv_.wait(flow_mutex_, [&] { return closed_ || w->closed || w->sent - w->credited < window_; });
    flow_mutex_.unlock();
    if (closed_ || w->closed) return std::unexpected(logos::err(ErrCode::closed));
    w->sent += b.size();
    return send_raw(b.data(), b.size());
}

// ---------------------------------------------------------------------------
// Credit for what was consumed
// ---------------------------------------------------------------------------

void Session::consumed(InWindow& w, MessageType credit_type, CallID call_id,
                       ChannelCode code, uint32_t size) noexcept {
    w.consumed += size;
    if (closed_) return;
    uint64_t half = window_ / 2;
    if (w.consumed - w.reported >= (half ? half : 1)) {
        w.reported = w.consumed;
        (void)send_credit(credit_type, call_id, code, w.consumed);   // a failed send ends the session
    }
}

void session_consumed_call(Session* s, PendingCall& pc, ChannelCode code, uint32_t size) noexcept {
    if (code < pc.in_win.size())
        s->consumed(pc.in_win[code], MessageType::CallChannelCredit, pc.call_id, code, size);
}

void Session::consumed_ctx(CallID call_id, ChannelCode code, uint32_t size) noexcept {
    std::shared_ptr<ActiveContext> actx;
    {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(call_id);
        if (it == contexts_.end()) return;
        actx = it->second;
    }
    if (code < actx->in_win.size())
        consumed(actx->in_win[code], MessageType::ContextChannelCredit, call_id, code, size);
}

void session_consumed_ctx(Session* s, CallID call_id, ChannelCode code, uint32_t size) noexcept {
    s->consumed_ctx(call_id, code, size);
}

// ---------------------------------------------------------------------------
// handle_message() — dispatch inbound messages
// ---------------------------------------------------------------------------

logos::expected<void> Session::handle_message(const MessageHeader& hdr,
                                               const EndpointID& endpoint,
                                               uint64_t credit,
                                               Writ payload) noexcept {
    // Nothing but the start (or a close) before the negotiation; no second start.
    if (hdr.type() == MessageType::SessionStart) {
        if (negotiated_) return fail(ErrCode::parse_error);
        return handle_session_start(hdr, std::move(payload));
    }
    if (hdr.type() == MessageType::SessionClose) {
        handle_session_close();
        return {};
    }
    if (!negotiated_) return fail(ErrCode::parse_error);

    switch (hdr.type()) {
        case MessageType::Call:
            return handle_call(hdr, endpoint, std::move(payload));
        case MessageType::Return:
            handle_return(hdr, std::move(payload));
            break;
        case MessageType::CallChannelMessage:
            return handle_call_channel_msg(hdr, std::move(payload));
        case MessageType::ContextChannelMessage:
            return handle_ctx_channel_msg(hdr, std::move(payload));
        case MessageType::CallCloseOutput:
            handle_call_close_output(hdr);
            break;
        case MessageType::ContextCloseOutput:
            handle_ctx_close_output(hdr);
            break;
        case MessageType::CallCloseInput:
        case MessageType::ContextCloseInput:
            handle_close_input(hdr);
            break;
        case MessageType::CallChannelCredit:
        case MessageType::ContextChannelCredit:
            return handle_credit(hdr, credit);
        case MessageType::CancelCall:
            handle_cancel(hdr);
            break;
        default:
            break;
    }
    return {};
}

// ---------------------------------------------------------------------------
// handle_session_start()
// ---------------------------------------------------------------------------

// ADR 0065 W6: this side's schema documents, copied into the metadata as SCHEMAS.
logos::expected<void> Session::add_schema(logos::writ::TypeDoc doc, AnyVal root) noexcept {
    auto shape = logos::writ::schema_shape(doc);
    if (!shape.valid) return std::unexpected(logos::err(ErrCode::schema_refused));
    schema_docs_.push_back(root);
    schema_shapes_.push_back(std::move(shape));
    return {};
}

logos::expected<void> Session::put_schemas(ConnectionMetadata& meta) noexcept {
    if (schema_docs_.empty()) return {};
    LOGOS_TRY(auto arr, meta.doc.make_array(schema_docs_.size()));
    logos::writ::DeepCopyState dedup(meta.doc.holder());
    for (AnyVal d : schema_docs_) {
        AnyVal c = logos::writ::deep_copy_anyval(d, dedup);
        if (dedup.failed) return std::unexpected(logos::err(ErrCode::out_of_memory));
        LOGOS_TRY_VOID(arr.push_back(c));
    }
    return meta.map.put(keys::SCHEMAS, arr.to_anyval());
}

logos::expected<void> Session::handle_session_start(const MessageHeader& hdr,
                                                     Writ payload) noexcept {
    // The peer's protocol version. A server answers another one with its own start
    // first, so that the peer learns this side's version and refuses it the same way.
    if (hdr.call_id != PROTOCOL_VERSION) {
        if (side_ == SessionSide::Server) (void)send_start();
        auto r = fail(ErrCode::unsupported);
        logos::reactor::LockGuard lock(ngt_mutex_);
        negotiated_ = true;
        ngt_cv_.notify_all();
        return r;
    }
    if (!payload.live_header()) return fail(ErrCode::parse_error);
    auto peer = ConnectionMetadata::from_doc(std::move(payload));
    if (!peer.valid()) return fail(ErrCode::parse_error);

    uint64_t theirs = peer.channel_buffer_size();
    window_         = theirs < our_window_ ? theirs : our_window_;
    peer_max_calls_ = peer.max_concurrent_calls();

    if (side_ == SessionSide::Server) {
        // Compare each client schema with ours of the same schema code.
        std::string why;
        auto arr = logos::writ::as_array(peer.map.get(keys::SCHEMAS), peer.doc.holder());
        for (uint64_t i = 0; i < arr.size(); ++i) {
            auto theirs_s = logos::writ::schema_shape(logos::writ::TypeDoc::of(arr.get(i)));
            if (!theirs_s.valid) { why += "a SESSION_START schema is not a schema document\n"; continue; }
            for (auto& ours : schema_shapes_) {
                if (ours.code != theirs_s.code) continue;
                for (auto& r : logos::writ::schema_compat(ours, theirs_s))
                    why += "schema " + std::to_string(ours.code) + ": " + r + "\n";
            }
        }
        // Acknowledge: send our own SESSION_START, with the refusal if any.
        refusal_ = why;
        LOGOS_TRY_VOID(send_start());

        {
            logos::reactor::LockGuard lock(ngt_mutex_);
            negotiated_ = true;
            ngt_cv_.notify_all();
        }
        if (!why.empty()) {
            failure_ = ErrCode::schema_refused;
            handle_session_close();
            return std::unexpected(logos::err(ErrCode::schema_refused));
        }
    } else {
        // Client received server's acknowledgment: a refusal ends the session.
        std::string why;
        if (peer.map.has_key(keys::REFUSED))
            why = std::string(logos::writ::as_string(peer.map.get(keys::REFUSED), peer.doc.holder()).view());
        logos::reactor::LockGuard lock(ngt_mutex_);
        refusal_ = why;
        negotiated_ = true;
        ngt_cv_.notify_all();
        if (!why.empty()) {
            failure_ = ErrCode::schema_refused;
            return std::unexpected(logos::err(ErrCode::schema_refused));
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// handle_session_close()
// ---------------------------------------------------------------------------

void Session::handle_session_close() noexcept {
    closed_ = true;
    sock_.shutdown_and_close();
}

// ---------------------------------------------------------------------------
// handle_call() — server side: dispatch inbound call to a handler fiber
// ---------------------------------------------------------------------------

logos::expected<void> Session::handle_call(const MessageHeader& hdr,
                                            const EndpointID& endpoint_id,
                                            Writ payload) noexcept {
    HandlerFn* handler_fn_ptr = endpoints_.get(endpoint_id);
    if (!handler_fn_ptr) {
        LOGOS_TRY(auto err_resp, Response::error("Unknown endpoint", ErrorType::Hrpc,
                                                 HrpcErrors::InvalidEndpoint));
        return send_return(hdr.call_id, std::move(err_resp));
    }

    // At this side's limit of handlers, the CALL waits here, and so does the reading:
    // the peer's data behind it waits in TCP (one CALL parked).
    if (our_max_calls_) {
        flow_mutex_.lock();
        flow_cv_.wait(flow_mutex_, [this] { return closed_ || running_ < our_max_calls_; });
        flow_mutex_.unlock();
        if (closed_) return {};
    }

    // The handler stays in the registry (a node container: the pointer is stable)
    // and serves every call to its endpoint. Moving it out left the registry
    // holding an empty function, and the endpoint's second call jumped to null.
    HandlerFn* handler_fn = handler_fn_ptr;

    Request request = Request::from_doc(std::move(payload));

    uint16_t in_count  = request.input_channels();
    uint16_t out_count = request.output_channels();

    // Build ActiveContext.
    auto actx = std::make_shared<ActiveContext>();

    // Create input channels and collect raw pointers before moving ownership
    // into Context. Context owns the Channel objects (unique_ptr); ActiveContext
    // keeps raw pointers so Session can feed them when CallChannelMessage arrives.
    std::vector<std::unique_ptr<logos::reactor::Channel<StreamMessage>>> owned_channels;
    owned_channels.reserve(in_count);
    actx->raw_input_ptrs.reserve(in_count);
    for (uint16_t i = 0; i < in_count; ++i) {
        auto ch = std::make_unique<logos::reactor::Channel<StreamMessage>>(0);
        actx->raw_input_ptrs.push_back(ch.get());
        owned_channels.push_back(std::move(ch));
    }
    actx->in_win.resize(in_count);
    actx->out_win.resize(out_count);

    // Set up Context.
    actx->ctx.set_session(this);
    actx->ctx.set_request(std::move(request));
    actx->ctx.set_endpoint_id(endpoint_id);
    actx->ctx.set_call_id(hdr.call_id);

    // Transfer channel ownership into Context.
    actx->ctx.set_input_channels(std::move(owned_channels));

    // Register context.
    {
        std::lock_guard lock(contexts_mutex_);
        contexts_[hdr.call_id] = actx;
    }
    ++running_;
    ++handler_fibers_;

    CallID call_id = hdr.call_id;

    // Spawn handler fiber.
    Scheduler::current()->spawn(
        [this, handler_fn, actx, call_id]() mutable {
            Response rs = (*handler_fn)(actx->ctx);

            // The handler's output channels still open close toward the peer before
            // the response, so that the caller's input channels always end.
            for (size_t k = 0; k < actx->out_win.size(); ++k) {
                if (actx->out_win[k].closed) continue;
                actx->out_win[k].closed = true;
                if (!closed_) (void)send_message(MessageType::ContextCloseOutput, call_id, nullptr,
                                                 static_cast<ChannelCode>(k), nullptr);
            }
            // The handler's slot is free before the RETURN is written (so the peer,
            // counting RETURNs, never makes this side run more than its limit).
            --running_;
            flow_notify();

            if (!closed_) (void)send_return(call_id, std::move(rs));  // a failed send ends the session

            {
                std::lock_guard lock(contexts_mutex_);
                contexts_.erase(call_id);
            }
            --handler_fibers_;
            flow_notify();
        },
        "hrpc-handler"
    );

    return {};
}

// ---------------------------------------------------------------------------
// handle_return() — client side: deliver response to waiting Call
// ---------------------------------------------------------------------------

void Session::handle_return(const MessageHeader& hdr, Writ payload) noexcept {
    // Every CALL is answered by one RETURN, also when the call was dropped here.
    if (peer_max_calls_ && calls_out_ > 0) {
        --calls_out_;
        flow_notify();
    }

    std::shared_ptr<PendingCall> pc;
    {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(hdr.call_id);
        if (it == pending_calls_.end()) return;
        pc = it->second;
        pending_calls_.erase(it);
    }

    // The peer's context and its windows are gone: the call's output channels close.
    for (auto& w : pc->out_win) w.closed = true;
    flow_notify();

    Response rs = Response::from_doc(std::move(payload));

    logos::reactor::LockGuard pc_lock(pc->mutex);
    pc->response = std::move(rs);
    pc->cv.notify_one();
}

// ---------------------------------------------------------------------------
// Channel messages: the receiver's window
// ---------------------------------------------------------------------------

// A message that starts while the bytes received and not yet credited are at least
// the window is the peer's fault.
static bool window_admits(InWindow& w, uint64_t window, uint32_t size) noexcept {
    if (w.received - w.reported >= window) return false;
    w.received += size;
    return true;
}

logos::expected<void> Session::handle_call_channel_msg(const MessageHeader& hdr, Writ payload) noexcept {
    std::shared_ptr<ActiveContext> actx;
    {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(hdr.call_id);
        if (it == contexts_.end()) return {};   // late: its call is gone
        actx = it->second;
    }

    ChannelCode code = hdr.channel_code();
    if (code < actx->raw_input_ptrs.size()) {
        if (!window_admits(actx->in_win[code], window_, hdr.message_size)) return fail(ErrCode::parse_error);
        StreamMessage msg = StreamMessage::from_doc(std::move(payload));
        msg.wire_size = hdr.message_size;
        actx->raw_input_ptrs[code]->send(std::move(msg));
    }
    return {};
}

logos::expected<void> Session::handle_ctx_channel_msg(const MessageHeader& hdr, Writ payload) noexcept {
    std::shared_ptr<PendingCall> pc;
    {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(hdr.call_id);
        if (it == pending_calls_.end()) return {};   // late: its call is gone
        pc = it->second;
    }

    ChannelCode code = hdr.channel_code();
    if (code < pc->output_channels.size()) {
        if (!window_admits(pc->in_win[code], window_, hdr.message_size)) return fail(ErrCode::parse_error);
        StreamMessage msg = StreamMessage::from_doc(std::move(payload));
        msg.wire_size = hdr.message_size;
        pc->output_channels[code]->send(std::move(msg));
    }
    return {};
}

// ---------------------------------------------------------------------------
// handle_call_close_output() — call side closed its output → sentinel to ctx
// ---------------------------------------------------------------------------

void Session::handle_call_close_output(const MessageHeader& hdr) noexcept {
    std::shared_ptr<ActiveContext> actx;
    {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(hdr.call_id);
        if (it == contexts_.end()) return;
        actx = it->second;
    }

    ChannelCode code = hdr.channel_code();
    if (code < actx->raw_input_ptrs.size()) {
        // Null-doc sentinel signals end-of-stream to Context::pop().
        actx->raw_input_ptrs[code]->send(StreamMessage{});
    }
}

// ---------------------------------------------------------------------------
// handle_ctx_close_output() — context closed its output → sentinel to call
// ---------------------------------------------------------------------------

void Session::handle_ctx_close_output(const MessageHeader& hdr) noexcept {
    std::shared_ptr<PendingCall> pc;
    {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(hdr.call_id);
        if (it == pending_calls_.end()) return;
        pc = it->second;
    }

    ChannelCode code = hdr.channel_code();
    if (code < pc->output_channels.size()) {
        pc->output_channels[code]->send(StreamMessage{});
    }
}

// ---------------------------------------------------------------------------
// handle_close_input() — the peer stopped reading one of our output channels: it
// is closed here (a sender waiting for its credit wakes).
//   CallCloseInput:    the call's side released a context's output channel.
//   ContextCloseInput: the context's side released a call's output channel.
// ---------------------------------------------------------------------------

void Session::handle_close_input(const MessageHeader& hdr) noexcept {
    ChannelCode code = hdr.channel_code();
    if (hdr.type() == MessageType::CallCloseInput) {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(hdr.call_id);
        if (it != contexts_.end() && code < it->second->out_win.size())
            it->second->out_win[code].closed = true;
    } else {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(hdr.call_id);
        if (it != pending_calls_.end() && code < it->second->out_win.size())
            it->second->out_win[code].closed = true;
    }
    flow_notify();
}

// ---------------------------------------------------------------------------
// handle_credit() — the peer's credit for one of our output channels
//   CallChannelCredit:    from the call's side, for a context's output channel.
//   ContextChannelCredit: from the context's side, for a call's output channel.
// A credit that goes back or passes the bytes sent is the peer's fault.
// ---------------------------------------------------------------------------

logos::expected<void> Session::handle_credit(const MessageHeader& hdr, uint64_t credit) noexcept {
    ChannelCode code = hdr.channel_code();
    std::shared_ptr<PendingCall> pc;
    std::shared_ptr<ActiveContext> actx;
    OutWindow* w = nullptr;
    if (hdr.type() == MessageType::CallChannelCredit) {
        std::lock_guard lock(contexts_mutex_);
        auto it = contexts_.find(hdr.call_id);
        if (it != contexts_.end()) actx = it->second;
        if (actx && code < actx->out_win.size()) w = &actx->out_win[code];
    } else {
        std::lock_guard lock(pending_calls_mutex_);
        auto it = pending_calls_.find(hdr.call_id);
        if (it != pending_calls_.end()) pc = it->second;
        if (pc && code < pc->out_win.size()) w = &pc->out_win[code];
    }
    if (!w) return {};   // the channel's call or context is gone
    if (credit < w->credited || credit > w->sent) return fail(ErrCode::parse_error);
    w->credited = credit;
    flow_notify();
    return {};
}

// ---------------------------------------------------------------------------
// handle_cancel()
// ---------------------------------------------------------------------------

void Session::handle_cancel(const MessageHeader& hdr) noexcept {
    std::lock_guard lock(contexts_mutex_);
    auto it = contexts_.find(hdr.call_id);
    if (it != contexts_.end()) {
        it->second->ctx.set_cancelled(true);
    }
}

} // namespace logos::hrpc

// ---------------------------------------------------------------------------
// Context::push() — defined here to avoid circular include with session.hpp.
// Sends a ContextChannelMessage from server to client via the wire.
// ---------------------------------------------------------------------------

#include <logos/hrpc/context.hpp>

namespace logos::hrpc {

logos::expected<void> Context::push(StreamMessage msg, ChannelCode code) noexcept {
    if (session_) {
        return session_->send_channel_message(
            MessageType::ContextChannelMessage, call_id_, code, std::move(msg));
    }
    return {};
}

} // namespace logos::hrpc

// ---------------------------------------------------------------------------
// Call::push() — sends a CallChannelMessage from client to server via wire.
// ---------------------------------------------------------------------------

#include <logos/hrpc/call.hpp>

namespace logos::hrpc {

logos::expected<void> Call::push(StreamMessage msg, ChannelCode code) noexcept {
    if (session_) {
        return session_->send_channel_message(
            MessageType::CallChannelMessage,
            state_->call_id,
            code,
            std::move(msg));
    }
    return {};
}

} // namespace logos::hrpc
