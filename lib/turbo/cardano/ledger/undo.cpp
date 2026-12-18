/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/dijkstra.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/ledger/undo.hpp>
#include <turbo/common/numeric-cast.hpp>
#include <turbo/zpp.hpp>
#include <atomic>
#include <ranges>

namespace turbo::cardano::ledger {
    // Keep ZPP's four-byte length prefix and reject narrowing before writing it.
    struct undo_lengths_t: ::zpp::bits::option<undo_lengths_t> {
        struct default_size_type {
            uint32_t value{};

            default_size_type() =default;
            explicit default_size_type(size_t size): value{ numeric_cast<uint32_t>(size) } {}

            static constexpr auto serialize(auto &archive, auto &self)
            {
                return archive(self.value);
            }
        };
    };

    static void encode_undo(auto &dest, const auto &data)
    {
        ::zpp::bits::out out{ dest, undo_lengths_t{} };
        out(data).or_throw();
    }

    struct undo_data_t {
        update_scope_t scope;
        uint64_t epoch, begin_offset, end_offset, previous_tip, tip;
        size_t era_count;
        uint64_t epoch_slot, past_deadline, fees_next_reward, fees_utxo, deposited, treasury;
        uint64_t delta_treasury, delta_reserves, reward_pot;
        bool snapshot_ready, rewards_ready, likelihoods_empty;
        undo_capture_t capture{};
        before_images_t<decltype(shelley::state::_accounts)> accounts{};
        before_images_t<ptr_to_stake_map> pointers{};
        before_images_t<pool_info_map> active_params{}, future_params{};
        before_images_t<pool_retiring_map> retiring{};
        before_images_t<pool_deposit_map> pool_deposits{};
        before_images_t<pool_vrf_key_hash_map> vrf_keys{};
        before_images_t<stake_distribution> instant_reserves{}, instant_treasury{};
        before_images_t<std::map<pool_hash, param_update>> proposals{}, future_proposals{};

        struct delegates_t {
            future_shelley_delegate_map future;
            shelley_delegate_map active;
            shelley_delegate_schedule schedule;
        };
        std::optional<delegates_t> genesis{};
        struct membership_t {
            stake_ident id;
            bool present;
        };
        std::map<pool_hash, std::vector<membership_t>> pool_links{};
        std::set<pool_hash> absent_pools{};

        uint64_t donations = 0, dormant_epochs = 0;
        bool saved_expiries = false;
        decltype(conway::state::_certificate_tx) certificate_tx{};
        decltype(conway::state::_pending_drep_removals) pending_removals{};
        before_images_t<conway::committee_t::member_key_map> committee{};
        before_images_t<conway::drep_info_map> dreps{};
        std::map<credential_t, std::pair<optional_anchor_t, size_t>> drep_updates{};
        std::map<credential_t, uint64_t> expiries{};
        std::map<credential_t, std::vector<membership_t>> drep_links{};
        std::vector<gov_action_id_t> new_actions{};
        struct votes_t {
            before_images_t<decltype(conway::gov_action_state_t::committee_votes)> committee{};
            before_images_t<decltype(conway::gov_action_state_t::drep_votes)> dreps{};
            before_images_t<decltype(conway::gov_action_state_t::pool_votes)> pools{};
        };
        std::map<gov_action_id_t, votes_t> changed_votes{};
        std::optional<conway::state::ratify_state_t> ratification{};

        struct vrf_undo_t {
            vrf_nonce epoch, evolving, candidate, lab;
            std::optional<vrf_nonce> previous;
            nonce previous_lab;
            uint64_t slot, max_slot;
            before_images_t<shelley::vrf_state::pool_update_map> counters{};

            static constexpr auto serialize(auto &archive, auto &v)
            {
                return archive(v.epoch, v.evolving, v.candidate, v.lab, v.previous, v.previous_lab,
                    v.slot, v.max_slot, v.counters);
            }
        };
        std::optional<vrf_undo_t> vrf{};
        std::vector<uint8_vector> epoch_fields{};
        uint64_t end_epoch = 0;

        undo_data_t() =default;

