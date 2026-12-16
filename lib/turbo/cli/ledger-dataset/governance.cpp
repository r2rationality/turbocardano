/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "state.hpp"
#include <turbo/cardano/ledger/updates.hpp>
#include <turbo/cardano/ledger/rules/ledger/transaction.hpp>

namespace turbo::cli::ledger_dataset {
    gov_action_id_t action_id(const value &v)
    {
        return { hash_of<tx_hash>(v[0]), numeric_cast<uint16_t>(v[1].u()) };
    }

    static value encode(const gov_action_id_t &id)
    {
        return array({ id_of(id.tx_id), id.idx });
    }

    static constitution_t constitution(const value &hash, const value &policy)
    {
        constitution_t result {};
        result.anchor.hash = hash_of<datum_hash>(hash);
        if (!policy.null())
            result.policy_id = hash_of(policy);
        return result;
    }

    // Native enactment keys withdrawals by credential. Preserve the abstract network in the unused hash prefix.
    static reward_id_t withdrawal(const value &address)
    {
        auto id = reward(address);
        id[1] = id.network_id();
        return id;
    }

    static gov_action_t action(const value &v, const value &parent, const value &policy={}, std::optional<uint8_t> network={})
    {
        using A = gov_action_t;
        const auto prev = action_id(parent);
        optional_script_t script {};
        if (!policy.null())
            script = hash_of(policy);
        switch (v[0].u()) {
            case 0: {
                A::parameter_change_t a { prev, {}, script };
                for (size_t i = 0; i < v[1].items.size(); ++i) {
                    const auto &field = v[1][i];
                    if (field.null())
                        continue;
                    switch (i) {
                        case 1: a.update.max_transaction_size = numeric_cast<uint32_t>(field.u()); break;
                        case 8: a.update.min_fee_a = field.u(); break;
                        case 24: a.update.n_opt = field.u(); break;
                        case 30: a.update.gov_action_deposit = field.u(); break;
                        case 32: a.update.drep_activity = numeric_cast<uint32_t>(field.u()); break;
                        default: throw unsupported { "protocol update field " + std::to_string(i) };
                    }
                }
                return { a };
            }
            case 1: return { A::hard_fork_init_t { prev, { { v[1][0].u(), v[1][1].u() } } } };
            case 2: {
                A::treasury_withdrawals_t a { {}, script };
                for (const auto &pair: v[1].items) {
                    auto addr = network ? reward(pair[0]) : withdrawal(pair[0]);
                    if (network)
                        addr[0] ^= *network;
                    a.withdrawals.emplace(addr, pair[1].u());
                }
                return { a };
            }
            case 3: return { A::no_confidence_t { prev } };
            case 4: {
                A::update_committee_t a { prev, {}, {}, ratio(v[3]) };
                for (const auto &pair: v[1].items)
                    a.members_to_add.emplace(credential(pair[0]), pair[1].u());
                for (const auto &id: v[2].items)
                    a.members_to_remove.emplace(credential(id));
                return { a };
            }
            case 5: return { A::new_constitution_t { prev, constitution(v[1], v[2]) } };
            case 6: return { A::info_action_t {} };
            default: throw error("invalid governance action");
        }
    }

    conway::vote_info_t vote_info(const value &v)
    {
        const auto id = credential(v[1][1]);
        return { { static_cast<voter_t::type_t>(v[1][0].u() * 2 + id.script), id.hash },
            action_id(v[0]), { static_cast<vote_t>(v[2].u()), {} } };
    }

    // Network 0 in a proposal denotes the configured ledger network.
    proposal_t proposal_info(const value &gid, const value &v, uint8_t network)
    {
        return { action_id(gid), { v[3].u(), credential(v[4][1]), numeric_cast<uint8_t>(v[4][0].u() ^ network),
            action(v[0], v[1], v[2], network), anchor(v[5]) } };
    }

