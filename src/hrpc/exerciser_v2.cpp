// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC protocol version 2 (Memoria docs/hrpc-transport.md, docs/hrpc-quic.md "On TCP
// since step 1" and "Calls in flight on TCP"), checked against a RAW peer: a socket
// whose frames this file builds and reads by hand from Memoria's description, so the
// wire is pinned by the description and not by session.cpp's own code:
//
//   header (16, little-endian): u32 size, u32 bits (type 0-5, channel 8-23, optional
//   fields 24-27), u64 call ID (SESSION_START: the version); then the optional fields
//   in order: session ID 32, endpoint ID 32, shard ID 8, credit 8; then the image.
//
// Tests:
//   start      both starts carry version 2; the server's metadata is fields 1-3
//              (window, features 0, call limit); the window is the smaller side's;
//              an unknown endpoint answers an HRPC error record (type 1, code 0, no
//              field 4).
//   defaults   this side offers a 1 MiB window; the smaller side's wins.
//   version    a version-1 client gets the server's start, then the close, and the
//              server fails with unsupported; a Session client refuses a version-1
//              server the same way.
//   window     a Session client's pushes stop at a full window (never more than the
//              window less a byte plus one message in flight) and go on with the
//              raw peer's credit (a 24-byte message: type 11, field 0x8).
//   credit     a Session client credits what it pops: 24-byte messages of type 10,
//              field 0x8, the total of framed bytes consumed, at half the window.
//   overrun    a peer that sends past the window ends the session (parse_error).
//   badcredit  a credit past the bytes sent ends the session (parse_error).
//   limit      a server limit of 4: a Session client never has more than 4 calls in
//              flight, the server never runs more than 4 handlers, and reaches 4 (with
//              Nagle's algorithm on, the client's pipelined CALLs waited for the ACK the
//              server sent only with a RETURN: never more than 3 ran); a raw peer that
//              sends 40 calls at once is held back to 4 and all 40 are answered.
//   too_deep   a document past Writ's 4096 levels: a call or push returns the error to
//              its sender, a handler's response is answered HRPC / OTHER, the session
//              goes on; a peer's document 4000 deep is checked and handled (the fiber
//              stack holds Writ's recursion to its limit).
//   too_many   a document past MAX_DOCUMENT_VALUES as a tree (shared arrays, 2^31
//              values in a few hundred bytes) or with a cycle: a call returns the
//              error to its sender, a handler's response is HRPC / OTHER, the session
//              goes on; a shared document within it goes; a peer's past it is a parse
//              error, unrun.
//   caller     the Request's METADATA (CallerInfo), on the wire and read back; HRPC
//              DENIED and CHANGED reach the caller.
//   malformed  an unknown type, a credit field on a CALL, a message before the
//              start: each ends the session (parse_error).

#include <logos/hrpc/hrpc.hpp>
#include <logos/writ/clone.hpp>
#include <logos/reactor/reactor.hpp>
#include <logos/reactor/scheduler.hpp>
#include "../reactor/exerciser_ports.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace logos::hrpc;
using namespace logos::reactor;
using namespace logos::reactor::exerciser_ports;
using logos::writ::WritCtr;

// Listener ids (exerciser_ports.hpp), not ports: the kernel picks the ports.
static constexpr uint16_t kBasePort = 0;

#define CHECK(cond, what) do { if (!(cond)) { std::printf("FAIL %s: %s (line %d)\n", (what), #cond, __LINE__); std::exit(1); } } while (0)

static const EndpointID kEcho = [] { EndpointID id{}; id[0] = 0xEC; id[1] = 0x40; return id; }();

// ---------------------------------------------------------------------------
// The raw peer
// ---------------------------------------------------------------------------

static void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
static void put64(std::vector<uint8_t>& b, size_t at, uint64_t v) { std::memcpy(b.data() + at, &v, 8); }
static uint32_t get32(const std::vector<uint8_t>& b, size_t at) { uint32_t v; std::memcpy(&v, b.data() + at, 4); return v; }
static uint64_t get64(const std::vector<uint8_t>& b, size_t at) { uint64_t v; std::memcpy(&v, b.data() + at, 8); return v; }

static size_t opt_bytes(uint32_t opt) {
    return ((opt & 1) ? 32 : 0) + ((opt & 2) ? 32 : 0) + ((opt & 4) ? 8 : 0) + ((opt & 8) ? 8 : 0);
}

// A frame by the description. `ep` / `credit`: the endpoint ID / credit fields.
static std::vector<uint8_t> raw_frame(uint32_t type, uint64_t call_id, uint16_t ch,
                                      const EndpointID* ep, const uint64_t* credit,
                                      const WritCtr* doc, uint32_t extra_opt = 0) {
    uint32_t opt = (ep ? 2u : 0u) | (credit ? 8u : 0u) | extra_opt;
    size_t hdr = 16 + opt_bytes(opt);
    std::vector<uint8_t> image;
    if (doc) {
        auto packed = logos::writ::compactify(*doc).value();
        image.assign(packed.blob_data(), packed.blob_data() + packed.blob_size());
    }
    std::vector<uint8_t> b(hdr + image.size(), 0);
    put32(b, 0, uint32_t(b.size()));
    put32(b, 4, (type & 0x3F) | (uint32_t(ch) << 8) | (opt << 24));
    put64(b, 8, call_id);
    size_t at = 16;
    if (opt & 1) at += 32;
    if (ep)     { std::memcpy(b.data() + at, ep->data(), 32); at += 32; }
    if (opt & 4) at += 8;
    if (credit) { put64(b, at, *credit); at += 8; }
    std::memcpy(b.data() + hdr, image.data(), image.size());
    return b;
}

