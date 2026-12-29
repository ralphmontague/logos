// The interop client: asks a server of interfaces over HRPC what it serves
// (logos.idl.Describe), then calls interop.Probe and the Counters it gives, and
// checks each answer. The calls are the generated classes of probe.logos
// (interop.hpp) over interface.hpp's binding, the one Memoria's services use;
// the channels, which the generated classes do not carry yet, are sent and read
// here by hand. No Logos code is linked in.
//
//   client ADDRESS INTERFACE [--user NAME] [--no-digest]
//       ADDRESS     tcp://HOST:PORT or HOST:PORT
//       INTERFACE   the interface to ask Describe of; the calls run when it is
//                   interop.Probe and the server's description of it is this one's
//       --user      the caller's name in each request's METADATA (default: logos)
//       --no-digest do not send the description's digest with the probe's calls
//       --leave     after the counter's calls, leave without releasing it or
//                   closing the session (the server's end of it releases it)
//       --cut       instead of the calls, begin a `total` (In<i64>), send three
//                   numbers and leave in the middle of it: the server's handler
//                   waits for the channel when the connection goes
//
// Each line is a call and what it answered; "FAIL" marks one that is not what
// the probe answers (the values are derived in probe.logos's doc comments).
// The exit code is 0 when all is as it should be, 1 otherwise, 2 on bad usage.
#include "interop.hpp"

#include <logos/hrpc/interface.hpp>
#include <logos/idl/describe.hpp>
#include <logos/idl/descriptions.hpp>
#include <logos/reactor/reactor.hpp>
#include <logos/writ/stringify.hpp>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <print>
#include <string>
#include <vector>

using namespace logos::hrpc;
using logos::idl::ObjectId;