    cw::gov_action_state_t proposal(const value &v)
    {
        cw::gov_action_state_t result {};
        result.proposal.action = action(v[3], v[4]);
        result.proposal.return_addr = credential(v[1][1]);
        result.proposal.return_addr_network_id = numeric_cast<uint8_t>(v[1][0].u());
        result.expires_after = v[2].u();
        for (const auto &p: v[0][0].items)
            result.committee_votes[credential(p[0])].vote = static_cast<vote_t>(p[1].u());
        for (const auto &p: v[0][1].items)
            result.drep_votes[credential(p[0])].vote = static_cast<vote_t>(p[1].u());
        for (const auto &p: v[0][2].items)
            result.pool_votes[hash_of(p[0])].vote = static_cast<vote_t>(p[1].u());
        return result;
    }

    cw::enact_state_t enacted(const value &v, uint64_t treasury)
    {
        cw::enact_state_t st {};
        if (!v[0][0].null()) {
            auto &committee = st.committee.emplace();
            committee.threshold = ratio(v[0][0][1]);
            for (const auto &pair: v[0][0][0].items)
                committee.members[credential(pair[0])] = pair[1].u();
        }
        st.constitution = constitution(v[1][0][0], v[1][0][1]);
        st.prev_actions.committee_updates = action_id(v[0][1]);
        st.prev_actions.constitution_updates = action_id(v[1][1]);
        st.prev_actions.hard_forks = action_id(v[2][1]);
        st.prev_actions.param_updates = action_id(v[3][1]);
        st.params = parameters(v[3][0]);
        st.params.protocol_ver = { v[2][0][0].u(), v[2][0][1].u() };
        st.treasury = treasury;
        for (const auto &pair: v[4].items) {
            if (pair[1].u() > st.treasury)
                throw unsupported { "existing withdrawals exceed treasury" };
            st.treasury -= pair[1].u();
            st.withdrawals[withdrawal(pair[0])] += pair[1].u();
        }
        return st;
    }

    value encode(const cw::enact_state_t &st, value v)
    {
        v[0][0] = {};
        if (st.committee) {
            auto members = map();
            for (const auto &[id, end]: st.committee->members)
                members.put(encode(id), end);
            v[0][0] = array({ members, encode(st.committee->threshold) });
        }
        v[0][1] = encode(*st.prev_actions.committee_updates);
        v[1][0] = array({ id_of(st.constitution.anchor.hash), st.constitution.policy_id ? id_of(*st.constitution.policy_id) : value {} });
        v[1][1] = encode(*st.prev_actions.constitution_updates);
        v[2] = array({ array({ st.params.protocol_ver.major, st.params.protocol_ver.minor }), encode(*st.prev_actions.hard_forks) });
        v[3][1] = encode(*st.prev_actions.param_updates);
        auto &pp = v[3][0];
        pp[1] = st.params.max_transaction_size;
        pp[8] = st.params.min_fee_a;
        pp[24] = st.params.n_opt;
        pp[30] = st.params.gov_action_deposit;
        pp[32] = st.params.drep_activity;
        v[4] = map();
        for (const auto &[id, amount]: st.withdrawals)
            v[4].put(array({ id.hash[0], encode(id) }), amount);
        return v;
    }

    static value enact(const value &env, const value &st, const value &signal)
    {
        auto es = enacted(st, env[1].u());
        if (!cw::rules::enact::step(es, action_id(env[0]), action(signal, env[0]), env[2].u()))
            throw rejected {};
        return encode(es, st);
    }