static void raw_send(TcpSocket& s, const std::vector<uint8_t>& b) { s.write_all(b.data(), b.size()).value(); }

// One message, or false at the connection's end.
static bool raw_read(TcpSocket& s, std::vector<uint8_t>& m) {
    uint8_t sz[4];
    size_t got = 0;
    while (got < 4) { auto n = s.read(sz + got, 4 - got); if (!n || *n == 0) return false; got += size_t(*n); }
    uint32_t size; std::memcpy(&size, sz, 4);
    m.assign(size, 0);
    std::memcpy(m.data(), sz, 4);
    got = 4;
    while (got < size) { auto n = s.read(m.data() + got, size - got); if (!n || *n == 0) return false; got += size_t(*n); }
    return true;
}

static uint32_t m_type(const std::vector<uint8_t>& m) { return get32(m, 4) & 0x3F; }
static uint32_t m_ch(const std::vector<uint8_t>& m)   { return (get32(m, 4) >> 8) & 0xFFFF; }
static uint32_t m_opt(const std::vector<uint8_t>& m)  { return (get32(m, 4) >> 24) & 0xF; }
static uint64_t m_call(const std::vector<uint8_t>& m) { return get64(m, 8); }
static size_t   m_hdr(const std::vector<uint8_t>& m)  { return 16 + opt_bytes(m_opt(m)); }

static WritCtr m_doc(const std::vector<uint8_t>& m) {
    size_t h = m_hdr(m);
    return WritCtr::from_bytes(m.data() + h, m.size() - h).value();
}

// A record (tiny map) document with integer fields.
static WritCtr int_record(std::initializer_list<std::pair<uint8_t, int64_t>> fields) {
    auto doc = logos::writ::make_doc().value();
    auto raw = doc.make_tiny_map(8).value();
    logos::writ::TinyMapView map(raw, doc.holder());
    doc.set_root(map.to_anyval());
    for (auto [k, v] : fields) map.put(k, int_val(v)).value();
    return doc;
}

static int64_t int_of(const WritCtr& doc, logos::writ::TinyMapView m, uint8_t k) {
    return logos::writ::Object(m.get(k), doc.holder()).as_i64().value();
}

// A channel message's document of `n` payload bytes (a string).
static StreamMessage chunk(size_t n, char c) {
    StreamMessage msg;
    msg.doc = logos::writ::make_doc().value();
    auto raw = msg.doc.make_tiny_map(2).value();
    msg.map = logos::writ::TinyMapView(raw, msg.doc.holder());
    msg.doc.set_root(msg.map.to_anyval());
    auto s = msg.doc.make_string(std::string(n, c)).value();
    msg.map.put(keys::MSG_DATA, s.to_anyval()).value();
    return msg;
}

// The raw peer's start as a server or client: version, window, optional call limit.
static std::vector<uint8_t> raw_start(uint64_t version, int64_t window, int64_t max_calls = 0) {
    auto meta = max_calls ? int_record({{1, window}, {2, 0}, {3, max_calls}}) : int_record({{1, window}, {2, 0}});
    return raw_frame(0, version, 0, nullptr, nullptr, &meta);
}

static void sleep_ms(int ms) { Reactor::current()->sleep_for(std::chrono::milliseconds(ms)); }

// ---------------------------------------------------------------------------
// start
// ---------------------------------------------------------------------------
static void test_start() {
    const uint16_t port = kBasePort;
    Reactor reactor;
    bool done = false;
    reactor.spawn([&] {
        auto l = listen_at(port).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.set_channel_buffer_size(4096);
        session.set_max_concurrent_calls(7);
        session.run();
        CHECK(session.channel_window() == 1000, "start: the window is the smaller side's");
        CHECK(session.peer_max_concurrent_calls() == 0, "start: the raw client sent no limit");
    }, "server");
    reactor.spawn([&] {
        auto s = connect_at(port).value();
        raw_send(s, raw_start(2, 1000));
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m), "start: the server's start");
        CHECK(m_type(m) == 0 && m_call(m) == 2 && m_opt(m) == 0, "start: SESSION_START, version 2, no fields");
        auto meta = m_doc(m);
        auto map = meta.root_object().as_tiny_map();
        CHECK(int_of(meta, map, 1) == 4096, "start: channel_buffer_size");
        CHECK(int_of(meta, map, 2) == 0, "start: features");
        CHECK(int_of(meta, map, 3) == 7, "start: max_concurrent_calls");
        CHECK(!map.has_key(4) && !map.has_key(5), "start: no schemas, no refusal");

        // A CALL to an unknown endpoint: an HRPC error record, code INVALID_ENDPOINT.
        auto rq = Request::make().value();
        raw_send(s, raw_frame(2, 8, 0, &kEcho, nullptr, &rq.doc));
        CHECK(raw_read(s, m), "start: the RETURN");
        CHECK(m_type(m) == 3 && m_call(m) == 8, "start: RETURN of call 8");
        auto rs = m_doc(m);
        auto rmap = rs.root_object().as_tiny_map();
        CHECK(int_of(rs, rmap, 2) == 1, "start: status ERROR");
        logos::writ::TinyMapView err(rmap.get(3), rs.holder());
        CHECK(int_of(rs, err, 1) == 1, "start: error type HRPC");
        CHECK(int_of(rs, err, 3) == 0, "start: code INVALID_ENDPOINT");
        CHECK(!err.has_key(4), "start: no endpoint ID field");
        raw_send(s, raw_frame(1, 0, 0, nullptr, nullptr, nullptr));   // SESSION_CLOSE
        done = true;
    }, "raw-client");
    reactor.run();
    CHECK(done, "start");
    std::printf("  [ok] test_start\n");
}