        static constexpr auto serialize(auto &archive, auto &v)
        {
            return archive(v.scope, v.epoch, v.begin_offset, v.end_offset, v.previous_tip, v.tip, v.era_count,
                v.epoch_slot, v.past_deadline, v.fees_next_reward, v.fees_utxo, v.deposited, v.treasury,
                v.delta_treasury, v.delta_reserves, v.reward_pot, v.snapshot_ready, v.rewards_ready,
                v.likelihoods_empty, v.capture, v.accounts, v.pointers, v.active_params, v.future_params,
                v.retiring, v.pool_deposits, v.vrf_keys, v.instant_reserves, v.instant_treasury,
                v.proposals, v.future_proposals, v.genesis, v.pool_links, v.absent_pools, v.donations,
                v.dormant_epochs, v.certificate_tx, v.pending_removals, v.committee, v.dreps, v.drep_updates,
                v.expiries, v.drep_links, v.new_actions, v.changed_votes, v.ratification, v.vrf,
                v.epoch_fields, v.end_epoch);
        }

        void remember_vrf(const shelley::vrf_state &v, const std::vector<index::vrf::item> *items)
        {
            vrf.emplace(v._nonce_epoch, v._nonce_evolving, v._nonce_candidate, v._lab_prev_hash,
                v._nonce_previous_epoch, v._prev_epoch_lab_prev_hash, v._slot_last, v._max_epoch_slot);
            if (items) {
                for (const auto &item: *items) {
                    const auto it = v._kes_counters.find(item.pool_id);
                    if (it == v._kes_counters.end() || it->second != item.kes_counter)
                        vrf->counters.remember(v._kes_counters, item.pool_id);
                }
            }
        }

        void restore_vrf(shelley::vrf_state &v)
        {
            v._nonce_epoch = vrf->epoch;
            v._nonce_evolving = vrf->evolving;
            v._nonce_candidate = vrf->candidate;
            v._lab_prev_hash = vrf->lab;
            v._nonce_previous_epoch = vrf->previous;
            v._prev_epoch_lab_prev_hash = vrf->previous_lab;
            v._slot_last = vrf->slot;
            v._max_epoch_slot = vrf->max_slot;
            vrf->counters.restore(v._kes_counters);
        }

        static void visit_epoch_fields(shelley::state &s, const auto &visit)
        {
            visit(s._pulsing_snapshot_slot);
            visit(s._reward_pulsing_snapshot);
            visit(s._active_pool_dist);
            visit(s._blocks_current);
            visit(s._blocks_before);
            visit(s._reserves);
            visit(s._mark);
            visit(s._set);
            visit(s._go);
            visit(s._delta_fees);
            visit(s._ppups);
            visit(s._ppups_future);
            visit(s._stake_pointers);
            visit(s._instant_rewards_reserves);
            visit(s._instant_rewards_treasury);
            visit(s._active_pool_params);
            visit(s._future_pool_params);
            visit(s._pools_retiring);
            visit(s._pool_deposits);
            visit(s._pool_vrf_key_hashes);
            visit(s._params);
            visit(s._params_prev);
            visit(s._nonmyopic);
            visit(s._nonmyopic_reward_pot);
            visit(s._potential_rewards);
            visit(s._nonmyopic_next);
            visit(s._operating_stake_dist);
            if (auto *gov = dynamic_cast<conway::state *>(&s)) {
                visit(gov->_enact_state);
                visit(gov->_ratify_state);
                visit(gov->_pulsing_data);
                visit(gov->_committee_hot_keys);
                visit(gov->_drep_state);
                visit(gov->_proposals);
                visit(gov->_conway_start_epoch);
                visit(gov->_ratify_ready);
            }
        }

        void remember_epoch(shelley::state &s)
        {
            remember_genesis(s);
            capture.outputs.resize(txo_map::num_parts);
            capture.rotations.resize(s._accounts.num_parts);
            size_t count = 0;
            visit_epoch_fields(s, [&](auto &) { ++count; });
            epoch_fields.resize(count);
            const std::string group{ "ledger-state:epoch-undo" };
            s._run_partitions(group, [&](const auto &submit) {
                size_t index = 0;
                visit_epoch_fields(s, [&](auto &field) {
                    submit({ 1000, group, [this, &field, i=index++] {
                        encode_undo(epoch_fields[i], field);
                    }});
                });
                for (size_t pi = 0; pi < capture.rotations.size(); ++pi) {
                    submit({ 1000, group, [this, &s, pi] {
                        const auto &part = s._accounts.partition(pi);
                        auto &rewards = capture.rotations[pi].rewards;
                        rewards.reserve(part.size());
                        for (const auto &[id, acc]: part)
                            rewards.emplace_back(acc.reward);
                    }});
                }
            });
        }

