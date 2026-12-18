/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/file.hpp>
#include <turbo/common/test.hpp>
#include <turbo/plutus/conformance-data.hpp>
#include <turbo/plutus/costs-config.hpp>
#include <turbo/plutus/flat-encoder.hpp>
#include <turbo/plutus/flat.hpp>
#include <turbo/plutus/machine.hpp>
#include <turbo/plutus/uplc.hpp>

using namespace turbo;
using namespace turbo::plutus;

namespace {
    static constexpr uint64_t conformance_protocol_major = machine::builtin_case_protocol_major;

    const costs::runtime_model &conformance_cost_model()
    {
        // The upstream corpus is generated with Plutus' testing defaults, not
        // with the node configuration's currently active ledger parameters.
        static const auto models = costs::ingest({});
        return models.for_script(cardano::script_type::plutus_v3, builtin_semantics::e);
    }

    cardano::ex_units parse_budget(const std::string &path)
    {
        cardano::ex_units budget {};
        const std::string text { file::read(path).str() };
        if (!text.starts_with("({cpu: ")) [[unlikely]]
            throw error{"unsupported budget format: {}", text};
        const auto eol_pos = text.find('\n');
        if (eol_pos == std::string::npos) [[unlikely]]
            throw error{"unsupported budget format: {}", text};
        budget.steps = std::stoull(text.substr(7, eol_pos - 7));
        const auto line2 = text.substr(eol_pos + 1);
        if (!line2.starts_with("| mem: ")) [[unlikely]]
            throw error{"unsupported budget format: {}", text};
        const auto rbr_pos = line2.find('}');
        if (rbr_pos == std::string::npos) [[unlikely]]
            throw error{"unsupported budget format: {}", text};
        budget.mem = std::stoull(line2.substr(7, rbr_pos - 7));
        return budget;
    }

    machine::result run_script(plutus::allocator &alloc, const std::string &path, const optional_budget &budget={})
    {
        const uplc::script s { alloc, file::read(path) };
        machine m { alloc, conformance_cost_model(), cardano::script_type::plutus_v3, budget,
            conformance_protocol_major, s.version() };
        return m.evaluate(s.program());
    }

    std::string eval_uplc(const std::string_view src, const uint64_t protocol_major)
    {
        plutus::allocator alloc {};
        const uplc::script s { alloc, uint8_vector { src } };
        machine m { alloc, cardano::script_type::plutus_v3, {}, protocol_major, s.version() };
        return fmt::format("{}", m.evaluate(s.program()).expr);
    }

    std::string eval_profile(const std::string_view src, const cardano::script_type typ,
            const uint64_t protocol_major)
    {
        plutus::allocator alloc {};
        const uplc::script s { alloc, uint8_vector { src }, typ, protocol_major };
        machine m { alloc, typ, {}, protocol_major, s.version() };
        return fmt::format("{}", m.evaluate(s.program()).expr);
    }

    void check_upstream_costs(const std::filesystem::path &dir)
    {
        for (const auto &path: file::files_with_ext(dir.string(), ".uplc")) {
            auto expected = file::read(path + ".expected");
            if (expected.str() == "evaluation failure")
                continue;
            plutus::allocator alloc {};
            const uplc::script reference { alloc, std::move(expected) };
            const auto [expr, cost] = run_script(alloc, path);
            expect_equal(reference.program(), expr, path);
            expect_equal(parse_budget(path + ".budget.expected"), cost, path);
        }
    }
}