// ---------------------------------------------------------------------------
// defaults: this side offers 1 MiB, and the window is the smaller side's: Memoria's
// default 64 KiB against it is 64 KiB, 4 MiB is 1 MiB.
// ---------------------------------------------------------------------------
static void test_defaults() {
    const uint16_t port = kBasePort + 11;   // malformed takes ids +8..+10
    for (int variant = 0; variant < 2; ++variant) {
        Reactor reactor;
        uint64_t window = 0;
        reactor.spawn([&] {
            auto l = listen_at(uint16_t(port + variant)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.run();
            window = session.channel_window();
        }, "server");
        reactor.spawn([&] {
            auto s = connect_at(uint16_t(port + variant)).value();
            auto meta = int_record({{1, variant ? 4 << 20 : 64 << 10}, {2, 0}});
            raw_send(s, raw_frame(0, 2, 0, nullptr, nullptr, &meta));
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m) && m_type(m) == 0, "defaults: the server's start");
            auto sm = m_doc(m);
            CHECK(int_of(sm, sm.root_object().as_tiny_map(), 1) == 1 << 20, "defaults: this side offers 1 MiB");
            raw_send(s, raw_frame(1, 0, 0, nullptr, nullptr, nullptr));
            while (raw_read(s, m)) {}
        }, "raw-client");
        reactor.run();
        CHECK(window == (variant ? 1u << 20 : 64u << 10),
              variant ? "defaults: 4 MiB against 1 MiB is 1 MiB" : "defaults: 64 KiB against 1 MiB is 64 KiB");
    }
    std::printf("  [ok] test_defaults\n");
}

// ---------------------------------------------------------------------------
// version
// ---------------------------------------------------------------------------
static void test_version() {
    const uint16_t port = kBasePort + 1;
    {
        Reactor reactor;
        std::optional<logos::hrpc::ErrCode> why;
        reactor.spawn([&] {
            auto l = listen_at(port).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.run();
            why = session.failure();
        }, "server");
        reactor.spawn([&] {
            auto s = connect_at(port).value();
            raw_send(s, raw_start(1, 65536));
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m), "version: the server answers with its start");
            CHECK(m_type(m) == 0 && m_call(m) == 2, "version: the server's version 2");
            CHECK(!raw_read(s, m), "version: then it closes");
        }, "raw-client");
        reactor.run();
        CHECK(why == logos::hrpc::ErrCode::unsupported, "version: the server refuses version 1");
    }
    {
        Reactor reactor;
        bool refused = false;
        reactor.spawn([&] {
            auto l = listen_at(port + 100).value();
            auto s = l.accept().value();
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m) && m_type(m) == 0 && m_call(m) == 2, "version: the client's start, version 2");
            raw_send(s, raw_start(1, 65536));
            (void)raw_read(s, m);
        }, "raw-server");
        reactor.spawn([&] {
            Session session(connect_at(port + 100).value(), SessionSide::Client);
            Scheduler::current()->spawn([&session] { session.run(); }, "reader");
            auto r = session.start();
            refused = !r && session.failure() == logos::hrpc::ErrCode::unsupported;
            session.close();
        }, "client");
        reactor.run();
        CHECK(refused, "version: the client refuses a version-1 server");
    }
    std::printf("  [ok] test_version\n");
}

// ---------------------------------------------------------------------------
// window: a Session client pushes; the raw server grants credit by hand.
// ---------------------------------------------------------------------------
static void test_window() {
    const uint16_t port = kBasePort + 2;
    constexpr uint64_t W = 4096;
    constexpr int N = 40;
    Reactor reactor;
    uint64_t max_in_flight = 0, max_msg = 0;
    int received = 0, pushed = 0, waits = 0;
    reactor.spawn([&] {
        auto l = listen_at(port).value();
        auto s = l.accept().value();
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "window: the client's start");
        raw_send(s, raw_start(2, int64_t(W)));
        CHECK(raw_read(s, m) && m_type(m) == 2, "window: the CALL");
        uint64_t call = m_call(m);
        uint64_t got = 0, credited = 0;
        while (true) {
            CHECK(raw_read(s, m), "window: a channel message");
            if (m_type(m) == 6) break;   // Memoria CALL_CLOSE_INPUT_CHANNEL: the client's channel ends
            CHECK(m_type(m) == 4 && m_call(m) == call && m_ch(m) == 0, "window: CALL_CHANNEL_MESSAGE on 0");
            ++received;
            got += m.size();
            if (m.size() > max_msg) max_msg = m.size();
            if (got - credited > max_in_flight) max_in_flight = got - credited;
            if (got - credited >= W) {
                // The client must wait now: after a pause it has pushed nothing more
                // than this side has read (its next push waits for the credit).
                sleep_ms(30);
                CHECK(pushed == received, "window: the client waits at a full window");
                ++waits;
                credited = got;
                raw_send(s, raw_frame(11, call, 0, nullptr, &credited, nullptr));
            }
        }
        auto ok = Response::ok().value();
        raw_send(s, raw_frame(3, call, 0, nullptr, nullptr, &ok.doc));
        (void)raw_read(s, m);
    }, "raw-server");
    reactor.spawn([&] {
        Session session(connect_at(port).value(), SessionSide::Client);
        Scheduler::current()->spawn([&session] { session.run(); }, "reader");
        session.start().value();
        auto c = session.call_async(kEcho, Request::make().value(), 1, 0).value();
        for (int i = 0; i < N; ++i) { c->push(chunk(900, char('a' + i % 26)), 0).value(); ++pushed; }
        c->push(StreamMessage{}, 0).value();
        CHECK(c->wait().is_ok(), "window: the response");
        session.close();
    }, "client");
    reactor.run();
    CHECK(received == N, "window: every message arrives");
    // A message that starts below the window goes whole: at most W - 1 + one message.
    CHECK(max_in_flight <= W - 1 + max_msg, "window: never more than a window and a message in flight");
    CHECK(max_in_flight >= W, "window: the client filled the window before waiting");
    CHECK(waits >= 5, "window: the client waited at each full window");
    std::printf("  [ok] test_window (max in flight %llu of %llu)\n",
                (unsigned long long)max_in_flight, (unsigned long long)W);
}

