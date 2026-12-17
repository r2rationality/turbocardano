/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Utxo.
// Included at class scope by lib/turbo/txwit/validator.cpp.

            // Valid updates read the ordered CERTS state. Only invalid transactions need a sparse overlay.
            struct deposit_observation_view {
                const state &ledger;
                batch_info::invalid_deposit_view *overlay = nullptr;

                void add_stake(const stake_ident &id, uint64_t amount)
                {
                    if (overlay)
                        stake(id) += amount;
                }

                void add_drep(const credential_t &id, uint64_t amount)
                {
                    if (overlay)
                        drep(id) += amount;
                }

                std::optional<rules::amount_sum> take_stake(const stake_ident &id)
                {
                    if (overlay)
                        return std::exchange(stake(id), 0);
                    if (ledger.has_stake(id))
                        return ledger.stake_deposit(id);
                    return {};
                }

                std::optional<rules::amount_sum> take_drep(const credential_t &id)
                {
                    if (overlay)
                        return std::exchange(drep(id), 0);
                    const auto amount = ledger.drep_deposit(id);
                    if (amount || ledger.has_drep(id))
                        return amount;
                    return {};
                }

                bool add_pool(const pool_hash &id, uint64_t)
                {
                    if (!overlay)
                        return !ledger.has_pool(id);
                    const auto [it, added] = overlay->pools.try_emplace(id, true);
                    return added && !ledger.has_pool(id);
                }

                void add_proposal(const gov_action_id_t &, uint64_t) {}

            private:
                rules::amount_sum &stake(const stake_ident &id)
                {
                    auto [it, added] = overlay->stake.try_emplace(id);
                    if (added && ledger.has_stake(id))
                        it->second = ledger.stake_deposit(id);
                    return it->second;
                }

                rules::amount_sum &drep(const credential_t &id)
                {
                    auto [it, added] = overlay->drep.try_emplace(id);
                    if (added)
                        it->second = ledger.drep_deposit(id);
                    return it->second;
                }
            };

            void _observe_deposit_effects(batch_info &part, const timed_update_info_t &upd, const timed_update_t &event) const
            {
                if (!upd.has_tx_loc)
                    return;
                if (upd.apply && _st.params().protocol_ver.major < 9) {
                    _observe_legacy_deposits(part, upd, event);
                    return;
                }
                auto &overlay = part.invalid_deposits;
                if (!upd.apply && (!overlay.tx || *overlay.tx != upd.tx_loc)) {
                    overlay = {};
                    overlay.tx = upd.tx_loc;
                }
                deposit_observation_view view { _st, upd.apply ? nullptr : &overlay };
                const auto change = std::visit([&](const auto &c) -> deposit_info_t {
                    return rules::certificate_deposits(c, _st.params(), view, upd.apply);
                }, event.update);
                if (!change.empty())
                    part.tx_deposits[upd.tx_loc] += change;
            }

            void _observe_legacy_deposits(batch_info &part, const timed_update_info_t &upd, const timed_update_t &event) const
            {
                std::visit([&](const auto &c) {
                    using T = std::decay_t<decltype(c)>;
                    if constexpr (std::is_same_v<T, stake_reg_cert>) {
                        if (!_st.has_stake(c.stake_id))
                            part.tx_deposits[upd.tx_loc].out_coin += _st.params().key_deposit;
                    } else if constexpr (std::is_same_v<T, reg_cert>
                            || std::is_same_v<T, stake_reg_deleg_cert>
                            || std::is_same_v<T, vote_reg_deleg_cert>
                            || std::is_same_v<T, stake_vote_reg_deleg_cert>) {
                        if (!_st.has_stake(c.stake_id))
                            part.tx_deposits[upd.tx_loc].out_coin += c.deposit;
                    } else if constexpr (std::is_same_v<T, stake_dereg_cert>) {
                        part.tx_deposits[upd.tx_loc].in_coin += _st.params().key_deposit;
                    } else if constexpr (std::is_same_v<T, unreg_cert>) {
                        part.tx_deposits[upd.tx_loc].in_coin += c.deposit;
                    } else if constexpr (std::is_same_v<T, pool_reg_cert>) {
                        if (!_st.has_pool(c.pool_id))
                            part.tx_deposits[upd.tx_loc].out_coin += _st.params().pool_deposit;
                    } else if constexpr (std::is_same_v<T, reg_drep_cert>) {
                        if (!_st.has_drep(c.drep_id))
                            part.tx_deposits[upd.tx_loc].out_coin += c.deposit;
                    } else if constexpr (std::is_same_v<T, unreg_drep_cert>) {
                        part.tx_deposits[upd.tx_loc].in_coin += c.deposit;
                    }
                }, event.update);
            }
