// ADR 0064 I4: the C++ backend of `logos-idl` (D6.2). Its only input is the
// description document (D6.1, idl_describe.cpp), read through its image as any
// backend reads it; it writes one header over include/logos/idl/runtime.hpp:
//
//   - a type a name only stands for (`UsersCfg`, an interface's argument) is a
//     tag struct; a generic one a variadic template;
//   - every schema (each command, every schema a field, result or channel names)
//     is a view class over a tiny map of its code: `make(doc)`, `view(object)`
//     (its code and required fields, ADR 0065 W2), a getter and a setter per
//     field (a retired one has neither);
//   - every `schema enum` (a sum over schemas, ADR 0011) is a class holding one
//     of its variants' views: `enum class Kind` (each variant at its code),
//     `view(object)` (the document's code picks the variant), `kind()`, and an
//     exhaustive `visit(f)`: a handler missing for a variant is a compile error
//     naming it, as a Logos `match` would be;
//   - every interface is a client class: a method per command, which builds the
//     command document from its arguments and invokes it over a Channel; its
//     result is a Reply<R>, owning the reply document R reads.
//
// Template mapping (D6.2): a generic Logos type maps to a C++ template, an
// instance to the template at its mapped arguments: a generic schema or
// interface to a variadic primary and an explicit specialization per instance,
// the stdlib's wire generics by the table in `wire_type` (Option ->
// std::optional, Result -> std::expected, ...). A type the backend has no
// mapping for is an error naming it, never a guess.
#include "idl_cxx.hpp"

#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>

#include <cmath>
#include <cstdio>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace logos::compiler {

namespace {

using logos::writ::AnyVal;
using logos::writ::Object;
using logos::writ::TinyMapView;

// A type's display form (ADR 0060 key 2), parsed.
struct Ty {
    enum K { Prim, Path, Ref, Slice, Dyn, Unit, Other } k = Other;
    std::string name;          // Prim / Path / Dyn: the name; Other: the text
    std::vector<Ty> args;      // Path / Dyn: type arguments; Ref / Slice: the one pointee
};

const std::set<std::string>& prims() {
    static const std::set<std::string> s{"bool", "i8", "i16", "i24", "i32", "i56", "i64", "isize", "u8", "u16", "u24",
                                         "u32", "u56", "u64", "usize", "f32", "f64", "char"};
    return s;
}

struct Parser {
    std::string_view s;
    size_t i = 0;
    void ws() { while (i < s.size() && s[i] == ' ') ++i; }
    bool eat(std::string_view t) {
        ws();
        if (s.substr(i, t.size()) != t) return false;
        i += t.size();
        return true;
    }
    std::string ident() {
        ws();
        size_t b = i;
        while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_' || s[i] == '.')) ++i;
        return std::string(s.substr(b, i - b));
    }
    Ty type() {
        ws();
        const size_t start = i;
        Ty t;
        if (eat("()")) { t.k = Ty::Unit; return t; }
        if (eat("&")) {
            if (eat("'")) ident();                 // a lifetime: erased on the wire
            eat("mut ");
            ws();
            if (eat("[")) {
                Ty e = type();
                if (!eat("]")) return other(start);
                Ty sl; sl.k = Ty::Slice; sl.args.push_back(std::move(e));
                t.k = Ty::Ref; t.args.push_back(std::move(sl));
                return t;
            }
            t.k = Ty::Ref; t.args.push_back(type());
            return t;
        }
        if (eat("dyn ")) { t = path(); t.k = Ty::Dyn; return t; }
        if (i < s.size() && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_')) {
            t = path();
            if (t.args.empty() && prims().count(t.name)) t.k = Ty::Prim;
            return t;
        }
        return other(start);
    }
    Ty path() {
        Ty t; t.k = Ty::Path; t.name = ident();
        if (eat("<")) {
            do {
                ws();
                if (i < s.size() && s[i] == '\'') { ++i; ident(); continue; }   // a lifetime argument
                t.args.push_back(type());
            } while (eat(","));
            if (!eat(">")) t.k = Ty::Other;
        }
        return t;
    }
    Ty other(size_t start) {
        // Skip to the end of this argument, keeping its text for the diagnostic.
        int depth = 0;
        while (i < s.size()) {
            const char c = s[i];
            if ((c == ',' || c == '>') && depth == 0) break;
            if (c == '<' || c == '(' || c == '[' || c == '{') ++depth;
            if (c == '>' || c == ')' || c == ']' || c == '}') --depth;
            ++i;
        }
        Ty t; t.k = Ty::Other; t.name = std::string(s.substr(start, i - start));
        return t;
    }
};

Ty parse_type(std::string_view s) {
    Parser p{s};
    Ty t = p.type();
    p.ws();
    if (p.i != s.size()) { Ty o; o.k = Ty::Other; o.name = std::string(s); return o; }
    return t;
}

const std::set<std::string>& cxx_keywords() {
    static const std::set<std::string> k{
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch",
        "char", "class", "compl", "concept", "const", "consteval", "constexpr", "constinit", "const_cast",
        "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do", "double",
        "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto",
        "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr",
        "operator", "or", "or_eq", "private", "protected", "public", "register", "reinterpret_cast", "requires",
        "return", "short", "signed", "sizeof", "static", "static_assert", "static_cast", "struct", "switch",
        "template", "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
        // the generated classes' own members
        "make", "view", "id", "idl_code", "idl_required", "idl_map_", "idl_ch_", "idl_id_",
        // the borrowed twins' (`S::Ref`, `idl_borrow()`, `idl_own()`): a field named `own` keeps its name
        "Ref", "idl_borrow", "idl_own"};
    return k;
}

// A Logos identifier as a C++ one: a keyword or a generated member's name gets `_`.
std::string cxx_ident(std::string_view n) {
    std::string s(n);
    return cxx_keywords().count(s) ? s + "_" : s;
}

std::string ns_of(std::string_view path) {     // `a.b.Name` -> `a::b`
    const size_t dot = path.rfind('.');
    if (dot == std::string_view::npos) return {};
    std::string out;
    for (char c : path.substr(0, dot)) { if (c == '.') out += "::"; else out += c; }
    return out;
}
std::string base_of(std::string_view path) {   // `a.b.Name` -> `Name`
    const size_t dot = path.rfind('.');
    return std::string(dot == std::string_view::npos ? path : path.substr(dot + 1));
}

struct Gen {
    // Every nominal the description defines (schemas, interfaces), by path:
    // whether some instance of it is generic.
    std::map<std::string, bool> schema_paths, iface_paths, sum_paths;
    std::map<std::string, bool> tag_paths;        // a nominal named only as an argument
    std::set<std::string> schema_names;           // display names of the schemas the header defines
    std::string error;