// ---------------------------------------------------------------------------
// credit: a Session client pops; the raw server reads its credits byte by byte.
// ---------------------------------------------------------------------------
static void test_credit() {
    const uint16_t port = kBasePort + 3;
    constexpr uint64_t W = 4096;
    constexpr int N = 30;
    Reactor reactor;
    int popped = 0, credits = 0;
    reactor.spawn([&] {
        auto l = listen_at(port).value();
        auto s = l.accept().value();
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "credit: the client's start");
        raw_send(s, raw_start(2, int64_t(W)));
        CHECK(raw_read(s, m) && m_type(m) == 2, "credit: the CALL");
        uint64_t call = m_call(m);
        uint64_t sent = 0, credited = 0;
        for (int i = 0; i < N; ++i) {
            // Send only below the window; else wait for the client's credit.
            while (sent - credited >= W) {
                CHECK(raw_read(s, m), "credit: a credit");
                CHECK(m.size() == 24, "credit: 24 bytes");
                CHECK(m_type(m) == 10 && m_opt(m) == 8 && m_ch(m) == 0 && m_call(m) == call,
                      "credit: CALL_CHANNEL_CREDIT, field 0x8, channel 0, the call");
                CHECK(get32(m, 0) == 24, "credit: size field 24");
                uint64_t c = get64(m, 16);
                CHECK(c > credited && c <= sent, "credit: forward, within what was sent");
                CHECK(c - credited >= W / 2, "credit: at half the window");
                credited = c;
                ++credits;
            }
            auto msg = chunk(700, 'x');
            auto f = raw_frame(5, call, 0, nullptr, nullptr, &msg.doc);
            sent += f.size();
            raw_send(s, f);
        }
        raw_send(s, raw_frame(7, call, 0, nullptr, nullptr, nullptr));   // Memoria CONTEXT_CLOSE_INPUT_CHANNEL: ours ends
        auto ok = Response::ok().value();
        raw_send(s, raw_frame(3, call, 0, nullptr, nullptr, &ok.doc));
        // Credits still in flight, then the close.
        while (raw_read(s, m)) {
            if (m_type(m) == 10) { CHECK(get64(m, 16) <= sent, "credit: within what was sent"); ++credits; }
        }
    }, "raw-server");
    reactor.spawn([&] {
        Session session(connect_at(port).value(), SessionSide::Client);
        Scheduler::current()->spawn([&session] { session.run(); }, "reader");
        session.start().value();
        auto c = session.call_async(kEcho, Request::make().value(), 0, 1).value();
        StreamMessage msg;
        while (c->pop(msg, 0)) { ++popped; sleep_ms(1); }
        CHECK(c->wait().is_ok(), "credit: the response");
        session.close();
    }, "client");
    reactor.run();
    CHECK(popped == N, "credit: every message popped");
    CHECK(credits >= 3, "credit: credits came as the client popped");
    std::printf("  [ok] test_credit (%d credits)\n", credits);
}

// ---------------------------------------------------------------------------
// overrun / badcredit: the peer's fault ends the session.
// ---------------------------------------------------------------------------
static void test_overrun_badcredit() {
    const uint16_t port = kBasePort + 4;
    for (int variant = 0; variant < 2; ++variant) {
        Reactor reactor;
        std::optional<logos::hrpc::ErrCode> why;
        bool answered_error = false;
        reactor.spawn([&] {
            auto l = listen_at(uint16_t(port + variant)).value();
            auto s = l.accept().value();
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m) && m_type(m) == 0, "overrun: the client's start");
            raw_send(s, raw_start(2, 4096));
            CHECK(raw_read(s, m) && m_type(m) == 2, "overrun: the CALL");
            uint64_t call = m_call(m);
            if (variant == 0) {
                // Past the window with no credit: 6 messages of ~1 KiB into 4 KiB.
                for (int i = 0; i < 6; ++i) {
                    auto msg = chunk(1000, 'o');
                    raw_send(s, raw_frame(5, call, 0, nullptr, nullptr, &msg.doc));
                }
            } else {
                CHECK(raw_read(s, m) && m_type(m) == 4, "badcredit: the client's push");
                uint64_t c = m.size() + 1;   // past what was sent
                raw_send(s, raw_frame(11, call, 0, nullptr, &c, nullptr));
            }
            while (raw_read(s, m)) {}
        }, "raw-server");
        reactor.spawn([&] {
            Session session(connect_at(uint16_t(port + variant)).value(), SessionSide::Client);
            Scheduler::current()->spawn([&session] { session.run(); }, "reader");
            session.start().value();
            auto c = session.call_async(kEcho, Request::make().value(), 1, 1).value();
            if (variant == 1) c->push(chunk(100, 'p'), 0).value();
            answered_error = !c->wait().is_ok();   // never popped; the session ends
            why = session.failure();
        }, "client");
        reactor.run();
        CHECK(answered_error, variant ? "badcredit: the call fails" : "overrun: the call fails");
        CHECK(why == logos::hrpc::ErrCode::parse_error, variant ? "badcredit: parse_error" : "overrun: parse_error");
    }
    std::printf("  [ok] test_overrun_badcredit\n");
}