        void restore_epoch(shelley::state &s)
        {
            s._epoch = epoch;
            const std::string group{ "ledger-state:restore-epoch" };
            s._run_partitions(group, [&](const auto &submit) {
                size_t index = 0;
                visit_epoch_fields(s, [&](auto &field) {
                    submit({ 1000, group, [this, &field, i=index++] {
                        if constexpr (requires { field.clear(); })
                            field.clear();
                        zpp::deserialize(field, epoch_fields.at(i));
                    }});
                });
                for (size_t pi = 0; pi < capture.rotations.size(); ++pi) {
                    submit({ 1000, group, [this, &s, pi] {
                        capture.rotations[pi].restore(s._accounts.partition(pi));
                    }});
                }
            });
            for (const auto &[pool, ids]: capture.retired_pools) {
                auto &delegators = s._active_inv_delegs[pool];
                for (const auto &id: ids) {
                    delegators.emplace(id);
                    s._accounts.at(id).deleg = pool;
                }
            }
            for (const auto &[id, vote]: capture.revoked_votes)
                s._accounts.at(id).vote_deleg = vote;
        }

        undo_data_t(update_scope_t granularity, uint64_t previous, size_t eras, const shelley::state &s):
            scope{ granularity }, epoch{ s._epoch }, begin_offset{ s._end_offset }, end_offset{ begin_offset },
            previous_tip{ previous }, tip{}, era_count{ eras }, epoch_slot{ s._epoch_slot },
            past_deadline{ s._blocks_past_voting_deadline }, fees_next_reward{ s._fees_next_reward },
            fees_utxo{ s._fees_utxo }, deposited{ s._deposited }, treasury{ s._treasury },
            delta_treasury{ s._delta_treasury }, delta_reserves{ s._delta_reserves }, reward_pot{ s._reward_pot },
            snapshot_ready{ s._reward_pulsing_snapshot_ready }, rewards_ready{ s._rewards_ready },
            likelihoods_empty{ s._nonmyopic_next.empty() }
        {}

        void remember_updates(const shelley::state &s, const updates_t &updates, const uint64_t tick)
        {
            if (scope == update_scope_t::block && updates.blocks.size() != 1) [[unlikely]]
                throw error("a block undo requires exactly one block");
            std::optional<uint64_t> chunk;
            const auto check_slot = [&](uint64_t number) {
                const slot location{ number, s._cfg };
                if (location.epoch() != epoch) [[unlikely]]
                    throw error{"slot {} outside undo epoch {}", number, epoch};
                if (scope == update_scope_t::chunk) {
                    const auto id = location.chunk_id();
                    if (chunk && *chunk != id) [[unlikely]]
                        throw error("update spans multiple chunks");
                    chunk = id;
                }
                if (scope == update_scope_t::block && number != updates.blocks.front().slot) [[unlikely]]
                    throw error("timed update outside undo block");
                return location;
            };
            auto last = std::max(epoch_slot, tick);
            for (const auto &block: updates.blocks)
                last = std::max(last, check_slot(block.slot).epoch_slot());
            if (!s._future_shelley_delegs.empty())
                remember_genesis(s);
            const auto *gov = dynamic_cast<const conway::state *>(&s);
            if (gov) {
                donations = gov->_donations;
                dormant_epochs = gov->_num_dormant_epochs;
                certificate_tx = gov->_certificate_tx;
                pending_removals = gov->_pending_drep_removals;
                for (const auto &[id, delegators]: pending_removals)
                    remember_removal(*gov, id, delegators);
                if (epoch_fields.empty() && !gov->_ratify_ready && last >= s._cfg.shelley_rewards_ready_slot)
                    ratification.emplace(gov->_ratify_state);
            }
            for (const auto &event: updates.timed) {
                check_slot(event.loc.slot);
                std::visit([&](const auto &item) { remember(s, gov, event.loc, item); }, event.update);
            }
        }