    struct ratify_state: case_state {
        value run(const value &e, value st, const value &signals)
        {
            _epoch = e[1].u();
            _ratify_state = {};
            _ratify_state.new_state = enacted(st[0], e[4].u());
            _params = _ratify_state.new_state.params;
            _ratify_state.delayed = st[2].flag();
            _pulsing_data = {};
            _pulsing_data.treasury = _ratify_state.new_state.treasury;
            _pulsing_data.committee_hot_keys = hot_keys(e[3]);
            _drep_state.clear();
            for (const auto &pair: e[2].items)
                _drep_state[credential(pair[0])].expire_epoch = pair[1].u();
            _pulsing_data.drep_state = _drep_state;
            for (const auto &pair: e[0][0].items)
                _pulsing_data.drep_voting_power[drep(pair[0])] = pair[1].u();
            for (const auto &pair: e[0][1].items) {
                const auto id = hash_of(pair[0]);
                _pulsing_data.pool_voting_power.create(id);
                _pulsing_data.pool_voting_power.add(id, pair[1].u());
            }
            _accounts.clear();
            _mark.pool_params.clear();
            for (const auto &pair: e[5].items)
                _mark.pool_params.try_emplace(hash_of(pair[0]), pool(pair[1]));
            for (const auto &pair: e[6].items)
                _accounts[credential(pair[0])].vote_deleg = drep(pair[1]);
            _snapshot_pool_default_votes();
            for (const auto &entry: signals.items)
                _pulsing_data.proposals.emplace_back(action_id(entry[0]), proposal(entry[1]));
            _gov_finalize();
            st[0] = encode(_ratify_state.new_state, st[0]);
            for (const auto &entry: signals.items) {
                const auto id = action_id(entry[0]);
                if (_ratify_state.expired.contains(id) || std::ranges::any_of(_ratify_state.enacted,
                        [&](const auto &item) { return item.first == id; })) {
                    auto &removed = st[1].items.emplace_back(entry);
                    if (!cw::rules::gov::action_has_parent(proposal(entry[1]).proposal.action))
                        removed[1][4] = array({ 0, 0 });
                }
            }
            st[2] = boolean(_ratify_state.delayed);
            return st;
        }
    };

    void gov_state::load_ledger(const value &env, const value &st, const protocol_params &params)
    {
        reset();
        _epoch = env[0].u() / slots_per_epoch;
        _params = params;
        load(st[2][0], st[2][1], st[2][2]);
        _enact_state = enacted(env[3], UINT64_MAX);
        _enact_state.constitution.policy_id.reset();
        if (!env[1].null())
            _enact_state.constitution.policy_id = hash_of(env[1]);
        for (const auto &entry: st[1].items)
            _proposals.emplace(action_id(entry[0]), proposal(entry[1]));
        _deposited = 0;
        for (const auto &pair: st[0][2].items) {
            const auto &key = pair[0];
            const auto amount = pair[1].u();
            _deposited += amount;
            switch (key[0].u()) {
                case 0: _accounts[credential(key[1])].deposit = amount; break;
                case 1: _pool_deposits[hash_of(key[1])] = amount; break;
                case 2:
                    if (auto it = _drep_state.find(credential(key[1])); it != _drep_state.end())
                        it->second.deposited = amount;
                    break;
                default: break;
            }
        }
    }

    static void validate_policy(const gov_action_t &action, const value &declared, const cw::enact_state_t &es)
    {
        std::optional<script_hash> policy;
        if (!declared.null())
            policy = hash_of<script_hash>(declared);
        if (!cw::rules::gov::policy_valid(action, policy, es.constitution.policy_id))
            throw rejected {};
    }

