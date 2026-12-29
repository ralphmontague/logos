// Logos project — https://github.com/victor-smirnov/logos
//
// ADR 0064 I10: the server's side of `logos.idl.Describe`, the object that tells
// of a server's interfaces. A server keeps one Descriptions and serves it at the
// endpoint `endpoint_id_from_name(describe_interface)`; `answer` turns a command
// sent there into its reply. The client's side is the generated class
// `logos::idl::Describe` (describe.hpp).
//
//   describe(name)  the image `logos-idl -o` wrote of the file that exports the
//                   interface `name`; none when it is not served here
//   interfaces()    the names served, in the order they were added
//   digest(name)    the SHA-256 of describe(name), 32 bytes; none likewise
//
// The same IDL source, through the same compiler, gives the same image
// (tests/logos/idl_digest_gate.sh), so a peer that keeps a description asks for
// its digest at a new session and fetches the description again only when it
// differs. Describe does not list or describe itself: a peer that can call it
// knows it.
#pragma once

#include <logos/compiler/sha256.hpp>
#include <logos/idl/describe.hpp>
#include <logos/writ/image_check.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace logos::idl {

// The interface's name, as its description names it; its root object's endpoint
// is endpoint_id_from_name() of it.
inline constexpr std::string_view describe_interface = "logos.idl.Describe";

// The names of the interfaces a description image describes (key 1, each one's
// key 0); bad_image when it is no image of a description (ADR 0064 I3: version 1).
inline logos::expected<std::vector<std::string>> described_interfaces(std::span<const uint8_t> image) noexcept {
    const auto bad = [] { return std::unexpected(logos::err(ErrCode::bad_image)); };
    if (logos::writ::check_image(image)) return bad();
    LOGOS_TRY(auto doc, document_of(image));
    const auto top = doc.root_object().try_tiny_map();
    if (!top) return bad();
    const logos::writ::Object version(top->get(0), doc.holder()), ifaces(top->get(1), doc.holder());
    if (version.as_u64() != std::optional<uint64_t>(1)) return bad();
    const auto list = ifaces.try_array();
    if (!list) return bad();
    std::vector<std::string> names;
    for (uint64_t i = 0; i < list->size(); ++i) {
        const auto iface = logos::writ::Object(list->get(i), doc.holder()).try_tiny_map();
        if (!iface) return bad();
        const auto name = logos::writ::Object(iface->get(0), doc.holder()).try_string();
        if (!name) return bad();
        names.emplace_back(name->view());
    }
    return names;
}

class Descriptions {
public:
    // Serves `image` as the description of `name`, which the image must describe
    // (bad_image otherwise). Added again, a name takes the new image.
    logos::expected<void> add(std::string_view name, std::span<const uint8_t> image) {
        LOGOS_TRY(auto names, described_interfaces(image));
        if (std::ranges::find(names, name) == names.end()) return std::unexpected(logos::err(ErrCode::bad_image));
        const auto digest = logos::compiler::sha256(
            std::string_view(reinterpret_cast<const char*>(image.data()), image.size()));
        Entry e{std::string(name), std::vector<uint8_t>(image.begin(), image.end()), digest};
        if (auto it = find(name); it != entries_.end()) *it = std::move(e);
        else entries_.push_back(std::move(e));
        return {};
    }

    std::optional<std::span<const uint8_t>> describe(std::string_view name) const noexcept {
        auto it = find(name);
        if (it == entries_.end()) return std::nullopt;
        return std::span<const uint8_t>(it->image);
    }
    std::optional<std::span<const uint8_t>> digest(std::string_view name) const noexcept {
        auto it = find(name);
        if (it == entries_.end()) return std::nullopt;
        return std::span<const uint8_t>(it->digest);
    }
    std::vector<std::string_view> interfaces() const {
        std::vector<std::string_view> names;
        for (const auto& e : entries_) names.push_back(e.name);
        return names;
    }

    // The reply document to `command`, a command image sent to this object:
    // bad_image when it is no document, no_command when it is none of Describe's.
    logos::expected<WritCtr> answer(std::span<const uint8_t> command) const noexcept {
        LOGOS_TRY(auto cmd, document_of(command));
        const auto root = cmd.root_object();
        LOGOS_TRY(auto reply, WritCtr::make());
        AnyVal value;
        if (const auto c = Describe__describe::view(root)) {
            LOGOS_TRY(value, Wire<std::optional<std::span<const uint8_t>>>::make(reply.holder(), describe(c->name())));
        } else if (const auto c = Describe__digest::view(root)) {
            LOGOS_TRY(value, Wire<std::optional<std::span<const uint8_t>>>::make(reply.holder(), digest(c->name())));
        } else if (Describe__interfaces::view(root)) {
            LOGOS_TRY(auto names, Seq<std::string_view>::make(reply, entries_.size() ? entries_.size() : 1));
            for (const auto& e : entries_) { LOGOS_TRY_VOID(names.push_back(e.name)); }
            LOGOS_TRY(value, Wire<Seq<std::string_view>>::make(reply.holder(), names));
        } else {
            return std::unexpected(logos::err(ErrCode::no_command));
        }
        reply.set_root(value);
        return reply;
    }

private:
    struct Entry {
        std::string name;
        std::vector<uint8_t> image;
        std::array<uint8_t, 32> digest;
    };
    std::vector<Entry>::const_iterator find(std::string_view name) const noexcept {
        return std::ranges::find(entries_, name, &Entry::name);
    }
    std::vector<Entry>::iterator find(std::string_view name) noexcept {
        return std::ranges::find(entries_, name, &Entry::name);
    }
    std::vector<Entry> entries_;
};

}  // namespace logos::idl