        void remember_genesis(const shelley::state &s)
        {
            if (!genesis)
                genesis.emplace(s._future_shelley_delegs, s._shelley_delegs, s._shelley_delegs_schedule);
        }

        void remember_pool(const shelley::state &s, const pool_hash &pool, const stake_ident *id=nullptr)
        {
            capture.pools.remember(s._active_pool_dist, pool);
            const auto it = s._active_inv_delegs.find(pool);
            if (it == s._active_inv_delegs.end())
                absent_pools.emplace(pool);
            else if (id)
                pool_links[pool].emplace_back(*id, it->second.contains(*id));
        }

        void remember_drep_link(const conway::state &gov, const drep_t &drep, const stake_ident &id)
        {
            if (const auto *key = std::get_if<credential_t>(&drep.val)) {
                if (const auto it = gov._drep_state.find(*key); it != gov._drep_state.end())
                    drep_links[*key].emplace_back(id, it->second.delegs.contains(id));
            }
        }

        void remember_account(const shelley::state &s, const conway::state *gov, const stake_ident &id)
        {
            if (const auto &old = accounts.remember(s._accounts, id)) {
                if (old->ptr)
                    pointers.remember(s._ptr_to_stake, *old->ptr);
                if (old->deleg)
                    remember_pool(s, *old->deleg, &id);
                if (gov && old->vote_deleg)
                    remember_drep_link(*gov, *old->vote_deleg, id);
            }
        }

        void remember_removal(const conway::state &gov, const credential_t &id, const auto &delegators)
        {
            for (const auto &stake: delegators)
                accounts.remember(gov._accounts, stake);
            for (const auto &[action, proposal]: gov._proposals)
                if (proposal.drep_votes.contains(id))
                    changed_votes[action].dreps.remember(proposal.drep_votes, id);
        }

        void remember(const shelley::state &s, const conway::state *gov, const cert_loc_t &loc, const auto &item)
        {
            using item_t = std::remove_cvref_t<decltype(item)>;
            if constexpr (requires { item.stake_id; }) {
                remember_account(s, gov, item.stake_id);
                if constexpr (std::same_as<item_t, stake_reg_cert> || std::same_as<item_t, reg_cert>
                        || std::same_as<item_t, stake_reg_deleg_cert> || std::same_as<item_t, vote_reg_deleg_cert>
                        || std::same_as<item_t, stake_vote_reg_deleg_cert>)
                    pointers.remember(s._ptr_to_stake, { loc.slot, loc.tx_idx, loc.cert_idx });
                if constexpr (requires { item.pool_id; })
                    remember_pool(s, item.pool_id, &item.stake_id);
                if constexpr (requires { item.drep; }) {
                    if (gov)
                        remember_drep_link(*gov, item.drep, item.stake_id);
                }
            } else if constexpr (std::same_as<item_t, pool_reg_cert>) {
                remember_pool(s, item.pool_id);
                active_params.remember(s._active_pool_params, item.pool_id);
                const auto &future = future_params.remember(s._future_pool_params, item.pool_id);
                retiring.remember(s._pools_retiring, item.pool_id);
                pool_deposits.remember(s._pool_deposits, item.pool_id);
                if (s._params.protocol_ver.major >= 11) {
                    vrf_keys.remember(s._pool_vrf_key_hashes, item.params.vrf_vkey);
                    if (future)
                        vrf_keys.remember(s._pool_vrf_key_hashes, future->params.vrf_vkey);
                }
            } else if constexpr (std::same_as<item_t, pool_retire_cert>) {
                retiring.remember(s._pools_retiring, item.pool_id);
            } else if constexpr (std::same_as<item_t, genesis_deleg_cert>) {
                remember_genesis(s);
            } else if constexpr (std::same_as<item_t, instant_reward_cert>) {
                for (const auto &[id, amount]: item.rewards) {
                    if (item.source == reward_source::reserves)
                        instant_reserves.remember(s._instant_rewards_reserves, id);
                    else
                        instant_treasury.remember(s._instant_rewards_treasury, id);
                }
            } else if constexpr (std::same_as<item_t, param_update_proposal> || std::same_as<item_t, param_update_vote>) {
                proposals.remember(s._ppups, item.key_id);
                future_proposals.remember(s._ppups_future, item.key_id);
            } else if (gov) {
                remember_governance(*gov, item);
            }
        }

