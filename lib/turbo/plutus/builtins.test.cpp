/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/test.hpp>
#include <turbo/crypto/blake2b.hpp>
#include <turbo/crypto/ed25519.hpp>
#include <turbo/crypto/sha2.hpp>
#include <turbo/crypto/sha3.hpp>
#include <turbo/plutus/builtins.hpp>

using namespace turbo;
using namespace turbo::crypto;
using namespace turbo::plutus;
using namespace turbo::plutus::builtins;

suite plutus_builtins_suite = [] {
    using constant = plutus::constant;
    using plutus::allocator;
    using plutus::data;
    "plutus::builtins"_test = [] {
        "registry"_test = [] {
            for (size_t i = 0; i < builtin_tag_count; ++i) {
                const auto tag = static_cast<builtin_tag>(i);
                const auto &info = descriptor(tag);
                expect(!info.name.empty());
                expect_equal(static_cast<size_t>(info.num_args), t_builtin { tag }.num_args());
                expect_equal(static_cast<size_t>(info.polymorphic_args), t_builtin { tag }.polymorphic_args());
                expect_equal(tag, t_builtin::from_name(info.name).tag);
            }
        };
        "language and protocol boundaries"_test = [] {
            using enum cardano::script_type;
            for (const auto protocol: { 10U, 11U, 12U }) {
                expect(throws<error>([&] { semantics_variant(native, protocol); }));
                expect(!available(builtin_tag::add_integer, native, protocol));
                expect(!version_available({ 1, 0, 0 }, native, protocol));
            }
            expect(throws<error>([] { semantics_variant(plutus_v4, 11); }));
            expect(semantics_variant(plutus_v2, 11) == builtin_semantics::d);
            expect(semantics_variant(plutus_v4, 12) == builtin_semantics::g);
            for (const auto tag: { builtin_tag::byte_string_to_integer, builtin_tag::integer_to_byte_string }) {
                expect(!available(tag, plutus_v2, 9));
                expect(available(tag, plutus_v2, 10));
            }
        };
        "mapData rejects a non-Data key even in an empty list"_test = [] {
            allocator alloc {};
            const auto pair = constant_type::make_pair(alloc,
                constant_type { alloc, type_tag::integer }, constant_type { alloc, type_tag::data });
            expect(throws([&] { map_data(alloc, value::make_list(alloc, pair)); }));
        };
        "multiScalarMul checks the types of empty lists"_test = [] {
            allocator alloc {};
            const auto empty = [&](const type_tag tag) {
                return value::make_list(alloc, constant_type { alloc, tag });
            };
            const auto scalars = empty(type_tag::integer);
            const auto flags = empty(type_tag::boolean);
            const auto g1 = empty(type_tag::bls12_381_g1_element);
            const auto g2 = empty(type_tag::bls12_381_g2_element);
            expect(throws([&] { bls12_381_g1_multi_scalar_mul(alloc, flags, g1); }));
            expect(throws([&] { bls12_381_g2_multi_scalar_mul(alloc, flags, g2); }));
            expect(throws([&] { bls12_381_g1_multi_scalar_mul(alloc, scalars, g2); }));
            expect(throws([&] { bls12_381_g2_multi_scalar_mul(alloc, scalars, g1); }));
        };
        "v1"_test = [] {
            allocator alloc {};
            using namespace std::literals::string_view_literals;
            "subtract_integer"_test = [&] {
                expect(subtract_integer(alloc, { alloc, -5 }, { alloc, -15 }) == value { alloc, 10 });
            };
            "divide_integer"_test = [&] {
                expect(divide_integer(alloc, { alloc, 5 }, { alloc, 3 }) == value { alloc, 1 });
                expect_equal(value { alloc, -2 }, divide_integer(alloc, { alloc, -5 }, { alloc, 3 }));
                expect_equal(value { alloc, 1 }, divide_integer(alloc, { alloc, -5 }, { alloc, -3 }));
                expect(divide_integer(alloc, { alloc, 5 }, { alloc, -3 }) == value { alloc, -2 });
            };
            "mod_integer"_test = [&] {
                expect(mod_integer(alloc, { alloc, 5 }, { alloc, 3 }) == value { alloc, 2 });
                expect(mod_integer(alloc, { alloc, -5 }, { alloc, 3 }) == value { alloc, 1 });
                expect(mod_integer(alloc, { alloc, -5 }, { alloc, -3 }) == value { alloc, -2 });
                expect(mod_integer(alloc, { alloc, 5 }, { alloc, -3 }) == value { alloc, -1 });
            };
            "remainder_integer"_test = [&] {
                expect(remainder_integer(alloc, { alloc, 5 }, { alloc, 3 }) == value { alloc, 2 });
                expect(remainder_integer(alloc, { alloc, -5 }, { alloc, 3 }) == value { alloc, -2 });
                expect(remainder_integer(alloc, { alloc, -5 }, { alloc, -3 }) == value { alloc, -2 });
                expect(remainder_integer(alloc, { alloc, 5 }, { alloc, -3 }) == value { alloc, 2 });
            };
            "equals_integer"_test = [&] {
                expect(!equals_integer(alloc, { alloc, 5 }, { alloc, -5 }).as_bool());
                expect(equals_integer(alloc, { alloc, -5 }, { alloc, -5 }).as_bool());
                expect(!equals_integer(alloc, { alloc, -5 }, { alloc, 5 }).as_bool());
            };
            "less_than_integer"_test = [&] {
                expect(less_than_integer(alloc, { alloc, -5 }, { alloc, 5 }).as_bool());
                expect(!less_than_integer(alloc, { alloc, 5 }, { alloc, -5 }).as_bool());
            };
            "less_than_equals_integer"_test = [&] {
                expect(less_than_equals_integer(alloc, { alloc, -5 }, { alloc, 5 }).as_bool());
                expect(!less_than_equals_integer(alloc, { alloc, 5 }, { alloc, -5 }).as_bool());
            };
            "less_than_equals_byte_string"_test = [&] {
                expect(less_than_equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "") }).as_bool());
                expect(less_than_equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "AA") }).as_bool());
                expect(!less_than_equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "AA") }, { alloc, bstr_type::from_hex(alloc, "") }).as_bool());
                expect(less_than_equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "AABB") }, { alloc, bstr_type::from_hex(alloc, "AABBCC") }).as_bool());
            };
            "cons_byte_string"_test = [&] {
                expect(cons_byte_string(alloc, { alloc, 0x41 },
                        { alloc, bstr_type::from_hex(alloc, "42") }).as_bstr() == bstr_type::from_hex(alloc, "4142"));
                expect(cons_byte_string(alloc, { alloc, 0x42 },
                        { alloc, bstr_type::from_hex(alloc, "") }).as_bstr() == bstr_type::from_hex(alloc, "42"));
                expect_equal(bstr_type { alloc, uint8_vector::from_hex("FF") }, cons_byte_string(alloc, { alloc, -1 }, { alloc, bstr_type::from_hex(alloc, "") }).as_bstr());
                expect_equal(bstr_type { alloc, uint8_vector::from_hex("00") }, cons_byte_string(alloc, { alloc, 256 }, { alloc, bstr_type::from_hex(alloc, "") }).as_bstr());
            };
            "cons_byte_string_v2"_test = [&] {
                expect(cons_byte_string_v2(alloc, { alloc, 0x42 },
                        { alloc, bstr_type::from_hex(alloc, "") }).as_bstr() == bstr_type::from_hex(alloc, "42"));
                expect(throws([&] { cons_byte_string_v2(alloc, { alloc, -1 }, { alloc, bstr_type::from_hex(alloc, "") }); }));
            };
            "slice_byte_string"_test = [&] {
                expect(slice_byte_string(alloc, { alloc, 2 }, { alloc, 10 },
                    { alloc, bstr_type::from_hex(alloc, "0011223344") }).as_bstr() == bstr_type::from_hex(alloc, "223344"));
            };
            "length_of_byte_string"_test = [&] {
                expect(length_of_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }).as_int() == 0);
            };
            "index_byte_string"_test = [&] {
                expect(index_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "0011223344") }, { alloc, 0 }).as_int() == 0x00);
                expect(index_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "0011223344") }, { alloc, 4 }).as_int() == 0x44);
                expect(throws([&] { index_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "0011223344") }, { alloc, -1 }); }));
                expect(throws([&] { index_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "0011223344") }, { alloc, cpp_int { std::numeric_limits<size_t>::max() } + 1 }); }));
            };
            "equals_byte_string"_test = [&] {
                expect(equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "") }).as_bool());
                expect(!equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "AA") }).as_bool());
                expect(!equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "BB") }, { alloc, bstr_type::from_hex(alloc, "") }).as_bool());
                expect(!equals_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "AABB") }, { alloc, bstr_type::from_hex(alloc, "AABBCC") }).as_bool());
            };
            "less_than_byte_string"_test = [&] {
                expect(less_than_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "AA") }).as_bool());
                expect(!less_than_byte_string(alloc, { alloc, bstr_type::from_hex(alloc, "") }, { alloc, bstr_type::from_hex(alloc, "") }).as_bool());
            };
            "sha2_256"_test = [&] {
                const value exp { alloc, sha2::hash_256::from_hex("038051e9c324393bd1ca1978dd0952c2aa3742ca4f1bd5cd4611cea83892d382") };
                const auto act = sha2_256(alloc, { alloc, bstr_type::from_hex(alloc, "de188941a3375d3a8a061e67576e926dc71a7fa3f0cceb97452b4d3227965f9ea8cc75076d9fb9c5417aa5cb30fc22198b34982dbb629e") });
                expect(exp == act) <<fmt::format("{}", act);
            };
            "sha3_256"_test = [&] {
                const value exp { alloc, sha3::hash_256::from_hex("33BE80DD552BB39D0AC8212313AE729C26EDE50613491E5ABFB57686ECF037F5") };
                const auto act = sha3_256(alloc, { alloc, bstr_type::from_hex(alloc, "de188941a3375d3a8a061e67576e926dc71a7fa3f0cceb97452b4d3227965f9ea8cc75076d9fb9c5417aa5cb30fc22198b34982dbb629e") });
                expect(exp == act) <<fmt::format("{}", act);
            };
            "blake2b_256"_test = [&] {
                const value exp { alloc, blake2b::hash_32::from_hex("E1EAE5A8ADAE652EC9AF9677346A9D60ECED61E3A0A69BFACF518DB31F86E36B") };
                const auto act = blake2b_256(alloc, { alloc, bstr_type::from_hex(alloc, "00010203") });
                expect(exp == act) <<fmt::format("{}", act);
            };
            "verify_ed25519_signature"_test = [&] {
                static const ed25519::vkey vk {
                        0xe5, 0x2e, 0x09, 0xb2, 0xd3, 0x76, 0x3c, 0x57, 0x00, 0xd5, 0x41, 0xed, 0x9b, 0x88, 0xbe, 0xbd,
                        0xf8, 0x5b, 0x4a, 0x41, 0xd5, 0x42, 0x1a, 0xf1, 0x88, 0x85, 0x46, 0x98, 0x10, 0xf3, 0x17, 0xf7 };
                static const ed25519::signature sig {
                        0xa0, 0xdb, 0x79, 0x88, 0x7b, 0xcb, 0xb9, 0x2e, 0xe9, 0xcf, 0xe9, 0x0e, 0x83, 0x2c, 0x75, 0xab,
                        0xdb, 0xcb, 0xe7, 0x10, 0xb6, 0x29, 0x76, 0x55, 0x35, 0x59, 0x11, 0x33, 0xb4, 0xf2, 0xb6, 0xe6,
                        0xad, 0xfa, 0xb9, 0x33, 0xa8, 0x96, 0xda, 0x75, 0xf2, 0xcd, 0x5d, 0xb3, 0xa3, 0x35, 0x4a, 0x27,
                        0x3d, 0x3e, 0x37, 0xc7, 0x28, 0xca, 0x98, 0x07, 0x53, 0x8d, 0x83, 0x8f, 0xef, 0xbb, 0x2f, 0x00 };
                static const byte_array<84> msg {
                        0xa3, 0x00, 0x81, 0x82, 0x58, 0x20, 0xc1, 0xa1, 0xff, 0x8e, 0x54, 0x99, 0xc3, 0x9f, 0xfa, 0x4c,
                        0x70, 0x67, 0x43, 0x78, 0x5e, 0x62, 0x17, 0xa3, 0x3d, 0xf4, 0x8c, 0xef, 0x73, 0x42, 0xd0, 0xc4,
                        0x52, 0x60, 0x51, 0x58, 0x50, 0xa1, 0x00, 0x01, 0x81, 0x82, 0x58, 0x1d, 0x61, 0xc2, 0x6a, 0xc0,
                        0x99, 0x31, 0xf2, 0xff, 0x67, 0x58, 0x57, 0x30, 0x9b, 0xe6, 0xea, 0xf2, 0xd4, 0xbc, 0x18, 0xd2,
                        0xdd, 0x33, 0xf5, 0x29, 0x0f, 0xc3, 0xa2, 0xad, 0xd1, 0x1a, 0x01, 0x54, 0x45, 0x60, 0x02, 0x1a,
                        0x00, 0x0a, 0xae, 0x60 };
                const value hash { alloc, crypto::blake2b::digest(std::span<const uint8_t>(msg)) };
                expect(verify_ed25519_signature(alloc, { alloc, vk }, hash, { alloc, sig }).as_bool());
                expect(!verify_ed25519_signature(alloc, { alloc, vk }, { alloc, msg }, { alloc, sig }).as_bool());
            };
            "append_string"_test = [&] {
                expect(*append_string(alloc, { alloc, ""sv }, { alloc, "AAA"sv }).as_str() == "AAA");
                expect(*append_string(alloc, { alloc, "AAA"sv }, { alloc, ""sv }).as_str() == "AAA");
            };
            "equals_string"_test = [&] {
                expect(!equals_string(alloc, { alloc, "hello"sv }, { alloc, "Hello"sv }).as_bool());
                expect(equals_string(alloc, { alloc, ""sv }, { alloc, ""sv }).as_bool());
                expect(!equals_string(alloc, { alloc, ""sv }, { alloc, "A"sv }).as_bool());
            };
            "encode_utf8"_test = [&] {
                const value s { alloc, "Some UTF8 string: ÖÜ ЯЯ"sv };
                const auto b = encode_utf8(alloc, s);
                expect(b.as_bstr()->str() == *s.as_str());
            };
            "decode_utf8"_test = [&] {
                const value b { alloc, bstr_type { alloc, "Some UTF8 string: ÖÜ ЯЯ"sv } };
                const auto s = decode_utf8(alloc, b);
                expect(b.as_bstr()->str() == *s.as_str());
            };
            "choose_unit"_test = [&] {
                expect(throws([&] { choose_unit(alloc, value::boolean(alloc, true), value::boolean(alloc, false)); }));
            };
            "mk_cons preserves the source and materializes in order"_test = [&] {
                const auto src = value::make_list(alloc, {
                    constant { alloc, bint_type { alloc, 2 } },
                    constant { alloc, bint_type { alloc, 3 } }
                });
                const auto with_one = mk_cons(alloc, { alloc, 1 }, src);
                const auto with_zero = mk_cons(alloc, { alloc, 0 }, with_one);
                expect_equal(size_t { 2 }, src.as_list().size());
                expect_equal(bint_type { alloc, 2 }, src.as_list().front().as_int());
                expect_equal(size_t { 4 }, with_zero.as_list().size());
                expect_equal(bint_type { alloc, 0 }, with_zero.as_list().front().as_int());
                expect_equal(bint_type { alloc, 3 }, with_zero.as_list().back().as_int());
                expect(tail_list(alloc, with_one).as_list() == src.as_list());
                const auto materialized = list_to_array(alloc, with_zero);
                expect_equal(bint_type { alloc, 0 }, index_array(alloc, materialized, { alloc, 0 }).as_int());
                expect_equal(bint_type { alloc, 2 }, index_array(alloc, materialized, { alloc, 2 }).as_int());
                expect_equal(bint_type { alloc, 3 }, index_array(alloc, materialized, { alloc, 3 }).as_int());
            };
            "singleton list"_test = [&] {
                const auto list = value::make_list(alloc, { constant { alloc, bint_type { alloc, 22 } } });
                expect(!null_list(alloc, list).as_bool());
                expect(head_list(alloc, list).as_int() == 22);
            };
            "constr_data/un_constr_data"_test = [&] {
                {
                    const value id { alloc, 5 };
                    const auto val = value::make_list(alloc, constant_type { alloc, type_tag::data },
                        { constant { alloc, data::bint(alloc, -5) } });
                    const auto res = constr_data(alloc, id, val);
                    const auto act = un_constr_data(alloc, res).as_pair();
                    expect_equal(id.as_const(), act.first);
                    expect_equal(val.as_const(), act.second);
                }
                {
                    const value id { alloc, 25 };
                    const auto val = value::make_list(alloc, constant_type { alloc, type_tag::data },
                        { constant { alloc, data::bint(alloc, 1) }, constant { alloc, data::bint(alloc, 15) } });
                    const auto res = constr_data(alloc, id, val);
                    const auto act = un_constr_data(alloc, res);
                    const auto &act_vals = act.as_pair();
                    expect(act_vals.first == id.as_const());
                    expect(act_vals.second == val.as_const());
                }
                {
                    const value id { alloc, 1025 };
                    const auto val = value::make_list(alloc, constant_type { alloc, type_tag::data },
                        { constant { alloc, data::bstr(alloc, bstr_type::from_hex(alloc, "AABBCC")) },
                            constant { alloc, data::bstr(alloc, bstr_type::from_hex(alloc, "CCBBAA")) } });
                    const auto res = constr_data(alloc, id, val);
                    const auto act = un_constr_data(alloc, res);
                    const auto &act_vals = act.as_pair();
                    expect(act_vals.first == id.as_const());
                    expect(act_vals.second == val.as_const());
                }
            };
            "map_data/un_map_data"_test = [&] {
                {
                    const auto val = value::make_list(alloc, constant_type::make_pair(alloc, constant_type { alloc, type_tag::data }, constant_type { alloc, type_tag::data }));
                    const auto res = map_data(alloc, val);
                    const auto act = un_map_data(alloc, res);
                    expect(val == act) << fmt::format("exp: {} act: {}", val, act);
                }
                {
                    const auto val = value { alloc, constant { alloc, constant_list::make_one(alloc, constant {alloc,
                        constant_pair {alloc,
                            i_data(alloc, { alloc, -5 }).as_const(),
                            i_data(alloc, { alloc, 66 }).as_const()
                        }
                    }) } };
                    const auto res = map_data(alloc, val);
                    const auto act = un_map_data(alloc, res);
                    expect_equal(val, act);
                }
                {
                    const auto val = value::make_list(alloc, constant_list::list_type { alloc, {
                        constant {alloc,
                            constant_pair(alloc,
                               i_data(alloc, { alloc, -5 }).as_const(),
                               b_data(alloc, { alloc, bstr_type::from_hex(alloc, "112233") }).as_const()
                           )
                        },
                        constant { alloc, constant_pair(alloc,
                            i_data(alloc, { alloc, 17 }).as_const(),
                            b_data(alloc, { alloc, bstr_type::from_hex(alloc, "AABBCC") }).as_const()
                        ) }
                    }});
                    const auto res = map_data(alloc, val);
                    const auto act = un_map_data(alloc, res);
                    expect(val == act) << fmt::format("exp: {} act: {}", val, act);
                }
                expect(throws([&] { map_data(alloc, value::make_list(alloc, { plutus::constant(alloc, bint_type { alloc, 2 }) })); }));
            };
            "list_data/un_list_data"_test = [&] {
                {
                    const auto val = value::make_list(alloc, constant_type { alloc, type_tag::data });
                    const auto res = list_data(alloc, val);
                    const auto act = un_list_data(alloc, res);
                    expect(val == act);
                }
                {
                    const auto val = value::make_list(alloc, {
                        plutus::constant { i_data(alloc, { alloc, bint_type { alloc, -5 } }).as_const() },
                        plutus::constant { i_data(alloc, { alloc, bint_type { alloc, 88 } }).as_const() }
                    });
                    const auto res = list_data(alloc, val);
                    const auto act = un_list_data(alloc, res);
                    expect(val == act) << fmt::format("exp: {} act: {}", val, act);
                }
                {
                    const auto val = value::make_list(alloc, {
                        plutus::constant { b_data(alloc, { alloc, bstr_type::from_hex(alloc, "112233") }).as_const() },
                        plutus::constant { b_data(alloc, { alloc, bstr_type::from_hex(alloc, "556677") }).as_const() }
                    });
                    const auto res = list_data(alloc, val);
                    const auto act = un_list_data(alloc, res);
                    expect(val == act) << fmt::format("exp: {} act: {}", val, act);
                }
            };
            "i_data/un_i_data"_test = [&] {
                {
                    const bint_type val { alloc, -1 };
                    const auto res = i_data(alloc, { alloc, val });
                    expect_equal(data::bint(alloc, val), res.as_data());
                    expect_equal(val, un_i_data(alloc, res).as_int());
                }
                {
                    const bint_type val { alloc,std::numeric_limits<uint64_t>::min() };
                    const auto res = i_data(alloc, { alloc, val });
                    expect_equal(data::bint(alloc, val), res.as_data());
                    expect_equal(val, un_i_data(alloc, res).as_int());
                }
                {
                    const bint_type val { alloc,0 };
                    const auto res = i_data(alloc, { alloc, val });
                    expect_equal(data::bint(alloc, val), res.as_data());
                    expect_equal(val, un_i_data(alloc, res).as_int());
                }
                {
                    const bint_type val { alloc,std::numeric_limits<uint64_t>::max() };
                    const auto res = i_data(alloc, { alloc, val });
                    expect_equal(data::bint(alloc, val), res.as_data());
                    expect_equal(val, un_i_data(alloc, res).as_int());
                }
                {
                    const bint_type val { alloc, boost::multiprecision::pow(cpp_int { 2 }, 80) };
                    const auto res = i_data(alloc, { alloc, val });
                    expect_equal(data::bint(alloc, val), res.as_data());
                    expect_equal(val, un_i_data(alloc, res).as_int());
                }
            };
            "b_data over 64 bytes"_test = [&] {
                bstr_type exp { alloc, uint8_vector(65) };
                const value val { alloc, exp };
                const auto res = b_data(alloc, val);
                expect_equal(data { alloc, exp }, res.as_data());
            };
            "equals_data"_test = [&] {
                expect(equals_data(alloc, { alloc, data::bint(alloc, 123) }, { alloc, data::bint(alloc, 123) }).as_bool());
                expect(!equals_data(alloc, { alloc, data::bint(alloc, 123) }, { alloc, data::bstr(alloc, bstr_type::from_hex(alloc, "1234")) }).as_bool());;
            };
            "serialize"_test = [&] {
                {
                    const auto val = value::make_list(alloc, {
                        { alloc, constant_pair(alloc,
                            i_data(alloc, { alloc, -5 }).as_const(),
                            b_data(alloc, { alloc, bstr_type::from_hex(alloc, "112233") }).as_const()
                        ) },
                        { alloc, constant_pair(alloc,
                            i_data(alloc, { alloc, 17 }).as_const(),
                            b_data(alloc, { alloc, bstr_type::from_hex(alloc, "AABBCC") }).as_const()
                        ) }
                    });
                    const auto act = serialize_data(alloc, map_data(alloc, val)).as_bstr();
                    const auto exp = bstr_type::from_hex(alloc, "A224431122331143aabbcc");
                    expect_equal(exp, act);
                }
                {
                    const auto val = value::make_list(alloc, {
                        i_data(alloc, { alloc, -5 }).as_const(),
                        b_data(alloc, { alloc, bstr_type::from_hex(alloc, "112233") }).as_const(),
                        i_data(alloc, { alloc, 17 }).as_const(),
                        b_data(alloc, { alloc, bstr_type::from_hex(alloc, "AABBCC") }).as_const()
                    });
                    const auto act = serialize_data(alloc, list_data(alloc, val)).as_bstr();
                    const auto exp = bstr_type::from_hex(alloc, "9F24431122331143aabbccFF");
                    expect_equal(exp, act);
                }
                {
                    const auto val = value::make_list(alloc, constant_type { alloc, type_tag::data });
                    const auto act = serialize_data(alloc, list_data(alloc, val)).as_bstr();
                    const auto exp = bstr_type::from_hex(alloc, "80");
                    expect_equal(exp, act);
                }
                {
                    cpp_int big { 1 };
                    big <<= 512;
                    const auto act = serialize_data(alloc, i_data(alloc, { alloc, big })).as_bstr();
                    bstr_type::value_type exp { alloc };
                    exp << uint8_vector::from_hex("C25F5840") << uint8_t { 1 };
                    for (size_t i = 0; i < 63; ++i)
                        exp << uint8_t { 0 };
                    exp << uint8_vector::from_hex("4100FF");
                    expect_equal(bstr_type { alloc, std::move(exp) }, act);
                }
            };
        };
        "v3"_test = [] {
            allocator alloc {};
            "expModInteger"_test = [&] {
                expect_equal(bint_type { alloc, 4 }, exp_mod_integer(alloc, { alloc, 2 }, { alloc, 10 }, { alloc, 5 }).as_int());
                expect_equal(bint_type { alloc, 3 }, exp_mod_integer(alloc, { alloc, 2 }, { alloc, -1 }, { alloc, 5 }).as_int());
                expect(throws<error>([&] { exp_mod_integer(alloc, { alloc, -6 }, { alloc, -1 }, { alloc, 9 }); }));
                expect_equal(bint_type { alloc, 2 }, exp_mod_integer(alloc, { alloc, -2 }, { alloc, 3 }, { alloc, 5 }).as_int());
                expect_equal(bint_type { alloc, 0 }, exp_mod_integer(alloc, { alloc, 0 }, { alloc, -1 }, { alloc, 1 }).as_int());
            };
            "BLS scalars reduce modulo the group order"_test = [&] {
                const value generator { alloc, *blst_p1_generator() };
                const cpp_int order { "0x73eda753299d7d483339d80809a1d80553bda402fffe5bfeffffffff00000001" };
                const auto multiply = [&](const cpp_int &n) {
                    return bls12_381_g1_scalar_mul(alloc, { alloc, n }, generator);
                };
                expect(multiply(order - 1) == bls12_381_g1_neg(alloc, generator));
                expect(multiply(1 - (order << 1024)) == generator);
            };
            "dropList"_test = [&] {
                const auto src = value::make_list(alloc, {
                    constant { alloc, bint_type { alloc, 1 } },
                    constant { alloc, bint_type { alloc, 2 } },
                    constant { alloc, bint_type { alloc, 3 } }
                });
                const auto prefixed = mk_cons(alloc, { alloc, 0 }, mk_cons(alloc, { alloc, -1 }, src));
                expect(drop_list(alloc, { alloc, 2 }, prefixed).as_list() == src.as_list());
                cpp_int huge_count { 1 };
                huge_count <<= 100;
                expect(drop_list(alloc, { alloc, huge_count }, src).as_list().empty());
            };
            "arrays"_test = [&] {
                const auto src = value::make_list(alloc, {
                    constant { alloc, bint_type { alloc, 11 } },
                    constant { alloc, bint_type { alloc, 22 } }
                });
                const auto array = list_to_array(alloc, src);
                expect_equal(bint_type { alloc, 2 }, length_of_array(alloc, array).as_int());
                expect_equal(bint_type { alloc, 22 }, index_array(alloc, array, { alloc, 1 }).as_int());
            };
            "bls12_381_g1_compress_types"_test = [&] {
                const auto compressed_zero = bstr_type::from_hex(alloc, "C00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000");
                const value compressed { alloc, compressed_zero };
                expect(throws([&] { bls12_381_g1_compress(alloc, compressed); }));

                const auto g1 = bls12_381_g1_uncompress(alloc, compressed);
                expect_equal(compressed_zero, bls12_381_g1_compress(alloc, g1).as_bstr());
            };
        };
    };
};
