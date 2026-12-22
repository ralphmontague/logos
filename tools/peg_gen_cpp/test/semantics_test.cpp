// peg_gen_cpp_semantics: run the parser generated from test/semantics.peg.
#include "sem_parser.hpp"
#include "cls_parser.hpp"
#include "sch_parser.hpp"

#include <logos/verification/assert.hpp>

#include <print>

using sem::SemParser;

int main() {
    {   // `+` over a group whose value is null
        SemParser p("a b a b c");
        LOGOS_ASSERT(!p.parse_plus_null().is_null(), "PEGEN-SEM-001", "(A B)+ C over null-valued iterations");
        SemParser q("c");
        LOGOS_ASSERT(q.parse_plus_null().is_null(), "PEGEN-SEM-001", "(A B)+ needs one iteration");
    }
    {   // a nullable rule's null value is a match
        SemParser p("a c");
        LOGOS_ASSERT(!p.parse_nullable_tail().is_null(), "PEGEN-SEM-002", "A tail C with tail absent");
        SemParser q("a b c");
        LOGOS_ASSERT(!q.parse_nullable_tail().is_null(), "PEGEN-SEM-002", "A tail C with tail present");
    }
    {   // a zero-width iteration ends the repetition
        SemParser p("a");
        LOGOS_ASSERT(!p.parse_zero_width().is_null(), "PEGEN-SEM-003", "(&A)* A terminates and matches");
    }
    {   // character-class tokens, in a grammar without IDENT
        namespace A = cls::cls_ast;
        auto kinds = [](std::string_view text) {
            cls::ClsParser p(text);
            auto doc = std::make_shared<logos::writ::WritCtr>(p.parse_group());
            std::string out;
            if (doc->is_null() || doc->root().is_null() || !p.at_eof()) return std::string("-");
            auto items = doc->root_object().get(uint8_t(A::ITEMS.code));
            for (uint64_t i = 0; items && i < items->size(); i++) {
                auto it = items->at(i);
                auto code = it->get(uint8_t(A::CODE.code))->as_i64().value_or(-1);
                out += code == A::HEXN.code ? "H:" : "T:";
                out += std::string(*it->get(uint8_t(A::VALUE.code))->as_str()) + ";";
            }
            return out;
        };
        LOGOS_ASSERT(kinds("<09afAF>") == "H:09afAF;", "PEGEN-SEM-004", "/[0-9a-fA-F]+/ takes the whole hex run");
        LOGOS_ASSERT(kinds("<ab zz>") == "H:ab;T: zz;", "PEGEN-SEM-004", "a hex run, then /[^<>]+/ up to '>'");
        LOGOS_ASSERT(kinds("<>") == "-", "PEGEN-SEM-005", "part+ needs one part");
    }
    {   // %schema mode's image as a %nodes reader sees it (test/schema.peg)
        auto span = [](uint64_t start, uint64_t len) { return int64_t(start << 23 | len); };
        const std::string_view text = R"([a: "q\n" b:])";
        sch::SchParser p(text);
        auto doc = std::make_shared<logos::writ::WritCtr>(p.parse_top());
        LOGOS_ASSERT(!doc->is_null() && p.at_eof(), "PEGEN-SEM-006", "a %schema parse of a list of pairs");
        auto list = doc->root_object();
        LOGOS_ASSERT(list.as_tiny_map().schema_type_code() == 0x0001'0000'0000'0002ull, "PEGEN-SEM-006", "List's code");
        // span: "i64" — %nodes' SRC_SPAN encoding, from the first token to the end of the last.
        LOGOS_ASSERT(list.get(uint8_t(1))->as_i64() == span(0, text.size()), "PEGEN-SEM-007", "List.span: the whole text");
        // WAny <- $...: the repetition's array.
        auto items = list.get(uint8_t(0));
        LOGOS_ASSERT(items && items->is_array() && items->size() == 2, "PEGEN-SEM-008", "List.items: the two pairs");
        auto a = *items->at(0), b = *items->at(1);
        LOGOS_ASSERT(a.as_tiny_map().schema_type_code() == 0x0001'0000'0000'0001ull, "PEGEN-SEM-006", "Pair's code");
        LOGOS_ASSERT(a.get(uint8_t(1))->as_str() == "a", "PEGEN-SEM-009", "Pair.name: the IDENT's text");
        // tok: the token as the lexer saw it — quotes and the escape kept.
        LOGOS_ASSERT(a.get(uint8_t(2))->as_str() == R"("q\n")", "PEGEN-SEM-009", "Pair.value: the STRING token, undecoded");
        LOGOS_ASSERT(a.get(uint8_t(3))->as_i64() == span(1, 8), "PEGEN-SEM-007", "Pair a's span: `a: \"q\\n\"`");
        // tok of an absent optional token: null, as %nodes writes it — not "".
        auto bv = b.get(uint8_t(2));
        LOGOS_ASSERT(!bv || bv->tagged().is_null(), "PEGEN-SEM-009", "Pair.value of `b:`: null");
        LOGOS_ASSERT(b.get(uint8_t(3))->as_i64() == span(10, 2), "PEGEN-SEM-007", "Pair b's span: `b:`");
        // An empty repetition is still an array, as in %nodes mode.
        sch::SchParser q("[]");
        auto edoc = std::make_shared<logos::writ::WritCtr>(q.parse_top());
        auto eitems = edoc->root_object().get(uint8_t(0));
        LOGOS_ASSERT(eitems && eitems->is_array() && eitems->size() == 0, "PEGEN-SEM-008", "List.items of `[]`: an empty array");
    }
    std::println("peg_gen_cpp_semantics: 19 checks OK");
    return 0;
}
