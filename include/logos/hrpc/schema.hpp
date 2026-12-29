// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC schema types — Writ-backed request/response/message wrappers.
//
// All types carry an owned Writ (the document) plus a TinyMapView into
// its root map. Field key codes mirror Memoria HRPC for future wire compat.

#pragma once

#include <logos/hrpc/common.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/compat.hpp>
#include <logos/writ/view.hpp>
#include <logos/writ/any_val.hpp>
#include <logos/core/named_code.hpp>
#include <logos/writ/binary_codec.hpp>
#include <logos/writ/arena_string.hpp>

#include <logos/writ/typed_array.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace logos::hrpc {

using logos::writ::Writ;
using logos::writ::WritView;
using logos::writ::TinyMapView;
using logos::writ::AnyVal;
using logos::NamedCode;

// ---------------------------------------------------------------------------
// Field key constants — uint8_t codes for TinyObjectMap keys.
// Values match Memoria HRPC schema for binary compatibility.
// ---------------------------------------------------------------------------

namespace keys {

// Request fields
inline constexpr NamedCode<uint8_t> PARAMETERS    {"PARAMETERS",    1};
// The call's channels, counted as the CALLER sees them (Memoria's Request, and its
// HRPCContextImpl: "output stream at the Call side becomes input stream at the
// Context"): INPUT_CHANNELS are the ones the caller reads, the handler's outputs;
// OUTPUT_CHANNELS the ones it writes, the handler's inputs.
inline constexpr NamedCode<uint8_t> INPUT_CHANNELS {"INPUT_CHANNELS", 2};
inline constexpr NamedCode<uint8_t> OUTPUT_CHANNELS{"OUTPUT_CHANNELS",3};
inline constexpr NamedCode<uint8_t> METADATA      {"METADATA",      4};   // a record: CallerInfo

// Request METADATA fields (Memoria CallerInfo), all optional
inline constexpr NamedCode<uint8_t> CALLER_ACTION    {"CALLER_ACTION",     1};   // string: the same for all tries of one thing
inline constexpr NamedCode<uint8_t> CALLER_TIMEOUT_MS{"CALLER_TIMEOUT_MS", 2};   // integer >= 0: till the caller gives up
inline constexpr NamedCode<uint8_t> CALLER_USER      {"CALLER_USER",       3};   // string: who it says it is
inline constexpr NamedCode<uint8_t> CALLER_DIGEST    {"CALLER_DIGEST",     4};   // u8 array of 32: SHA-256 of the description

// Response fields
inline constexpr NamedCode<uint8_t> RESULT       {"RESULT",       1};
inline constexpr NamedCode<uint8_t> STATUS_CODE  {"STATUS_CODE",  2};
inline constexpr NamedCode<uint8_t> ERROR        {"ERROR",        3};

// Error fields (Memoria ResponseError; HrpcError adds CODE)
inline constexpr NamedCode<uint8_t> ERROR_TYPE   {"ERROR_TYPE",   1};
inline constexpr NamedCode<uint8_t> ERROR_DESC   {"ERROR_DESC",   2};
inline constexpr NamedCode<uint8_t> ERROR_CODE   {"ERROR_CODE",   3};

// StreamMessage fields
inline constexpr NamedCode<uint8_t> MSG_DATA     {"MSG_DATA",     1};

// ConnectionMetadata fields (Memoria's 1-3; 4 and 5 reserved for Logos by Memoria)
inline constexpr NamedCode<uint8_t> CHAN_BUF_SIZE{"CHAN_BUF_SIZE", 1};          // the channel window, bytes
inline constexpr NamedCode<uint8_t> FEATURES{"FEATURES", 2};                    // SessionFeatures bits
inline constexpr NamedCode<uint8_t> MAX_CONCURRENT_CALLS{"MAX_CONCURRENT_CALLS", 3}; // the peer's calls run at once
inline constexpr NamedCode<uint8_t> SCHEMAS{"SCHEMAS", 4};   // array of schema type documents (ADR 0065 W6)
inline constexpr NamedCode<uint8_t> REFUSED{"REFUSED", 5};   // the server's refusal, one reason per line

} // namespace keys

