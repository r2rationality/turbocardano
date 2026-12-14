/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <numeric>
#include <turbo/cbor/zero2.hpp>
#include <turbo/json.hpp>
#include <turbo/math/big-int.hpp>
#include "rational.hpp"

namespace turbo {
    std::weak_ordering rational_u64::operator<=>(const rational_u64 &other) const noexcept
    {
        using boost::multiprecision::uint128_t;
        const uint128_t left = uint128_t { numerator } * other.denominator;
        const uint128_t right = uint128_t { other.numerator } * denominator;
        return left.compare(right) <=> 0;
    }

    void rational_u64::normalize()
    {
        if (denominator == 1)
            return;
        if (numerator == 0) {
            denominator = 1;
            return;
        }
        if (numerator == denominator) {
            numerator = 1;
            denominator = 1;
            return;
        }
        const auto div = std::gcd(numerator, denominator);
        if (div > 1) {
            numerator /= div;
            denominator /= div;
        }
    }

    rational_u64 rational_u64::from_double(double d)
    {
        double num = d;
        uint64_t denominator = 1;
        while (std::fabs(num - static_cast<uint64_t>(num)) > 1e-6) {
            if (denominator >= 1'000'000'000) [[unlikely]]
                throw error{"an unsupported value for a conversion to rational: {}", d};
            num *= 10;
            denominator *= 10;
        }
        rational_u64 res { static_cast<uint64_t>(num), denominator };
        res.normalize();
        return res;
    }

    rational_u64 rational_u64::from_cbor(cbor::zero2::array_reader &it)
    {
        rational_u64 res { it.read().uint(), it.read().uint() };
        res.normalize();
        return res;
    }

    rational_u64 rational_u64::from_cbor(cbor::zero2::value &v)
    {
        auto &t = v.tag();
        if (t.id() != 30U) [[unlikely]]
            throw error{"rationals must be encoded as CBOR tag #30 only!"};
        return from_cbor(t.read().array());
    }

    rational_u64 rational_u64::from_json(const json::value &v)
    {
        if (v.is_object())
            return { json::value_to<uint64_t>(v.at("numerator")), json::value_to<uint64_t>(v.at("denominator")) };
        return from_double(json::value_to<double>(v));
    }

}
