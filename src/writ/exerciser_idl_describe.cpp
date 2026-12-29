// Logos project — https://github.com/victor-smirnov/logos
//
// ADR 0064 I10: `logos.idl.Describe` from C++, both sides. A Descriptions serves
// the images `logos-idl -o` wrote; the generated client (logos/idl/describe.hpp)
// asks it over an in-process channel that carries each command and reply as an
// image, as a session would.
//
//   writ_exerciser_idl_describe STORE_IMAGE STORE_SHA256 DESCRIBE_IMAGE
//
// STORE_IMAGE is the description of tests/logos/pass/idl_describe_store.logos
// (three interfaces), STORE_SHA256 its digest as sha256sum prints it, a second
// producer of the number `digest` answers; DESCRIBE_IMAGE the description of
// logos.idl.Describe itself. tests/logos/idl_digest_gate.sh makes them.
#include <logos/idl/descriptions.hpp>

#include <cstdio>
#include <fstream>
#include <iterator>

using namespace logos::idl;

namespace {
int fails = 0;
void expect(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++fails; }
    else std::printf("  [ok] %s\n", what);
}
std::vector<uint8_t> read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}
std::vector<uint8_t> unhex(std::string_view s) {
    std::vector<uint8_t> b;
    auto nib = [](char c) { return uint8_t(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10); };
    for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back(uint8_t(nib(s[i]) << 4 | nib(s[i + 1])));
    return b;
}
bool same(std::span<const uint8_t> a, std::span<const uint8_t> b) { return std::ranges::equal(a, b); }
template <typename E> uint64_t code_of(const E& e) { return uint64_t(e.code()); }

// What carries a command to the Descriptions and its reply back, both as images.
class Local final : public Channel {
public:
    explicit Local(const Descriptions& d) noexcept : d_(&d) {}
    logos::expected<WritCtr> call(const ObjectId&, std::span<const uint8_t> command) noexcept override {
        LOGOS_TRY(auto reply, d_->answer(command));
        LOGOS_TRY(auto words, image_of(reply));
        return document_of(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(words.data()), words.size() * 8));
    }
private:
    const Descriptions* d_;
};

// The image of a document whose root is the string "x": a document, no description.
std::vector<uint8_t> not_a_description() {
    auto d = WritCtr::make().value();
    d.set_root(Wire<std::string_view>::make(d.holder(), "x").value());
    auto w = image_of(d).value();
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(w.data()), reinterpret_cast<const uint8_t*>(w.data()) + w.size() * 8);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) { std::fprintf(stderr, "usage: %s STORE_IMAGE STORE_SHA256 DESCRIBE_IMAGE\n", argv[0]); return 2; }
    const auto store = read_file(argv[1]);
    const auto store_digest = unhex(argv[2]);
    const auto self = read_file(argv[3]);
    expect(!store.empty() && store_digest.size() == 32 && !self.empty(), "the images and the digest are read");

    std::printf("--- what a description describes\n");
    {
        auto names = described_interfaces(store);
        expect(names && *names == std::vector<std::string>{"idl_store.Store", "idl_store.Snapshot",
                                                           "idl_store.Container<idl_store.UsersCfg>"},
               "the store's description names its three interfaces, in its order");
        auto own = described_interfaces(self);
        expect(own && *own == std::vector<std::string>{std::string(describe_interface)},
               "Describe's own description names logos.idl.Describe");
        std::vector<uint8_t> garbage(64, 0xa5);
        auto g = described_interfaces(garbage);
        expect(!g && code_of(g.error()) == uint64_t(ErrCode::bad_image), "bytes that are no image: bad_image");
        auto nd = described_interfaces(not_a_description());
        expect(!nd && code_of(nd.error()) == uint64_t(ErrCode::bad_image), "a document that is no description: bad_image");
        std::vector<uint8_t> cut(store.begin(), store.begin() + store.size() / 2 / 8 * 8);
        auto c = described_interfaces(cut);
        expect(!c && code_of(c.error()) == uint64_t(ErrCode::bad_image), "a description cut in half: bad_image");
    }

    std::printf("--- serving\n");
    Descriptions d;
    expect(d.add("idl_store.Store", store).has_value(), "Store is served by the store's description");
    expect(d.add("idl_store.Snapshot", store).has_value(), "so is Snapshot");
    {
        auto r = d.add("idl_store.Nothing", store);
        expect(!r && code_of(r.error()) == uint64_t(ErrCode::bad_image), "a name the image does not describe is refused");
        auto n = d.add("x", not_a_description());
        expect(!n && code_of(n.error()) == uint64_t(ErrCode::bad_image), "an image that is no description is refused");
    }
    expect(d.add("idl_store.Store", store).has_value() && d.interfaces().size() == 2, "added again, a name is still one");

    std::printf("--- the generated client asks\n");
    Local ch(d);
    Describe describe(ch, ObjectId{});
    {
        auto names = describe.interfaces();
        expect(names && names->value().size() == 2 && names->value()[0] == "idl_store.Store" &&
                   names->value()[1] == "idl_store.Snapshot",
               "interfaces(): the names served, in the order added");
        auto img = describe.describe("idl_store.Snapshot");
        expect(img && img->value() && same(*img->value(), store), "describe(Snapshot): the image, byte for byte");
        auto dg = describe.digest("idl_store.Store");
        expect(dg && dg->value() && same(*dg->value(), store_digest), "digest(Store): sha256sum's number of the image");
        auto none = describe.describe("idl_store.Container<idl_store.UsersCfg>");
        expect(none && !none->value(), "describe() of an interface the image has but nobody serves: none");
        auto nd = describe.digest("nothing");
        expect(nd && !nd->value(), "digest() of a name not served: none");
    }

    std::printf("--- what is not Describe's\n");
    {
        auto cmd = WritCtr::make().value();
        auto m = cmd.make_root_tiny_map(1).value();
        m.set_schema_type_code(release_code);
        auto w = image_of(cmd).value();
        auto r = d.answer(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 8));
        expect(!r && code_of(r.error()) == uint64_t(ErrCode::no_command), "a Release sent to Describe: no_command");
        std::vector<uint8_t> odd(13, 0);
        auto o = d.answer(odd);
        expect(!o && code_of(o.error()) == uint64_t(ErrCode::bad_image), "a command that is no image: bad_image");
        auto empty = Descriptions{}.interfaces();
        expect(empty.empty(), "a server of nothing lists nothing");
    }

    std::printf(fails ? "writ_exerciser_idl_describe: %d FAILED\n" : "writ_exerciser_idl_describe: all passed\n", fails);
    return fails ? 1 : 0;
}
