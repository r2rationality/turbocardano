#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/updates.hpp>
#include <algorithm>
#include <queue>

namespace turbo::cardano::ledger {
    template<typename container_t>
    struct before_images_t {
        using key_t = typename container_t::key_type;
        using value_t = std::optional<typename container_t::mapped_type>;
        std::map<key_t, value_t> entries{};

        const value_t &remember(const container_t &map, const key_t &key)
        {
            auto [entry, added] = entries.try_emplace(key);
            if (added) {
                if (const auto it = map.find(key); it != map.end())
                    entry->second.emplace(it->second);
            }
            return entry->second;
        }

        void restore(container_t &map)
        {
            for (auto &[key, previous]: entries) {
                if constexpr (requires { map.restore_entry(key, previous); }) {
                    map.restore_entry(key, previous);
                } else if (previous) {
                    map[key] = std::move(*previous);
                } else {
                    map.erase(key);
                }
            }
        }
    };

    struct rotation_undo_t {
        std::vector<uint64_t> rewards{};
        std::vector<std::pair<size_t, uint64_t>> stakes{};
        std::vector<std::pair<size_t, std::optional<pool_hash>>> delegations{};
        std::vector<std::pair<stake_ident, account_info>> retired{};
        size_t rotated = 0;

        void remember(const stake_ident &id, const account_info &acc, bool keep)
        {
            if (keep) {
                if (acc.go_stake != acc.set_stake)
                    stakes.emplace_back(rotated, acc.go_stake);
                if (acc.go_deleg != acc.set_deleg)
                    delegations.emplace_back(rotated, acc.go_deleg);
                ++rotated;
            } else {
                retired.emplace_back(id, acc);
            }
        }

        void restore(auto &part)
        {
            size_t i = 0;
            auto stake = stakes.begin();
            auto deleg = delegations.begin();
            for (auto &[id, acc]: part) {
                if (i == rotated)
                    break;
                acc.mark_stake = acc.set_stake;
                acc.set_stake = acc.go_stake;
                acc.mark_deleg = acc.set_deleg;
                acc.set_deleg = acc.go_deleg;
                if (stake != stakes.end() && stake->first == i)
                    acc.go_stake = (stake++)->second;
                if (deleg != delegations.end() && deleg->first == i)
                    acc.go_deleg = (deleg++)->second;
                ++i;
            }
            for (auto &[id, acc]: retired)
                part.insert_or_assign(id, std::move(acc));
            if (part.size() != rewards.size()) [[unlikely]]
                throw error("account partition does not match epoch undo");
            auto reward = rewards.begin();
            for (auto &[id, acc]: part)
                acc.reward = *reward++;
        }
    };

    struct undo_capture_t {
        using stake_list_t = std::vector<std::pair<stake_ident, std::optional<uint64_t>>>;
        std::vector<utxo_undo_partition_t> outputs{};
        std::vector<stake_list_t> stakes{};
        std::vector<rotation_undo_t> rotations{};
        std::map<pool_hash, std::vector<stake_ident>> retired_pools{};
        std::vector<std::pair<stake_ident, drep_t>> revoked_votes{};
        before_images_t<pool_block_dist> blocks{};
        before_images_t<pool_stake_distribution> pools{};
        before_images_t<stake_pointer_distribution> pointers{};

        void prepare_partitions()
        {
            outputs.resize(txo_map::num_parts);
            stakes.resize(partitioned_map<stake_ident, account_info>::num_parts);
        }

        // Ordered by key, then batch. Only one cursor per input partition is live.
        static void merge(utxo_update_list &batches, size_t part, const auto &apply)
        {
            using iterator_t = txo_map::partition_type::iterator;
            struct cursor_t {
                iterator_t it, end;
                size_t batch;

                bool operator<(const cursor_t &other) const
                {
                    const auto cmp = it->first <=> other.it->first;
                    return cmp == 0 ? batch > other.batch : cmp > 0;
                }
            };
            std::priority_queue<cursor_t> queue;
            for (size_t i = 0; i < batches.size(); ++i) {
                auto &changes = batches[i].partition(part);
                if (!changes.empty())
                    queue.emplace(changes.begin(), changes.end(), i);
            }
            while (!queue.empty()) {
                auto next = queue.top();
                queue.pop();
                apply(next.it->first, next.it->second);
                if (++next.it != next.end)
                    queue.emplace(std::move(next));
            }
        }

        static void created(utxo_undo_partition_t &part, const tx_out_ref &id)
        {
            if (part.add.empty() || part.add.back().first != id)
                part.del.emplace_back(id);
        }

        static void spent(utxo_undo_partition_t &part, const tx_out_ref &id, tx_out_data &&data)
        {
            if (!part.del.empty() && part.del.back() == id)
                part.del.pop_back();
            else if (part.add.empty() || part.add.back().first != id)
                part.add.emplace_back(id, std::move(data));
        }

        void collateral(const tx_out_ref &id, tx_out_data &&data)
        {
            auto &part = outputs[txo_map::partition_idx(id)];
            const auto created_it = std::lower_bound(part.del.begin(), part.del.end(), id);
            if (created_it != part.del.end() && *created_it == id) {
                part.del.erase(created_it);
            } else {
                const auto it = std::lower_bound(part.add.begin(), part.add.end(), id,
                    [](const auto &entry, const auto &key) { return entry.first < key; });
                if (it == part.add.end() || it->first != id)
                    part.add.emplace(it, id, std::move(data));
            }
        }

        void compact()
        {
            std::erase_if(outputs, [](const auto &p) { return p.del.empty() && p.add.empty(); });
            std::erase_if(stakes, [](const auto &s) { return s.empty(); });
            outputs.shrink_to_fit();
            stakes.shrink_to_fit();
        }
    };
}
