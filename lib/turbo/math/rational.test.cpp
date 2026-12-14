/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <array>
#include <turbo/cbor/encoder.hpp>
#include <turbo/cbor/zero2.hpp>
#include <turbo/common/test.hpp>
#include <turbo/json.hpp>
#include "big-int.hpp"
#include "rational.hpp"

using namespace turbo;

namespace {
    uint64_t member_reward_f64(uint64_t max_reward, uint64_t pool_stake, uint64_t deleg_stake, uint64_t cost, const cpp_rational &margin)
    {
        return static_cast<uint64_t>((max_reward - cost) * (1 - static_cast<double>(margin)) * deleg_stake / pool_stake);
    }

    uint64_t member_reward_rat(uint64_t max_reward, uint64_t pool_stake, uint64_t deleg_stake, uint64_t cost, const cpp_rational & margin)
    {
        cpp_rational reward = max_reward - cost;
        reward *= (1 - static_cast<cpp_rational>(margin));
        reward *= deleg_stake;
        reward /= pool_stake;
        return static_cast<uint64_t>(reward);
    }

    uint64_t leader_reward_f64(uint64_t max_reward, uint64_t pool_stake, uint64_t owner_stake, uint64_t cost, const cpp_rational &margin)
    {
        return static_cast<uint64_t>(cost + (max_reward - cost) * (static_cast<double>(margin) + (1.0 - static_cast<double>(margin)) * owner_stake / pool_stake));
    }

    uint64_t leader_reward_rat(uint64_t max_reward, uint64_t pool_stake, uint64_t owner_stake, uint64_t cost, const cpp_rational &margin)
    {
        cpp_rational ratio = 1 - static_cast<cpp_rational>(margin);
        ratio *= owner_stake;
        ratio /= pool_stake;
        cpp_rational reward = (max_reward - cost) * (static_cast<cpp_rational>(margin) + ratio) + cost;
        return static_cast<uint64_t>(reward);
    }

    uint64_t reward_pot_f64(uint64_t reserves, uint64_t fees, uint64_t num_blocks, const cpp_rational &expansion_rate,
        const cpp_rational &treasury_growth_rate, const cpp_rational &decentralization)
    {
        uint64_t expansion = static_cast<double>(expansion_rate) * reserves
            * std::min(1.0, static_cast<double>(num_blocks) / ((1.0 - static_cast<double>(decentralization)) * 21600));
        uint64_t total_reward_pool = expansion + fees;
        uint64_t treasury_rewards = static_cast<double>(treasury_growth_rate) * total_reward_pool;
        return total_reward_pool - treasury_rewards;
    }

    uint64_t reward_pot_rat(uint64_t reserves, uint64_t fees, uint64_t num_blocks, const cpp_rational &expansion_rate,
        const cpp_rational &treasury_growth_rate, const cpp_rational &decentralization)
    {
        cpp_rational expansion = static_cast<cpp_rational>(expansion_rate);
        expansion *= reserves;
        cpp_rational perf = num_blocks;
        perf /= (1.0 - static_cast<cpp_rational>(decentralization)) * 21600;
        perf = std::min(cpp_rational { 1 }, perf);
        expansion *= perf;
        uint64_t total_reward_pool = static_cast<uint64_t>(expansion) + fees;
        uint64_t treasury_rewards = static_cast<uint64_t>(static_cast<cpp_rational>(treasury_growth_rate) * total_reward_pool);
        return total_reward_pool - treasury_rewards;
    }
}

