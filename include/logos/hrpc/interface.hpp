// Logos project — https://github.com/victor-smirnov/logos
//
// Interfaces (ADR 0064) over HRPC, as Memoria binds them (its
// docs/reeve-services-design.md §4, runtimes/include/memoria/hrpc/interface.hpp):
//
//   the interface's root object   the endpoint endpoint_id_from_name(<its name>)
//   a Ref<I>, 32 bytes            the endpoint, as it is (the id's four words, little-endian)
//   the command's document        the request's field 1, PARAMETERS (the document itself)
//   the reply                     the response's field 1, RESULT
//   Out<T> number k               the call's channel k from the handler; each message's data a T
//   In<T> number k                the call's channel k to the handler
//   what the caller says of itself the request's METADATA (CallerInfo: action, timeout, user, digest)
//   no such object / command      an error of the response: InvalidEndpoint / Other
//
// A document travels as an image of Writ (8-aligned), as logos-idl's clients and
// Logos servers make them. The Logos side of a served call reaches its channels
// through `logos_idl_out` / `logos_idl_in` (stdlib logos.lang.idl), defined in
// src/hrpc/interface.cpp over the call a `ServedChannels` names.
#pragma once

#include <logos/hrpc/hrpc.hpp>
#include <logos/idl/runtime.hpp>
#include <logos/writ/clone.hpp>

#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace logos::hrpc {

using logos::writ::WritCtr;
using InterfaceImage = std::vector<uint8_t>;

// The endpoint of an object, and the object of an endpoint.
inline EndpointID endpoint_of(const logos::idl::ObjectId& id) noexcept {
    EndpointID e{};
    for (size_t i = 0; i < 32; ++i) e[i] = uint8_t(id[i / 8] >> ((i % 8) * 8));
    return e;
}
inline logos::idl::ObjectId object_of(const EndpointID& e) noexcept {
    logos::idl::ObjectId id{};
    for (size_t i = 0; i < 32; ++i) id[i / 8] |= uint64_t(e[i]) << ((i % 8) * 8);
    return id;
}
// An interface's root object: the endpoint of its name.
inline logos::idl::ObjectId root_of(std::string_view interface) noexcept {
    return object_of(endpoint_id_from_name(interface));
}

namespace detail {

inline InterfaceImage bytes_of(const WritCtr& packed) {
    return InterfaceImage(packed.blob_data(), packed.blob_data() + packed.blob_size());
}

// An image to be added to: in chunks that never move, as views of it are held
// meanwhile.
inline logos::expected<WritCtr> grown(std::span<const uint8_t> image) noexcept {
    if (image.size() < 8 || image.size() % 8 != 0) return std::unexpected(logos::err(ErrCode::parse_error));
    return WritCtr::from_bytes(image.data(), image.size(), logos::writ::ArenaMode::MultiChunk);
}

// The image of one value of a document (compactified: what it reaches, nothing else).
inline logos::expected<InterfaceImage> image_of_value(AnyVal v) noexcept {
    LOGOS_TRY(auto packed, logos::writ::compactify_root(v));
    return bytes_of(packed);
}

}  // namespace detail

// ---- the caller's side

// The request of a command: its document becomes PARAMETERS of a request in the
// same document; the caller's metadata when it says anything. The channels are
// Session::call's arguments.
inline logos::expected<Request> interface_request(std::span<const uint8_t> command,
                                                  const CallerInfo& from = {}) noexcept {
    LOGOS_TRY(auto doc, detail::grown(command));
    const AnyVal root = doc.root_object().tagged();
    // The peer would end the session, and with it the calls of others.
    if (!doc.root_object().is_tiny_map()) return std::unexpected(logos::err(ErrCode::parse_error));
    LOGOS_TRY(auto raw, doc.make_tiny_map(4));
    Request rq;
    rq.doc = std::move(doc);
    rq.map = TinyMapView(raw, rq.doc.holder());
    LOGOS_TRY_VOID(rq.map.put(keys::PARAMETERS, root));
    LOGOS_TRY_VOID(from.put_into(rq));
    rq.doc.set_root(rq.map.to_anyval());
    return rq;
}

// The reply of a response of StatusCode::Ok: its RESULT's image.
inline logos::expected<InterfaceImage> interface_reply(const Response& rs) noexcept {
    return detail::image_of_value(rs.result());
}

// A message of a channel, of a document's image; and the image of a message's data.
inline logos::expected<StreamMessage> interface_message(std::span<const uint8_t> image) noexcept {
    LOGOS_TRY(auto doc, detail::grown(image));
    const AnyVal root = doc.root_object().tagged();
    LOGOS_TRY(auto raw, doc.make_tiny_map(2));
    TinyMapView m(raw, doc.holder());
    LOGOS_TRY_VOID(m.put(keys::MSG_DATA, root));
    doc.set_root(m.to_anyval());
    return StreamMessage::from_doc(std::move(doc));
}
inline logos::expected<InterfaceImage> interface_image(const StreamMessage& m) noexcept {
    return detail::image_of_value(m.data());
}

// ---- the handler's side

// The command of a call: PARAMETERS' image.
inline logos::expected<InterfaceImage> interface_command(const Request& rq) noexcept {
    if (!rq.map.has_key(keys::PARAMETERS)) return std::unexpected(logos::err(ErrCode::parse_error));
    return detail::image_of_value(rq.get_param(keys::PARAMETERS));
}

