// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC EndpointRegistry — maps EndpointIDs to handler functions.

#pragma once

#include <logos/hrpc/common.hpp>
#include <logos/hrpc/schema.hpp>

#include <functional>
#include <unordered_map>

namespace logos::hrpc {

class Context;

// Handler function type: receives a Context reference, returns a Response.
// May call fiber-blocking reactor primitives (ctx.pop(), session.call(), etc.).
using HandlerFn = std::move_only_function<Response(Context&)>;

// ---------------------------------------------------------------------------
// EndpointRegistry — thread-local (single-core fiber) registry mapping
// 256-bit EndpointIDs to handler functions.
// ---------------------------------------------------------------------------
class EndpointRegistry {
public:
    EndpointRegistry()  = default;
    ~EndpointRegistry() = default;

    // EndpointRegistry is not copyable (handlers are move-only-capable).
    EndpointRegistry(const EndpointRegistry&)            = delete;
    EndpointRegistry& operator=(const EndpointRegistry&) = delete;

    // Register a handler for the given endpoint ID.
    // Overwrites any previously registered handler for the same ID.
    [[nodiscard]] logos::expected<void> add(const EndpointID& id, HandlerFn handler) noexcept {
        handlers_[id] = std::move(handler);
        return {};
    }

    // Unregister the handler for the given endpoint ID (no-op if not found).
    void remove(const EndpointID& id) noexcept {
        handlers_.erase(id);
    }

    // The handler of every endpoint that has none of its own: a server whose
    // endpoints come and go with its objects (ADR 0064 over HRPC: a Ref is the
    // endpoint of its object), which says itself which are there
    // (HrpcErrors::InvalidEndpoint for one that is not). A handler that runs is
    // never removed under it: this one stays for the registry's life.
    void set_fallback(HandlerFn handler) noexcept { fallback_ = std::move(handler); }

    // Look up a handler: the endpoint's own, else the fallback. Returns nullptr
    // if there is neither.
    HandlerFn* get(const EndpointID& id) noexcept {
        auto it = handlers_.find(id);
        if (it == handlers_.end()) return fallback_ ? &fallback_ : nullptr;
        return &it->second;
    }

private:
    std::unordered_map<EndpointID, HandlerFn, EndpointIDHash> handlers_;
    HandlerFn fallback_;
};

} // namespace logos::hrpc
