#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/babbage/block.hpp>
#include <turbo/storage/partition.hpp>
#include <concepts>
#include <functional>
#include <unordered_map>
#include <utility>

namespace turbo {
    struct account_history {
        struct transaction {
            cardano::tx_hash hash;
            uint64_t slot;
            cardano::multi_balance_change change {};
        };

        std::map<uint64_t, transaction> transactions {};
        size_t total_tx_outputs = 0;
        size_t total_tx_outputs_unspent = 0;
        cardano::amount balance {};
        cardano::multi_balance balance_assets {};
    };

    template<typename T>
    struct history: account_history {
        const cardano::config &cfg;
        T id;
        uint64_t last_slot;
    };

    struct reconstructor {
        explicit reconstructor(const chunk_registry &cr)
            : _cr { cr }, _parts { cr, 8 * cr.sched().num_workers() }
        {
        }

        uint64_t last_slot() const
        {
            return _cr.max_slot();
        }

        std::optional<std::string> find_tx(const cardano::tx_hash &hash) const
        {
            auto matches = _scan<std::optional<std::string>>(_parts, "find transaction", [&](auto &match, const auto &tx) {
                if (!match && tx.hash() == hash) [[unlikely]]
                    match = fmt::format("{}", tx);
            });
            for (auto &match: matches)
                if (match)
                    return std::move(match);
            return {};
        }

        template<typename T>
        history<T> find_history(const T &id) const
        {
            history<T> result { {}, _cr.config(), id, last_slot() };
            _reconstruct([&](const cardano::address &addr) -> account_history * {
                if constexpr (std::same_as<T, cardano::stake_ident>)
                    return addr.has_stake_id() && addr.stake_id() == id ? &result : nullptr;
                else
                    return addr.has_pay_id() && addr.pay_id() == id ? &result : nullptr;
            });
            return result;
        }

        auto find_stake_histories(std::span<const cardano::stake_ident> ids) const
        {
            std::unordered_map<cardano::stake_ident, account_history> results;
            results.reserve(ids.size());
            for (const auto &id: ids)
                results.try_emplace(id);
            if (!results.empty()) {
                _reconstruct([&](const cardano::address &addr) -> account_history * {
                    if (!addr.has_stake_id())
                        return nullptr;
                    const auto it = results.find(addr.stake_id());
                    return it == results.end() ? nullptr : &it->second;
                });
            }
            return results;
        }
    private:
        void _reconstruct(const auto &account_for) const
        {
            auto receipts = _scan<std::vector<receipt>>(_parts, "find outputs", [&](auto &found, const cardano::tx_base &tx) {
                const auto add = [&](const cardano::tx_output &out, size_t idx) {
                    auto *account = account_for(out.addr());
                    if (!account) [[likely]]
                        return;
                    auto &item = found.emplace_back(account, tx.offset(), tx.block().slot(), cardano::tx_out_ref { tx.hash(), idx }, out.coin);
                    for (const auto &[policy, assets]: out.assets)
                        for (const auto &[name, quantity]: assets)
                            item.assets[name.to_string(policy)] = quantity;
                };
                if (tx.invalid()) [[unlikely]] {
                    if (const auto *babbage = dynamic_cast<const cardano::babbage::tx_base *>(&tx))
                        if (const auto &refund = babbage->collateral_return())
                            add(*refund, tx.outputs().size());
                } else {
                    size_t idx = 0;
                    for (const auto &out: tx.outputs())
                        add(out, idx++);
                }
            });
            size_t count = 0;
            for (const auto &part: receipts)
                count += part.size();
            if (!count)
                return;

            std::unordered_map<cardano::tx_out_ref, receipt *> outputs;
            outputs.reserve(count);
            for (auto &part: receipts) {
                for (auto &out: part) {
                    if (!outputs.try_emplace(out.ref, &out).second) [[unlikely]]
                        throw error{"duplicate output {}", out.ref};
                    ++out.account->total_tx_outputs;
                    out.apply(out.account->transactions.try_emplace(out.offset, out.ref.hash, out.slot).first->second.change, 1);
                }
            }

            const auto first = std::ranges::find_if(receipts, [](const auto &part) { return !part.empty(); });
            const storage::partition_map tail { _parts.begin() + (first - receipts.begin()), _parts.end() };
            const auto &lookup = std::as_const(outputs);
            const auto spends = _scan<std::vector<spend>>(tail, "find spends", [&](auto &found, const cardano::tx_base &tx) {
                const auto use = [&](const cardano::tx_out_ref &ref) {
                    if (const auto it = lookup.find(ref); it != lookup.end()) [[unlikely]]
                        found.emplace_back(tx.offset(), tx.block().slot(), tx.hash(), it->second);
                };
                if (tx.invalid()) [[unlikely]]
                    tx.foreach_collateral(std::cref(use));
                else
                    tx.foreach_input(std::cref(use));
            });
            for (const auto &part: spends) {
                for (const auto &in: part) {
                    auto &out = *in.output;
                    if (out.spent || in.offset <= out.offset) [[unlikely]]
                        throw error{"invalid spend of {}", out.ref};
                    out.spent = true;
                    out.apply(out.account->transactions.try_emplace(in.offset, in.hash, in.slot).first->second.change, -1);
                }
            }
            for (const auto &part: receipts) {
                for (const auto &out: part) {
                    if (out.spent)
                        continue;
                    auto &result = *out.account;
                    ++result.total_tx_outputs_unspent;
                    result.balance.coins += out.coin;
                    for (const auto &[name, quantity]: out.assets)
                        result.balance_assets[name] += quantity;
                }
            }
        }