// The response of a reply: its document becomes RESULT of a response in the same document.
inline logos::expected<Response> interface_response(std::span<const uint8_t> reply) noexcept {
    LOGOS_TRY(auto doc, detail::grown(reply));
    const AnyVal root = doc.root_object().tagged();
    LOGOS_TRY(auto raw, doc.make_tiny_map(4));
    Response rs;
    rs.doc = std::move(doc);
    rs.map = TinyMapView(raw, rs.doc.holder());
    LOGOS_TRY_VOID(rs.map.put(keys::STATUS_CODE, int_val(int64_t(StatusCode::Ok))));
    if (!root.is_null()) { LOGOS_TRY_VOID(rs.map.put(keys::RESULT, root)); }
    rs.doc.set_root(rs.map.to_anyval());
    return rs;
}

// A response that says the call was not run, and why.
inline Response interface_refusal(HrpcErrors code, std::string_view why) noexcept {
    auto rs = Response::error(why, ErrorType::Hrpc, code);
    if (rs) return std::move(*rs);
    return Response{};
}

// In a handler: a message into the call's output channel k (Out<T> number k); the
// next one of its input channel k (In<T> number k), none after the last.
// ErrCode::closed when the caller has gone or has no such channel.
inline logos::expected<void> put_out(Context& ctx, size_t k, std::span<const uint8_t> image) noexcept {
    LOGOS_TRY(auto m, interface_message(image));
    return ctx.push(std::move(m), ChannelCode(k));
}
inline logos::expected<std::optional<InterfaceImage>> take_in(Context& ctx, size_t k) noexcept {
    if (k >= ctx.input_channel_count()) return std::unexpected(logos::err(ErrCode::closed));
    StreamMessage m;
    if (!ctx.pop(m, ChannelCode(k))) return std::optional<InterfaceImage>();
    LOGOS_TRY(auto image, interface_image(m));
    return std::optional<InterfaceImage>(std::move(image));
}

// While one lives, the Logos code that its fiber runs sends and takes on `ctx`'s
// channels (`Out::push`, `In::next`). One per call into Logos code, on the
// handler's fiber; the hooks set it back after each wait, as other calls' Logos
// code runs meanwhile.
class ServedChannels {
public:
    explicit ServedChannels(Context& ctx) noexcept;
    ~ServedChannels();
    ServedChannels(const ServedChannels&) = delete;
    ServedChannels& operator=(const ServedChannels&) = delete;

    Context& ctx() noexcept { return *ctx_; }
    InterfaceImage held;            // the last message taken, the Logos side's to read

    static ServedChannels* current() noexcept;
    static void make_current(ServedChannels* c) noexcept;

private:
    Context* ctx_;
    ServedChannels* prev_;
};

// ---- an IDL channel over a session (logos-idl's clients)

// What the server said when it did not run a call: the error's type, its code, and
// why. The code is one of HrpcErrors only when the type is ErrorType::Hrpc; another
// type's code is that type's own (a Memoria error's, say).
struct Refusal {
    ErrorType   type = ErrorType::Unknown;
    int64_t     code = int64_t(HrpcErrors::Other);
    std::string why;

    bool is_hrpc(HrpcErrors c) const noexcept { return type == ErrorType::Hrpc && code == int64_t(c); }
};

// The IDL errors of a refusal: no such object for InvalidEndpoint, no such command
// for a description that says so; any other refusal is ErrCode::transport, with
// `last_refusal()` telling which.
class InterfaceChannel final : public logos::idl::Channel {
public:
    explicit InterfaceChannel(Session& s, CallerInfo from = {}) noexcept : s_(&s), from_(std::move(from)) {}

    CallerInfo& caller() noexcept { return from_; }
    const std::optional<Refusal>& last_refusal() const noexcept { return refusal_; }
    uint64_t round_trips() const noexcept { return trips_; }

    logos::expected<WritCtr> call(const logos::idl::ObjectId& object,
                                  std::span<const uint8_t> command) noexcept override {
        ++trips_;
        refusal_.reset();
        LOGOS_TRY(auto rq, interface_request(command, from_));
        LOGOS_TRY(auto rs, s_->call(endpoint_of(object), std::move(rq)));
        if (!rs.is_ok()) return refused(rs);
        LOGOS_TRY(auto img, interface_reply(rs));
        return logos::idl::document_of(img);
    }

    // A refused response's IDL error, noted.
    logos::Err refused_error(const Response& rs) {
        refusal_ = Refusal{rs.error_type(), int64_t(rs.hrpc_error()), std::string(rs.error_description())};
        if (refusal_->is_hrpc(HrpcErrors::InvalidEndpoint)) return logos::err(logos::idl::ErrCode::no_object);
        if (refusal_->why == "no such command") return logos::err(logos::idl::ErrCode::no_command);
        return logos::err(logos::idl::ErrCode::transport);
    }

private:
    std::unexpected<logos::Err> refused(const Response& rs) { return std::unexpected(refused_error(rs)); }

    Session* s_;
    CallerInfo from_;
    std::optional<Refusal> refusal_;
    uint64_t trips_ = 0;
};

}  // namespace logos::hrpc
