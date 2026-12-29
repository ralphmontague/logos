// The interop server: the Logos probe (probe.logos, compiled to probe.o) behind
// HRPC sessions over TCP, as Memoria's services are called (interface.hpp's
// binding). This file is only the host: it accepts connections, runs a session
// on each, and hands every command to the Logos side's `interop_serve`.
//
//   server [--host H] [--port P] [--sessions N] [--quiet]
//       listen on H:P (127.0.0.1, 0: a free port) and print "listening on H:PORT";
//       serve N sessions (0, the default: until killed), several at once, each
//       with its own objects. A session's end releases what it holds.
//
// Endpoints of a session:
//   endpoint_id_from_name("interop.Probe")      the session's probe
//   endpoint_id_from_name("logos.idl.Describe") the descriptions of interop.Probe
//                                               and interop.Counter (one document)
//   any other                                   the object of that id, a Ref the
//                                               session gave (InvalidEndpoint if none)
// What the caller says of itself (METADATA) is not checked: any user may call.
#include <logos/hrpc/interface.hpp>
#include <logos/idl/descriptions.hpp>
#include <logos/reactor/reactor.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <random>
#include <string>

extern "C" {
struct Sess;
Sess* interop_open(uint64_t n0, uint64_t n1, uint64_t n2);
void interop_root(const Sess* s, uint64_t* out);
int64_t interop_serve(const Sess* s, const uint64_t* obj, const uint8_t* cmd, size_t len, void** reply);
uint64_t interop_image(const void* img, const uint8_t** p);
void interop_free(void* img);
uint64_t interop_objects(const Sess* s);
int64_t interop_counters(const Sess* s);
int64_t interop_close(Sess* s);
}

using namespace logos::hrpc;

namespace {

// The description of probe.logos (logosc --emit-idl), built in.
constexpr unsigned char kDescription[] = {
#embed "probe.idl"
};
constexpr std::string_view kProbe = "interop.Probe";
constexpr std::string_view kCounter = "interop.Counter";

bool g_quiet = false;

Response refuse(HrpcErrors code, std::string_view why) noexcept { return interface_refusal(code, why); }

// One command of a call, to the Logos object `id` of session `s`, its channels the call's.
Response serve(Sess* s, const logos::idl::ObjectId& id, Context& ctx) noexcept {
    auto command = interface_command(ctx.request());
    if (!command) return refuse(HrpcErrors::Other, "a call without a command");
    void* reply = nullptr;
    int64_t rc;
    {
        ServedChannels channels(ctx);
        rc = interop_serve(s, id.data(), command->data(), command->size(), &reply);
    }
    switch (rc) {
        case 0: break;
        case -1: return refuse(HrpcErrors::Other, "no such command");
        case -2: return refuse(HrpcErrors::InvalidEndpoint, "no such object");
        case -4: return refuse(HrpcErrors::Other, "the command is no document");
        case -5: return refuse(HrpcErrors::Other, "a pipeline that does not run");
        default: return refuse(HrpcErrors::Other, "the reply cannot be written");
    }
    const uint8_t* p = nullptr;
    const uint64_t n = interop_image(reply, &p);
    auto rs = interface_response(std::span<const uint8_t>(p, size_t(n)));
    interop_free(reply);
    if (!rs) return refuse(HrpcErrors::Other, "the reply cannot be sent");
    return std::move(*rs);
}

struct Options {
    std::string host = "127.0.0.1";
    uint16_t port = 0;
    int sessions = 0;
};

int usage(const char* me) {
    std::println(stderr, "usage: {} [--host H] [--port P] [--sessions N] [--quiet]", me);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--quiet") { g_quiet = true; continue; }
        if (i + 1 >= argc) return usage(argv[0]);
        if (a == "--host") o.host = argv[++i];
        else if (a == "--port") o.port = uint16_t(std::atoi(argv[++i]));
        else if (a == "--sessions") o.sessions = std::atoi(argv[++i]);
        else return usage(argv[0]);
    }

    logos::idl::Descriptions descriptions;
    const std::span<const uint8_t> desc(kDescription, sizeof kDescription);
    if (!descriptions.add(kProbe, desc) || !descriptions.add(kCounter, desc)) {
        std::println(stderr, "server: the built-in description does not name {} and {}", kProbe, kCounter);
        return 1;
    }

    int rc = 0;
    logos::reactor::Reactor reactor;
    reactor.spawn([&]() {
        auto listener = logos::reactor::TcpSocket::listen_on(o.host.c_str(), o.port);
        if (!listener) { std::println(stderr, "server: cannot listen on {}:{}", o.host, o.port); rc = 1; return; }
        std::println("listening on {}:{}", o.host, listener->local_port());
        std::fflush(stdout);
        std::random_device rd;
        for (int k = 1; o.sessions == 0 || k <= o.sessions; ++k) {
            auto conn = listener->accept();
            if (!conn) { rc = 1; return; }
            // Each session on a fiber of its own; the last one is waited for.
            const bool last = o.sessions != 0 && k == o.sessions;
            auto run = [&descriptions, k, sock = std::make_shared<logos::reactor::TcpSocket>(std::move(*conn)),
                        n0 = (uint64_t(rd()) << 32) | rd(), n1 = (uint64_t(rd()) << 32) | rd()]() mutable {
                Sess* s = interop_open(n0, n1, uint64_t(k));
                logos::idl::ObjectId root{};
                interop_root(s, root.data());
                Session session(std::move(*sock), SessionSide::Server);
                (void)session.endpoints().add(endpoint_id_from_name(logos::idl::describe_interface),
                    [&descriptions](Context& ctx) -> Response {
                        auto command = interface_command(ctx.request());
                        if (!command) return refuse(HrpcErrors::Other, "a call without a command");
                        auto reply = descriptions.answer(*command);
                        if (!reply) return refuse(HrpcErrors::Other, "no such command");
                        auto img = logos::idl::image_of(*reply);
                        if (!img) return refuse(HrpcErrors::Other, "the reply cannot be written");
                        auto rs = interface_response(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(img->data()), img->size() * 8));
                        if (!rs) return refuse(HrpcErrors::Other, "the reply cannot be sent");
                        return std::move(*rs);
                    });
                const EndpointID probe = endpoint_id_from_name(kProbe);
                session.endpoints().set_fallback([s, root, probe](Context& ctx) -> Response {
                    const EndpointID& e = ctx.endpoint_id();
                    return serve(s, e == probe ? root : object_of(e), ctx);
                });
                if (!session.start()) { interop_close(s); return; }
                if (!g_quiet) { std::println("session {} open", k); std::fflush(stdout); }
                session.run();
                const uint64_t held = interop_objects(s) - 1;
                const int64_t left = interop_close(s);
                if (!g_quiet) {
                    std::println("session {} closed holding {} object(s); released, {} counter(s) left", k, held, left);
                    std::fflush(stdout);
                }
            };
            if (last) run();
            else logos::reactor::Scheduler::current()->spawn(std::move(run), "interop-session");
        }
    }, "server");
    reactor.run();
    return rc;
}