    void fail(std::string m) { if (error.empty()) error = std::move(m); }

    std::string qualified(const Ty& t, bool tag) {   // a nominal as C++: `::a::b::Name<args>`
        std::string ns = ns_of(t.name);
        if (ns.empty()) fail(std::format("`{}` names no package", t.name));
        std::string s = "::" + (ns.empty() ? "" : ns + "::") + cxx_ident(base_of(t.name));
        if (!t.args.empty()) {
            s += "<";
            for (size_t k = 0; k < t.args.size(); ++k) s += (k ? ", " : "") + arg_type(t.args[k]);
            s += ">";
        }
        (void)tag;
        return s;
    }

    std::string prim(const std::string& n) {
        static const std::map<std::string, std::string> m{
            {"bool", "bool"}, {"i8", "int8_t"}, {"i16", "int16_t"}, {"i32", "int32_t"}, {"i64", "int64_t"},
            {"isize", "int64_t"}, {"u8", "uint8_t"}, {"u16", "uint16_t"}, {"u32", "uint32_t"}, {"u64", "uint64_t"},
            {"usize", "uint64_t"}, {"f32", "float"}, {"f64", "double"}};
        auto it = m.find(n);
        if (it == m.end()) { fail(std::format("`{}` has no C++ mapping (D6.2)", n)); return "void"; }
        return it->second;
    }

    // A type argument of a name (`Container<UsersCfg>`): a nominal the
    // description does not define is a tag.
    std::string arg_type(const Ty& t) {
        if (t.k == Ty::Prim) return prim(t.name);
        if (t.k == Ty::Path) {
            if (!schema_paths.count(t.name) && !iface_paths.count(t.name) && !sum_paths.count(t.name)) {
                auto [it, fresh] = tag_paths.emplace(t.name, !t.args.empty());
                if (!fresh && it->second != !t.args.empty())
                    fail(std::format("`{}` is named both with and without arguments", t.name));
            }
            return qualified(t, true);
        }
        if (t.k == Ty::Dyn) return qualified(t, true);
        if (t.k == Ty::Ref || t.k == Ty::Unit) return wire_type(t);
        fail(std::format("`{}` as a type argument has no C++ mapping (D6.2)", t.name));
        return "void";
    }

