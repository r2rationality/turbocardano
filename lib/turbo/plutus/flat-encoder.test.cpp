/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cbor/zero2.hpp>
#include <turbo/common/test.hpp>
#include <turbo/file.hpp>
#include <turbo/plutus/conformance-data.hpp>
#include <turbo/plutus/flat-encoder.hpp>
#include <turbo/plutus/uplc.hpp>

namespace {
    using namespace turbo;
    using namespace turbo::plutus;
    using namespace turbo::plutus::flat;
    using allocator = plutus::allocator;

    std::string stringify_diff(const buffer b1, const buffer b2)
    {
        std::string res {};
        auto out_it = std::back_inserter(res);
        if (b1.size() != b2.size())
            out_it = fmt::format_to(out_it, "sizes mismatch: {} vs {}\n", b1.size(), b2.size());
        const auto min_sz = std::min(b1.size(), b2.size());
        for (size_t i = 0; i < min_sz; ++i) {
            if (b1[i] != b2[i]) {
                out_it = fmt::format_to(out_it, "diff at byte {}: {:02x} != {:02x}\n", i, b1[i], b2[i]);
            }
        }
        return res;
    }

    void test_flat(const std::string &path)
    {
        auto cbor = file::read(path);
        if (path.ends_with(".hex")) {
            cbor = uint8_vector::from_hex(cbor.str());
        }
        const uint8_vector wo_cbor { cbor::zero2::parse(cbor).get().bytes() };
        allocator alloc {};
        const script s { alloc, cbor };
        const auto new_cbor = encode(s.version(), s.program());
        if (!expect_equal(wo_cbor, new_cbor, path)) {
            logger::warn("{}", stringify_diff(wo_cbor, new_cbor));
        }
    }

    void test_uplc(const std::string &path, const bool evaluation_failure)
    {
        try {
            allocator alloc {};
            const uplc::script s_uplc { alloc, file::read(path) };
            const auto bytes = encode(s_uplc.version(), s_uplc.program(), bls_literals::allow_for_testing);
            const script s_flat { alloc, bytes, cardano::script_type::plutus_v3, 11, false,
                term_mode::optimized, bls_literals::allow_for_testing };
            expect_equal(s_uplc.version(), s_flat.version(), path);
            expect_equal(s_uplc.program(), s_flat.program(), path);
        } catch (const scope_error &ex) {
            expect(evaluation_failure) << path << ex.what();
            allocator alloc {};
            expect(throws<scope_error>([&] {
                uplc::script invalid { alloc, file::read(path), cardano::script_type::plutus_v3, 11 };
            })) << path;
        } catch (const std::exception &ex) {
            expect(false) << path << "exception:" << ex.what();
        }
    }

    void test_uplc_hex(const std::string &code, const std::string &exp_hex)
    {
        allocator alloc {};
        const uplc::script s_uplc { alloc, buffer { code } };
        const auto cbor = encode_cbor(s_uplc.version(), s_uplc.program());
        expect_equal(uint8_vector::from_hex(exp_hex), cbor, code);
    }
}

suite plutus_flat_encoder_suite = [] {
    "plutus::flat::encoder"_test = [] {
        "constr"_test = [] {
            test_uplc_hex("(program 1.1.0 [ (builtin serialiseData) (con data (Constr 1 [I 0, I 1])) ])", "500101003766980106d87a9f0001ff0001");
            test_uplc_hex("(program 1.1.0 (constr 1))", "450101008011");
            test_uplc_hex("(program 1.1.0 (constr 1 (con integer 0) (con integer 1)))", "4a010100801a4001480081");
        };
        "free variables have no Flat encoding"_test = [] {
            for (const std::string_view src: { "(program 1.0.0 x)", "(program 1.0.0 (lam a x))" }) {
                allocator alloc {};
                const uplc::script open { alloc, uint8_vector { src } };
                expect(throws<scope_error>([&] { encode_cbor(open.version(), open.program()); })) << src;
            }
        };
        "BLS types are allowed in empty containers"_test = [] {
            for (const std::string_view code: {
                    "(program 1.0.0 (con (list (list bls12_381_G1_element)) [[]]))",
                    "(program 1.0.0 (con (list bls12_381_G2_element) []))",
                    "(program 1.0.0 (con (list bls12_381_mlresult) []))" }) {
                allocator alloc {};
                const uplc::script source { alloc, uint8_vector { code } };
                const auto bytes = encode_cbor(source.version(), source.program());
                const script decoded { alloc, bytes, cardano::script_type::plutus_v3, 10 };
                expect_equal(source.program(), decoded.program());
                expect_equal(code, fmt::format("{}", decoded));
            }
        };
        "BLS literals are limited to generated test inputs"_test = [] {
            allocator alloc {};
            const version ver { 1, 0, 0 };
            const value g1 { alloc, *blst_p1_generator() };
            const value g2 { alloc, *blst_p2_generator() };
            const constant list { alloc, constant_list::make_one(alloc, g1.as_const()) };
            for (const auto &c: { g1.as_const(), g2.as_const(), list }) {
                const term expr { alloc, c };
                expect(throws([&] { encode(ver, expr); }));
                const auto bytes = encode(ver, expr, bls_literals::allow_for_testing);
                expect(throws([&] { script invalid { alloc, bytes, cardano::script_type::plutus_v3, 11, false }; }));
                const script decoded { alloc, bytes, cardano::script_type::plutus_v3, 11, false,
                    term_mode::generic, bls_literals::allow_for_testing };
                expect_equal(expr, decoded.program());
            }
            const term ml { alloc, value { alloc, *blst_fp12_one() }.as_const() };
            expect(throws([&] { encode(ver, ml, bls_literals::allow_for_testing); }));
        };
        "UPLC to Flat round trips"_test = [] {
            const auto &root = conformance_data_dir();
            for (const auto &path: file::files_with_ext_path(root.string(), ".uplc")) {
                const auto name = path.lexically_relative(root).generic_string();
                // The dataset runner already encodes these UPLC-only constants.
                if (name.starts_with("builtin/constant/bls12-381/") || name.starts_with("builtin/constant/value/"))
                    continue;
                const auto expected = file::read(path.string() + ".expected");
                if (expected.str() != "parse error")
                    test_uplc(path.string(), expected.str() == "evaluation failure");
            }
        };
        "conformance"_test = [] {
            for (const auto &path: file::files_with_ext("./data/plutus/term", ".hex")) {
                test_flat(path);
            }
        };
        "scripts"_test = [] {
            for (const auto &path: file::files_with_ext("./data/plutus/script-v2", ".bin")) {
                test_flat(path);
            }
        };
    };
};