suite rational_suite = [] {
    "rational"_test = [] {
        uint64_t reward_pot = 31834688329017;
        uint64_t total_stake = 31737719158318701;
        "max_pool_reward"_test = [&] {
            cpp_rational a0 = 3;
            a0 /= 10;
            uint64_t pledge = 10000000000;
            uint64_t pool_stake = 94511860029536;
            cpp_rational z0 = 1;
            z0 /= 150;
            cpp_rational pool_s = pool_stake;
            pool_s /= total_stake;
            pool_s = std::min(pool_s, z0);
            cpp_rational pledge_s = pledge;
            pledge_s /= total_stake;
            pledge_s = std::min(pledge_s, z0);
            cpp_rational reward_s = reward_pot;
            reward_s /= (1 + a0);
            cpp_rational y = (z0 - pool_s) / z0;
            cpp_rational x = (pool_s - pledge_s * y) / z0;
            cpp_rational max_reward = reward_s * (pool_s + pledge_s * a0 * x);
            auto max_reward_u = static_cast<uint64_t>(max_reward);
            expect(max_reward_u == 72924591476_ull);
        };
        "leader reward #1"_test = [&] {
            uint64_t cost = 340000000;
            uint64_t owner_stake = 1304513815286;
            uint64_t pool_stake = 1304513815286;
            uint64_t pool_reward_pot = 1620341316;
            cpp_rational margin { 1, 40 };
            expect(pool_stake == owner_stake);
            expect(leader_reward_f64(pool_reward_pot, pool_stake, owner_stake, cost, margin) == 1620341315_ull);
            expect(leader_reward_rat(pool_reward_pot, pool_stake, owner_stake, cost, margin) == 1620341316_ull);
        };

        "member reward #1"_test = [&] {
            uint64_t cost = 340000000;
            uint64_t deleg_stake = 1304513815286;
            uint64_t pool_stake = 122064488772828;
            uint64_t pool_reward_pot = 70564577986;
            cpp_rational margin { 3, 100 };
            uint64_t reward_f64 = member_reward_f64(pool_reward_pot, pool_stake, deleg_stake, cost, margin);
            uint64_t reward_rat = member_reward_rat(pool_reward_pot, pool_stake, deleg_stake, cost, margin);
            expect(reward_f64 == reward_rat) << reward_f64 << reward_rat;
        };

        "member reward #2"_test = [&] {
            uint64_t cost = 340000000;
            uint64_t deleg_stake = 8642660310954;
            uint64_t pool_stake = 61139181786687;
            uint64_t pool_reward_pot = 43128231125;
            cpp_rational margin { 1, 100 };
            expect(member_reward_f64(pool_reward_pot, pool_stake, deleg_stake, cost, margin) == 5988076627_ull);
            expect(member_reward_rat(pool_reward_pot, pool_stake, deleg_stake, cost, margin) == 5988076626_ull);
        };

        "member reward #3"_test = [&] {
            uint64_t cost = 345000000;
            uint64_t deleg_stake = 150103776586505;
            uint64_t pool_stake = 150103776586505;
            uint64_t pool_reward_pot = 87679113050;
            cpp_rational margin { 6, 100 };
            expect(member_reward_f64(pool_reward_pot, pool_stake, deleg_stake, cost, margin) == 82094066267_ull);
            expect(member_reward_rat(pool_reward_pot, pool_stake, deleg_stake, cost, margin) == 82094066267_ull);
        };

        "pool reward pot"_test = [&] {
            uint64_t reserves = 12963125292915959;
            uint64_t fees = 4962718967;
            cpp_rational expansion_rate { 3, 1000 };
            cpp_rational treasury_growth_rate { 1, 5 };
            cpp_rational decentralization { 1, 2 };
            uint64_t num_blocks = 10375;
            expect(reward_pot_f64(reserves, fees, num_blocks, expansion_rate, treasury_growth_rate, decentralization) == 29891175711619_ull);
            expect(reward_pot_rat(reserves, fees, num_blocks, expansion_rate, treasury_growth_rate, decentralization) == 29891175711619_ull);
        };

        "comparison"_test = [] {
            cpp_rational v { 4, 5 };
            expect(v >= cpp_rational { 8, 10 });
            expect(!(v < cpp_rational { 8, 10 }));
        };
        "exact decimal rationals"_test = [] {
            const auto parse = rational_u64::from_decimal;
            expect(parse("0.003") == rational_u64 { 3, 1000 });
            expect(parse("1.0") == rational_u64 { 1, 1 });
            expect(parse("-0.000e-99") == rational_u64 { 0, 1 });
            expect(parse("7.21e-5") == rational_u64 { 721, 10'000'000 });
            expect(parse("0.000000000000000000010E+1") == rational_u64 { 1, 10'000'000'000'000'000'000ULL });
            expect(parse("1e19") == rational_u64 { 10'000'000'000'000'000'000ULL, 1 });
            expect(parse("1000000000000000000000000000000e-30") == rational_u64 { 1, 1 });
            expect(parse("18446744073709551615.0") == rational_u64 { UINT64_MAX, 1 });
            expect(parse("1844674407370955161.6") == rational_u64 { 9'223'372'036'854'775'808ULL, 5 });
            for (const auto token: { "", "-1", "01", ".1", "1.", "1e", "1e+-1", "1e-20", "1e20",
                    "1e9223372036854775808", "1e-9223372036854775808", "18446744073709551616",
                    "2e19", "0.10000000000000000008", "999999999999999999999999999999999999999e-19" })
                expect(throws<error>([&] { parse(token); })) << token;
        };
        "JSON rationals require exact integers"_test = [] {
            expect(rational_u64::from_json(json::value(UINT64_MAX)) == rational_u64 { UINT64_MAX, 1 });
            expect(throws<error>([] { rational_u64::from_json(json::value(0.57)); }));
            expect(throws<error>([] { rational_u64::from_json(json::value(-1)); }));
            expect(throws<error>([] {
                rational_u64::from_json(json::object { { "numerator", 1.0 }, { "denominator", 2 } });
            }));
        };
        "unit intervals validate every input format"_test = [] {
            const json::value above_one = json::object { { "numerator", 3 }, { "denominator", 2 } };
            expect(rational_u64::from_json(above_one) == rational_u64 { 3, 2 });
            expect(unit_interval::from_json(json::value(0)) == rational_u64 { 0, 1 });
            expect(unit_interval::from_json(json::value(1)) == rational_u64 { 1, 1 });
            expect(throws<error>([&] { unit_interval::from_json(above_one); }));
            expect(throws<error>([] { unit_interval::from_decimal("1.0000000000000000001"); }));
            expect(throws<error>([] { return unit_interval { 1, 0 }; }));

            cbor::encoder enc {};
            rational_u64 { 3, 2 }.to_cbor(enc);
            auto parsed = cbor::zero2::parse(enc.cbor());
            expect(throws<error>([&] { unit_interval::from_cbor(parsed.get()); }));

            unit_interval value { 2, 4 };
            const auto bytes = turbo::zpp::serialize(rational_u64 { 2, 4 });
            expect(turbo::zpp::serialize(value) == bytes);
            expect(turbo::zpp::deserialize<unit_interval>(bytes) == value);
            const auto invalid = turbo::zpp::serialize(rational_u64 { 3, 2 });
            expect(throws<error>([&] { turbo::zpp::deserialize(value, invalid); }));
            expect(value == rational_u64 { 2, 4 });
        };
        "r64 normalize"_test = [] {
            {
                rational_u64 r { 2ULL, 4ULL };
                expect(r.numerator == 2);
                expect(r.denominator == 4);
                r.normalize();
                expect(r.numerator == 1);
                expect(r.denominator == 2);
            }
            {
                rational_u64 r {};
                expect(r.numerator == 0);
                expect(r.denominator == 1);
                r = { 33, 66 };
                r.normalize();
                expect(r.numerator == 1);
                expect(r.denominator == 2);
            }
        };
        "r64 zero compare"_test = [] {
            expect_equal(true, rational_u64 { 0, 2 } >= rational_u64 { 0, 1 });
        };
        "r64 ordering widens both cross products"_test = [] {
            const rational_u64 half { 1, 2 };
            const rational_u64 unreduced { UINT64_MAX / 2, UINT64_MAX - 1 };
            const rational_u64 above { UINT64_MAX / 2 + 1, UINT64_MAX };
            static_assert(noexcept(half >= unreduced));
            expect((unreduced <=> half) == std::weak_ordering::equivalent);
            expect(above > unreduced);
            expect(!(unreduced >= above));
        };
        "r64 construction rejects zero denominators"_test = [] {
            expect(throws<error>([] { return rational_u64 { 1, 0 }; }));
        };
        "r64 snapshot decoding validates before assignment"_test = [] {
            const auto encoded = turbo::zpp::serialize(std::array<uint64_t, 2> { 2, 4 });
            auto value = turbo::zpp::deserialize<rational_u64>(encoded);
            expect(value == rational_u64 { 2, 4 });
            const auto truncated = turbo::zpp::serialize(uint64_t { 1 });
            expect(throws([&] { turbo::zpp::deserialize(value, truncated); }));
            const auto invalid = turbo::zpp::serialize(std::array<uint64_t, 2> { 0, 0 });
            expect(throws<error>([&] { turbo::zpp::deserialize(value, invalid); }));
            expect(value == rational_u64 { 2, 4 });
        };
    };
};