namespace {

constexpr unsigned char kDescription[] = {
#embed "probe.idl"
};
constexpr std::string_view kProbe = "interop.Probe";

int g_failed = 0;
bool g_leave = false;
bool g_cut = false;
uint64_t g_streamed = 0;   // calls with channels, sent here and not through the IDL channel

template <typename... A>
void line(bool ok, std::format_string<A...> f, A&&... a) {
    std::println("{}{}", ok ? "" : "FAIL ", std::format(f, std::forward<A>(a)...));
    std::fflush(stdout);
    if (!ok) ++g_failed;
}

std::string hex(std::span<const uint8_t> b) {
    std::string s;
    for (uint8_t c : b) s += std::format("{:02x}", c);
    return s;
}

std::span<const uint8_t> bytes(const std::vector<uint64_t>& w) {
    return {reinterpret_cast<const uint8_t*>(w.data()), w.size() * 8};
}

// An error's code as its type reads it: an HRPC code, or another type's own.
std::string code_text(ErrorType type, int64_t code) {
    if (type == ErrorType::Hrpc) return std::format("HRPC code {}", code);
    return std::format("error type {}, code {}", int(type), code);
}

std::string_view err_name(const logos::Err& e) {
    using logos::idl::ErrCode;
    for (auto [c, n] : {std::pair{ErrCode::transport, "transport"}, {ErrCode::no_command, "no_command"},
                        {ErrCode::bad_image, "bad_image"}, {ErrCode::no_object, "no_object"},
                        {ErrCode::bad_pipeline, "bad_pipeline"}})
        if (e.code() == logos::err(c).code()) return n;
    return "error";
}

// What went wrong with a call, for its line.
std::string why(InterfaceChannel& ch, const logos::Err& e) {
    std::string s(err_name(e));
    if (const auto& r = ch.last_refusal()) s += std::format(" ({}: {})", code_text(r->type, r->code), r->why);
    return s;
}

// A value's document, imaged: a channel's message.
template <typename T>
logos::expected<InterfaceImage> value_image(const T& v) {
    LOGOS_TRY(auto doc, logos::writ::WritCtr::make(256));
    LOGOS_TRY(auto a, logos::idl::Wire<T>::make(doc.holder(), v));
    doc.set_root(a);
    LOGOS_TRY(auto w, logos::idl::image_of(doc));
    auto b = bytes(w);
    return InterfaceImage(b.begin(), b.end());
}

// A call with channels: `send` goes on the handler's input 0 (from a fiber of its
// own, while the outputs are read), every output 0 message is answered, then the
// response.
struct Streamed {
    Response response;
    std::vector<InterfaceImage> got;
};

logos::expected<Streamed> stream_call(Session& s, const CallerInfo& by, const ObjectId& obj, logos::writ::WritCtr& cmd,
                                      const std::vector<InterfaceImage>& send, uint16_t ins, uint16_t outs) {
    ++g_streamed;
    LOGOS_TRY(auto w, logos::idl::image_of(cmd));
    LOGOS_TRY(auto rq, interface_request(bytes(w), by));
    LOGOS_TRY(auto call, s.call_async(endpoint_of(obj), std::move(rq), ins, outs));
    bool sent = ins == 0;
    logos::reactor::Mutex mu;
    logos::reactor::ConditionVariable cv;
    if (ins) {
        logos::reactor::Scheduler::current()->spawn([&] {
            for (const auto& img : send) {
                auto m = interface_message(img);
                if (!m || !call->push(std::move(*m), 0)) break;
            }
            (void)call->push(StreamMessage{}, 0);   // the end
            mu.lock(); sent = true; mu.unlock();
            cv.notify_all();
        }, "interop-send");
    }
    Streamed r;
    if (outs) {
        StreamMessage m;
        while (call->pop(m, 0)) {
            auto img = interface_image(m);
            if (img) r.got.push_back(std::move(*img));
        }
    }
    r.response = call->wait();
    mu.lock();
    cv.wait(mu, [&] { return sent; });
    mu.unlock();
    return r;
}

template <typename T>
std::optional<T> reply_value(const Response& rs) {
    if (!rs.is_ok()) return std::nullopt;
    auto img = interface_reply(rs);
    if (!img) return std::nullopt;
    auto doc = logos::idl::document_of(*img);
    if (!doc) return std::nullopt;
    return logos::idl::Wire<T>::read(doc->root_object().tagged(), doc->holder());
}

std::string refusal_of(const Response& rs) {
    return std::format("refused ({}: {})", code_text(rs.error_type(), int64_t(rs.hrpc_error())), rs.error_description());
}

int usage(const char* me) {
    std::println(stderr, "usage: {} ADDRESS INTERFACE [--user NAME] [--no-digest] [--leave] [--cut]", me);
    return 2;
}

// The calls of interop.Probe and of a Counter.
void probe(Session& s, InterfaceChannel& ch) {
    interop::Probe p(ch, logos::hrpc::root_of(kProbe));

    if (auto r = p.add(2, 3)) line(**r == 5, "add 2 3                {}", **r);
    else line(false, "add 2 3                {}", why(ch, r.error()));

    if (auto r = p.greet("Memoria")) line(**r == "hello, Memoria", "greet Memoria          {}", **r);
    else line(false, "greet                  {}", why(ch, r.error()));

    // A sum, both ways.
    for (int64_t k : {4, 3}) {
        auto r = p.shape(k);
        if (!r) { line(false, "shape {}                {}", k, why(ch, r.error())); continue; }
        const interop::Shape sh = **r;
        std::string seen;
        if (auto* c = sh.get_if<interop::Circle>()) seen = std::format("circle r {}", c->r());
        else if (auto* q = sh.get_if<interop::Rect>()) seen = std::format("rect {} x {}", q->w(), q->h());
        const std::string want = k % 2 == 0 ? std::format("circle r {}", k) : std::format("rect {} x {}", k, k + 1);
        auto a = p.area(sh);
        const int64_t area = k % 2 == 0 ? 3 * k * k : k * (k + 1);
        if (!a) { line(false, "shape {}                {}; area {}", k, seen, why(ch, a.error())); continue; }
        line(seen == want && **a == area, "shape {}                {}; area {}", k, seen, **a);
    }

    // A schema with a sum, an array and an option: the server's, then one of ours.
    if (auto r = p.figure(4)) {
        const interop::Figure& f = **r;
        std::string sides;
        const auto xs = f.sides();
        for (uint64_t i = 0; i < xs.size(); ++i) sides += std::format("{}{}", i ? " " : "", xs[i]);
        const interop::Shape sh = f.shape();
        const auto* c = sh.get_if<interop::Circle>();
        const std::string note = f.note() ? std::string(*f.note()) : "none";
        const bool ok = f.name() == "figure" && c && c->r() == 4 && sides == "1 2 3 4" && note == "even";
        line(ok, "figure 4               {}, circle r {}, sides {}, note {}", f.name(), c ? c->r() : -1, sides, note);
        // 48 + 10 + 6 ("figure") + 4 ("even")
        if (auto m = p.measure(f)) line(**m == 68, "measure figure 4       {}", **m);
        else line(false, "measure figure 4       {}", why(ch, m.error()));
    } else line(false, "figure 4               {}", why(ch, r.error()));
    {
        auto doc = logos::writ::WritCtr::make(1024).value();
        auto f = interop::Figure::make(doc).value();
        auto rect = interop::Rect::make(doc).value();
        (void)rect.set_w(2); (void)rect.set_h(3);
        auto xs = logos::idl::Seq<int64_t>::make(doc).value();
        (void)xs.push_back(5); (void)xs.push_back(7);
        (void)f.set_name("mine"); (void)f.set_shape(interop::Shape(rect)); (void)f.set_sides(xs);
        // 6 + 12 + 4, no note
        if (auto m = p.measure(f)) line(**m == 22, "measure ours           {}", **m);
        else line(false, "measure ours           {}", why(ch, m.error()));
    }

    // A refusal in the reply (Result's Err), and none.
    if (auto r = p.divide(7, 2)) line(r->value() == std::expected<int64_t, std::string_view>(3), "divide 7 2             ok {}", r->value().value_or(-1));
    else line(false, "divide 7 2             {}", why(ch, r.error()));
    if (auto r = p.divide(1, 0)) {
        const bool ok = !r->value() && r->value().error() == "division by zero";
        line(ok, "divide 1 0             err {}", r->value() ? "none" : std::string(r->value().error()));
    } else line(false, "divide 1 0             {}", why(ch, r.error()));

    // Out<i64>: 10 .. 14.
    {
        auto doc = logos::writ::WritCtr::make(256).value();
        auto c = interop::Probe__count::make(doc).value();
        (void)c.set_from(10); (void)c.set_n(5);
        doc.set_root(c.idl_map_.to_anyval());
        auto r = stream_call(s, ch.caller(), logos::hrpc::root_of(kProbe), doc, {}, 0, 1);
        std::string got;
        if (r) for (const auto& img : r->got) {
            auto d = logos::idl::document_of(img);
            got += std::format("{}{}", got.empty() ? "" : " ", d ? logos::idl::Wire<int64_t>::read(d->root_object().tagged(), d->holder()) : -1);
        }
        const auto n = r ? reply_value<int64_t>(r->response) : std::nullopt;
        line(n == 5 && got == "10 11 12 13 14", "count 10 5 (Out<i64>)  {}; {}", got,
             n ? std::to_string(*n) : r ? refusal_of(r->response) : why(ch, r.error()));
    }
    // In<i64>: 1 .. 100.
    {
        auto doc = logos::writ::WritCtr::make(256).value();
        auto c = interop::Probe__total::make(doc).value();
        doc.set_root(c.idl_map_.to_anyval());
        std::vector<InterfaceImage> send;
        for (int64_t i = 1; i <= 100; ++i) send.push_back(value_image<int64_t>(i).value());
        auto r = stream_call(s, ch.caller(), logos::hrpc::root_of(kProbe), doc, send, 1, 0);
        const auto n = r ? reply_value<int64_t>(r->response) : std::nullopt;
        line(n == 5050, "total 1..100 (In<i64>) {}", n ? std::to_string(*n) : r ? refusal_of(r->response) : why(ch, r.error()));
    }
    // Out<&[u8]>: 3 chunks of 1000 bytes, byte j of chunk k (1000k + j) mod 256.
    {
        auto doc = logos::writ::WritCtr::make(256).value();
        auto c = interop::Probe__chunks::make(doc).value();
        (void)c.set_size(1000); (void)c.set_n(3);
        doc.set_root(c.idl_map_.to_anyval());
        auto r = stream_call(s, ch.caller(), logos::hrpc::root_of(kProbe), doc, {}, 0, 1);
        bool ok = r && r->got.size() == 3;
        if (r) for (size_t k = 0; ok && k < r->got.size(); ++k) {
            auto d = logos::idl::document_of(r->got[k]);
            auto b = d ? logos::idl::Wire<std::span<const uint8_t>>::read(d->root_object().tagged(), d->holder()) : std::span<const uint8_t>{};
            ok = b.size() == 1000;
            for (size_t j = 0; ok && j < b.size(); ++j) ok = b[j] == uint8_t((1000 * k + j) % 256);
        }
        const auto n = r ? reply_value<int64_t>(r->response) : std::nullopt;
        line(ok && n == 3000, "chunks 1000 3          {} chunk(s) as they should be; {}", r ? r->got.size() : 0,
             n ? std::to_string(*n) : r ? refusal_of(r->response) : why(ch, r.error()));
    }
    // In<&[u8]> and Out<&[u8]> in one call: each chunk back reversed.
    {
        auto doc = logos::writ::WritCtr::make(256).value();
        auto c = interop::Probe__echo::make(doc).value();
        doc.set_root(c.idl_map_.to_anyval());
        std::vector<std::vector<uint8_t>> chunks = {{1, 2, 3}, {}, std::vector<uint8_t>(70000)};
        for (size_t j = 0; j < chunks[2].size(); ++j) chunks[2][j] = uint8_t(j * 7);
        std::vector<InterfaceImage> send;
        for (const auto& b : chunks) send.push_back(value_image<std::span<const uint8_t>>(b).value());
        auto r = stream_call(s, ch.caller(), logos::hrpc::root_of(kProbe), doc, send, 1, 1);
        bool ok = r && r->got.size() == chunks.size();
        if (r) for (size_t k = 0; ok && k < r->got.size(); ++k) {
            auto d = logos::idl::document_of(r->got[k]);
            auto b = d ? logos::idl::Wire<std::span<const uint8_t>>::read(d->root_object().tagged(), d->holder()) : std::span<const uint8_t>{};
            std::vector<uint8_t> want(chunks[k].rbegin(), chunks[k].rend());
            ok = std::equal(b.begin(), b.end(), want.begin(), want.end());
        }
        const auto n = r ? reply_value<int64_t>(r->response) : std::nullopt;
        line(ok && n == 70003, "echo 3 chunks          {} back reversed; {}", r ? r->got.size() : 0,
             n ? std::to_string(*n) : r ? refusal_of(r->response) : why(ch, r.error()));
    }

    // An object: given, called, released; then it is gone.
    auto cr = p.counter(5);
    if (!cr) { line(false, "counter 5              {}", why(ch, cr.error())); return; }
    interop::Counter c(ch, **cr);
    auto b1 = c.bump(2);
    auto b2 = c.bump(3);
    auto v = c.value();
    auto live = p.counters();
    line(b1 && b2 && v && live && **b1 == 7 && **b2 == 10 && **v == 10 && **live == 1,
         "counter 5              bump 2: {}, bump 3: {}, value {}, counters {}", b1 ? **b1 : -1, b2 ? **b2 : -1, v ? **v : -1,
         live ? **live : -1);
    if (g_leave) { line(true, "leave                  holding the counter"); std::fflush(stdout); std::_Exit(g_failed ? 1 : 0); }
    auto rel = logos::idl::release(ch, (**cr).id);
    auto after = c.value();
    auto live2 = p.counters();
    line(rel && !after && after.error().code() == logos::err(logos::idl::ErrCode::no_object).code() && live2 && **live2 == 0,
         "release counter        value: {}, counters {}", after ? std::to_string(**after) : why(ch, after.error()),
         live2 ? **live2 : -1);
    // A command its object does not have.
    {
        interop::Counter wrong(ch, logos::hrpc::root_of(kProbe));
        auto r = wrong.value();
        line(!r, "Counter.value at probe {}", r ? std::to_string(**r) : why(ch, r.error()));
    }
}

// A call whose input channel never ends: the process leaves in the middle of it.
void cut(Session& s, InterfaceChannel& ch) {
    auto doc = logos::writ::WritCtr::make(256).value();
    auto c = interop::Probe__total::make(doc).value();
    doc.set_root(c.idl_map_.to_anyval());
    auto w = logos::idl::image_of(doc).value();
    auto rq = interface_request(bytes(w), ch.caller()).value();
    auto call = s.call_async(endpoint_of(logos::hrpc::root_of(kProbe)), std::move(rq), 1, 0);
    if (!call) { line(false, "cut                    {}", why(ch, call.error())); return; }
    for (int64_t i = 1; i <= 3; ++i) {
        auto m = interface_message(value_image<int64_t>(i).value()).value();
        if (!(*call)->push(std::move(m), 0)) { line(false, "cut                    the push failed"); return; }
    }
    line(true, "cut                    total: 3 numbers sent, leaving in the middle");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return usage(argv[0]);
    std::string address = argv[1];
    const std::string interface = argv[2];
    CallerInfo by;
    by.user = "logos";
    bool send_digest = true;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--user" && i + 1 < argc) by.user = argv[++i];
        else if (a == "--no-digest") send_digest = false;
        else if (a == "--leave") g_leave = true;
        else if (a == "--cut") g_cut = true;
        else return usage(argv[0]);
    }
    if (address.starts_with("tcp://")) address = address.substr(6);
    const auto colon = address.rfind(':');
    if (colon == std::string::npos) return usage(argv[0]);
    const std::string host = address.substr(0, colon);
    const uint16_t port = uint16_t(std::atoi(address.c_str() + colon + 1));