// ---------------------------------------------------------------------------
// StatusCode
// ---------------------------------------------------------------------------

// Memoria ErrorType: what an error record's ERROR_TYPE says.
enum class ErrorType : uint32_t { Memoria = 0, Hrpc = 1, Boost = 2, CxxStd = 3, CxxSystem = 4, Unknown = 5 };
// Memoria HrpcErrors: an ErrorType::Hrpc record's ERROR_CODE. InvalidEndpoint, Refused,
// Limit, Denied and Changed say the call was NOT run (a caller may try it again); Other
// is any other failure, the handler's run included.
//   Denied  — this caller may not make the call (who it is: its certificate, or METADATA's
//             CALLER_USER);
//   Changed — the interface is another one than the caller knows (METADATA's
//             CALLER_DIGEST); sent only to a caller that sent a digest.
// A code this side does not know is a failure all the same.
enum class HrpcErrors : int32_t { InvalidEndpoint = 0, Other = 1, Refused = 2, Limit = 3, Denied = 4, Changed = 5 };

// An integer field's value: an inline i56 (every reader takes it through as_i64).
inline AnyVal int_val(int64_t v) noexcept { return AnyVal::pod(v, uint8_t(logos::writ::tc::WA_I56)); }

// An integer field of `map` (any integer encoding), or `dflt` when absent or not one.
inline int64_t int_field(const TinyMapView& map, NamedCode<uint8_t> k, int64_t dflt) noexcept {
    if (!map.has_key(k)) return dflt;
    auto i = logos::writ::Object(map.get(k), map.holder()).as_i64();
    return i ? *i : dflt;
}

enum class StatusCode : uint32_t {
    Ok    = 0,
    Error = 1,
};

// ---------------------------------------------------------------------------
// Request — parameters for an RPC call.
//
// Wire format: TinyObjectMap root with optional fields:
//   PARAMETERS (1)     — any AnyVal
//   INPUT_CHANNELS (2) — uint16_t embedded value: the channels the caller reads
//   OUTPUT_CHANNELS(3) — uint16_t embedded value: the channels the caller writes
// The accessors below are named for the HANDLER, as Session::call's arguments are:
// input_channels() is how many it reads (key 3), output_channels() how many it
// writes (key 2).
// ---------------------------------------------------------------------------

struct Request {
    Writ    doc;
    TinyMapView  map;

    // Create a new empty Request document.
    [[nodiscard]] static logos::expected<Request> make() noexcept {
        Request rq;
        LOGOS_TRY(rq.doc, logos::writ::make_doc());
        LOGOS_TRY(auto tiny_raw, rq.doc.make_tiny_map(4));
        TinyMapView tiny(tiny_raw, rq.doc.holder());
        rq.doc.set_root(tiny.to_anyval());
        rq.map = tiny;
        return rq;
    }

    // Wrap an existing document (used on the receiving side).
    static Request from_doc(Writ doc) noexcept {
        Request rq;
        rq.doc = std::move(doc);
        rq.map = rq.doc.root_object().as_tiny_map();
        return rq;
    }

    [[nodiscard]] logos::expected<void> set_param(NamedCode<uint8_t> key, AnyVal value) noexcept {
        return map.put(key, value);
    }

    AnyVal get_param(NamedCode<uint8_t> key) const noexcept {
        if (!map.has_key(key)) return AnyVal{};
        return map.get(key);
    }

    uint16_t input_channels() const noexcept {
        int64_t n = int_field(map, keys::OUTPUT_CHANNELS, 0);
        return n < 0 || n > 0xFFFF ? 0 : uint16_t(n);
    }

    uint16_t output_channels() const noexcept {
        int64_t n = int_field(map, keys::INPUT_CHANNELS, 0);
        return n < 0 || n > 0xFFFF ? 0 : uint16_t(n);
    }