        void remember_governance(const conway::state &gov, const auto &item)
        {
            using item_t = std::remove_cvref_t<decltype(item)>;
            const auto expiry = [&](const credential_t &id) {
                if (const auto it = gov._drep_state.find(id); it != gov._drep_state.end())
                    expiries.try_emplace(id, it->second.expire_epoch);
            };
            const auto wake = [&] {
                if (dormant_epochs && !saved_expiries) {
                    for (const auto &[id, drep]: gov._drep_state)
                        expiries.try_emplace(id, drep.expire_epoch);
                    saved_expiries = true;
                }
            };
            if constexpr (requires { item.cold_id; }) {
                committee.remember(gov._committee_hot_keys, item.cold_id);
            } else if constexpr (std::same_as<item_t, update_drep_cert>) {
                if (const auto it = gov._drep_state.find(item.drep_id); it != gov._drep_state.end()) {
                    drep_updates.try_emplace(item.drep_id, it->second.anchor, it->second.num_updates);
                    expiries.try_emplace(item.drep_id, it->second.expire_epoch);
                }
            } else if constexpr (requires { item.drep_id; }) {
                const auto &old = dreps.remember(gov._drep_state, item.drep_id);
                if constexpr (std::same_as<item_t, unreg_drep_cert>) {
                    if (old)
                        remember_removal(gov, item.drep_id, old->delegs);
                }
            } else if constexpr (std::same_as<item_t, index::timed_update::conway_tx_prelude>) {
                if (gov._params.protocol_ver.major >= 11) {
                    if (item.has_proposals)
                        wake();
                    for (const auto &id: item.voting_dreps)
                        expiry(id);
                    for (const auto &withdrawal: item.withdrawals)
                        remember_account(gov, &gov, static_cast<stake_ident>(withdrawal.reward_id));
                }
            } else if constexpr (std::same_as<item_t, proposal_t>) {
                if (gov._params.protocol_ver.major < 11)
                    wake();
                if (!gov._proposals.contains(item.id))
                    new_actions.emplace_back(item.id);
            } else if constexpr (std::same_as<item_t, cardano::conway::vote_info_t>) {
                const auto &v = item.voter;
                const credential_t who{ v.hash, v.type == voter_t::drep_script || v.type == voter_t::const_comm_script };
                const auto is_drep = v.type == voter_t::drep_key || v.type == voter_t::drep_script;
                if (is_drep)
                    expiry(who);
                if (const auto it = gov._proposals.find(item.action_id); it != gov._proposals.end()) {
                    auto &previous = changed_votes[item.action_id];
                    if (is_drep)
                        previous.dreps.remember(it->second.drep_votes, who);
                    else if (v.type == voter_t::pool_key)
                        previous.pools.remember(it->second.pool_votes, v.hash);
                    else
                        previous.committee.remember(it->second.committee_votes, who);
                }
            }
        }

        static void restore_links(auto &set, const std::vector<membership_t> &links)
        {
            for (const auto &[id, present]: links) {
                if (present)
                    set.emplace(id);
                else
                    set.erase(id);
            }
        }

        void restore_governance(conway::state &gov)
        {
            gov._donations = donations;
            gov._num_dormant_epochs = dormant_epochs;
            gov._certificate_tx = certificate_tx;
            gov._pending_drep_removals = std::move(pending_removals);
            committee.restore(gov._committee_hot_keys);
            dreps.restore(gov._drep_state);
            for (auto &[id, previous]: drep_updates) {
                auto &drep = gov._drep_state.at(id);
                drep.anchor = std::move(previous.first);
                drep.num_updates = previous.second;
            }
            for (const auto &[id, expiry]: expiries)
                gov._drep_state.at(id).expire_epoch = expiry;
            for (const auto &[id, links]: drep_links)
                restore_links(gov._drep_state.at(id).delegs, links);
            for (const auto &id: new_actions)
                gov._proposals.erase(id);
            for (auto &[id, previous]: changed_votes) {
                auto &action = gov._proposals.at(id);
                previous.committee.restore(action.committee_votes);
                previous.dreps.restore(action.drep_votes);
                previous.pools.restore(action.pool_votes);
            }
            if (ratification) {
                gov._ratify_state = std::move(*ratification);
                gov._ratify_ready = false;
            }
        }

