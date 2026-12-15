/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/test.hpp>
#include <turbo/plutus/uplc.hpp>

using namespace turbo;
using namespace turbo::plutus;
using namespace turbo::plutus::uplc;

suite plutus_uplc_suite = [] {
    "plutus::uplc"_test = [] {
        "generated names"_test = [] {
            plutus::allocator alloc {};
            const script s { alloc, uint8_vector { std::string_view { "(program 1.0.0 (lam j_1-0 j_1-0))" } } };
            expect_equal("(lam v0 v0)", fmt::format("{}", s.program()));
        };
        "generated names preserve nested bindings"_test = [] {
            plutus::allocator alloc {};
            const script s { alloc, uint8_vector { std::string_view { "(program 1.0.0 (lam outer (lam inner outer)))" } } };
            expect_equal("(lam v0 (lam v1 v0))", fmt::format("{}", s.program()));
        };
        "open term"_test = [] {
            plutus::allocator alloc {};
            const script s { alloc, uint8_vector { std::string_view { "(program 1.0.0 x)" } } };
            expect_equal("v0", fmt::format("{}", s.program()));
        };
        "legacy verifySignature alias"_test = [] {
            plutus::allocator alloc {};
            const script s { alloc, uint8_vector { std::string_view { "(program 1.0.0 (builtin verifySignature))" } },
                cardano::script_type::plutus_v3, 10 };
            expect_equal("(builtin verifyEd25519Signature)", fmt::format("{}", s.program()));
        };
        "DEL escape and literal backslash"_test = [] {
            plutus::allocator alloc {};
            const script s { alloc, uint8_vector { std::string_view { R"((program 1.0.0 (con string "[\DEL]\\DEL")))" } } };
            const str_type expected { alloc, std::string_view { "[\x7F]\\DEL" } };
            expect_equal(term { alloc, plutus::constant { alloc, expected } }, s.program());
        };
        "lexical boundaries and complete programs"_test = [] {
            for (const auto mode: { term_mode::generic, term_mode::optimized }) {
                plutus::allocator alloc {};
                const auto parse = [&](const std::string_view text) {
                    return script { alloc, uint8_vector { text }, cardano::script_type::plutus_v3, 11, mode };
                };
                const auto valid = parse("(program 1.0.0 -- identity\r(lam a_b'1-23 a_b'1-23)) -- end");
                expect(valid.program() == parse("(program 1.0.0 (lam x x))").program());
                expect(parse("(program 1.0.0 (con integer +7))").program() == parse("(program 1.0.0 (con integer 7))").program());
                for (const auto text: {
                        "(program +1.0.0 (con unit ()))",
                        "(program 1.-0.0 (con unit ()))",
                        "(program 1.0.+0 (con unit ()))",
                        "(program 1.0.0 (lam 1x 1x))",
                        "(program 1.0.0 (lam a-b a-b))",
                        "(program 1.0.0 (lam a- a-))",
                        "(program 1.0.0 (lam x y))",
                        "(program 1.0.0 (delay unbound))",
                        "(program 1.1.0 (constr +1))",
                        R"((program 1.0.0 (con string "\1114112")))",
                        "(program 1.0.0 (con unit ())) (error)" }) {
                    expect(throws([&] { parse(text); })) << text;
                }
            }
        };
        "surrogates in string constants become replacement characters"_test = [] {
            expect(nothrow([] {
                plutus::allocator alloc {};
                const str_type expected { alloc, std::string_view { "\xef\xbf\xbd\xef\xbf\xbd" } };
                for (const std::string_view text: {
                        R"((program 1.0.0 (con string "\55296\57343")))",
                        R"((program 1.0.0 (con string "\xD800\o157777")))" }) {
                    const script source { alloc, uint8_vector { text } };
                    expect_equal(term { alloc, plutus::constant { alloc, expected } }, source.program(), text);
                }
            }));
        };
    };
};