    [[nodiscard]] logos::expected<void> set_input_channels(uint16_t n) noexcept {
        return map.put(keys::OUTPUT_CHANNELS, int_val(n));
    }

    [[nodiscard]] logos::expected<void> set_output_channels(uint16_t n) noexcept {
        return map.put(keys::INPUT_CHANNELS, int_val(n));
    }
};

// ---------------------------------------------------------------------------
// CallerInfo — what a caller tells of itself: the Request's METADATA (4), a record
// whose fields are all optional (Memoria CallerInfo, docs/hrpc-transport.md). A field
// of another kind than its own reads as absent.
// ---------------------------------------------------------------------------
struct CallerInfo {
    std::string                            action;      // empty: none
    std::optional<int64_t>                 timeout_ms;  // till the caller gives up
    std::string                            user;        // empty: it does not say
    std::optional<std::array<uint8_t, 32>> digest;      // SHA-256 of the description its command was made by

    bool empty() const noexcept { return action.empty() && !timeout_ms && user.empty() && !digest; }

    // The request's METADATA; nothing when the caller tells nothing.
    [[nodiscard]] logos::expected<void> put_into(Request& rq) const noexcept {
        if (empty()) return {};
        LOGOS_TRY(auto raw, rq.doc.make_tiny_map(4));
        TinyMapView m(raw, rq.doc.holder());
        if (!action.empty()) { LOGOS_TRY(auto sv, rq.doc.make_string(action)); LOGOS_TRY_VOID(m.put(keys::CALLER_ACTION, sv.to_anyval())); }
        if (timeout_ms) { LOGOS_TRY_VOID(m.put(keys::CALLER_TIMEOUT_MS, int_val(*timeout_ms < 0 ? 0 : *timeout_ms))); }
        if (!user.empty()) { LOGOS_TRY(auto sv, rq.doc.make_string(user)); LOGOS_TRY_VOID(m.put(keys::CALLER_USER, sv.to_anyval())); }
        if (digest) {
            LOGOS_TRY(auto* arr, logos::writ::TypedArray<uint8_t>::create_from(rq.doc.arena(), digest->data(), digest->size()));
            AnyVal a; a.set_ref(arr);
            LOGOS_TRY_VOID(m.put(keys::CALLER_DIGEST, a));
        }
        return rq.map.put(keys::METADATA, m.to_anyval());
    }

    static CallerInfo of(const Request& rq) noexcept {
        CallerInfo r;
        if (!rq.map.has_key(keys::METADATA)) return r;
        logos::writ::Object md(rq.map.get(keys::METADATA), rq.doc.holder());
        if (!md.is_tiny_map()) return r;
        TinyMapView m = md.as_tiny_map();
        auto field = [&](NamedCode<uint8_t> k) { return logos::writ::Object(m.has_key(k) ? m.get(k) : AnyVal{}, rq.doc.holder()); };
        if (auto o = field(keys::CALLER_ACTION); o.is_string()) r.action = o.as_string().to_string();
        if (auto o = field(keys::CALLER_TIMEOUT_MS); o.is_int()) { if (auto v = o.as_i64(); v && *v >= 0) r.timeout_ms = *v; }
        if (auto o = field(keys::CALLER_USER); o.is_string()) r.user = o.as_string().to_string();
        if (auto o = field(keys::CALLER_DIGEST); !o.is_null() && o.kind_code() == logos::writ::tc::ARRAY_U8) {
            const auto* a = reinterpret_cast<const logos::writ::TypedArray<uint8_t>*>(o.tagged().resolve());
            if (a->size() == 32) { r.digest.emplace(); std::memcpy(r.digest->data(), a->data(), 32); }
        }
        return r;
    }
};

