#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <compare>
#include <cstddef>
#include <string_view>
#include <turbo/cbor/fwd.hpp>
#include <turbo/common/format.hpp>
#include <turbo/json-fwd.hpp>
#include <turbo/zpp.hpp>

namespace turbo {
    struct alignas(std::max_align_t) cpp_rational_storage: byte_array<64> {
        using byte_array<64>::byte_array;
    };

    struct rational_u64 {
        uint64_t numerator = 0;
        uint64_t denominator = 1;

        constexpr rational_u64() =default;

        constexpr rational_u64(const uint64_t num, const uint64_t den):
            numerator{num},
            denominator{den}
        {
            if (!den) [[unlikely]]
                throw error("rational denominator must be nonzero");
        }

        template<typename Archive>
        static constexpr auto serialize(Archive &archive, auto &self)
        {
            if constexpr (Archive::kind() == ::zpp::bits::kind::in) {
                uint64_t num{}, den{};
                const auto result = archive(num, den);
                if (::zpp::bits::success(result))
                    self = { num, den };
                return result;
            } else {
                return archive(self.numerator, self.denominator);
            }
        }

        static rational_u64 from_cbor(cbor::zero2::array_reader &);
        static rational_u64 from_cbor(cbor::zero2::value &);
        static rational_u64 from_json(const json::value &);
        static rational_u64 from_decimal(std::string_view);
        void to_cbor(cbor::encoder &) const;

        bool operator==(const rational_u64 &b) const =default;

        // Ordering compares values, while equality preserves the stored representation.
        std::weak_ordering operator<=>(const rational_u64 &other) const noexcept;

        operator double() const
        {
            return static_cast<double>(numerator) / denominator;
        }

        void normalize();
    };

    struct unit_interval: rational_u64 {
        constexpr unit_interval() =default;

        constexpr unit_interval(uint64_t num, uint64_t den): rational_u64 { num, den }
        {
            if (num > den) [[unlikely]]
                throw error{"unit interval numerator {} exceeds denominator {}", num, den};
        }

        constexpr unit_interval(const rational_u64 &r): unit_interval { r.numerator, r.denominator } {}

        static unit_interval from_json(const json::value &v) { return rational_u64::from_json(v); }
        static unit_interval from_decimal(std::string_view s) { return rational_u64::from_decimal(s); }
        static unit_interval from_cbor(cbor::zero2::value &v) { return rational_u64::from_cbor(v); }
        static unit_interval from_cbor(cbor::zero2::array_reader &it) { return rational_u64::from_cbor(it); }
    };
}

namespace fmt {
    template<>
    struct formatter<turbo::rational_u64>: formatter<uint64_t> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "{} % {}", v.numerator, v.denominator);
        }
    };

    template<>
    struct formatter<turbo::unit_interval>: formatter<turbo::rational_u64> {};
}
