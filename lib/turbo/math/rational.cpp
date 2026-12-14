/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <charconv>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <type_traits>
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

    rational_u64 rational_u64::from_decimal(std::string_view token)
    {
        const auto invalid = [] { throw error{"invalid nonnegative decimal rational"}; };
        const bool negative = token.starts_with('-');
        if (negative)
            token.remove_prefix(1);
        const auto e = token.find_first_of("eE");
        const auto mantissa = token.substr(0, e);
        const auto dot = mantissa.find('.');
        auto whole = mantissa.substr(0, dot);
        auto fraction = dot == std::string_view::npos ? std::string_view{} : mantissa.substr(dot + 1);
        constexpr auto digits = "0123456789";
        if (whole.empty() || (whole.size() > 1 && whole.front() == '0')
                || whole.find_first_not_of(digits) != std::string_view::npos
                || (dot != std::string_view::npos && fraction.empty())
                || fraction.find_first_not_of(digits) != std::string_view::npos) [[unlikely]]
            invalid();

        int64_t exponent = 0;
        if (e != std::string_view::npos) {
            auto suffix = token.substr(e + 1);
            if (suffix.starts_with('+')) {
                suffix.remove_prefix(1);
                if (suffix.starts_with('-')) [[unlikely]]
                    invalid();
            }
            const auto end = suffix.data() + suffix.size();
            const auto [ptr, ec] = std::from_chars(suffix.data(), end, exponent);
            if (ec != std::errc{} || ptr != end) [[unlikely]]
                invalid();
        }

        while (fraction.ends_with('0'))
            fraction.remove_suffix(1);
        if (whole == "0" && fraction.empty())
            return {};
        if (negative) [[unlikely]]
            invalid();

        int64_t shift = -static_cast<int64_t>(fraction.size());
        if (fraction.empty()) {
            while (whole.ends_with('0')) {
                whole.remove_suffix(1);
                ++shift;
            }
        }
        constexpr int64_t max_exponent = std::numeric_limits<uint64_t>::digits10;
        if (exponent < -max_exponent - shift || exponent > max_exponent - shift) [[unlikely]]
            throw error{"decimal exponent outside [-19, 19] after normalization"};
        exponent += shift;
        if (whole == "0") {
            whole = {};
            fraction.remove_prefix(fraction.find_first_not_of('0'));
        }

        uint64_t scale = 1;
        for (auto i = std::abs(exponent); i > 0; --i)
            scale *= 10;
        const auto den = exponent < 0 ? scale : uint64_t{1};
        const auto factor = exponent > 0 ? scale : uint64_t{1};
        const auto convert = [&](auto n) -> rational_u64 {
            for (const auto part: { whole, fraction }) {
                for (const auto c: part) {
                    if constexpr (!std::is_same_v<decltype(n), uint64_t>) {
                        // One more digit would exceed UINT64_MAX * 10^19, even before reduction.
                        constexpr auto max_prefix = decltype(n){ UINT64_MAX } * 1'000'000'000'000'000'000ULL;
                        if (n > max_prefix) [[unlikely]]
                            throw error{"decimal coefficient too large"};
                    }
                    n = n * 10 + (c - '0');
                }
            }
            const auto divisor = std::gcd(static_cast<uint64_t>(n % den), den);
            n /= divisor;
            if (n > UINT64_MAX / factor) [[unlikely]]
                throw error{"decimal numerator out of range"};
            return { static_cast<uint64_t>(n) * factor, den / divisor };
        };
        if (whole.size() + fraction.size() <= max_exponent) [[likely]]
            return convert(uint64_t{});
        return convert(boost::multiprecision::uint128_t{});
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
        const auto integer = [](const json::value &x) -> uint64_t {
            if (x.is_uint64())
                return x.as_uint64();
            if (x.is_int64() && x.as_int64() >= 0)
                return static_cast<uint64_t>(x.as_int64());
            throw error{"expected a nonnegative JSON integer in a rational"};
        };
        if (v.is_object())
            return { integer(v.at("numerator")), integer(v.at("denominator")) };
        return { integer(v), 1 };
    }
}