    logos::idl::Descriptions ours;
    const std::span<const uint8_t> desc(kDescription, sizeof kDescription);
    if (!ours.add(kProbe, desc)) { std::println(stderr, "client: the built-in description does not name {}", kProbe); return 1; }

    int rc = 1;   // till the calls have run
    logos::reactor::Reactor reactor;
    reactor.spawn([&]() {
        auto sock = logos::reactor::TcpSocket::connect_to(host.c_str(), port);
        if (!sock) { std::println(stderr, "client: cannot connect to {}:{}", host, port); rc = 1; return; }
        Session session(std::move(*sock), SessionSide::Client);
        // The reader first: start() waits for the server's SESSION_START. The session
        // lives until the reader has left it (its end runs after close()).
        bool read_all = false;
        logos::reactor::Mutex mu;
        logos::reactor::ConditionVariable cv;
        logos::reactor::Scheduler::current()->spawn([&] {
            session.run();
            mu.lock(); read_all = true; mu.unlock();
            cv.notify_all();
        }, "client-session");
        const auto leave = [&] {
            session.close();
            mu.lock();
            cv.wait(mu, [&] { return read_all; });
            mu.unlock();
        };
        if (!session.start()) { std::println(stderr, "client: the session did not start"); leave(); rc = 1; return; }

        InterfaceChannel ch(session, by);
        logos::idl::Describe d(ch, logos::hrpc::root_of(logos::idl::describe_interface));
        if (auto r = d.interfaces()) {
            std::string names;
            const auto xs = **r;
            for (uint64_t i = 0; i < xs.size(); ++i) names += std::format("{}{}", i ? ", " : "", xs[i]);
            line(true, "interfaces             {}", names);
        } else line(false, "interfaces             {}", why(ch, r.error()));
        bool same = false;
        if (auto r = d.digest(interface)) {
            if (!r->value()) line(false, "digest                 none: the server has no {}", interface);
            else {
                const auto got = *r->value();
                const bool ours_too = interface == kProbe;
                same = ours_too && ours.digest(kProbe) && std::ranges::equal(got, *ours.digest(kProbe));
                line(true, "digest                 {}{}", hex(got), ours_too ? (same ? " (this client's)" : " (not this client's)") : "");
            }
        } else line(false, "digest                 {}", why(ch, r.error()));
        if (auto r = d.describe(interface)) {
            if (!r->value()) line(false, "describe               none");
            else {
                const auto img = *r->value();
                auto names = logos::idl::described_interfaces(img);
                std::string ns;
                if (names) for (const auto& n : *names) ns += std::format("{}{}", ns.empty() ? "" : ", ", n);
                line(bool(names), "describe               {} bytes, interfaces {}", img.size(), names ? ns : "(not a description)");
            }
        } else line(false, "describe               {}", why(ch, r.error()));

        if (interface == kProbe) {
            if (!same) line(false, "calls                  none: the server's {} is another than this client's", kProbe);
            else {
                if (send_digest) {
                    by.digest.emplace();
                    std::ranges::copy(*ours.digest(kProbe), by.digest->begin());
                    ch.caller() = by;
                }
                if (g_cut) cut(session, ch);
                else probe(session, ch);
            }
        }
        line(true, "round trips            {}", ch.round_trips() + g_streamed);
        leave();
        rc = g_failed ? 1 : 0;
    }, "client");
    reactor.run();
    return rc;
}
