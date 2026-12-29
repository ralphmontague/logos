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
//   malformed  an unknown type, a credit field on a CALL, a message before the
//              start: each ends the session (parse_error).

#include <logos/hrpc/hrpc.hpp>
#include <logos/writ/clone.hpp>
#include <logos/reactor/reactor.hpp>
#include <logos/reactor/scheduler.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace logos::hrpc;
using namespace logos::reactor;
using logos::writ::WritCtr;

static constexpr uint16_t kBasePort = 57020;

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
        auto l = TcpSocket::listen_on("127.0.0.1", port).value();
        Session session(l.accept().value(), SessionSide::Server);
        session.set_channel_buffer_size(4096);
        session.set_max_concurrent_calls(7);
        session.run();
        CHECK(session.channel_window() == 1000, "start: the window is the smaller side's");
        CHECK(session.peer_max_concurrent_calls() == 0, "start: the raw client sent no limit");
    }, "server");
    reactor.spawn([&] {
        auto s = TcpSocket::connect_to("127.0.0.1", port).value();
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
    const uint16_t port = kBasePort + 11;   // malformed takes +8..+10
    for (int variant = 0; variant < 2; ++variant) {
        Reactor reactor;
        uint64_t window = 0;
        reactor.spawn([&] {
            auto l = TcpSocket::listen_on("127.0.0.1", uint16_t(port + variant)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.run();
            window = session.channel_window();
        }, "server");
        reactor.spawn([&] {
            auto s = TcpSocket::connect_to("127.0.0.1", uint16_t(port + variant)).value();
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
            auto l = TcpSocket::listen_on("127.0.0.1", port).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.run();
            why = session.failure();
        }, "server");
        reactor.spawn([&] {
            auto s = TcpSocket::connect_to("127.0.0.1", port).value();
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
            auto l = TcpSocket::listen_on("127.0.0.1", port + 100).value();
            auto s = l.accept().value();
            std::vector<uint8_t> m;
            CHECK(raw_read(s, m) && m_type(m) == 0 && m_call(m) == 2, "version: the client's start, version 2");
            raw_send(s, raw_start(1, 65536));
            (void)raw_read(s, m);
        }, "raw-server");
        reactor.spawn([&] {
            Session session(TcpSocket::connect_to("127.0.0.1", port + 100).value(), SessionSide::Client);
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
        auto l = TcpSocket::listen_on("127.0.0.1", port).value();
        auto s = l.accept().value();
        std::vector<uint8_t> m;
        CHECK(raw_read(s, m) && m_type(m) == 0, "window: the client's start");
        raw_send(s, raw_start(2, int64_t(W)));
        CHECK(raw_read(s, m) && m_type(m) == 2, "window: the CALL");
        uint64_t call = m_call(m);
        uint64_t got = 0, credited = 0;
        while (true) {
            CHECK(raw_read(s, m), "window: a channel message");
            if (m_type(m) == 8) break;   // CALL_CLOSE_OUTPUT_CHANNEL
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
        Session session(TcpSocket::connect_to("127.0.0.1", port).value(), SessionSide::Client);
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
        auto l = TcpSocket::listen_on("127.0.0.1", port).value();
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
        raw_send(s, raw_frame(9, call, 0, nullptr, nullptr, nullptr));   // CONTEXT_CLOSE_OUTPUT
        auto ok = Response::ok().value();
        raw_send(s, raw_frame(3, call, 0, nullptr, nullptr, &ok.doc));
        // Credits still in flight, then the close.
        while (raw_read(s, m)) {
            if (m_type(m) == 10) { CHECK(get64(m, 16) <= sent, "credit: within what was sent"); ++credits; }
        }
    }, "raw-server");
    reactor.spawn([&] {
        Session session(TcpSocket::connect_to("127.0.0.1", port).value(), SessionSide::Client);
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
            auto l = TcpSocket::listen_on("127.0.0.1", uint16_t(port + variant)).value();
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
            Session session(TcpSocket::connect_to("127.0.0.1", uint16_t(port + variant)).value(), SessionSide::Client);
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
            auto l = TcpSocket::listen_on("127.0.0.1", uint16_t(port + raw_client)).value();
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
                auto s = TcpSocket::connect_to("127.0.0.1", uint16_t(port + raw_client)).value();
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
                Session session(TcpSocket::connect_to("127.0.0.1", uint16_t(port + raw_client)).value(), SessionSide::Client);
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
            auto l = TcpSocket::listen_on("127.0.0.1", uint16_t(port + variant)).value();
            Session session(l.accept().value(), SessionSide::Server);
            session.endpoints().add(kEcho, [](Context&) noexcept -> Response { return Response::ok().value(); }).value();
            session.run();
            why = session.failure();
        }, "server");
        reactor.spawn([&] {
            auto s = TcpSocket::connect_to("127.0.0.1", uint16_t(port + variant)).value();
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
    std::printf("=== all tests passed ===\n");
    return 0;
}