// ---------------------------------------------------------------------------
// Response — result of an RPC call.
//
// Wire format: TinyObjectMap root with fields:
//   STATUS_CODE (2) — uint32_t embedded (StatusCode)
//   RESULT (1)      — optional, any AnyVal (on success)
//   ERROR (3)       — optional, pointer to inner TinyObjectMap (on error)
//     ERROR_DESC(2) — string
// ---------------------------------------------------------------------------

struct Response {
    Writ   doc;
    TinyMapView map;

    // Successful response with no result value.
    [[nodiscard]] static logos::expected<Response> ok() noexcept {
        Response rs;
        LOGOS_TRY(rs.doc, logos::writ::make_doc());
        LOGOS_TRY(auto tiny_raw, rs.doc.make_tiny_map(4));
        TinyMapView tiny(tiny_raw, rs.doc.holder());
        rs.doc.set_root(tiny.to_anyval());
        rs.map = tiny;
        LOGOS_TRY_VOID(rs.map.put(keys::STATUS_CODE, int_val(int64_t(StatusCode::Ok))));
        return rs;
    }

    // Successful response with a result value.
    [[nodiscard]] static logos::expected<Response> ok(AnyVal result) noexcept {
        LOGOS_TRY(auto rs, Response::ok());
        LOGOS_TRY_VOID(rs.map.put(keys::RESULT, result));
        return rs;
    }

    // Error response with a human-readable description: an error record of `type`
    // (Memoria ResponseError), with `code` when the type is Hrpc (HrpcError).
    [[nodiscard]] static logos::expected<Response> error(std::string_view description,
                                                         ErrorType type = ErrorType::Unknown,
                                                         HrpcErrors code = HrpcErrors::Other) noexcept {
        Response rs;
        LOGOS_TRY(rs.doc, logos::writ::make_doc());
        LOGOS_TRY(auto root_raw, rs.doc.make_tiny_map(4));
        TinyMapView root(root_raw, rs.doc.holder());
        rs.doc.set_root(root.to_anyval());
        rs.map = root;

        LOGOS_TRY_VOID(rs.map.put(keys::STATUS_CODE, int_val(int64_t(StatusCode::Error))));

        // Error sub-map with description string.
        LOGOS_TRY(auto err_map_raw,  rs.doc.make_tiny_map(3));
        TinyMapView err_map(err_map_raw, rs.doc.holder());
        LOGOS_TRY_VOID(err_map.put(keys::ERROR_TYPE, int_val(int64_t(type))));
        LOGOS_TRY(auto desc_str, rs.doc.make_string(description));
        LOGOS_TRY_VOID(err_map.put(keys::ERROR_DESC, desc_str.to_anyval()));
        // No endpoint ID field (HrpcError 4): an ID derived from a name is not a
        // valid UID256, and a peer that checks the document would refuse it.
        if (type == ErrorType::Hrpc) {
            LOGOS_TRY_VOID(err_map.put(keys::ERROR_CODE, int_val(int64_t(code))));
        }
        LOGOS_TRY_VOID(rs.map.put(keys::ERROR, err_map.to_anyval()));
        return rs;
    }

    // Wrap an existing document (used on the receiving side).
    static Response from_doc(Writ doc) noexcept {
        Response rs;
        rs.doc = std::move(doc);
        rs.map = rs.doc.root_object().as_tiny_map();
        return rs;
    }

    bool is_ok() const noexcept {
        return int_field(map, keys::STATUS_CODE, int64_t(StatusCode::Error)) == int64_t(StatusCode::Ok);
    }

    // The error record's type and HRPC code (Other when absent).
    ErrorType error_type() const noexcept {
        if (!map.has_key(keys::ERROR)) return ErrorType::Unknown;
        TinyMapView err(map.get(keys::ERROR), doc.holder());
        return ErrorType(int_field(err, keys::ERROR_TYPE, int64_t(ErrorType::Unknown)));
    }
    HrpcErrors hrpc_error() const noexcept {
        if (!map.has_key(keys::ERROR)) return HrpcErrors::Other;
        TinyMapView err(map.get(keys::ERROR), doc.holder());
        return HrpcErrors(int_field(err, keys::ERROR_CODE, int64_t(HrpcErrors::Other)));
    }