    // A value's type (a field, a result, a channel element).
    std::string wire_type(const Ty& t) {
        switch (t.k) {
            case Ty::Prim: return prim(t.name);
            case Ty::Unit: return "void";
            case Ty::Ref: {
                const Ty& p = t.args[0];
                if (p.k == Ty::Path && p.name == "str") return "std::string_view";
                if (p.k == Ty::Slice && p.args[0].k == Ty::Prim && p.args[0].name == "u8") return "std::span<const uint8_t>";
                fail("a reference other than `&str` or `&[u8]` has no wire form");
                return "void";
            }
            case Ty::Path: {
                auto one = [&](std::string_view tmpl) {
                    if (t.args.size() != 1) { fail(std::format("`{}` takes one argument", t.name)); return std::string("void"); }
                    return std::format("{}<{}>", tmpl, wire_type(t.args[0]));
                };
                if (t.name == "logos.lang.option.Option") return one("std::optional");
                if (t.name == "logos.lang.writ.wmap.WSeq") return one("::logos::idl::Seq");
                if (t.name == "logos.lang.writ.wmap.WDict") return one("::logos::idl::Dict");
                if (t.name == "logos.lang.result.Result") {
                    if (t.args.size() != 2) { fail("`Result` takes two arguments"); return "void"; }
                    return std::format("std::expected<{}, {}>", wire_type(t.args[0]), wire_type(t.args[1]));
                }
                if (t.name == "logos.lang.idl.Ref") {
                    if (t.args.size() != 1 || t.args[0].k != Ty::Dyn) { fail("`Ref` takes `dyn I`"); return "void"; }
                    return std::format("::logos::idl::Ref<{}>", qualified(t.args[0], false));
                }
                if (t.name == "logos.lang.writ.anyval.WAny" && t.args.empty()) return "::logos::writ::Object";
                // The owned string (I5b) is a string on the wire, as `&str`.
                if (t.name == "logos.mem.string.String" && t.args.empty()) return "std::string_view";
                if (schema_paths.count(t.name) || sum_paths.count(t.name)) return qualified(t, false);
                // A reference to another node of the document (`WRef<S>`, ADR 0011): on the
                // wire the node itself, read through the ref as its view.
                if (t.name == "logos.mem.writ.el_ir.WRef") {
                    if (t.args.size() != 1) { fail("`WRef` takes one argument"); return "void"; }
                    return wire_type(t.args[0]);
                }
                fail(std::format("`{}` has no C++ mapping: not a schema of this description nor a wire type "
                                 "the backend knows (D6.2)", t.name));
                return "void";
            }
            default:
                fail(std::format("`{}` has no C++ mapping (D6.2)", t.name));
                return "void";
        }
    }
};

std::string str_at(TinyMapView m, uint8_t k) { return std::string(logos::writ::as_string(m.get(k), m.holder()).view()); }
uint64_t u64_at(TinyMapView m, uint8_t k) { return Object(m.get(k), m.holder()).as_u64().value_or(0); }
logos::writ::ArrayView arr_at(TinyMapView m, uint8_t k) { return logos::writ::as_array(m.get(k), m.holder()); }
TinyMapView map_in(const logos::writ::ArrayView& a, uint64_t i) { return logos::writ::as_tinymap(a.get(i), a.holder()); }

// `doc`: the field's document in the description (key 6 holds a `#[default]`'s value).
struct Field { std::string name; uint64_t key = 0, presence = 0; std::string type; TinyMapView doc; };
struct Schema { std::string display; Ty ty; uint64_t code = 0; std::vector<Field> fields; };
struct Method { std::string name; Schema* cmd = nullptr; std::string ret; size_t n_in = 0, n_out = 0; };
struct Iface { std::string display; Ty ty; std::vector<Method> methods; };
struct Variant { std::string name, schema; uint64_t code = 0; };
struct Sum { std::string display; Ty ty; uint64_t category = 0; std::vector<Variant> variants; };

// A field's `#[default]` value (its document's key 6: i64, f64, bool or a
// string) as a C++ expression of `ct`; empty when the field has none.
std::string default_expr(TinyMapView f, const std::string& ct) {
    if (!f.has_key(6)) return {};
    const Object v(f.get(6), f.holder());
    if (auto b = v.as_bool()) return *b ? "true" : "false";
    if (auto i = v.as_i64()) return std::format("{}(INT64_C({}))", ct, *i);
    if (auto d = v.as_f64()) {   // a hexadecimal literal: the exact bits
        if (std::isnan(*d)) return std::format("{}(std::numeric_limits<double>::quiet_NaN())", ct);
        if (std::isinf(*d)) return std::format("{}({}std::numeric_limits<double>::infinity())", ct, *d < 0 ? "-" : "");
        return std::format("{}({}0x{:a})", ct, std::signbit(*d) ? "-" : "", std::fabs(*d));
    }
    const auto s = logos::writ::as_string(f.get(6), f.holder()).view();
    std::string lit = "std::string_view(\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') lit += std::format("\\{}", char(c));
        else if (c >= 0x20 && c < 0x7f) lit += char(c);
        else lit += std::format("\\{:03o}", c);
    }
    return lit + std::format("\", {})", s.size());
}

Schema read_schema(std::string display, TinyMapView doc) {
    Schema s;
    s.display = std::move(display);
    s.ty = parse_type(s.display);
    s.code = u64_at(doc, 0);
    auto fs = arr_at(doc, 1);
    for (uint64_t i = 0; i < fs.size(); ++i) {
        auto f = map_in(fs, i);
        s.fields.push_back({str_at(f, 0), u64_at(f, 1), u64_at(f, 2), str_at(f, 3), f});
    }
    return s;
}

}  // namespace

