/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at namespace scope by lib/turbo/cardano/ledger/shelley.cpp.

    void state::_process_timed_update(tx_out_ref_list &collected_collateral, uint64_t &collateral_refund, timed_update_t &&upd)
    {
        std::visit([&](const auto &u) {
            using T = std::decay_t<decltype(u)>;
            if constexpr (std::is_same_v<T, index::timed_update::stake_withdraw>) {
                withdraw_reward(u.stake_id, u.amount);
            } else if constexpr (std::is_same_v<T, param_update_proposal>) {
                propose_update(upd.loc.slot, u);
            } else if constexpr (std::is_same_v<T, param_update_vote>) {
                proposal_vote(upd.loc.slot, u);
            } else if constexpr (std::is_same_v<T, index::timed_update::collected_collateral_input>) {
                collected_collateral.emplace_back(u.tx_hash, u.txo_idx);
            } else if constexpr (std::is_same_v<T, index::timed_update::collected_collateral_refund>) {
                collateral_refund += u.refund;
            } else if constexpr (std::is_same_v<T, stake_reg_cert>
                || std::is_same_v<T, stake_dereg_cert>
                || std::is_same_v<T, stake_deleg_cert>
                || std::is_same_v<T, pool_reg_cert>
                || std::is_same_v<T, pool_retire_cert>
                || std::is_same_v<T, genesis_deleg_cert>
                || std::is_same_v<T, instant_reward_cert>) {
                process_cert(cert_t { u }, upd.loc);
            } else {
                throw error{"unsupported timed update: {}", typeid(u).name()};
            }
        }, upd.update);
    }

    std::pair<tx_out_ref_list, uint64_t> state::_process_timed_updates(timed_update_list &&timed_updates, const update_options_t &options)
    {
        timer tp { fmt::format("validator epoch: {} process {} timed updates", _epoch, timed_updates.size()) };
        std::vector<tx_out_ref> collected_collateral {};
        uint64_t collateral_refund = 0;
        rules::apply_ledger_updates(timed_updates,
            [](const auto &upd) { return upd.loc; }, [&](auto &upd) {
                if (!options.before_event || options.before_event(&upd - timed_updates.data(), upd))
                    _process_timed_update(collected_collateral, collateral_refund, std::move(upd));
            }, [&] { finish_transaction(); });
        return { std::move(collected_collateral), collateral_refund };
    }