    AnyVal result() const noexcept {
        if (!map.has_key(keys::RESULT)) return AnyVal{};
        return map.get(keys::RESULT);
    }

    // Returns a view into the arena's error description string, or empty view if none.
    // Lifetime: tied to this Response's arena — do not outlive the Response.
    std::string_view error_description() const noexcept {
        if (!map.has_key(keys::ERROR)) return {};
        AnyVal err_val = map.get(keys::ERROR);
        if (err_val.is_null()) return {};

        // err_val is a pointer to TinyObjectMap.
        TinyMapView err_map(err_val, doc.holder());
        if (!err_map.has_key(keys::ERROR_DESC)) return {};
        AnyVal desc_val = err_map.get(keys::ERROR_DESC);
        if (desc_val.is_null()) return {};

        // desc_val is a pointer to ArenaString.
        logos::writ::StringView sv(desc_val, doc.holder());
        return sv.view();
    }
};

// ---------------------------------------------------------------------------
// StreamMessage — a single chunk of data on a streaming channel.
//
// Wire format: TinyObjectMap root with field:
//   MSG_DATA (1) — any AnyVal
// ---------------------------------------------------------------------------

struct StreamMessage {
    Writ   doc;
    TinyMapView map;
    // The message's framed size on the wire (header and image), set by the session
    // that received it: what popping it hands back to the sender as credit.
    uint32_t wire_size = 0;

    [[nodiscard]] static logos::expected<StreamMessage> make(AnyVal data) noexcept {
        StreamMessage msg;
        LOGOS_TRY(msg.doc, logos::writ::make_doc());
        LOGOS_TRY(auto tiny_raw, msg.doc.make_tiny_map(2));
        TinyMapView tiny(tiny_raw, msg.doc.holder());
        msg.doc.set_root(tiny.to_anyval());
        msg.map = tiny;
        LOGOS_TRY_VOID(msg.map.put(keys::MSG_DATA, data));
        return msg;
    }

    static StreamMessage from_doc(Writ doc) noexcept {
        StreamMessage msg;
        msg.doc = std::move(doc);
        msg.map = msg.doc.root_object().as_tiny_map();
        return msg;
    }

    AnyVal data() const noexcept {
        if (!map.has_key(keys::MSG_DATA)) return AnyVal{};
        return map.get(keys::MSG_DATA);
    }
};

// ---------------------------------------------------------------------------
// ConnectionMetadata — each side's SESSION_START document (Memoria's, version 2).
//
// Wire format: TinyObjectMap root with fields:
//   CHAN_BUF_SIZE (1)        — integer: the channel window this side offers, bytes
//   FEATURES (2)             — integer: SessionFeatures bits
//   MAX_CONCURRENT_CALLS (3) — integer >= 1: the peer's calls this side runs at
//                              once; absent: no limit
//   SCHEMAS (4)              — array of the sender's schema type documents (key 11,
//                              ADR 0065 W6)
//   REFUSED (5)              — server only: why it refuses the client's schemas
//                              (it then closes)
// ---------------------------------------------------------------------------

// How deep the values in a message may be nested (Memoria's hrpc-transport.md): a
// deeper document is not sent (too_deep to the sender) and a peer's deeper image is a
// parse error. Writ itself checks and copies deeper, within a limit in bytes; this is
// the protocol's rule.
inline constexpr int MAX_DOCUMENT_DEPTH = 4096;

