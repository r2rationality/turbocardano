/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Utxo.
// Included at namespace scope by lib/turbo/cardano/ledger/shelley.cpp.

    void state::_process_utxo_updates(utxo_update_list &&utxo_updates)
    {
        std::vector<size_t> active_parts;
        for (size_t pi = 0; pi < txo_map::num_parts; ++pi)
            if (std::ranges::any_of(utxo_updates, [pi](const auto &batch) { return !batch.partition(pi).empty(); }))
                active_parts.emplace_back(pi);
        if (active_parts.empty())
            return;
        _undo->prepare_partitions();
        using account_map = partitioned_map<stake_ident, account_info>;
        constexpr size_t num_account_parts = account_map::num_parts;
        struct partitioned_stake_deltas {
            std::vector<std::pair<stake_ident, int64_t>> values {};
            std::array<size_t, account_map::num_parts + 1> offsets {};
        };
        using pool_delta_map = std::map<pool_hash, int64_t>;

        const std::string utxo_task_group = fmt::format("ledger-state:apply-utxo-updates:epoch-{}", _epoch);
        const std::string stake_task_group = fmt::format("ledger-state:apply-stake-deltas:epoch-{}", _epoch);
        std::array<partitioned_stake_deltas, txo_map::num_parts> stake_deltas_by_source {};
        std::array<pointer_update_map, txo_map::num_parts> pointer_deltas_by_source {};
        std::array<pool_delta_map, num_account_parts> pool_deltas_by_account_part {};
        {
            turbo::timer t { fmt::format("validator epoch {} apply utxo partitions batches: {}", _epoch, utxo_updates.size()), logger::level::trace };
            _sched.wait_all(utxo_task_group,
                [&](const auto &, const auto &submit_f) {
                    for (const auto part_idx: active_parts) {
                        submit_f({ 1000, utxo_task_group, [this, part_idx, &utxo_updates, &stake_deltas_by_source,
                                &pointer_deltas_by_source] {
                            stake_update_map deltas {};
                            pointer_update_map pointer_deltas {};
                            auto &utxo_part = _utxo.partition(part_idx);
                            auto &undo = _undo->outputs[part_idx];
                            const auto apply = [&](const tx_out_ref &id, tx_out_data &data) {
                                const auto stake_delta = [&](const tx_out_data &output, int64_t delta) {
                                    const auto addr = output.addr();
                                    if (addr.has_stake_id()) [[likely]]
                                        _update_stake_delta(deltas, addr.stake_id(), delta);
                                    else if (addr.has_pointer()) [[unlikely]]
                                        pointer_deltas[addr.pointer()] += delta;
                                };
                                if (data) {
                                    stake_delta(data, static_cast<int64_t>(data.coin));
                                    if (auto [it, created] = utxo_part.try_emplace(id, std::move(data)); !created) [[unlikely]]
                                        logger::warn("a non-unique TXO {}!", it->first);
                                    else {
                                        try {
                                            undo_capture_t::created(undo, id);
                                        } catch (...) {
                                            utxo_part.erase(it);
                                            throw;
                                        }
                                    }
                                } else {
                                    auto it = utxo_part.find(id);
                                    if (it == utxo_part.end()) [[unlikely]]
                                        throw error{"request to remove an unknown TXO {}!", id};
                                    stake_delta(it->second, -static_cast<int64_t>(it->second.coin));
                                    undo_capture_t::spent(undo, id, std::move(it->second));
                                    utxo_part.erase(it);
                                }
                            };
                            if (utxo_updates.size() == 1) {
                                for (auto &entry: utxo_updates.front().partition(part_idx))
                                    apply(entry.first, entry.second);
                            } else {
                                undo_capture_t::merge(utxo_updates, part_idx, apply);
                            }
                            auto &partitioned_deltas = stake_deltas_by_source[part_idx];
                            for (const auto &[stake_id, delta]: deltas)
                                ++partitioned_deltas.offsets[account_map::partition_idx(stake_id) + 1];
                            for (size_t dest_part_idx = 1; dest_part_idx < partitioned_deltas.offsets.size(); ++dest_part_idx)
                                partitioned_deltas.offsets[dest_part_idx] += partitioned_deltas.offsets[dest_part_idx - 1];
                            auto positions = partitioned_deltas.offsets;
                            partitioned_deltas.values.resize(deltas.size());
                            for (const auto &[stake_id, delta]: deltas) {
                                const auto dest_part_idx = account_map::partition_idx(stake_id);
                                partitioned_deltas.values[positions[dest_part_idx]++] = { stake_id, delta };
                            }
                            pointer_deltas_by_source[part_idx] = std::move(pointer_deltas);
                        }});
                    }
                });
        }
        {
            turbo::timer t { fmt::format("validator epoch {} apply stake delta partitions and destroy utxo update maps", _epoch),
                logger::level::trace };
            _sched.wait_all(stake_task_group,
                [&](const auto &, const auto &submit_f) {
                    for (size_t part_idx = 0; part_idx < num_account_parts; ++part_idx) {
                        size_t num_partial_deltas = 0;
                        for (const auto source: active_parts)
                            num_partial_deltas += stake_deltas_by_source[source].offsets[part_idx + 1]
                                - stake_deltas_by_source[source].offsets[part_idx];
                        if (!num_partial_deltas)
                            continue;
                        submit_f({ 1000, stake_task_group, [this, part_idx, num_partial_deltas, &active_parts,
                                &stake_deltas_by_source, &pool_deltas_by_account_part] {
                            stake_update_map deltas {};
                            deltas.reserve(num_partial_deltas);
                            for (const auto source: active_parts) {
                                const auto &source_deltas = stake_deltas_by_source[source];
                                for (size_t delta_idx = source_deltas.offsets[part_idx];
                                        delta_idx < source_deltas.offsets[part_idx + 1]; ++delta_idx) {
                                    const auto &[stake_id, delta] = source_deltas.values[delta_idx];
                                    _update_stake_delta(deltas, stake_id, delta);
                                }
                            }
                            auto &account_part = _accounts.partition(part_idx);
                            auto &pool_deltas = pool_deltas_by_account_part[part_idx];
                            auto &previous = _undo->stakes[part_idx];
                            previous.reserve(deltas.size());
                            for (const auto &[stake_id, delta]: deltas) {
                                const auto [account, created_account] = account_part.try_emplace(stake_id);
                                auto &acc = account->second;
                                previous.emplace_back(stake_id, created_account ? std::nullopt : std::optional{ acc.stake });
                                if (delta >= 0) {
                                    acc.stake += static_cast<uint64_t>(delta);
                                } else {
                                    const uint64_t dec = static_cast<uint64_t>(-delta);
                                    if (acc.stake < dec) [[unlikely]] {
                                        throw error{"trying to remove from account {} more stake {} than it has: {}",
                                            stake_id, dec, acc.stake};
                                    }
                                    acc.stake -= dec;
                                }
                                if (acc.deleg && _active_pool_params.contains(*acc.deleg)) {
                                    const auto [it, created] = pool_deltas.try_emplace(*acc.deleg, delta);
                                    if (!created) {
                                        it->second += delta;
                                        if (!it->second)
                                            pool_deltas.erase(it);
                                    }
                                }
                            }
                        }});
                    }
                    // The preceding UTXO-partition barrier is the last reader of these maps.
                    // Retire them alongside the stake-delta tasks so both operations share one wait cycle.
                    for (size_t batch_idx = 0; batch_idx < utxo_updates.size(); ++batch_idx) {
                        submit_f({ 1000, stake_task_group, [batch_idx, &utxo_updates] {
                            for (size_t pi = 0; pi < txo_map::num_parts; ++pi)
                                if (!utxo_updates[batch_idx].partition(pi).empty())
                                    utxo_updates[batch_idx].clear_partition(pi);
                        }});
                    }
                });
        }
        utxo_updates.clear();
        {
            pool_delta_map all_pool_deltas {};
            for (const auto &pool_deltas: pool_deltas_by_account_part) {
                for (const auto &[pool_id, delta]: pool_deltas) {
                    const auto [it, created] = all_pool_deltas.try_emplace(pool_id, delta);
                    if (!created) {
                        it->second += delta;
                        if (!it->second)
                            all_pool_deltas.erase(it);
                    }
                }
            }
            for (const auto &[pool_id, delta]: all_pool_deltas) {
                _undo->pools.remember(_active_pool_dist, pool_id);
                if (delta >= 0)
                    _active_pool_dist.add(pool_id, static_cast<uint64_t>(delta));
                else
                    _active_pool_dist.sub(pool_id, static_cast<uint64_t>(-delta));
            }
        }
        {
            pointer_update_map all_pointer_deltas {};
            for (const auto &pointer_deltas: pointer_deltas_by_source) {
                for (const auto &[stake_ptr, delta]: pointer_deltas) {
                    const auto [it, created] = all_pointer_deltas.try_emplace(stake_ptr, delta);
                    if (!created) {
                        it->second += delta;
                        if (!it->second)
                            all_pointer_deltas.erase(it);
                    }
                }
            }
            for (const auto &[stake_ptr, delta]: all_pointer_deltas)
                update_pointer(stake_ptr, delta);
        }
    }

    void state::_process_collateral_use(tx_out_ref_list &&collected_collateral)
    {
        if (!collected_collateral.empty())
            _undo->prepare_partitions();
        for (const auto &txo_id: collected_collateral) {
            const auto it = _utxo.find(txo_id);
            if (it == _utxo.end()) [[unlikely]]
                throw error{"epoch {}: cannot find data about a TXO used as a collateral input: {}", _epoch, txo_id};
            add_fees(it->second.coin);
            if (const auto addr = it->second.addr(); addr.has_stake_id_hybrid()) [[likely]]
                update_stake_id_hybrid(addr.stake_id_hybrid(), -static_cast<int64_t>(it->second.coin));
            _undo->collateral(txo_id, std::move(it->second));
            _utxo.erase(it);
        }
    }

    void state::update_stake(const stake_ident &stake_id, const int64_t delta)
    {
        const auto [it, created] = _accounts.try_emplace(stake_id);
        auto &acc = it->second;
        if (_undo) {
            _undo->stakes[_accounts.partition_idx(stake_id)].emplace_back(stake_id, created ? std::nullopt : std::optional{ acc.stake });
            if (acc.deleg)
                _undo->pools.remember(_active_pool_dist, *acc.deleg);
        }
        if (delta >= 0) {
            acc.stake += static_cast<uint64_t>(delta);
            if (acc.deleg && _active_pool_params.contains(*acc.deleg))
                _active_pool_dist.add(*acc.deleg, static_cast<uint64_t>(delta));
        } else {
            const uint64_t dec = static_cast<uint64_t>(-delta);
            if (acc.stake < dec) [[unlikely]]
                throw error{"trying to remove from account {} more stake {} than it has: {}", stake_id, dec, acc.stake};
            acc.stake -= dec;
            if (acc.deleg && _active_pool_params.contains(*acc.deleg))
                _active_pool_dist.sub(*acc.deleg, static_cast<uint64_t>(-delta));
        }
    }

    void state::update_pointer(const cardano::stake_pointer &ptr, const int64_t delta)
    {
        if (delta) {
            if (_undo)
                _undo->pointers.remember(_stake_pointers, ptr);
            if (delta >= 0)
                _stake_pointers.add(ptr, delta);
            else if (_stake_pointers.contains(ptr))
                _stake_pointers.sub(ptr, static_cast<uint64_t>(-delta));
            else
                logger::warn("epoch: {} skipping an unknown stake pointer: {} delta: {}", _epoch, ptr, cardano::balance_change { delta });
        }
    }

    void state::update_stake_id_hybrid(const cardano::stake_ident_hybrid &stake_id, const int64_t delta)
    {
        if (delta) {
            if (std::holds_alternative<cardano::stake_ident>(stake_id))
                update_stake(std::get<cardano::stake_ident>(stake_id), delta);
            else if (std::holds_alternative<cardano::stake_pointer>(stake_id))
                update_pointer(std::get<cardano::stake_pointer>(stake_id), delta);
            else
                throw error("internal error: an unexpected value for a stake_indent!");
        }
    }

    void state::sub_fees(const uint64_t refund)
    {
        if (_fees_next_reward >= refund) [[likely]]
            _fees_next_reward -= refund;
        else
            throw error{"insufficient fees_next_reward: {} to refund {}", _fees_next_reward, refund};
        if (_fees_utxo >= refund) [[likely]]
            _fees_utxo -= refund;
        else
            throw error{"insufficient fees_utxo: {} to refund {}", _fees_utxo, refund};
    }

    void state::add_fees(const uint64_t amount)
    {
        _fees_next_reward += amount;
        _fees_utxo += amount;
    }