int emit_idl_cxx(const logos::writ::WritCtr& desc, const std::string& source, const std::string& out_path) {
    auto root = desc.root_object().as_tiny_map();
    if (root.is_null() || u64_at(root, 0) != 1) {
        std::fprintf(stderr, "logos-idl: --cxx: not a version-1 description document\n");
        return 1;
    }
    std::vector<Schema> schemas;   // commands first, in description order, then the named schemas
    std::vector<Iface> ifaces;
    std::vector<Sum> sums;
    {
        auto is = arr_at(root, 1);
        for (uint64_t i = 0; i < is.size(); ++i) {
            auto im = map_in(is, i);
            Iface f; f.display = str_at(im, 0); f.ty = parse_type(f.display);
            auto ms = arr_at(im, 1);
            for (uint64_t j = 0; j < ms.size(); ++j) {
                auto mm = map_in(ms, j);
                Method m; m.name = str_at(mm, 0); m.ret = str_at(mm, 5);
                m.n_in = arr_at(mm, 3).size(); m.n_out = arr_at(mm, 4).size();
                schemas.push_back(read_schema(str_at(mm, 1), logos::writ::as_tinymap(mm.get(2), mm.holder())));
                f.methods.push_back(std::move(m));
            }
            ifaces.push_back(std::move(f));
        }
        auto ss = arr_at(root, 2);
        for (uint64_t i = 0; i < ss.size(); ++i) {
            auto sm = map_in(ss, i);
            schemas.push_back(read_schema(str_at(sm, 0), logos::writ::as_tinymap(sm.get(1), sm.holder())));
        }
        if (root.has_key(3)) {
            auto us = arr_at(root, 3);
            for (uint64_t i = 0; i < us.size(); ++i) {
                auto um = map_in(us, i);
                Sum su; su.display = str_at(um, 0); su.ty = parse_type(su.display); su.category = u64_at(um, 1);
                auto vs = arr_at(um, 2);
                for (uint64_t j = 0; j < vs.size(); ++j) {
                    auto vm = map_in(vs, j);
                    su.variants.push_back({str_at(vm, 0), str_at(vm, 1), u64_at(vm, 2)});
                }
                sums.push_back(std::move(su));
            }
        }
        size_t c = 0;   // the commands' schemas, now that the vector no longer moves
        for (auto& f : ifaces) for (auto& m : f.methods) m.cmd = &schemas[c++];
    }
    Gen g;
    for (auto& s : schemas) {
        if (s.ty.k != Ty::Path) { g.fail(std::format("schema `{}`: not a nominal", s.display)); continue; }
        g.schema_paths[s.ty.name] |= !s.ty.args.empty();
        g.schema_names.insert(s.display);
    }
    for (auto& f : ifaces) {
        if (f.ty.k != Ty::Path) { g.fail(std::format("interface `{}`: not a nominal", f.display)); continue; }
        g.iface_paths[f.ty.name] |= !f.ty.args.empty();
    }
    for (auto& su : sums) {
        if (su.ty.k != Ty::Path) { g.fail(std::format("schema enum `{}`: not a nominal", su.display)); continue; }
        // A generic sum's instances would each be a specialization of one
        // primary; none needs one yet.
        if (!su.ty.args.empty()) { g.fail(std::format("schema enum `{}`: a generic one has no C++ mapping yet", su.display)); continue; }
        g.sum_paths[su.ty.name] = false;
        // The variant is the document's code: two variants of one code, or one
        // of none, could not be told apart.
        std::map<uint64_t, std::string> by_code;
        for (auto& v : su.variants) {
            if (v.code == 0) g.fail(std::format("schema enum `{}`: variant `{}` (`{}`) has no code", su.display, v.name, v.schema));
            auto [it, fresh] = by_code.emplace(v.code, v.name);
            if (!fresh) g.fail(std::format("schema enum `{}`: variants `{}` and `{}` share the code {:#x}: a document's "
                                           "code could not tell them apart", su.display, it->second, v.name, v.code));
            if (!g.schema_names.count(v.schema)) g.fail(std::format("schema enum `{}`: variant `{}` names `{}`, no schema "
                                                                    "of this description", su.display, v.name, v.schema));
        }
        if (su.variants.empty()) g.fail(std::format("schema enum `{}` has no variant", su.display));
    }
    for (auto& [p, gen] : g.schema_paths)
        if (g.iface_paths.count(p)) g.fail(std::format("`{}` is both a schema and an interface", p));
    for (auto& [p, gen] : g.sum_paths)
        if (g.schema_paths.count(p) || g.iface_paths.count(p)) g.fail(std::format("`{}` is a schema enum and also another nominal", p));

    // Each section's text, then the header in dependency order.
    std::string views, refviews, sumtext, sumrefs, clients, defs;
    std::map<std::string, std::string> decls;   // namespace -> forward declarations
    auto declare = [&](const std::string& path, bool generic, const char* kw, const std::string& spec) {
        std::string& d = decls[ns_of(path)];
        const std::string primary = generic ? std::format("    template <typename...> {} {};\n", kw, cxx_ident(base_of(path)))
                                            : std::format("    {} {};\n", kw, cxx_ident(base_of(path)));
        if (d.find(primary) == std::string::npos) d += primary;
        if (!spec.empty() && d.find(spec) == std::string::npos) d += spec;
    };
    // A class head: the plain name, or the explicit specialization of the primary.
    auto head = [&](const Ty& t, const char* kw) {
        const std::string name = cxx_ident(base_of(t.name));
        if (t.args.empty()) return std::format("{} {}", kw, name);
        std::string a;
        for (size_t k = 0; k < t.args.size(); ++k) a += (k ? ", " : "") + g.arg_type(t.args[k]);
        return std::format("template <> {} {}<{}>", kw, name, a);
    };

    // A class's name inside its namespace: `Name`, or `Name<args>` for a specialization.
    auto local = [&](const Ty& t) {
        std::string name = cxx_ident(base_of(t.name));
        if (t.args.empty()) return name;
        name += "<";
        for (size_t k = 0; k < t.args.size(); ++k) name += (k ? ", " : "") + g.arg_type(t.args[k]);
        return name + ">";
    };

    for (auto& s : schemas) {
        if (s.ty.k != Ty::Path) continue;
        const std::string q = g.qualified(s.ty, false);
        const bool generic = !s.ty.args.empty();
        declare(s.ty.name, g.schema_paths[s.ty.name], "struct", generic ? "    " + head(s.ty, "struct") + ";\n" : "");
        uint64_t required = 0, live = 0;
        std::string members, bodies, rmembers;
        for (auto& f : s.fields) {
            if (f.presence == 4) continue;   // retired: its key stays taken, nothing reads or writes it
            ++live;
            if (f.presence == 0) required |= 1ull << f.key;
            const std::string ct = g.wire_type(parse_type(f.type));
            const std::string fn = cxx_ident(f.name);
            members += std::format("    /// `{}: {}` (key {}{}).\n    {} {}() const noexcept;\n"
                                   "    ::logos::expected<void> set_{}(const {}& v) noexcept;\n",
                                   f.name, f.type, f.key, f.presence == 0 ? ", required" : f.presence == 2 ? ", absent: its default" : "", ct, fn, f.name, ct);
            // ADR 0065: an absent field with a `#[default]` reads as its default.
            const std::string dflt = default_expr(f.doc, ct);
            const std::string absent = dflt.empty() ? std::string()
                : std::format("    if (!idl_map_.has_key({})) return {};\n", f.key, dflt);
            bodies += std::format("inline auto {}::{}() const noexcept -> {} {{\n{}"
                                  "    return ::logos::idl::Wire<{}>::read(idl_map_.at({}), idl_map_.holder());\n}}\n",
                                  q, fn, ct, absent, ct, f.key);
            // The borrowed twin's getter: the same field, its child borrowed (WireRef).
            rmembers += std::format("    /// `{}: {}` (key {}), borrowed.\n    ::logos::idl::WireRef<{}>::type {}() const noexcept;\n",
                                    f.name, f.type, f.key, ct, fn);
            bodies += std::format("inline auto {}::Ref::{}() const noexcept -> ::logos::idl::WireRef<{}>::type {{\n{}"
                                  "    return ::logos::idl::WireRef<{}>::read(idl_map_.at({}), idl_map_.holder());\n}}\n",
                                  q, fn, ct, absent, ct, f.key);
            bodies += std::format("inline auto {}::set_{}(const {}& v) noexcept -> ::logos::expected<void> {{\n"
                                  "    return ::logos::idl::set_field<{}>(idl_map_, {}, v);\n}}\n",
                                  q, f.name, ct, ct, f.key);
        }
        const std::string ns = ns_of(s.ty.name);
        views += std::format("namespace {} {{\n/// The schema `{}`.\n{} {{\n"
                             "    static constexpr uint64_t idl_code = {:#x}ull;\n"
                             "    static constexpr uint64_t idl_required = {:#x}ull;\n"
                             "    ::logos::writ::TinyMapView idl_map_;\n"
                             "    /// A fresh document of this schema in `doc`, every field absent.\n"
                             "    static ::logos::expected<{}> make(::logos::writ::WritCtr& doc) noexcept;\n"
                             "    /// `o` read as this schema: none unless a tiny map of its code holding every required field.\n"
                             "    static std::optional<{}> view(const ::logos::writ::Object& o) noexcept;\n"
                             "    /// This view borrowed: no ref on the document, which must outlive it.\n"
                             "    struct Ref;\n"
                             "    Ref idl_borrow() const noexcept;\n"
                             "{}}};\n}}  // namespace {}\n\n",
                             ns, s.display, head(s.ty, "struct"), s.code, required, q, q, members, ns);
        refviews += std::format("namespace {} {{\n/// The schema `{}` borrowed (LOGOS_IDL_BORROWED_VIEWS): its getters, no ref on the\n"
                                "/// document (which must outlive the view); a child it reads is borrowed too.\n"
                                "struct {}::Ref {{\n"
                                "    static constexpr uint64_t idl_code = {:#x}ull;\n"
                                "    static constexpr uint64_t idl_required = {:#x}ull;\n"
                                "    ::logos::writ::TinyMapRef idl_map_;\n"
                                "    /// `o` read as this schema: none unless a tiny map of its code holding every required field.\n"
                                "    static std::optional<Ref> view(const ::logos::writ::Object& o) noexcept;\n"
                                "    /// Whether a document is viewed (a default-constructed one is the null ref).\n"
                                "    explicit operator bool() const noexcept {{ return !idl_map_.is_null(); }}\n"
                                "    /// The viewed node's identity: its address in the document (null for the null ref).\n"
                                "    const void* id() const noexcept {{ return idl_map_.ptr(); }}\n"
                                "    /// The same node.\n"
                                "    friend bool operator==(const Ref& a, const Ref& b) noexcept {{ return a.id() == b.id(); }}\n"
                                "    /// The owning view (a ref on the document).\n"
                                "    {} idl_own() const noexcept;\n"
                                "{}}};\n}}  // namespace {}\n\n",
                                ns, s.display, local(s.ty), s.code, required, q, rmembers, ns);
        defs += std::format("inline auto {}::make(::logos::writ::WritCtr& doc) noexcept -> ::logos::expected<{}> {{\n"
                            "    LOGOS_TRY(auto m, doc.make_tiny_map_view({}));\n"
                            "    m.set_schema_type_code(idl_code);\n"
                            "    return {}{{std::move(m)}};\n}}\n"
                            "inline auto {}::view(const ::logos::writ::Object& o) noexcept -> std::optional<{}> {{\n"
                            "    auto m = o.try_tiny_map();\n"
                            "    if (!m || m->schema_type_code() != idl_code || (m->bitmap() & idl_required) != idl_required) return std::nullopt;\n"
                            "    return {}{{*m}};\n}}\n"
                            "inline auto {}::idl_borrow() const noexcept -> {}::Ref {{ return {}::Ref{{idl_map_.borrow()}}; }}\n"
                            "inline auto {}::Ref::idl_own() const noexcept -> {} {{ return {}{{idl_map_.own()}}; }}\n"
                            "inline auto {}::Ref::view(const ::logos::writ::Object& o) noexcept -> std::optional<{}::Ref> {{\n"
                            "    if (!o.is_tiny_map()) return std::nullopt;\n"
                            "    auto m = o.as_tiny_map_ref();\n"
                            "    if (m.schema_type_code() != idl_code || (m.bitmap() & idl_required) != idl_required) return std::nullopt;\n"
                            "    return {}::Ref{{m}};\n}}\n{}",
                            q, q, live == 0 ? 1 : live, q, q, q, q, q, q, q, q, q, q, q, q, q, bodies);
    }

    for (auto& su : sums) {
        if (su.ty.k != Ty::Path || !su.ty.args.empty()) continue;
        const std::string q = g.qualified(su.ty, false);
        const std::string name = cxx_ident(base_of(su.ty.name));
        declare(su.ty.name, false, "struct", "");
        std::string kinds, alts, ctors, checks, cases, kind_cases, map_cases, read_cases, view_cases;
        std::string ralts, rctors, rchecks, rread_cases, rview_cases, borrow_cases, own_cases;
        for (size_t k = 0; k < su.variants.size(); ++k) {
            const Variant& v = su.variants[k];
            const std::string vq = g.wire_type(parse_type(v.schema));
            const std::string vn = cxx_ident(v.name);
            const size_t ix = k + 1;   // 0 is std::monostate: no variant
            kinds += std::format("{}        {} = {:#x}ull,   ///< `{}({})`\n", "", vn, v.code, v.name, v.schema);
            alts += ", " + vq;
            ctors += std::format("    {}({} v) noexcept : idl_v_(std::in_place_index<{}>, std::move(v)) {{}}\n", name, vq, ix);
            checks += std::format("        static_assert(std::is_invocable_v<F&, const {}&>, \"{}::visit: no handler for "
                                  "the variant `{}` ({})\");\n", vq, name, v.name, v.schema);
            cases += std::format("        case {}: return f(*std::get_if<{}>(&idl_v_));\n", ix, ix);
            kind_cases += std::format("        case {}: return Kind::{};\n", ix, vn);
            map_cases += std::format("        case {}: return std::get_if<{}>(&idl_v_)->idl_map_;\n", ix, ix);
            read_cases += std::format("        case {:#x}ull: return {}{{{}{{m}}}};\n", v.code, q, vq);
            view_cases += std::format("        case {:#x}ull: if (auto v = {}::view(o)) return {}{{std::move(*v)}}; return std::nullopt;\n",
                                      v.code, vq, q);
            ralts += ", " + vq + "::Ref";
            rctors += std::format("    Ref({}::Ref v) noexcept : idl_v_(std::in_place_index<{}>, v) {{}}\n", vq, ix);
            rchecks += std::format("        static_assert(std::is_invocable_v<F&, const {}::Ref&>, \"{}::Ref::visit: no handler for "
                                   "the variant `{}` ({})\");\n", vq, name, v.name, v.schema);
            rread_cases += std::format("        case {:#x}ull: return {}::Ref{{{}::Ref{{m}}}};\n", v.code, q, vq);
            rview_cases += std::format("        case {:#x}ull: if (auto v = {}::Ref::view(o)) return {}::Ref{{*v}}; return std::nullopt;\n",
                                       v.code, vq, q);
            borrow_cases += std::format("        case {}: return {}::Ref{{std::get_if<{}>(&idl_v_)->idl_borrow()}};\n", ix, q, ix);
            own_cases += std::format("        case {}: return {}{{std::get_if<{}>(&idl_v_)->idl_own()}};\n", ix, q, ix);
        }
        const std::string ns = ns_of(su.ty.name);
        sumtext += std::format(
            "namespace {} {{\n/// The schema enum `{}`: one of its variants' documents, told by the document's code.\n"
            "struct {} {{\n"
            "    static constexpr uint64_t idl_category = {:#x}ull;\n"
            "    /// The variants, each at its schema's code.\n"
            "    enum class Kind : uint64_t {{\n{}    }};\n"
            "    std::variant<std::monostate{}> idl_v_;\n"
            "    /// No variant: what a document of none of the variants' codes reads as.\n"
            "    {}() noexcept = default;\n{}"
            "    /// Whether a variant is held.\n"
            "    explicit operator bool() const noexcept {{ return idl_v_.index() != 0; }}\n"
            "    /// The variant held; none when none is.\n"
            "    std::optional<Kind> kind() const noexcept;\n"
            "    /// The variant held, if it is `T`: a pointer into this sum, so not on a temporary one.\n"
            "    template <typename T> const T* get_if() const& noexcept {{ return std::get_if<T>(&idl_v_); }}\n"
            "    template <typename T> const T* get_if() const&& = delete;  // get_if points into the sum: keep the sum in a variable\n"
            "    /// The held variant's document (null when none is).\n"
            "    ::logos::writ::TinyMapView idl_map() const noexcept;\n"
            "    /// `o` read as the variant its code names, by that schema's `view`; none otherwise.\n"
            "    static std::optional<{}> view(const ::logos::writ::Object& o) noexcept;\n"
            "    /// `m` as the variant its code names (as a field reads it); no variant otherwise.\n"
            "    static {} idl_read(const ::logos::writ::TinyMapView& m) noexcept;\n"
            "    /// `f` called with the variant held: it must take each one (exhaustive, as a\n"
            "    /// Logos `match`). Holding none is a precondition violation (aborts).\n"
            "    template <typename F> decltype(auto) visit(F&& f) const {{\n{}"
            "        switch (idl_v_.index()) {{\n{}        default: ::logos::idl::detail::empty_visit();\n        }}\n"
            "    }}\n"
            "    /// This sum borrowed: no ref on the document, which must outlive it.\n"
            "    struct Ref;\n"
            "    Ref idl_borrow() const noexcept;\n"
            "}};\n}}  // namespace {}\n\n",
            ns, su.display, name, su.category, kinds, alts, name, ctors, q, q, checks, cases, ns);
        sumrefs += std::format(
            "namespace {} {{\n/// The schema enum `{}` borrowed (LOGOS_IDL_BORROWED_VIEWS): one of its variants' borrowed\n"
            "/// views, no ref on the document (which must outlive it).\n"
            "struct {}::Ref {{\n"
            "    static constexpr uint64_t idl_category = {:#x}ull;\n"
            "    std::variant<std::monostate{}> idl_v_;\n"
            "    /// No variant.\n"
            "    Ref() noexcept = default;\n{}"
            "    /// Whether a variant is held.\n"
            "    explicit operator bool() const noexcept {{ return idl_v_.index() != 0; }}\n"
            "    /// The variant held; none when none is.\n"
            "    std::optional<Kind> kind() const noexcept;\n"
            "    /// The variant held, if it is `T` (a variant's `::Ref`): a pointer into this sum, so not\n"
            "    /// on a temporary one.\n"
            "    template <typename T> const T* get_if() const& noexcept {{ return std::get_if<T>(&idl_v_); }}\n"
            "    template <typename T> const T* get_if() const&& = delete;  // get_if points into the sum: keep the sum in a variable\n"
            "    /// The held variant's document (null when none is).\n"
            "    ::logos::writ::TinyMapRef idl_map() const noexcept;\n"
            "    /// The held node's identity: its address in the document (null when none is held).\n"
            "    const void* id() const noexcept {{ return idl_map().ptr(); }}\n"
            "    /// The same node.\n"
            "    friend bool operator==(const Ref& a, const Ref& b) noexcept {{ return a.id() == b.id(); }}\n"
            "    /// `o` read as the variant its code names, borrowed; none otherwise.\n"
            "    static std::optional<Ref> view(const ::logos::writ::Object& o) noexcept;\n"
            "    /// `m` as the variant its code names; no variant otherwise.\n"
            "    static Ref idl_read(const ::logos::writ::TinyMapRef& m) noexcept;\n"
            "    /// The owning sum (a ref on the document).\n"
            "    {} idl_own() const noexcept;\n"
            "    /// `f` called with the variant held, as the owning sum's `visit`, over the borrowed views.\n"
            "    template <typename F> decltype(auto) visit(F&& f) const {{\n{}"
            "        switch (idl_v_.index()) {{\n{}        default: ::logos::idl::detail::empty_visit();\n        }}\n"
            "    }}\n"
            "}};\n}}  // namespace {}\n\n",
            ns, su.display, name, su.category, ralts, rctors, q, rchecks, cases, ns);
        defs += std::format("inline auto {0}::kind() const noexcept -> std::optional<Kind> {{\n"
                            "    switch (idl_v_.index()) {{\n{1}        default: return std::nullopt;\n    }}\n}}\n"
                            "inline auto {0}::idl_map() const noexcept -> ::logos::writ::TinyMapView {{\n"
                            "    switch (idl_v_.index()) {{\n{2}        default: return {{}};\n    }}\n}}\n"
                            "inline auto {0}::idl_read(const ::logos::writ::TinyMapView& m) noexcept -> {0} {{\n"
                            "    if (m.is_null()) return {0}{{}};\n"
                            "    switch (m.schema_type_code()) {{\n{3}        default: return {0}{{}};\n    }}\n}}\n"
                            "inline auto {0}::view(const ::logos::writ::Object& o) noexcept -> std::optional<{0}> {{\n"
                            "    auto m = o.try_tiny_map();\n"
                            "    if (!m) return std::nullopt;\n"
                            "    switch (m->schema_type_code()) {{\n{4}        default: return std::nullopt;\n    }}\n}}\n"
                            "inline auto {0}::idl_borrow() const noexcept -> {0}::Ref {{\n"
                            "    switch (idl_v_.index()) {{\n{5}        default: return {0}::Ref{{}};\n    }}\n}}\n"
                            "inline auto {0}::Ref::idl_own() const noexcept -> {0} {{\n"
                            "    switch (idl_v_.index()) {{\n{6}        default: return {0}{{}};\n    }}\n}}\n"
                            "inline auto {0}::Ref::kind() const noexcept -> std::optional<Kind> {{\n"
                            "    switch (idl_v_.index()) {{\n{1}        default: return std::nullopt;\n    }}\n}}\n"
                            "inline auto {0}::Ref::idl_map() const noexcept -> ::logos::writ::TinyMapRef {{\n"
                            "    switch (idl_v_.index()) {{\n{2}        default: return {{}};\n    }}\n}}\n"
                            "inline auto {0}::Ref::idl_read(const ::logos::writ::TinyMapRef& m) noexcept -> {0}::Ref {{\n"
                            "    if (m.is_null()) return {0}::Ref{{}};\n"
                            "    switch (m.schema_type_code()) {{\n{7}        default: return {0}::Ref{{}};\n    }}\n}}\n"
                            "inline auto {0}::Ref::view(const ::logos::writ::Object& o) noexcept -> std::optional<{0}::Ref> {{\n"
                            "    if (!o.is_tiny_map()) return std::nullopt;\n"
                            "    switch (o.as_tiny_map_ref().schema_type_code()) {{\n{8}        default: return std::nullopt;\n    }}\n}}\n",
                            q, kind_cases, map_cases, read_cases, view_cases, borrow_cases, own_cases, rread_cases, rview_cases);
    }

    for (auto& f : ifaces) {
        if (f.ty.k != Ty::Path) continue;
        const std::string q = g.qualified(f.ty, false);
        const bool generic = !f.ty.args.empty();
        declare(f.ty.name, g.iface_paths[f.ty.name], "class", generic ? "    " + head(f.ty, "class") + ";\n" : "");
        std::string members, pmembers;
        for (auto& m : f.methods) {
            const Schema& c = *m.cmd;
            const Ty rt = parse_type(m.ret);
            const std::string r = g.wire_type(rt);
            std::string params, sets, pparams, psets;
            for (auto& fl : c.fields) {
                if (fl.presence == 4) continue;
                const std::string ct = g.wire_type(parse_type(fl.type));
                params += std::format("{}const {}& {}", params.empty() ? "" : ", ", ct, cxx_ident(fl.name));
                sets += std::format("    LOGOS_TRY_VOID(idl_c.set_{}({}));\n", fl.name, cxx_ident(fl.name));
                // ADR 0064 I7: a pipelined argument is its value, or an earlier step's result.
                pparams += std::format("{}const ::logos::idl::Arg<{}>& {}", pparams.empty() ? "" : ", ", ct, cxx_ident(fl.name));
                psets += std::format("    if ({0}.step()) {{ idl_pr.emplace_back(uint8_t({1}), *{0}.step()); }}\n"
                                     "    else {{ LOGOS_TRY_VOID(idl_c.set_{2}(*{0}.value())); }}\n",
                                     cxx_ident(fl.name), fl.key, fl.name);
            }
            const std::string pret = std::format("::logos::expected<::logos::idl::Promise<{}>>", r);
            pmembers += std::format("        /// `{}` as a step of the pipeline.\n        {} {}({}) noexcept;\n",
                                    m.name, pret, cxx_ident(m.name), pparams);
            defs += std::format("inline auto {}::Pipe::{}({}) noexcept -> {} {{\n"
                                "    LOGOS_TRY(auto idl_c, {}::make(idl_p_->doc()));\n"
                                "    std::vector<std::pair<uint8_t, uint64_t>> idl_pr;\n{}"
                                "    LOGOS_TRY(auto idl_s, idl_p_->add(idl_t_, idl_c.idl_map_, idl_pr));\n"
                                "    return ::logos::idl::Promise<{}>{{idl_s}};\n}}\n",
                                q, cxx_ident(m.name), pparams, pret, g.qualified(c.ty, false), psets, r);
            const std::string ret = std::format("::logos::expected<::logos::idl::Reply<{}>>", r);
            members += std::format("    /// `{}`: the command `{}`{}.\n    {} {}({}) noexcept;\n", m.name, c.display,
                                   m.n_in + m.n_out ? std::format(" ({} input, {} output channel(s), carried by the "
                                                                  "session, not here)", m.n_in, m.n_out) : "",
                                   ret, cxx_ident(m.name), params);
            defs += std::format("inline auto {}::{}({}) noexcept -> {} {{\n"
                                "    LOGOS_TRY(auto idl_doc, ::logos::writ::WritCtr::make(1024));\n"
                                "    LOGOS_TRY(auto idl_c, {}::make(idl_doc));\n{}"
                                "    idl_doc.set_root(idl_c.idl_map_.to_anyval());\n"
                                "    return ::logos::idl::invoke<{}>(*idl_ch_, idl_id_, idl_doc);\n}}\n",
                                q, cxx_ident(m.name), params, ret, g.qualified(c.ty, false), sets, r);
        }
        const std::string ns = ns_of(f.ty.name);
        const std::string name = cxx_ident(base_of(f.ty.name));
        clients += std::format("namespace {} {{\n/// A client of an object implementing `{}`.\n{} {{\npublic:\n"
                               "    {}(::logos::idl::Channel& ch, const ::logos::idl::ObjectId& id) noexcept : idl_ch_(&ch), idl_id_(id) {{}}\n"
                               "    {}(::logos::idl::Channel& ch, const ::logos::idl::Ref<{}>& r) noexcept : idl_ch_(&ch), idl_id_(r.id) {{}}\n"
                               "    const ::logos::idl::ObjectId& id() const noexcept {{ return idl_id_; }}\n"
                               "{}"
                               "    /// The same methods as steps of a pipeline (ADR 0064 I7): each appends its\n"
                               "    /// command and answers the step's Promise.\n"
                               "    class Pipe {{\n    public:\n"
                               "        Pipe(::logos::idl::Pipeline& p, const ::logos::idl::ObjectId& id) noexcept : idl_p_(&p), idl_t_(id) {{}}\n"
                               "        Pipe(::logos::idl::Pipeline& p, ::logos::idl::Promise<::logos::idl::Ref<{}>> r) noexcept : idl_p_(&p), idl_t_(r.step) {{}}\n"
                               "{}    private:\n        ::logos::idl::Pipeline* idl_p_;\n        ::logos::idl::Target idl_t_;\n    }};\n"
                               "private:\n    ::logos::idl::Channel* idl_ch_;\n    ::logos::idl::ObjectId idl_id_;\n}};\n"
                               "}}  // namespace {}\n\n",
                               ns, f.display, head(f.ty, "class"), name, name, q, members, q, pmembers, ns);
    }
    // Tags last: every argument has been mapped (arg_type records them).
    for (auto& [p, generic] : g.tag_paths) {
        std::string& d = decls[ns_of(p)];
        d = (generic ? std::format("    template <typename...> struct {} {{}};\n", cxx_ident(base_of(p)))
                     : std::format("    struct {} {{}};\n", cxx_ident(base_of(p)))) + d;
    }
    if (!g.error.empty()) {
        std::fprintf(stderr, "logos-idl: --cxx: %s\n", g.error.c_str());
        return 1;
    }
    std::string out = std::format(
        "// Generated by logos-idl --cxx from {} (ADR 0064 I4). Do not edit.\n"
        "#pragma once\n#include <logos/idl/runtime.hpp>\n\n", source);
    for (auto& [ns, d] : decls) out += std::format("namespace {} {{\n{}}}  // namespace {}\n\n", ns, d, ns);
    // The borrowed twins after every owning class: a getter's `WireRef<T>::type` selects on T's
    // concept (SchemaView / SumView), which an incomplete T would fail.
    out += views + sumtext + refviews + sumrefs + clients + defs;
    if (out_path.empty()) { std::fputs(out.c_str(), stdout); return 0; }
    std::FILE* fp = std::fopen(out_path.c_str(), "wb");
    if (!fp) { std::fprintf(stderr, "logos-idl: --cxx: cannot write %s\n", out_path.c_str()); return 1; }
    const bool ok = std::fwrite(out.data(), 1, out.size(), fp) == out.size();
    return std::fclose(fp) == 0 && ok ? 0 : 1;
}

}  // namespace logos::compiler