        void restore_partitions(shelley::state &s)
        {
            const std::string group{ "ledger-state:undo" };
            s._run_partitions(group, [&](const auto &submit) {
                for (auto &part: capture.outputs) {
                    if (part.del.empty() && part.add.empty())
                        continue;
                    submit({ 1000, group, [&s, &part] {
                        const auto &first = part.del.empty() ? part.add.front().first : part.del.front();
                        auto &storage = s._utxo.partition(txo_map::partition_idx(first));
                        for (const auto &id: part.del)
                            storage.erase(id);
                        for (auto &[id, data]: part.add)
                            storage.insert_or_assign(id, std::move(data));
                    }});
                }
                for (auto &part: capture.stakes) {
                    if (part.empty())
                        continue;
                    submit({ 1000, group, [&s, &part] {
                        auto &storage = s._accounts.partition(s._accounts.partition_idx(part.front().first));
                        for (const auto &[id, stake]: std::views::reverse(part)) {
                            if (stake)
                                storage.at(id).stake = *stake;
                            else
                                storage.erase(id);
                        }
                    }});
                }
            });
        }

        void restore(shelley::state &s)
        {
            if (!capture.outputs.empty() || !capture.stakes.empty())
                restore_partitions(s);
            s._end_offset = begin_offset;
            s._epoch_slot = epoch_slot;
            s._blocks_past_voting_deadline = past_deadline;
            s._fees_next_reward = fees_next_reward;
            s._fees_utxo = fees_utxo;
            s._deposited = deposited;
            s._treasury = treasury;
            s._delta_treasury = delta_treasury;
            s._delta_reserves = delta_reserves;
            s._reward_pot = reward_pot;
            if (!snapshot_ready && s._reward_pulsing_snapshot_ready)
                s._reward_pulsing_snapshot.clear();
            s._reward_pulsing_snapshot_ready = snapshot_ready;
            if (!rewards_ready && s._rewards_ready)
                s._potential_rewards.clear();
            if (likelihoods_empty)
                s._nonmyopic_next.clear();
            s._rewards_ready = rewards_ready;
            if (!epoch_fields.empty())
                restore_epoch(s);
            accounts.restore(s._accounts);
            pointers.restore(s._ptr_to_stake);
            capture.blocks.restore(s._blocks_current);
            capture.pools.restore(s._active_pool_dist);
            capture.pointers.restore(s._stake_pointers);
            for (const auto &[pool, links]: pool_links)
                restore_links(s._active_inv_delegs.at(pool), links);
            for (const auto &pool: absent_pools)
                s._active_inv_delegs.erase(pool);
            active_params.restore(s._active_pool_params);
            future_params.restore(s._future_pool_params);
            retiring.restore(s._pools_retiring);
            pool_deposits.restore(s._pool_deposits);
            vrf_keys.restore(s._pool_vrf_key_hashes);
            instant_reserves.restore(s._instant_rewards_reserves);
            instant_treasury.restore(s._instant_rewards_treasury);
            proposals.restore(s._ppups);
            future_proposals.restore(s._ppups_future);
            if (genesis) {
                s._future_shelley_delegs = std::move(genesis->future);
                s._shelley_delegs = std::move(genesis->active);
                s._shelley_delegs_schedule = std::move(genesis->schedule);
                s._recompute_caches();
            }
            if (auto *gov = dynamic_cast<conway::state *>(&s))
                restore_governance(*gov);
        }
    };

    update_undo_t::update_undo_t(std::unique_ptr<undo_data_t> data): _data{ std::move(data) } {}
    update_undo_t::update_undo_t(update_undo_t &&) noexcept =default;
    update_undo_t &update_undo_t::operator=(update_undo_t &&) noexcept =default;
    update_undo_t::~update_undo_t() =default;

    update_scope_t update_undo_t::scope() const { return _data->scope; }
    uint64_t update_undo_t::epoch() const { return _data->epoch; }
    uint64_t update_undo_t::begin_offset() const { return _data->begin_offset; }
    uint64_t update_undo_t::end_offset() const { return _data->end_offset; }
    std::span<const utxo_undo_partition_t> update_undo_t::utxos() const { return _data->capture.outputs; }

