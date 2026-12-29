// Logos project — https://github.com/victor-smirnov/logos
//
// HRPC common types — wire-compatible with Memoria HRPC, protocol version 2
// (Memoria docs/hrpc-transport.md, docs/hrpc-quic.md "On TCP since step 1").
//
// MessageHeader layout (16 bytes fixed, little-endian):
//   bytes [0..3]  = message_size  (total message size including header)
//   bytes [4..7]  = bits          ([5:0] message_type, [6] durability, [7] ordering,
//                                  [23:8] channel_code, [27:24] optional fields,
//                                  [31:28] extra data, zero)
//   bytes [8..15] = call_id       (in SESSION_START: the protocol version)
//
// The optional fields follow the fixed header in this order, each present when its
// bit is set: session ID (bit 0, 32 bytes), endpoint ID (bit 1, 32 bytes), shard ID
// (bit 2, 8 bytes), credit (bit 3, 8 bytes). Then the message's document image, if
// it has one.

#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>

#include <logos/core/expected.hpp>

namespace logos::hrpc {

// The protocol version this side speaks; SESSION_START carries it in the call ID
// field, and a peer with another one is refused (ErrCode::unsupported).
inline constexpr uint32_t PROTOCOL_VERSION = 2;

// The largest message accepted from the peer, header included (Memoria
// MESSAGE_SIZE_LIMIT): a frame that declares more is malformed.
inline constexpr uint32_t MESSAGE_SIZE_LIMIT = 256u * 1024u * 1024u;

// What a side understands beyond protocol version 2, announced in SESSION_START
// (ConnectionMetadata FEATURES). A peer that does not announce a feature is never
// sent what it adds. Logos announces none: it is never sent SESSION_DRAIN.
enum class SessionFeatures : uint64_t {
    None         = 0,
    SessionDrain = 1,
};
inline constexpr uint64_t SESSION_FEATURES = 0;

// ---------------------------------------------------------------------------
// HRPC error codes (range 0x0002'0000 … 0x0002'FFFF).
// ---------------------------------------------------------------------------
enum class ErrCode : uint64_t {
    transport_error = 0x0002'0001,  // TCP connect / read / write failure
    out_of_memory   = 0x0002'0002,  // arena or container allocation failed
    schema_refused  = 0x0002'0003,  // SESSION_START: the server refused a client schema (ADR 0065 W6)
    unsupported     = 0x0002'0004,  // SESSION_START: the peer speaks another protocol version
    parse_error     = 0x0002'0005,  // a malformed or unexpected message from the peer
    closed          = 0x0002'0006,  // an operation on a closed session or channel
};

// ---------------------------------------------------------------------------
// Fundamental types
// ---------------------------------------------------------------------------

// 256-bit endpoint identifier.
using EndpointID  = std::array<uint8_t, 32>;
using CallID      = uint64_t;
using ChannelCode = uint16_t;

enum class SessionSide : uint8_t {
    Client = 0,
    Server = 1,
};

// Message type codes — numeric values match Memoria HRPC.
enum class MessageType : uint8_t {
    SessionStart          =  0,
    SessionClose          =  1,
    Call                  =  2,
    Return                =  3,
    CallChannelMessage    =  4,
    ContextChannelMessage =  5,
    // A channel's close, named as Memoria names it, for the channel of the message's
    // RECEIVER (runtimes/hrpc_impl_output_channel.cpp, reactor/hrpc/input_channel.cpp):
    // the writer of a channel ends it with *CloseOutput, "your input ends" to the
    // peer (6, 7); its reader leaves it with *CloseInput, "stop sending" (8, 9).
    CallCloseOutput       =  6,   // Memoria CALL_CLOSE_INPUT_CHANNEL: the call side ends a channel it writes
    ContextCloseOutput    =  7,   // Memoria CONTEXT_CLOSE_INPUT_CHANNEL: the context side ends one
    CallCloseInput        =  8,   // Memoria CALL_CLOSE_OUTPUT_CHANNEL: the call side reads no more
    ContextCloseInput     =  9,   // Memoria CONTEXT_CLOSE_OUTPUT_CHANNEL: the context side reads no more
    // Channel credit (version 2; BUFFER_RESET in version 1): a message of only a
    // header whose CREDIT field is the total of framed bytes the sender of the
    // credit has consumed from the channel. CallChannelCredit is sent by the call's
    // side, for a context's output channel; ContextChannelCredit by the context's
    // side, for a call's output channel.
    CallChannelCredit     = 10,
    ContextChannelCredit  = 11,
    CancelCall            = 12,
    // The sender serves no new calls (call ID = the limit). Sent only to a peer
    // that announced SessionFeatures::SessionDrain, which Logos does not.
    SessionDrain          = 13,
};

// The number of message types: a received type at or above it is malformed.
inline constexpr uint32_t MESSAGE_TYPES = 14;

// ---------------------------------------------------------------------------
// EndpointIDHash — for use with std::unordered_map<EndpointID, ...>
//
// Strategy: reinterpret the first 8 bytes as a uint64_t. Fast, good enough
// for unique 256-bit random IDs (no collision pressure).
// ---------------------------------------------------------------------------
struct EndpointIDHash {
    size_t operator()(const EndpointID& id) const noexcept {
        uint64_t h = 0;
        std::memcpy(&h, id.data(), sizeof(h));
        return static_cast<size_t>(h);
    }
};

static_assert(std::endian::native == std::endian::little,
              "HRPC's wire is little-endian; MessageHeader reads it in place");

// ---------------------------------------------------------------------------
// MessageHeader — the 16 fixed bytes, alignas(8). The optional fields are read
// and written through the message's bytes (`msg` is the message's first byte).
// ---------------------------------------------------------------------------
struct alignas(8) MessageHeader {
    uint32_t message_size;  // total wire size of this message (header + payload)
    uint32_t bits;          // packed fields (see layout above)
    uint64_t call_id;

