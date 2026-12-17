/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <initializer_list>
#include <string_view>
#include <turbo/common/test.hpp>
#include <turbo/plutus/types.hpp>
#include <utility>

using namespace turbo;
using namespace turbo::plutus;

suite plutus_types_suite = [] {
    using namespace std::string_literals;
    "plutus::types"_test = [] {
        "version"_test = [&] {
            {
                const version v { "0.1.2" };
                expect_equal(0, v.major);
                expect_equal(1, v.minor);
                expect_equal(2, v.patch);
                expect_equal("0.1.2"s, static_cast<std::string>(v));
                expect(throws([]{ version { "0.2" }; }));
                expect(throws([]{ version { ".0.2.3" }; }));
                expect(throws([]{ version { "0.b.3" }; }));
                expect(throws([]{ version { "0.1.." }; }));
                expect(throws([]{ version { "0.1.3." }; }));
                expect(throws([]{ version { "0.1.3c" }; }));
                expect(throws([]{ version { " 0.1.3" }; }));
                expect(throws([]{ version { "0.1.3 " }; }));
            }
            {
                expect_equal(true, version { "1.1.0" } >= "1.0.0");
                expect_equal(true, version { "1.1.0" } >= "1.1.0");
                expect_equal(true, version { "2.0.0" } >= "1.9.10");
                expect_equal(true, version { "1.2.0" } >= "1.1.10");
                expect_equal(true, version { "1.2.1" } >= "1.2.0");
                expect_equal(false, version { "1.1.0" } >= "1.1.1");
                expect_equal(false, version { "1.1.9" } >= "1.2.3");
                expect_equal(false, version { "1.2.3" } >= "2.0.7");
            }
        };
        "Data CBOR decoding and canonical re-encoding"_test = [] {
            for (const auto &[input, canonical]: std::initializer_list<std::pair<std::string_view, std::string_view>> {
                    { "80", "80" }, { "9fff", "80" }, { "820020", "9f0020ff" },
                    { "a0", "a0" }, { "a200010002", "a200010002" },
                    { "bf0001ff", "a10001" }, { "81bfff", "9fa0ff" },
                    { "bf00010002ff", "a200010002" }, { "d87981bf01bfffff", "d8799fa101a0ff" },
                    { "5fff", "40" }, { "5f4041aaff", "41aa" },
                    { "c240", "00" }, { "c3420001", "21" },
                    { "c249010000000000000000", "c249010000000000000000" },
                    { "c349010000000000000000", "c349010000000000000000" },
                    { "d8799fff", "d87980" }, { "d87f80", "d87f80" },
                    { "d905008100", "d905009f00ff" }, { "d9057880", "d9057880" },
                    { "d866820080", "d87980" }, { "d86682009fff", "d87980" },
                    { "d8669f0080ff", "d87980" },
                    { "d86682c2410780", "d9050080" },
                    { "d86682c25f41004107ff80", "d9050080" },
                    { "d86682c248ffffffffffffffff80", "d866821bffffffffffffffff80" },
                    { "d86682188080", "d86682188080" },
                    { "d866821bffffffffffffffff80", "d866821bffffffffffffffff80" } }) {
                const auto bytes = uint8_vector::from_hex(input);
                expect(nothrow([&] { data::validate_cbor(bytes); })) << input;
                expect(nothrow([&] {
                    allocator alloc {};
                    const auto decoded = data::from_cbor(alloc, bytes);
                    cbor::encoder enc {};
                    decoded.to_cbor(enc);
                    expect_equal(uint8_vector::from_hex(canonical), enc.cbor(), input);
                })) << input;
            }
        };
        "Data CBOR constructor numbers outside Word64 encode but cannot decode"_test = [] {
            allocator alloc {};
            for (const auto &[tag, hex]: std::initializer_list<std::pair<cpp_int, std::string_view>> {
                    { -1, "d866822080" }, { cpp_int { 1 } << 64, "d86682c24901000000000000000080" } }) {
                const auto value = data::constr(alloc, bint_type { alloc, tag }, data::list_type { alloc });
                cbor::encoder enc {};
                value.to_cbor(enc);
                expect_equal(uint8_vector::from_hex(hex), enc.cbor(), hex);
                expect(throws([&] { data::validate_cbor(enc.cbor()); })) << hex;
                expect(throws([&] { data::from_cbor(alloc, enc.cbor()); })) << hex;
            }
        };
        "Data CBOR rejects invalid major types, tags and trailing input"_test = [] {
            for (const auto hex: {
                    "60", "f5", "0001", "bf00ff", "bf0001", "81bf", "bfff00", "d87880", "d88080", "d904ff80", "d9057980",
                    "d8668100", "d86683008000", "d8669f008000ff", "d8669f0080", "d866820000", "d879a0",
                    "d86682c3410080", "d86682c25f4101480000000000000000ff80" }) {
                allocator alloc {};
                const auto bytes = uint8_vector::from_hex(hex);
                expect(throws([&] { data::validate_cbor(bytes); })) << hex;
                expect(throws([&] { data::from_cbor(alloc, bytes); })) << hex;
            }
        };
        "Data CBOR limits each bytestring chunk to 64 bytes"_test = [] {
            allocator alloc {};
            const std::string chunk = "5840" + std::string(128, 'a');
            const std::string oversized = "5841" + std::string(130, 'a');
            for (const std::string prefix: { "", "c2", "c3" }) {
                for (const auto &payload: { chunk, "5f" + chunk + "41aaff" }) {
                    const auto bytes = uint8_vector::from_hex(prefix + payload);
                    data::validate_cbor(bytes);
                    const auto decoded = data::from_cbor(alloc, bytes);
                    cbor::encoder enc {};
                    decoded.to_cbor(enc);
                    expect_equal(bytes, enc.cbor(), prefix + payload);
                }
                for (const auto &payload: { oversized, "5f" + oversized + "ff" }) {
                    const auto bytes = uint8_vector::from_hex(prefix + payload);
                    expect(throws([&] { data::validate_cbor(bytes); })) << prefix << payload;
                    expect(throws([&] { data::from_cbor(alloc, bytes); })) << prefix << payload;
                }
            }
        };
        "builtin_tags"_test = [] {
            expect_equal(58, static_cast<int>(builtin_tag::bls12_381_g1_compress));
            expect_equal(59, static_cast<int>(builtin_tag::bls12_381_g1_uncompress));
            expect_equal(60, static_cast<int>(builtin_tag::bls12_381_g1_hash_to_group));
            expect_equal(65, static_cast<int>(builtin_tag::bls12_381_g2_compress));
            expect_equal(66, static_cast<int>(builtin_tag::bls12_381_g2_uncompress));
            expect_equal(67, static_cast<int>(builtin_tag::bls12_381_g2_hash_to_group));
        };
        "empty byte-string buffer operations"_test = [] {
            allocator alloc {};
            const buffer empty {};
            const bstr_type value { alloc, empty };
            expect(value->empty());

            bstr_type::value_type bytes { alloc, empty };
            bytes = empty;
            bytes << empty;
            expect(bytes.empty());
        };
        "builtin arguments use immutable fixed-capacity storage"_test = [] {
            allocator alloc {};
            const auto unit = value::unit(alloc);
            const auto boolean = value::boolean(alloc, true);
            const builtin_args empty {};
            const builtin_args one { alloc, empty, unit };
            const builtin_args two { alloc, one, boolean };
            const builtin_args three { alloc, two, unit };
            const builtin_args four { alloc, three, unit };
            const builtin_args five { alloc, four, unit };
            const builtin_args six { alloc, five, unit };

            expect_equal(0, empty.size());
            expect_equal(1, one.size());
            expect_equal(2, two.size());
            expect(one.at(0) == unit);
            expect(two.at(0) == unit);
            expect(two.at(1) == boolean);
            expect_equal(builtin_args::max_size, six.size());
            expect(throws([&] { builtin_args { alloc, six, unit }; }));
        };
        "terms use a pointer-sized tagged handle"_test = [] {
            allocator alloc {};
            const term unit { alloc, plutus::constant { alloc, std::monostate {} } };
            const term variable_val { alloc, variable { 3 } };
            const term delay_val { alloc, t_delay { unit } };
            const term force_val { alloc, force { unit } };
            const term lambda_val { alloc, t_lambda { unit } };
            const term apply_val { alloc, plutus::apply { unit, unit } };
            const term failure_val { alloc, failure {} };
            const term builtin_val { alloc, t_builtin { builtin_tag::add_integer } };
            const term constr_val { alloc, t_constr { 0, term_list { alloc, term_list::value_type { alloc } } } };
            const term case_val { alloc, t_case { unit, term_list { alloc, term_list::value_type { alloc } } } };

            const auto tag = [](const term &v) {
                return v.visit([](const auto &payload) {
                    using T = std::decay_t<decltype(payload)>;
                    if constexpr (std::is_same_v<T, variable>)
                        return 0;
                    else if constexpr (std::is_same_v<T, t_delay>)
                        return 1;
                    else if constexpr (std::is_same_v<T, force>)
                        return 2;
                    else if constexpr (std::is_same_v<T, t_lambda>)
                        return 3;
                    else if constexpr (std::is_same_v<T, plutus::apply>)
                        return 4;
                    else if constexpr (std::is_same_v<T, t_builtin_spine>)
                        return 4;
                    else if constexpr (std::is_same_v<T, plutus::constant>)
                        return 5;
                    else if constexpr (std::is_same_v<T, failure>)
                        return 6;
                    else if constexpr (std::is_same_v<T, t_builtin>)
                        return 7;
                    else if constexpr (std::is_same_v<T, t_constr>)
                        return 8;
                    else if constexpr (std::is_same_v<T, t_case>)
                        return 9;
                });
            };

            expect_equal(sizeof(void *), sizeof(term));
            expect_equal(0, tag(variable_val));
            expect_equal(1, tag(delay_val));
            expect_equal(2, tag(force_val));
            expect_equal(3, tag(lambda_val));
            expect_equal(4, tag(apply_val));
            expect_equal(5, tag(unit));
            expect_equal(6, tag(failure_val));
            expect_equal(7, tag(builtin_val));
            expect_equal(8, tag(constr_val));
            expect_equal(9, tag(case_val));
        };
        "runtime values use a pointer-sized tagged handle"_test = [] {
            allocator alloc {};
            const term expr { alloc, plutus::constant { alloc, std::monostate {} } };
            const environment env {};
            const value constant_val = value::unit(alloc);
            const value delay_val { alloc, v_delay { env, expr } };
            const value lambda_val { alloc, v_lambda { env, expr } };
            const value builtin_val { alloc, v_builtin { t_builtin { builtin_tag::add_integer }, {} } };
            const value constr_val { alloc, v_constr { 0, value_list { alloc } } };

            const auto tag = [](const value &v) {
                return v.visit([](const auto &payload) {
                    using T = std::decay_t<decltype(payload)>;
                    if constexpr (std::is_same_v<T, plutus::constant>)
                        return 0;
                    else if constexpr (std::is_same_v<T, v_delay>)
                        return 1;
                    else if constexpr (std::is_same_v<T, v_lambda>)
                        return 2;
                    else if constexpr (std::is_same_v<T, v_builtin>)
                        return 3;
                    else if constexpr (std::is_same_v<T, v_constr>)
                        return 4;
                });
            };

            expect_equal(sizeof(void *), sizeof(value));
            expect_equal(0, tag(constant_val));
            expect_equal(1, tag(delay_val));
            expect_equal(2, tag(lambda_val));
            expect_equal(3, tag(builtin_val));
            expect_equal(4, tag(constr_val));
            constant_val.as_unit();
            expect(throws([&] { delay_val.as_const(); }));
        };
    };
};
