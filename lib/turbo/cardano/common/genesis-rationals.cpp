/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <boost/json/basic_parser_impl.hpp>
#include <string>
#include <turbo/cardano/common/config.hpp>
#include <vector>

namespace turbo::cardano {
    namespace {
        struct frame {
            json::object *object = nullptr;
            json::value *member = nullptr;
            json::array *array = nullptr;
            size_t index = 0;
        };

        struct rational_handler {
            using ec = boost::system::error_code;
            using view = boost::json::string_view;
            static constexpr size_t max_array_size = SIZE_MAX;
            static constexpr size_t max_object_size = SIZE_MAX;
            static constexpr size_t max_key_size = SIZE_MAX;
            static constexpr size_t max_string_size = SIZE_MAX;

            json::object &root;
            std::vector<frame> path;
            std::string partial_key;

            explicit rational_handler(json::object &obj): root { obj } {}

            json::value &next()
            {
                if (path.empty()) [[unlikely]]
                    throw error{"expected a genesis JSON object"};
                auto &parent = path.back();
                if (parent.array)
                    return parent.array->at(parent.index++);
                return *parent.member;
            }

            bool on_object_begin(ec &)
            {
                auto &obj = path.empty() ? root : next().as_object();
                path.push_back({ .object = &obj });
                return true;
            }

            bool on_object_end(size_t count, ec &)
            {
                if (count != path.back().object->size()) [[unlikely]]
                    throw error{"duplicate key in genesis JSON"};
                path.pop_back();
                return true;
            }

            bool on_array_begin(ec &)
            {
                path.push_back({ .array = &next().as_array() });
                return true;
            }

            bool on_array_end(size_t, ec &)
            {
                path.pop_back();
                return true;
            }

            bool on_key_part(view part, size_t, ec &)
            {
                partial_key.append(part.data(), part.size());
                return true;
            }

            bool on_key(view tail, size_t, ec &)
            {
                auto &parent = path.back();
                if (!partial_key.empty()) {
                    partial_key.append(tail.data(), tail.size());
                    tail = view { partial_key.data(), partial_key.size() };
                }
                parent.member = &parent.object->at(tail);
                partial_key.clear();
                return true;
            }

            bool number(view token)
            {
                auto &value = next();
                if (!value.is_double())
                    return true;
                const auto r = rational_u64::from_decimal({ token.data(), token.size() });
                if (r.denominator == 1)
                    value = r.numerator;
                else
                    value = json::object { { "numerator", r.numerator }, { "denominator", r.denominator } };
                return true;
            }

            bool on_int64(int64_t, view s, ec &) { return number(s); }
            bool on_uint64(uint64_t, view s, ec &) { return number(s); }
            bool on_double(double, view s, ec &) { return number(s); }
            bool on_number_part(view, ec &) { throw error{"unexpected split genesis number"}; }
            bool on_string(view, size_t, ec &) { next(); return true; }
            bool on_string_part(view, size_t, ec &) { return true; }
            bool on_null(ec &) { next(); return true; }
            bool on_bool(bool, ec &) { next(); return true; }
            bool on_document_begin(ec &) { return true; }
            bool on_document_end(ec &) { return true; }
            bool on_comment_part(view, ec &) { return true; }
            bool on_comment(view, ec &) { return true; }
        };
    }

    json::object genesis_with_rationals(const turbo::config &genesis)
    {
        auto result = genesis.json();
        const std::string_view bytes = genesis.bytes();
        json::parse_options opts {};
        opts.numbers = json::number_precision::none;
        json::basic_parser<rational_handler> parser { opts, result };
        boost::system::error_code ec;
        // A single final buffer keeps every numeric token contiguous.
        const auto used = parser.write_some(false, bytes.data(), bytes.size(), ec);
        if (ec || !parser.done() || used != bytes.size()) [[unlikely]]
            throw error{"invalid genesis JSON at byte {}: {}", used, ec.message()};
        return result;
    }
}