// How many values a message's document may be as a tree (Memoria's hrpc-transport.md,
// agreed 2026-12-29): the walk of it as a tree (stringify, hash, equal) visits at most
// max(MAX_DOCUMENT_VALUES, the image's bytes) values (writ::ImageCheckOpts::max_nodes:
// the root and every element, map value, field, column; a shared object at each reach),
// and has no cycle. Both sides count the same image, so they have the same limit; a
// document with no shared object never passes it (a value a slot, a slot 8 bytes). One
// past it is not sent (too_many_values to the sender); a peer's is a parse error.
inline constexpr uint64_t MAX_DOCUMENT_VALUES = uint64_t(1) << 24;
inline constexpr uint64_t document_values_limit(size_t image_bytes) noexcept {
    return image_bytes > MAX_DOCUMENT_VALUES ? uint64_t(image_bytes) : MAX_DOCUMENT_VALUES;
}

// The channel window this side offers by default (field 1, required both here and
// in Memoria). Larger than Memoria's default of 64 KiB: with
// 64 KiB a sender of 64 KiB chunks waited for credit half the time (loopback, ARRAY_U8
// documents: 1950 MiB/s at 64 KiB, 3350 at 4 MiB, raw TCP 4140). The session's window
// is the smaller side's, so a peer that offers 64 KiB still gets 64 KiB; the cost is
// receive-side memory, a window per open channel.
inline constexpr uint64_t DEFAULT_CHANNEL_BUFFER_SIZE = 1024 * 1024;
// The peer's calls this side runs at once by default; 0 turns the limit off.
inline constexpr uint64_t DEFAULT_MAX_CONCURRENT_CALLS = 100;

struct ConnectionMetadata {
    Writ   doc;
    TinyMapView map;

    [[nodiscard]] static logos::expected<ConnectionMetadata>
    make(uint64_t buffer_size = DEFAULT_CHANNEL_BUFFER_SIZE,
         uint64_t max_calls   = DEFAULT_MAX_CONCURRENT_CALLS) noexcept {
        ConnectionMetadata meta;
        LOGOS_TRY(meta.doc, logos::writ::make_doc());
        LOGOS_TRY(auto tiny_raw, meta.doc.make_tiny_map(5));
        TinyMapView tiny(tiny_raw, meta.doc.holder());
        meta.doc.set_root(tiny.to_anyval());
        meta.map = tiny;
        LOGOS_TRY_VOID(meta.map.put(keys::CHAN_BUF_SIZE, int_val(int64_t(buffer_size))));
        LOGOS_TRY_VOID(meta.map.put(keys::FEATURES, int_val(int64_t(SESSION_FEATURES))));
        if (max_calls) {
            LOGOS_TRY_VOID(meta.map.put(keys::MAX_CONCURRENT_CALLS, int_val(int64_t(max_calls))));
        }
        return meta;
    }

    static ConnectionMetadata from_doc(Writ doc) noexcept {
        ConnectionMetadata meta;
        meta.doc = std::move(doc);
        meta.map = meta.doc.root_object().as_tiny_map();
        return meta;
    }

    uint64_t channel_buffer_size() const noexcept {
        return uint64_t(int_field(map, keys::CHAN_BUF_SIZE, int64_t(DEFAULT_CHANNEL_BUFFER_SIZE)));
    }
    uint64_t features() const noexcept { return uint64_t(int_field(map, keys::FEATURES, 0)); }
    // 0 when absent: no limit.
    uint64_t max_concurrent_calls() const noexcept {
        return uint64_t(int_field(map, keys::MAX_CONCURRENT_CALLS, 0));
    }

    // A received start (Memoria ConnectionMetadata::validate): a window of at least
    // one byte; features, when present, a non-negative integer; the call limit,
    // when present, at least one.
    bool valid() const noexcept {
        auto ok_int = [&](NamedCode<uint8_t> k, bool required, int64_t lo) {
            if (!map.has_key(k)) return !required;
            auto i = logos::writ::Object(map.get(k), map.holder()).as_i64();
            return i && *i >= lo;
        };
        return ok_int(keys::CHAN_BUF_SIZE, true, 1) && ok_int(keys::FEATURES, false, 0)
            && ok_int(keys::MAX_CONCURRENT_CALLS, false, 1);
    }
};

} // namespace logos::hrpc