// ---------------------------------------------------------------------------
// limit
// ---------------------------------------------------------------------------
static void test_limit() {
    const uint16_t port = kBasePort + 6;
    constexpr int N = 40;
    for (int raw_client = 0; raw_client < 2; ++raw_client) {
        Reactor reactor;
        int running = 0, max_running = 0, answered = 0;
        uint64_t max_in_flight = 0;
        reactor.spawn([&] {
            auto l = listen_at(uint16_t(port + raw_client)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.set_max_concurrent_calls(4);
            session.endpoints().add(kEcho, [&](Context&) noexcept -> Response {
                ++running;
                if (running > max_running) max_running = running;
                sleep_ms(5);
                --running;
                return Response::ok().value();
            }).value();
            session.run();
        }, "server");
        reactor.spawn([&] {
            if (raw_client) {
                // A peer that ignores the limit: 40 CALLs at once.
                auto s = connect_at(uint16_t(port + raw_client)).value();
                raw_send(s, raw_start(2, 65536));
                std::vector<uint8_t> m;
                CHECK(raw_read(s, m) && m_type(m) == 0, "limit: the server's start");
                auto meta = m_doc(m);
                CHECK(int_of(meta, meta.root_object().as_tiny_map(), 3) == 4, "limit: the server's limit 4");
                for (int i = 0; i < N; ++i) {
                    auto rq = Request::make().value();
                    raw_send(s, raw_frame(2, uint64_t(2 + 2 * i), 0, &kEcho, nullptr, &rq.doc));
                }
                while (answered < N && raw_read(s, m)) if (m_type(m) == 3) ++answered;
                raw_send(s, raw_frame(1, 0, 0, nullptr, nullptr, nullptr));
            } else {
                Session session(connect_at(uint16_t(port + raw_client)).value(), SessionSide::Client);
                Scheduler::current()->spawn([&session] { session.run(); }, "reader");
                session.start().value();
                CHECK(session.peer_max_concurrent_calls() == 4, "limit: the client sees the server's limit");
                std::vector<std::shared_ptr<Call>> calls;
                for (int i = 0; i < N; ++i) {
                    calls.push_back(session.call_async(kEcho, Request::make().value()).value());
                    if (session.calls_in_flight() > max_in_flight) max_in_flight = session.calls_in_flight();
                }
                for (auto& c : calls) if (c->wait().is_ok()) ++answered;
                session.close();
            }
        }, "client");
        reactor.run();
        CHECK(answered == N, "limit: every call answered");
        CHECK(max_running <= 4, "limit: never more than 4 handlers");
        CHECK(max_running == 4, "limit: the limit was reached");
        if (!raw_client) CHECK(max_in_flight <= 4, "limit: the client never has more than 4 calls in flight");
    }
    std::printf("  [ok] test_limit\n");
}

// ---------------------------------------------------------------------------
// malformed
// ---------------------------------------------------------------------------
static void test_malformed() {
    const uint16_t port = kBasePort + 8;
    for (int variant = 0; variant < 3; ++variant) {
        Reactor reactor;
        std::optional<logos::hrpc::ErrCode> why;
        reactor.spawn([&] {
            auto l = listen_at(uint16_t(port + variant)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.endpoints().add(kEcho, [](Context&) noexcept -> Response { return Response::ok().value(); }).value();
            session.run();
            why = session.failure();
        }, "server");
        reactor.spawn([&] {
            auto s = connect_at(uint16_t(port + variant)).value();
            std::vector<uint8_t> m;
            auto rq = Request::make().value();
            if (variant == 2) {
                raw_send(s, raw_frame(2, 2, 0, &kEcho, nullptr, &rq.doc));   // a CALL before the start
            } else {
                raw_send(s, raw_start(2, 65536));
                CHECK(raw_read(s, m) && m_type(m) == 0, "malformed: the server's start");
                if (variant == 0) raw_send(s, raw_frame(20, 2, 0, nullptr, nullptr, nullptr));   // type 20
                else { uint64_t c = 0; raw_send(s, raw_frame(2, 2, 0, &kEcho, &c, &rq.doc)); }   // CALL with credit
            }
            while (raw_read(s, m)) {}
        }, "raw-client");
        reactor.run();
        CHECK(why == logos::hrpc::ErrCode::parse_error, variant == 0 ? "malformed: unknown type"
                                         : variant == 1 ? "malformed: credit on a CALL"
                                                        : "malformed: before the start");
    }
    std::printf("  [ok] test_malformed\n");
}

// ---------------------------------------------------------------------------
// too_deep: a document nested past Writ's 4096 levels does not go, and nothing
// waits for ever: a call or a push returns the error to its sender; a handler's
// response that cannot go is answered HRPC / OTHER; the session goes on.
// ---------------------------------------------------------------------------
static AnyVal nested(WritCtr& doc, int depth) {
    AnyVal v = int_val(7);
    for (int i = 0; i < depth; ++i) {
        auto a = doc.make_array(1).value();
        a.push_back(v).value();
        v = a.to_anyval();
    }
    return v;
}

static void test_too_deep() {
    const uint16_t port = kBasePort + 13;
    static const EndpointID kDeep = [] { EndpointID id{}; id[0] = 0xDE; return id; }();
    Reactor reactor;
    bool done = false, deep_call_refused = false, deep_push_refused = false;
    Response deep_rs, after_rs;
    reactor.spawn([&] {
        auto l = listen_at(port).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.endpoints().add(kDeep, [](Context&) noexcept -> Response {
            auto rs = Response::ok().value();
            rs.map.put(keys::RESULT, nested(rs.doc, 5000)).value();
            return rs;
        }).value();
        session.endpoints().add(kEcho, [](Context& ctx) noexcept -> Response {
            StreamMessage m;
            int n = 0;
            while (ctx.pop(m, 0)) ++n;
            auto rs = Response::ok().value();
            rs.map.put(keys::RESULT, int_val(n)).value();
            return rs;
        }).value();
        session.run();
    }, "server");
    reactor.spawn([&] {
        Session session(connect_at(port).value(), SessionSide::Client);
        Scheduler::current()->spawn([&session] { session.run(); }, "reader");
        session.start().value();
        deep_rs = session.call(kDeep, Request::make().value()).value();   // a handler's response too deep
        auto rq = Request::make().value();
        rq.map.put(keys::PARAMETERS, nested(rq.doc, 5000)).value();
        deep_call_refused = !session.call_async(kEcho, std::move(rq), 1, 0);
        auto c = session.call_async(kEcho, Request::make().value(), 1, 0).value();
        StreamMessage deep;
        deep.doc = logos::writ::make_doc().value();
        auto raw = deep.doc.make_tiny_map(2).value();
        deep.map = logos::writ::TinyMapView(raw, deep.doc.holder());
        deep.doc.set_root(deep.map.to_anyval());
        deep.map.put(keys::MSG_DATA, nested(deep.doc, 5000)).value();
        deep_push_refused = !c->push(std::move(deep), 0);
        c->push(chunk(10, 'k'), 0).value();
        c->push(StreamMessage{}, 0).value();
        after_rs = c->wait();
        session.close();
        done = true;
    }, "client");
    reactor.spawn([&] {   // nothing may wait for ever
        for (int i = 0; i < 200 && !done; ++i) sleep_ms(25);
        CHECK(done, "too_deep: the client finished (nothing waits for a RETURN that never comes)");
    }, "watchdog");
    reactor.run();
    CHECK(!deep_rs.is_ok(), "too_deep: a response too deep is an error");
    CHECK(deep_rs.error_type() == ErrorType::Hrpc && deep_rs.hrpc_error() == HrpcErrors::Other,
          "too_deep: HRPC / OTHER (the handler ran)");
    CHECK(deep_rs.error_description().find("nested too deep") != std::string_view::npos, "too_deep: it says why");
    CHECK(deep_call_refused, "too_deep: a call too deep returns the error to the caller");
    CHECK(deep_push_refused, "too_deep: a push too deep returns the error to the pusher");
    CHECK(after_rs.is_ok() && int_field(after_rs.map, keys::RESULT, -1) == 1,
          "too_deep: the session goes on (the call after them is answered, one message popped)");

    // A peer's CALL 4000 deep (within the limit): the server's reader checks the image
    // and the handler gets it. With fiber stacks of 256 KiB, check_image overflowed the
    // reader's stack at about 900 levels: a peer ended the process.
    Reactor r2;
    bool answered = false;
    int64_t depth_seen = -1;
    r2.spawn([&] {
        auto l = listen_at(uint16_t(port + 100)).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.endpoints().add(kEcho, [&](Context& ctx) noexcept -> Response {
            logos::writ::Object o(ctx.request().get_param(keys::PARAMETERS), ctx.request().doc.holder());
            int64_t d = 0;
            while (o.is_array()) { o = logos::writ::Object(o.as_array().get(0), o.holder()); ++d; }
            depth_seen = d;
            return Response::ok().value();
        }).value();
        session.run();
    }, "server");
    r2.spawn([&] {
        auto s = connect_at(uint16_t(port + 100)).value();
        raw_send(s, raw_start(2, 65536));
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "too_deep: the server's start");
        auto rq = Request::make().value();
        rq.map.put(keys::PARAMETERS, nested(rq.doc, 4000)).value();
        raw_send(s, raw_frame(2, 2, 0, &kEcho, nullptr, &rq.doc));
        CHECK(raw_read(s, m) && m_type(m) == 3, "too_deep: the deep CALL is answered");
        answered = Response::from_doc(m_doc(m)).is_ok();
        raw_send(s, raw_frame(1, 0, 0, nullptr, nullptr, nullptr));
        while (raw_read(s, m)) {}
    }, "raw-client");
    r2.run();
    CHECK(answered && depth_seen == 4000, "too_deep: a peer's document 4000 deep reaches the handler whole");

    // A peer's CALL 4097 deep, past MAX_DOCUMENT_DEPTH: Writ checks deeper now (its walk
    // is in the heap), so the session asks check_image for 4096; the image is a parse
    // error, the session ends, the handler never runs.
    Reactor r3;
    bool ran = false, closed = false;
    r3.spawn([&] {
        auto l = listen_at(uint16_t(port + 101)).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.endpoints().add(kEcho, [&](Context&) noexcept -> Response { ran = true; return Response::ok().value(); }).value();
        session.run();
    }, "server");
    r3.spawn([&] {
        auto s = connect_at(uint16_t(port + 101)).value();
        raw_send(s, raw_start(2, 65536));
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "too_deep: the server's start (4097)");
        auto rq = Request::make().value();
        rq.map.put(keys::PARAMETERS, nested(rq.doc, 4097)).value();
        raw_send(s, raw_frame(2, 2, 0, &kEcho, nullptr, &rq.doc));
        closed = true;
        while (raw_read(s, m))
            if (m_type(m) == 3) { closed = false; break; }             // a RETURN: it was run
        s.shutdown_and_close();
    }, "raw-client");
    r3.run();
    CHECK(closed && !ran, "too_deep: a peer's document 4097 deep ends the session unrun (parse error)");
    std::printf("  [ok] test_too_deep\n");
}

