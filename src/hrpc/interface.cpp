// Logos project — https://github.com/victor-smirnov/logos
//
// The host's side of a Logos method's channels (stdlib logos.lang.idl, ADR 0064
// I11): `Out::push` and `In::next` call these, which reach the HRPC call that the
// fiber's ServedChannels names (include/logos/hrpc/interface.hpp).
#include <logos/hrpc/interface.hpp>

namespace logos::hrpc {

namespace {
thread_local ServedChannels* g_current = nullptr;
}

ServedChannels::ServedChannels(Context& ctx) noexcept : ctx_(&ctx), prev_(g_current) { g_current = this; }
ServedChannels::~ServedChannels() { g_current = prev_; }
ServedChannels* ServedChannels::current() noexcept { return g_current; }
void ServedChannels::make_current(ServedChannels* c) noexcept { g_current = c; }

}  // namespace logos::hrpc

using logos::hrpc::ServedChannels;

// 0 when the message went; -1 when it did not (no call, no such channel, the caller gone).
extern "C" int32_t logos_idl_out(uint32_t channel, const uint8_t* image, uint64_t len) {
    ServedChannels* me = ServedChannels::current();
    if (!me) return -1;
    auto r = logos::hrpc::put_out(me->ctx(), channel, std::span<const uint8_t>(image, size_t(len)));
    // The push may have waited for the window, and another call's Logos code run meanwhile.
    ServedChannels::make_current(me);
    return r ? 0 : -1;
}

// 1 and the next message's image (held until the next take); 0 after the last; -1
// when there is no call, no such channel, or the message cannot be read.
extern "C" int32_t logos_idl_in(uint32_t channel, const uint8_t** image, uint64_t* len) {
    ServedChannels* me = ServedChannels::current();
    if (!me) return -1;
    auto r = logos::hrpc::take_in(me->ctx(), channel);
    ServedChannels::make_current(me);
    if (!r) return -1;
    if (!*r) return 0;
    me->held = std::move(**r);
    *image = me->held.data();
    *len = me->held.size();
    return 1;
}