        struct receipt {
            account_history *account;
            uint64_t offset, slot;
            cardano::tx_out_ref ref;
            uint64_t coin;
            cardano::multi_balance assets {};
            bool spent = false;

            void apply(cardano::multi_balance_change &change, int sign) const
            {
                change["ADA"] += sign * numeric_cast<int64_t>(coin);
                for (const auto &[name, quantity]: assets)
                    change[name] += sign * numeric_cast<int64_t>(quantity);
            }
        };

        struct spend {
            uint64_t offset, slot;
            cardano::tx_hash hash;
            receipt *output;
        };

        const chunk_registry &_cr;
        storage::partition_map _parts;

        template<typename Part>
        std::vector<Part> _scan(const storage::partition_map &parts, const std::string &name, const auto &visit) const
        {
            std::vector<Part> results(parts.size());
            storage::parse_parallel<Part>(_cr, parts, [&](Part &part, const cardano::block_container &block) {
                for (const auto *tx: block->txs())
                    visit(part, *tx);
            }, [](size_t, const auto &) { return Part {}; },
            [&](Part &&part, size_t i, const auto &) { results[i] = std::move(part); }, name);
            return results;
        }
    };
}

namespace fmt {
    template<typename T>
    struct formatter<turbo::history<T>>: formatter<size_t> {
        template<typename FormatContext>
        auto format(const auto &h, FormatContext &ctx) const -> decltype(ctx.out()) {
            auto out = ctx.out();
            for (const auto &[offset, tx]: h.transactions)
                out = fmt::format_to(out, "slot: {} tx: {} change: {}\n", turbo::cardano::slot { tx.slot, h.cfg }, tx.hash, tx.change);
            out = fmt::format_to(out, "transaction outputs affecting {}: {} of them unspent: {}\n",
                h.id, h.total_tx_outputs, h.total_tx_outputs_unspent);
            out = fmt::format_to(out, "available balance without rewards: {}\n", h.balance);
            if (!h.balance_assets.empty())
                out = fmt::format_to(out, "asset balances: {}\n", h.balance_assets);
            return fmt::format_to(out, "last scanned slot: {}\n", h.last_slot);
        }
    };
}