// ---------------------------------------------------------------------------
// too_many: MAX_DOCUMENT_VALUES. n arrays in one another, each holding the next twice:
// a few bytes an array, 2^(n+1) - 1 values as a tree (the innermost two ints).
// ---------------------------------------------------------------------------
static AnyVal ladder(WritCtr& doc, int n) {
    AnyVal v = int_val(7);
    for (int i = 0; i < n; ++i) {
        auto a = doc.make_array(2).value();
        a.push_back(v).value();
        a.push_back(v).value();
        v = a.to_anyval();
    }
    return v;
}

static void test_too_many() {
    const uint16_t port = kBasePort + 15;
    static const EndpointID kMany = [] { EndpointID id{}; id[0] = 0xDA; return id; }();
    Reactor reactor;
    bool done = false, many_refused = false, cycle_refused = false, many_said = false;
    Response many_rs, shared_rs, after_rs;
    reactor.spawn([&] {
        auto l = listen_at(port).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.endpoints().add(kMany, [](Context&) noexcept -> Response {
            auto rs = Response::ok().value();
            rs.map.put(keys::RESULT, ladder(rs.doc, 30)).value();
            return rs;
        }).value();
        session.endpoints().add(kEcho, [](Context& ctx) noexcept -> Response {
            logos::writ::Object o(ctx.request().get_param(keys::PARAMETERS), ctx.request().doc.holder());
            int64_t d = 0;
            while (o.is_array()) { o = logos::writ::Object(o.as_array().get(1), o.holder()); ++d; }
            auto rs = Response::ok().value();
            rs.map.put(keys::RESULT, int_val(d)).value();
            return rs;
        }).value();
        session.run();
    }, "server");
    reactor.spawn([&] {
        Session session(connect_at(port).value(), SessionSide::Client);
        Scheduler::current()->spawn([&session] { session.run(); }, "reader");
        session.start().value();
        many_rs = session.call(kMany, Request::make().value()).value();   // a handler's response too many
        auto rq = Request::make().value();
        rq.map.put(keys::PARAMETERS, ladder(rq.doc, 30)).value();
        auto refused = session.call_async(kEcho, std::move(rq), 0, 0);
        many_refused = !refused;
        many_said = !refused && refused.error().code() == uint64_t(logos::writ::ErrCode::too_many_values);
        auto cq = Request::make().value();
        auto self = cq.doc.make_array(1).value();
        self.push_back(self.to_anyval()).value();
        cq.map.put(keys::PARAMETERS, self.to_anyval()).value();
        cycle_refused = !session.call_async(kEcho, std::move(cq), 0, 0);
        auto sq = Request::make().value();
        sq.map.put(keys::PARAMETERS, ladder(sq.doc, 20)).value();   // 2^21 values: shared, within
        shared_rs = session.call(kEcho, std::move(sq)).value();
        after_rs = session.call(kEcho, Request::make().value()).value();
        session.close();
        done = true;
    }, "client");
    reactor.spawn([&] {   // nothing may wait for ever
        for (int i = 0; i < 200 && !done; ++i) sleep_ms(25);
        CHECK(done, "too_many: the client finished");
    }, "watchdog");
    reactor.run();
    CHECK(!many_rs.is_ok() && many_rs.error_type() == ErrorType::Hrpc && many_rs.hrpc_error() == HrpcErrors::Other,
          "too_many: a response too many as a tree is HRPC / OTHER (the handler ran)");
    CHECK(many_rs.error_description().find("too many as a tree") != std::string_view::npos, "too_many: it says why");
    CHECK(many_refused && many_said, "too_many: a call too many as a tree returns too_many_values to the caller");
    CHECK(cycle_refused, "too_many: a call with a cycle returns the error to the caller");
    CHECK(shared_rs.is_ok() && int_field(shared_rs.map, keys::RESULT, -1) == 20,
          "too_many: a shared document within the limit goes and is read whole");
    CHECK(after_rs.is_ok(), "too_many: the session goes on");

    // A peer's CALL past it (packed without the count): a parse error, the session
    // ends, the handler never runs.
    Reactor r2;
    bool ran = false, closed = false;
    r2.spawn([&] {
        auto l = listen_at(uint16_t(port + 100)).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.endpoints().add(kEcho, [&](Context&) noexcept -> Response { ran = true; return Response::ok().value(); }).value();
        session.run();
    }, "server");
    r2.spawn([&] {
        auto s = connect_at(uint16_t(port + 100)).value();
        raw_send(s, raw_start(2, 65536));
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "too_many: the server's start");
        auto rq = Request::make().value();
        rq.map.put(keys::PARAMETERS, ladder(rq.doc, 30)).value();
        raw_send(s, raw_frame(2, 2, 0, &kEcho, nullptr, &rq.doc));
        closed = true;
        while (raw_read(s, m))
            if (m_type(m) == 3) { closed = false; break; }
        s.shutdown_and_close();
    }, "raw-client");
    r2.run();
    CHECK(closed && !ran, "too_many: a peer's document past it ends the session unrun (parse error)");
    std::printf("  [ok] test_too_many\n");
}

