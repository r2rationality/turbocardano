/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#pragma once
#include <turbo/common/error.hpp>
#include <algorithm>
#include <vector>

namespace turbo::cli::ledger_dataset {
    struct unsupported { std::string reason; };
    struct rejected {};

    // Only a failed ledger premise counts as rejection. Conversion and runtime errors propagate.
    template<typename F>
    void premise(F &&check)
    {
        try {
            check();
        } catch (const error &) {
            throw rejected {};
        }
    }

    struct value {
        enum class kind { null, number, negative, boolean, text, array, map, fraction, big };
        kind type = kind::null;
        uint64_t number = 0;
        std::vector<value> items {};
        std::string text {};

        value() = default;
        value(uint64_t n): type { kind::number }, number { n } {}
        explicit value(kind t, uint64_t n=0): type { t }, number { n } {}

        bool null() const { return type == kind::null; }
        uint64_t u() const
        {
            if (type == kind::big)
                throw unsupported { "integer outside uint64" };
            if (type != kind::number)
                throw error("expected unsigned integer");
            return number;
        }
        bool flag() const
        {
            if (type != kind::boolean)
                throw error("expected boolean");
            return number != 0;
        }
        auto &operator[](this auto &self, size_t i) { return self.items.at(i); }
        bool operator==(const value &) const = default;
        auto find(this auto &self, const value &key)
        {
            return std::ranges::find_if(self.items, [&](const auto &pair) { return pair[0] == key; });
        }
        bool contains(const value &key) const { return find(key) != items.end(); }
        void append(value key, value val)
        {
            auto &pair = items.emplace_back(kind::array).items;
            pair.reserve(2);
            pair.emplace_back(std::move(key));
            pair.emplace_back(std::move(val));
        }
        void put(value key, value val)
        {
            if (auto it = find(key); it != items.end())
                (*it)[1] = std::move(val);
            else
                append(std::move(key), std::move(val));
        }
        void erase(const value &key)
        {
            if (auto it = find(key); it != items.end())
                items.erase(it);
        }
    };

    inline value array(std::vector<value> fields={})
    {
        value result { value::kind::array };
        result.items = std::move(fields);
        return result;
    }

    inline value map() { return value { value::kind::map }; }
    inline value boolean(bool b) { return value { value::kind::boolean, b }; }

    struct sample {
        value env, state, signal, external;
    };

    value certificates(std::string_view, const value &, const value &, const value &);
    value governance(std::string_view, const value &, const value &, const value &);
    value transactions(std::string_view, const sample &);
    value epochs(std::string_view, const sample &);
    void block_transactions(const value &, const value &, value &, const value &, const value &, bool);
}