suite plutus_machine_suite = [] {
    using plutus::allocator;
    using boost::ext::ut::v2_1_0::nothrow;
    "plutus::machine"_test = [] {
        "UPLC and Flat application modes preserve evaluation and costing"_test = [] {
            constexpr auto typ = cardano::script_type::plutus_v3;
            const auto check = [&](const std::string_view text, const bool fuse_head) {
                allocator alloc {};
                const uplc::script source { alloc, uint8_vector { text }, typ, 11, term_mode::generic };
                const auto bytes = flat::encode(source.version(), source.program());
                machine baseline { alloc, typ, {}, 11, source.version() };
                const auto reference = baseline.evaluate(source.program());
                for (const auto mode: { term_mode::generic, term_mode::optimized }) {
                    const uplc::script uplc_input { alloc, uint8_vector { text }, typ, 11, mode };
                    const flat::script flat_input { alloc, bytes, typ, 11, false, mode };
                    for (const auto &expr: { uplc_input.program(), flat_input.program() }) {
                        expect_equal(source.program(), expr, text);
                        expect_equal(bytes, flat::encode(source.version(), expr), text);
                        const auto fused = expr.visit([](const auto &v) {
                            return std::is_same_v<std::decay_t<decltype(v)>, t_builtin_spine>;
                        });
                        expect_equal(fuse_head && mode == term_mode::optimized, fused, text);
                        machine exact { alloc, typ, reference.cost, 11, source.version() };
                        expect(exact.evaluate(expr) == reference) << text;
                        const auto validate = [&](const cardano::ex_units &budget) {
                            return machine::evaluate_no_res(alloc, costs::defaults(), typ, budget, 11, source.version(), expr);
                        };
                        expect(validate(reference.cost) == reference.cost) << text;
                        const auto [mem, steps] = reference.cost;
                        for (const auto budget: { cardano::ex_units { mem, steps - 1 }, cardano::ex_units { mem - 1, steps } }) {
                            machine insufficient { alloc, typ, budget, 11, source.version() };
                            expect(throws<budget_exceeded>([&] { insufficient.evaluate(expr); })) << text << budget.mem << budget.steps;
                            expect(throws<budget_exceeded>([&] { validate(budget); })) << text << budget.mem << budget.steps;
                        }
                    }
                }
            };
            check("(program 1.0.0 [(builtin addInteger) (con integer 1)])", true);
            check("(program 1.0.0 [[(builtin addInteger) (con integer 1)] (con integer 2)])", true);
            check("(program 1.0.0 [(builtin addInteger) (con integer 1) (con integer 2)])", true);
            check("(program 1.0.0 [(force (builtin chooseUnit)) (con unit ()) (con integer 1)])", true);
            check("(program 1.0.0 [(force (force (builtin fstPair))) (con (pair integer unit) (1, ()))])", true);
            check("(program 1.0.0 [[(force (builtin ifThenElse)) (con bool True) (lam x x) (lam y y)] (con integer 1)])", false);
            check("(program 1.0.0 [(force (delay (builtin addInteger))) (con integer 1) (con integer 2)])", false);
            check("(program 1.0.0 [(lam x (delay [(builtin addInteger) x (con integer 1)])) (con integer 2)])", false);

            std::string batch = "(program 1.1.0 (constr 0 (con unit ()) (con unit ()) (con unit ())";
            for (size_t i = 0; i < 40; ++i)
                batch += " [(builtin addInteger) (con integer 1) (con integer 2)]";
            check(batch + "))", false);
        };
        "wrong builtin force counts retain ordinary applications"_test = [] {
            for (const std::string_view text: {
                    "(program 1.0.0 [(builtin ifThenElse) (con bool True)])",
                    "(program 1.0.0 [(force (builtin addInteger)) (con integer 1)])" }) {
                allocator alloc {};
                const uplc::script source { alloc, uint8_vector { text }, term_mode::optimized };
                const auto bytes = flat::encode(source.version(), source.program());
                const flat::script decoded { alloc, bytes, false };
                for (const auto &expr: { source.program(), decoded.program() }) {
                    expect(expr.visit([](const auto &v) {
                        return std::is_same_v<std::decay_t<decltype(v)>, plutus::apply>;
                    }));
                    machine m { alloc, cardano::script_type::plutus_v3 };
                    expect(throws([&] { m.evaluate(expr); }));
                }
            }
        };
        "discharge updates variable indices"_test = [] {
            const std::string_view uplc { "(program 1.0.0 [(lam v0 (lam v1 v1)) (con bool True)])" };
            allocator alloc {};
            uplc::script s { alloc, uint8_vector { uplc } };
            machine m { alloc, cardano::script_type::plutus_v3 };
            const auto [res, cost] = m.evaluate(s.program());
            const std::string exp { "(lam v0 v0)" };
            const auto act = fmt::format("{}", res);
            expect_equal(exp, act);
        };
        "discharge substitutes a captured outer binding"_test = [] {
            const std::string_view uplc { "(program 1.0.0 [(lam v0 (lam v1 v0)) (con bool True)])" };
            allocator alloc {};
            uplc::script s { alloc, uint8_vector { uplc } };
            machine m { alloc, cardano::script_type::plutus_v3 };
            const auto [res, cost] = m.evaluate(s.program());
            const std::string exp { "(lam v0 (con bool True))" };
            const auto act = fmt::format("{}", res);
            expect_equal(exp, act);
        };
        "budget"_test = [] {
            allocator alloc {};
            const auto factorial = (conformance_data_dir() / "example/factorial/factorial.uplc").string();
            expect(throws<budget_exceeded>([&] { run_script(alloc, factorial, cardano::ex_units { 50026, 9352173 }); }));
            expect(throws<budget_exceeded>([&] { run_script(alloc, factorial, cardano::ex_units { 50025, 9352174 }); }));
            expect(nothrow([&] { run_script(alloc, factorial, cardano::ex_units { 50026, 9352174 }); }));
        };
        "batched fixed-step accounting"_test = [] {
            allocator alloc {};
            auto model = costs::defaults().for_script(cardano::script_type::plutus_v3, builtin_semantics::e);
            model.startup_op = { 1, 2 };
            model.force_op = { 3, 5 };
            model.delay_op = { 7, 11 };
            model.constant_op = { 13, 17 };

            term expr { alloc, plutus::constant { alloc, std::monostate {} } };
            // 101 force/delay pairs plus the constant cross the 200-step checkpoint
            // and leave three steps to be charged at normal evaluation completion.
            for (size_t i = 0; i < 101; ++i) {
                auto delayed = term { alloc, t_delay { std::move(expr) } };
                expr = term { alloc, force { std::move(delayed) } };
            }

            machine unbudgeted { alloc, model, cardano::script_type::plutus_v3, {},
                conformance_protocol_major };
            const auto [res, cost] = unbudgeted.evaluate(expr);
            expect_equal(cardano::ex_units { 1024, 1635 }, cost);

            machine exact { alloc, model, cardano::script_type::plutus_v3,
                cardano::ex_units { 1024, 1635 }, conformance_protocol_major };
            expect(nothrow([&] { exact.evaluate(expr); }));

            machine low_cpu { alloc, model, cardano::script_type::plutus_v3,
                cardano::ex_units { 1024, 1634 }, conformance_protocol_major };
            expect(throws([&] { low_cpu.evaluate(expr); }));

            machine low_mem { alloc, model, cardano::script_type::plutus_v3,
                cardano::ex_units { 1023, 1635 }, conformance_protocol_major };
            expect(throws([&] { low_mem.evaluate(expr); }));
        };
        "pre-protocol 11 case"_test = [] {
            const std::initializer_list<std::string_view> builtin_cases {
                "(program 1.1.0 (case (con unit ()) (con integer 10)))",
                "(program 1.1.0 (case (con bool False) (con integer 10)))",
                "(program 1.1.0 (case (con integer 0) (con integer 10)))",
                "(program 1.1.0 (case (con (list integer) []) (lam h (lam t h)) (con integer 0)))",
                "(program 1.1.0 (case (con (pair integer integer) (3, 4)) (lam a (lam b b))))"
            };
            for (const uint64_t protocol_major: { 9, 10 }) {
                expect_equal("(con integer 2)", eval_uplc("(program 1.1.0 (case (constr 0 (con integer 2)) (lam x x)))", protocol_major));
                for (const auto src: builtin_cases)
                    expect(throws([&] { eval_uplc(src, protocol_major); }));
            }
        };
        "builtin semantics variants"_test = [] {
            using cardano::script_type;
            expect(builtins::semantics_variant(script_type::plutus_v1, 8) == builtin_semantics::a);
            expect(builtins::semantics_variant(script_type::plutus_v2, 9) == builtin_semantics::b);
            expect(builtins::semantics_variant(script_type::plutus_v3, 9) == builtin_semantics::c);
            expect(builtins::semantics_variant(script_type::plutus_v1, 11) == builtin_semantics::d);
            expect(builtins::semantics_variant(script_type::plutus_v3, 11) == builtin_semantics::e);

            const std::string_view cons_out_of_range {
                "(program 1.0.0 [[(builtin consByteString) (con integer 256)] (con bytestring #)])"
            };
            expect(nothrow([&] { eval_profile(cons_out_of_range, script_type::plutus_v1, 8); }));
            expect(throws([&] { eval_profile(cons_out_of_range, script_type::plutus_v3, 9); }));
        };
        "builtin availability by ledger language and protocol"_test = [] {
            using cardano::script_type;
            expect(!builtins::available(builtin_tag::add_integer, script_type::plutus_v1, 4));
            expect(builtins::available(builtin_tag::add_integer, script_type::plutus_v1, 5));
            expect(!builtins::available(builtin_tag::serialise_data, script_type::plutus_v1, 10));
            expect(builtins::available(builtin_tag::serialise_data, script_type::plutus_v1, 11));

            expect(builtins::available(builtin_tag::serialise_data, script_type::plutus_v2, 7));
            expect(!builtins::available(builtin_tag::verify_ecdsa_secp_256k1_signature, script_type::plutus_v2, 7));
            expect(builtins::available(builtin_tag::verify_ecdsa_secp_256k1_signature, script_type::plutus_v2, 8));
            expect(builtins::available(builtin_tag::integer_to_byte_string, script_type::plutus_v2, 10));
            expect(!builtins::available(builtin_tag::bls12_381_g1_add, script_type::plutus_v2, 10));
            expect(builtins::available(builtin_tag::bls12_381_g1_add, script_type::plutus_v2, 11));

            expect(builtins::available(builtin_tag::bls12_381_g1_add, script_type::plutus_v3, 9));
            expect(!builtins::available(builtin_tag::and_byte_string, script_type::plutus_v3, 9));
            expect(builtins::available(builtin_tag::and_byte_string, script_type::plutus_v3, 10));
            expect(!builtins::available(builtin_tag::exp_mod_integer, script_type::plutus_v3, 10));
            expect(builtins::available(builtin_tag::exp_mod_integer, script_type::plutus_v3, 11));
            expect(!builtins::available(builtin_tag::insert_coin, script_type::plutus_v3, 10));
            expect(builtins::available(builtin_tag::insert_coin, script_type::plutus_v3, 11));
        };
        "UPLC versions by ledger language and protocol"_test = [] {
            using cardano::script_type;
            expect(nothrow([&] {
                eval_profile("(program 1.0.0 (con unit ()))", script_type::plutus_v1, 10);
            }));
            expect(nothrow([&] {
                eval_profile("(program 1.1.0 (con unit ()))", script_type::plutus_v3, 9);
            }));
            expect(throws([&] {
                eval_profile("(program 1.0.0 (con unit ()))", script_type::plutus_v2, 6);
            }));
        };
        "free constructor fields fail during decoding"_test = [] {
            constexpr auto typ = cardano::script_type::plutus_v3;
            constexpr std::string_view text { "(program 1.1.0 (constr 0 x))" };
            const auto bytes = uint8_vector::from_hex("01010080080081");
            for (const auto protocol: { 11U, 12U }) {
                for (const auto mode: { term_mode::generic, term_mode::optimized }) {
                    allocator alloc {};
                    expect(throws<scope_error>([&] {
                        uplc::script invalid { alloc, uint8_vector { text }, typ, protocol, mode };
                    })) << text << protocol;
                    expect(throws<scope_error>([&] {
                        flat::script invalid { alloc, bytes, typ, protocol, false, mode };
                    })) << text << protocol;
                }
            }
        };
        "upstream costs for compressed BLS programs"_test = [] {
            const auto root = conformance_data_dir() / "builtin" / "semantics";
            for (const auto group: { "G1", "G2" }) {
                check_upstream_costs(root / "bls12_381-cardano-crypto-tests" / group / "arith");
                const auto prefix = fmt::format("bls12_381_{}_", group);
                for (const auto op: { "add", "compress", "equal", "multiScalarMul", "neg", "scalarMul", "uncompress" })
                    check_upstream_costs(root / (prefix + op));
                for (const auto name: { "hash", "hash-dst-len-255", "hash-empty-dst" })
                    check_upstream_costs(root / (prefix + "hashToGroup") / name);
            }
            check_upstream_costs(root / "bls12_381_millerLoop");
        };
        "Value costs with the upstream default model"_test = [] {
            const auto root = conformance_data_dir() / "builtin" / "semantics";
            for (const auto op: { "insertCoin", "scaleValue", "unionValue", "unValueData" })
                check_upstream_costs(root / op);
            check_upstream_costs(root / "valueData" / "roundtrip-from-value");
        };
        "dropList results beyond the ledger budget"_test = [] {
            const auto root = conformance_data_dir() / "builtin" / "semantics" / "dropList";
            for (const auto name: { "dropList-09", "dropList-10", "dropList-14", "dropList-15", "dropList-16" })
                check_upstream_costs(root / name);
        };
    };
};