    uint8_vector update_undo_t::encode() const
    {
        uint8_vector result;
        encode_undo(result, *_data);
        return result;
    }

    update_undo_t update_undo_t::decode(const buffer bytes)
    {
        auto data = std::make_unique<undo_data_t>();
        if (zpp::deserialize(*data, bytes) != bytes.size() || !data->tip) [[unlikely]]
            throw error("invalid ledger undo record");
        return update_undo_t{ std::move(data) };
    }

    update_undo_t state::start_epoch(const std::optional<uint64_t> next)
    {
        return _apply(update_scope_t::epoch, {}, [&] { _start_epoch(next); }, { .boundary=true });
    }

    update_undo_t state::vrf_process_updates(const std::vector<index::vrf::item> &updates)
    {
        return _apply(update_scope_t::epoch, {}, [&] { _vrf_state->process_updates(updates); }, { .vrf=&updates });
    }

    update_undo_t state::_apply(const update_scope_t scope, const updates_t &updates,
        const std::function<void()> &apply, const undo_options_t options)
    {
        if (_state->_undo) [[unlikely]]
            throw error("nested ledger update");
        static std::atomic_uint64_t next_tip{ 1 };
        auto data = std::make_unique<undo_data_t>(scope, _undo_tip, _eras.size(), *_state);
        if (options.boundary)
            data->remember_epoch(*_state);
        if (!options.vrf)
            data->remember_updates(*_state, updates, options.complete_pulsers ? _cfg.shelley_rewards_ready_slot : options.tick);
        if (options.boundary || options.vrf)
            data->remember_vrf(*_vrf_state, options.vrf);
        _state->_undo = &data->capture;
        try {
            apply();
            data->capture.compact();
        } catch (...) {
            _state->_undo = nullptr;
            _restore(*data);
            throw;
        }
        _state->_undo = nullptr;
        data->end_offset = end_offset();
        data->end_epoch = epoch();
        auto current = next_tip.load(std::memory_order_relaxed);
        do {
            data->tip = std::max(current, data->previous_tip + 1);
        } while (!next_tip.compare_exchange_weak(current, data->tip + 1, std::memory_order_relaxed));
        _undo_tip = data->tip;
        return update_undo_t{ std::move(data) };
    }

    void state::_restore(undo_data_t &data)
    {
        if (!data.epoch_fields.empty()) {
            if (data.era_count < 5 && dynamic_cast<alonzo::state *>(_state.get())) {
                _state = std::make_unique<shelley::state>(std::move(*_state));
                _vrf_state = std::make_unique<shelley::vrf_state>(std::move(*_vrf_state));
            } else if (data.era_count == 5 && dynamic_cast<babbage::state *>(_state.get())) {
                _state = std::make_unique<alonzo::state>(std::move(dynamic_cast<alonzo::state &>(*_state)));
                _vrf_state = std::make_unique<alonzo::vrf_state>(std::move(dynamic_cast<alonzo::vrf_state &>(*_vrf_state)));
            } else if (data.era_count == 6 && dynamic_cast<conway::state *>(_state.get())) {
                _state = std::make_unique<babbage::state>(std::move(dynamic_cast<babbage::state &>(*_state)));
                _vrf_state = std::make_unique<babbage::vrf_state>(std::move(dynamic_cast<babbage::vrf_state &>(*_vrf_state)));
            } else if (data.era_count == 7 && dynamic_cast<dijkstra::state *>(_state.get())) {
                _state = std::make_unique<conway::state>(std::move(dynamic_cast<conway::state &>(*_state)));
            }
        }
        if (data.vrf)
            data.restore_vrf(*_vrf_state);
        if (!data.vrf || !data.epoch_fields.empty())
            data.restore(*_state);
        _eras.resize(data.era_count);
        _undo_tip = data.previous_tip;
    }

    void state::rollback(update_undo_t &&undo)
    {
        if (!undo._data || _undo_tip != undo._data->tip || epoch() != undo._data->end_epoch || end_offset() != undo.end_offset()) [[unlikely]]
            throw error("undo record does not match the current ledger tip");
        auto data = std::move(undo._data);
        _restore(*data);
    }
}