    // Total size of the fixed base header (without optional fields).
    static constexpr size_t kBaseSize = 16;

    // The optional-field bits, in wire order.
    static constexpr uint32_t kOptSessionId  = 1u;
    static constexpr uint32_t kOptEndpointId = 2u;
    static constexpr uint32_t kOptShardId    = 4u;
    static constexpr uint32_t kOptCredit     = 8u;

    static constexpr size_t opt_field_size(uint32_t bit) noexcept {
        return bit == kOptSessionId || bit == kOptEndpointId ? 32u : 8u;
    }

    // --- Accessors ---

    uint32_t type_code() const noexcept { return bits & 0x3Fu; }

    MessageType type() const noexcept {
        return static_cast<MessageType>(bits & 0x3Fu);
    }

    ChannelCode channel_code() const noexcept {
        return static_cast<ChannelCode>((bits >> 8) & 0xFFFFu);
    }

    uint32_t optionals() const noexcept {
        return (bits >> 24) & 0xFu;
    }

    uint32_t extra_data() const noexcept {
        return (bits >> 28) & 0xFu;
    }

    bool has_endpoint_id() const noexcept { return (optionals() & kOptEndpointId) != 0; }
    bool has_credit() const noexcept      { return (optionals() & kOptCredit) != 0; }

    // --- Mutators ---

    void set_type(MessageType t) noexcept {
        bits = (bits & ~0x3Fu) | (static_cast<uint32_t>(t) & 0x3Fu);
    }

    void set_channel_code(ChannelCode code) noexcept {
        bits = (bits & ~(0xFFFFu << 8)) | (static_cast<uint32_t>(code) << 8);
    }

    void set_optionals(uint32_t opt) noexcept {
        bits = (bits & ~(0xFu << 24)) | ((opt & 0xFu) << 24);
    }

    // --- Size helpers ---

    // The size of the optional fields `opt` names.
    static constexpr size_t optionals_size(uint32_t opt) noexcept {
        size_t n = 0;
        for (uint32_t b = 1; b <= kOptCredit; b <<= 1)
            if (opt & b) n += opt_field_size(b);
        return n;
    }

    // Total size of the header section (fixed + optional fields).
    size_t header_size() const noexcept {
        return kBaseSize + optionals_size(optionals());
    }

    // Size of the payload (the document image) following the header.
    size_t payload_size() const noexcept {
        size_t hdr = header_size();
        if (static_cast<size_t>(message_size) <= hdr) return 0;
        return static_cast<size_t>(message_size) - hdr;
    }

    // The offset of the optional field `bit` from the message's first byte (the
    // fields before it that are present come first).
    size_t opt_offset(uint32_t bit) const noexcept {
        return kBaseSize + optionals_size(optionals() & (bit - 1u));
    }

    // --- Optional fields, through the message's bytes ---

    EndpointID endpoint_id(const uint8_t* msg) const noexcept {
        EndpointID id{};
        std::memcpy(id.data(), msg + opt_offset(kOptEndpointId), 32);
        return id;
    }

    void set_endpoint_id(uint8_t* msg, const EndpointID& id) const noexcept {
        std::memcpy(msg + opt_offset(kOptEndpointId), id.data(), 32);
    }

    uint64_t credit(const uint8_t* msg) const noexcept {
        uint64_t c;
        std::memcpy(&c, msg + opt_offset(kOptCredit), 8);
        return c;
    }

    void set_credit(uint8_t* msg, uint64_t c) const noexcept {
        std::memcpy(msg + opt_offset(kOptCredit), &c, 8);
    }
};

static_assert(sizeof(MessageHeader) == 16, "MessageHeader must be exactly 16 bytes");
static_assert(alignof(MessageHeader) == 8, "MessageHeader must be 8-byte aligned");

// ---------------------------------------------------------------------------
// Utility functions
// ---------------------------------------------------------------------------

// Fill an EndpointID with random bytes using <random>.
[[nodiscard]] inline logos::expected<EndpointID> make_random_endpoint_id() noexcept {
    EndpointID id{};
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dist;
    for (size_t i = 0; i < 4; ++i) {
        uint64_t chunk = dist(gen);
        std::memcpy(id.data() + i * 8, &chunk, 8);
    }
    return id;
}

// Derive a deterministic EndpointID from a human-readable name string.
// Uses FNV-1a 64-bit with four independent seeds to fill all 32 bytes.
// Both client and server call this with the same name to get the same ID.
// Convention: "package.ServiceName/method_name" (e.g. "echo.Echo/ping").
inline EndpointID endpoint_id_from_name(std::string_view name) noexcept {
    EndpointID id{};
    static constexpr uint64_t kFNVPrime = 0x100000001b3ULL;
    static constexpr uint64_t kSeeds[4] = {
        0xcbf29ce484222325ULL,   // FNV-1a standard offset basis
        0x9e3779b97f4a7c15ULL,   // Fibonacci hashing constant
        0x6c62272e07bb0142ULL,   // FNV-1a alternative
        0x517cc1b727220a95ULL,   // Knuth multiplicative hash
    };
    for (int s = 0; s < 4; ++s) {
        uint64_t h = kSeeds[s];
        for (uint8_t c : name) { h ^= c; h *= kFNVPrime; }
        std::memcpy(id.data() + s * 8, &h, 8);
    }
    return id;
}

// Convert an EndpointID to a lowercase hex string (64 hex chars).
[[nodiscard]] inline logos::expected<std::string> endpoint_id_to_hex(const EndpointID& id) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t byte : id) {
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0xF]);
    }
    return out;
}

} // namespace logos::hrpc