    void gov_state::apply_ledger(value &st, std::span<const value> txs, ledger::timed_update_list &updates)
    {
        std::sort(updates.begin(), updates.end());
        tx_out_ref_list collateral;
        uint64_t refund = 0;
        ledger::rules::apply_ledger_updates(updates, [](const auto &upd) { return upd.loc; },
            [&](auto &upd) {
                const auto &body = txs[upd.loc.tx_idx][0];
                const auto index = upd.loc.cert_idx;
                const auto *prop = std::get_if<proposal_t>(&upd.update);
                if (prop)
                    validate_policy(prop->procedure.action, body[9][index][2], _enact_state);
                if (const auto *c = std::get_if<stake_reg_deleg_cert>(&upd.update); c && body[6][index][3].null()) {
                    // Agda's delegate can omit both targets. Only the registration step applies.
                    _begin_transaction(upd.loc);
                    premise([&] { _register_delegating_stake(c->stake_id, c->deposit, upd.loc); });
                } else {
                    premise([&] { _process_timed_update(collateral, refund, std::move(upd)); });
                }
                if (prop)
                    project_proposal(st, array({ body[14], index }), body[9][index]);
            }, [&] { finish_transaction(); });
        project_votes(st);
    }

    void gov_state::project_proposal(value &st, const value &gid, const value &v) const
    {
        const auto &added = _proposals.at(action_id(gid));
        const auto priority = added.proposal.action.priority();
        const auto pos = std::ranges::find_if(st.items, [&](const auto &entry) {
            return _proposals.at(action_id(entry[0])).proposal.action.priority() > priority;
        });
        const auto parent = cw::rules::gov::action_has_parent(added.proposal.action) ? v[1] : array({ 0, 0 });
        st.items.insert(pos, array({ gid, array({ {}, v[4], added.expires_after, v[0], parent }) }));
    }

    void gov_state::project_votes(value &st) const
    {
        for (auto &entry: st.items) {
            const auto &p = _proposals.at(action_id(entry[0]));
            auto &votes = entry[1][0];
            votes = array({ map(), map(), map() });
            for (const auto &[id, procedure]: p.committee_votes)
                votes[0].put(encode(id), static_cast<uint64_t>(procedure.vote));
            for (const auto &[id, procedure]: p.drep_votes)
                votes[1].put(encode(id), static_cast<uint64_t>(procedure.vote));
            for (const auto &[id, procedure]: p.pool_votes)
                votes[2].put(id_of(id), static_cast<uint64_t>(procedure.vote));
        }
    }

    value gov_state::run(const value &e, value result, const value &items, uint64_t index)
    {
        reset();
        _epoch = e[1].u();
        _params = parameters(e[2]);
        auto rewards = map();
        for (const auto &id: e[6].items)
            rewards.put(id, 0);
        load(array({ map(), map(), rewards }), e[5][1], e[5][2]);
        _enact_state = enacted(e[4], UINT64_MAX);
        _enact_state.constitution.policy_id.reset();
        if (!e[3].null())
            _enact_state.constitution.policy_id = hash_of(e[3]);
        for (const auto &entry: result.items)
            _proposals.emplace(action_id(entry[0]), proposal(entry[1]));
        const auto slot = cardano::slot::from_epoch(_epoch, _cfg);
        for (const auto &item: items.items) {
            const auto &v = item[1];
            const cert_loc_t loc { slot, 0, index };
            if (item[0].u() == 0) {
                const auto vote = vote_info(v);
                premise([&] { process_vote(vote, loc); });
            } else {
                const auto gid = array({ e[0], index });
                const auto p = proposal_info(gid, v, _cfg.shelley_network_id);
                validate_policy(p.procedure.action, v[2], _enact_state);
                premise([&] { process_proposal(p, loc); });
                project_proposal(result, gid, v);
            }
            ++index;
        }
        finish_transaction();
        project_votes(result);
        return result;
    }

    value governance(std::string_view rule, const value &env, const value &st, const value &signal)
    {
        if (rule == "ENACT")
            return enact(env, st, signal);
        if (rule == "RATIFY" || rule == "RATIFIES") {
            static thread_local ratify_state ledger;
            return ledger.run(env, st, rule == "RATIFY" ? array({ signal }) : signal);
        }
        static thread_local gov_state ledger;
        if (rule == "GOV")
            return ledger.run(env[0], st, array({ signal }), env[1].u());
        return ledger.run(env, st, signal, 0);
    }
}