// ---------------------------------------------------------------------------
// caller: the Request's METADATA (4), a record of action 1, timeout_ms 2, user 3,
// digest 4 (u8 array of 32), read on the wire by a raw server and through
// CallerInfo::of by a Session server; HRPC DENIED (4) and CHANGED (5) reach the caller.
// ---------------------------------------------------------------------------
static void test_caller() {
    const uint16_t port = kBasePort + 14;
    CallerInfo who;
    who.action = "act-17";
    who.timeout_ms = 2500;
    who.user = "alice";
    who.digest.emplace();
    for (int i = 0; i < 32; ++i) (*who.digest)[i] = uint8_t(0xA0 + i);
    {   // the wire, by hand
        Reactor reactor;
        bool seen = false;
        reactor.spawn([&] {
            auto l = listen_at(port).value();
            auto s = l.accept().value();
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m) && m_type(m) == 0, "caller: the client's start");
            raw_send(s, raw_start(2, 65536));
            CHECK(raw_read(s, m) && m_type(m) == 2, "caller: the CALL");
            auto rq = m_doc(m);
            auto map = rq.root_object().as_tiny_map();
            CHECK(map.has_key(4), "caller: METADATA is field 4");
            logos::writ::TinyMapView md(map.get(4), rq.holder());
            CHECK(logos::writ::Object(md.get(1), rq.holder()).as_string().view() == "act-17", "caller: action, field 1");
            CHECK(int_of(rq, md, 2) == 2500, "caller: timeout_ms, field 2");
            CHECK(logos::writ::Object(md.get(3), rq.holder()).as_string().view() == "alice", "caller: user, field 3");
            logos::writ::Object d(md.get(4), rq.holder());
            CHECK(d.kind_code() == logos::writ::tc::ARRAY_U8, "caller: digest, field 4, a u8 array");
            const auto* a = reinterpret_cast<const logos::writ::TypedArray<uint8_t>*>(d.tagged().resolve());
            CHECK(a->size() == 32 && a->data()[0] == 0xA0 && a->data()[31] == 0xA0 + 31, "caller: 32 bytes");
            seen = true;
            auto rs = Response::error("this caller may not", ErrorType::Hrpc, HrpcErrors::Denied).value();
            raw_send(s, raw_frame(3, m_call(m), 0, nullptr, nullptr, &rs.doc));
            while (raw_read(s, m)) {}
        }, "raw-server");
        reactor.spawn([&] {
            Session session(connect_at(port).value(), SessionSide::Client);
            Scheduler::current()->spawn([&session] { session.run(); }, "reader");
            session.start().value();
            auto rq = Request::make().value();
            who.put_into(rq).value();
            auto rs = session.call(kEcho, std::move(rq)).value();
            CHECK(!rs.is_ok() && rs.error_type() == ErrorType::Hrpc && rs.hrpc_error() == HrpcErrors::Denied,
                  "caller: DENIED reaches the caller");
            session.close();
        }, "client");
        reactor.run();
        CHECK(seen, "caller: the raw server read the metadata");
    }
    {   // CallerInfo::of on a Session server; CHANGED back
        Reactor reactor;
        CallerInfo got, none;
        reactor.spawn([&] {
            auto l = listen_at(uint16_t(port + 1)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.endpoints().add(kEcho, [&](Context& ctx) noexcept -> Response {
                auto ci = CallerInfo::of(ctx.request());
                if (ci.empty()) { none = ci; return Response::ok().value(); }
                got = ci;
                return Response::error("the interface is another one", ErrorType::Hrpc, HrpcErrors::Changed).value();
            }).value();
            session.run();
        }, "server");
        reactor.spawn([&] {
            Session session(connect_at(uint16_t(port + 1)).value(), SessionSide::Client);
            Scheduler::current()->spawn([&session] { session.run(); }, "reader");
            session.start().value();
            auto rq = Request::make().value();
            who.put_into(rq).value();
            auto rs = session.call(kEcho, std::move(rq)).value();
            CHECK(!rs.is_ok() && rs.hrpc_error() == HrpcErrors::Changed, "caller: CHANGED reaches the caller");
            CHECK(session.call(kEcho, Request::make().value()).value().is_ok(), "caller: no metadata reads empty");
            session.close();
        }, "client");
        reactor.run();
        CHECK(got.action == "act-17" && got.timeout_ms == 2500 && got.user == "alice" && got.digest == who.digest,
              "caller: CallerInfo::of reads what put_into wrote");
    }
    std::printf("  [ok] test_caller\n");
}

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::printf("=== HRPC protocol version 2 ===\n");
    test_start();
    test_defaults();
    test_version();
    test_window();
    test_credit();
    test_overrun_badcredit();
    test_limit();
    test_malformed();
    test_too_deep();
    test_too_many();
    test_caller();
    std::printf("=== all tests passed ===\n");
    return 0;
}
