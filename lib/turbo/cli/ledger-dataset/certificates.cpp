/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "state.hpp"

namespace turbo::cli::ledger_dataset {
    protocol_params parameters(const value &v)
    {
        protocol_params p {};
        p.max_block_body_size = numeric_cast<uint32_t>(v[0].u());
        p.max_transaction_size = numeric_cast<uint32_t>(v[1].u());
        p.max_block_header_size = numeric_cast<uint32_t>(v[2].u());
        p.max_value_size = v[3].u();
        p.max_collateral_inputs = v[4].u();
        p.max_tx_ex_units = { v[5][0].u(), v[5][1].u() };
        p.max_block_ex_units = { v[6][0].u(), v[6][1].u() };
        p.protocol_ver = { v[7][0].u(), v[7][1].u() };
        p.min_fee_a = v[8].u();
        p.min_fee_b = v[9].u();
        p.key_deposit = v[10].u();
        p.pool_deposit = v[11].u();
        p.expansion_rate = ratio(v[12]);
        p.treasury_growth_rate = ratio(v[13]);
        p.lovelace_per_utxo_byte = v[14].u();
        p.ex_unit_prices = { { 0, 1 }, { 0, 1 } };
        p.min_fee_ref_script_cost_per_byte = { v[16][0].u(), v[16][1].u() };
        p.max_ref_script_size_per_tx = numeric_cast<uint32_t>(v[17].u());
        p.max_ref_script_size_per_block = numeric_cast<uint32_t>(v[18].u());
        p.ref_script_cost_stride = numeric_cast<uint32_t>(v[19].u());
        p.ref_script_cost_multiplier = { v[20][0].u(), v[20][1].u() };
        p.min_utxo_value = v[21].u();
        p.pool_pledge_influence = ratio(v[22]);
        p.e_max = numeric_cast<uint32_t>(v[23].u());
        p.n_opt = v[24].u();
        p.max_collateral_pct = v[25].u();
        const auto &d = v[27], &s = v[28];
        p.drep_voting_thresholds = { ratio(d[0]), ratio(d[1]), ratio(d[2]), ratio(d[3]), ratio(d[4]),
            ratio(d[5]), ratio(d[6]), ratio(d[7]), ratio(d[8]), ratio(d[9]) };
        p.pool_voting_thresholds = { ratio(s[0]), ratio(s[1]), ratio(s[2]), ratio(s[3]), ratio(s[4]) };
        p.gov_action_lifetime = numeric_cast<uint32_t>(v[29].u());
        p.gov_action_deposit = v[30].u();
        p.drep_deposit = v[31].u();
        p.drep_activity = numeric_cast<uint32_t>(v[32].u());
        p.committee_min_size = numeric_cast<uint16_t>(v[33].u());
        p.committee_max_term_length = numeric_cast<uint32_t>(v[34].u());
        return p;
    }

    pool_params pool(const value &v)
    {
        pool_params p {};
        for (const auto &owner: v[0].items)
            p.owners.emplace(hash_of(owner));
        p.cost = v[1].u();
        p.margin = ratio(v[2]);
        p.pledge = v[3].u();
        p.reward_id = reward(array({ 0, v[4] }));
        return p;
    }

    value encode(const pool_params &p)
    {
        auto owners = array();
        for (const auto &owner: p.owners)
            owners.items.push_back(id_of(owner));
        return array({ owners, p.cost, encode(p.margin), p.pledge, encode(static_cast<credential_t>(p.reward_id)) });
    }

    drep_t drep(const value &v)
    {
        switch (v[0].u()) {
            case 0: return { credential(v[1]) };
            case 1: return { drep_t::abstain_t {} };
            case 2: return { drep_t::no_confidence_t {} };
            default: throw error("invalid vote delegation");
        }
    }

    cw::committee_t::member_key_map hot_keys(const value &v)
    {
        cw::committee_t::member_key_map result;
        for (const auto &pair: v.items) {
            auto &key = result[credential(pair[0])];
            if (pair[1].null())
                key.val = cw::committee_t::resigned_t {};
            else
                key.val = credential(pair[1]);
        }
        return result;
    }

    cert_t certificate(const value &c)
    {
        switch (c[0].u()) {
            case 0:
                if (!c[2].u())
                    return { stake_reg_cert { credential(c[1]) } };
                return { reg_cert { credential(c[1]), c[2].u() } };
            case 1:
                if (c[2].null())
                    return { stake_dereg_cert { credential(c[1]) } };
                return { unreg_cert { credential(c[1]), c[2].u() } };
            case 2: {
                const auto id = credential(c[1]);
                if (!c[2].null() && !c[3].null())
                    return { stake_vote_reg_deleg_cert { id, hash_of(c[3]), drep(c[2]), c[4].u() } };
                if (!c[2].null())
                    return { vote_reg_deleg_cert { id, drep(c[2]), c[4].u() } };
                if (!c[3].null())
                    return { stake_reg_deleg_cert { id, hash_of(c[3]), c[4].u() } };
                return { reg_cert { id, c[4].u() } };
            }
            case 3: return { pool_reg_cert { hash_of(c[1]), pool(c[2]) } };
            case 4: return { pool_retire_cert { hash_of(c[1]), c[2].u() } };
            case 5:
                if (!c[2].u())
                    return { update_drep_cert { credential(c[1]), anchor(c[3]) } };
                return { reg_drep_cert { credential(c[1]), c[2].u(), anchor(c[3]) } };
            case 6: return { unreg_drep_cert { credential(c[1]), c[2].u() } };
            case 7:
                if (c[2].null())
                    return { resign_committee_cold_cert { credential(c[1]), {} } };
                return { auth_committee_hot_cert { credential(c[1]), credential(c[2]) } };
            default: throw error("invalid certificate tag");
        }
    }

    void cert_state::reset()
    {
        _epoch = _deposited = _treasury = 0;
        finish_transaction();
        _pending_drep_removals.clear();
        _proposals.clear();
        _num_dormant_epochs = 0;
        _accounts.clear();
        _ptr_to_stake.clear();
        _drep_state.clear();
        _active_pool_params.clear();
        _active_pool_dist.clear();
        _active_inv_delegs.clear();
        _future_pool_params.clear();
        _pool_deposits.clear();
        _pools_retiring.clear();
    }

    void cert_state::load(const value &ds, const value &ps, const value &gs)
    {
        _enact_state.committee.emplace();
        _enact_state.committee->members.clear();
        _committee_hot_keys = hot_keys(gs[1]);
        for (const auto &pair: gs[0].items) {
            _drep_state[credential(pair[0])] = { _params.drep_deposit, {}, pair[1].u() };
            _deposited += _params.drep_deposit;
        }
        for (const auto &pair: ps[0].items) {
            const auto id = hash_of(pair[0]);
            _active_pool_params.try_emplace(id, pool(pair[1]));
            _active_inv_delegs.try_emplace(id);
            _active_pool_dist.create(id);
        }
        for (const auto &pair: ps[1].items)
            _future_pool_params.try_emplace(hash_of(pair[0]), pool(pair[1]));
        for (const auto &pair: ps[2].items)
            _pools_retiring[hash_of(pair[0])] = pair[1].u();
        for (const auto &pair: ds[2].items) {
            auto &acc = _accounts[credential(pair[0])];
            acc.ptr.emplace(0, 0, 0);
            acc.reward = pair[1].u();
            acc.deposit = _params.key_deposit;
            _deposited += acc.deposit;
        }
        for (const auto &pair: ds[0].items) {
            const auto id = credential(pair[0]);
            auto &vote = _accounts[id].vote_deleg;
            vote = drep(pair[1]);
            if (const auto *c = std::get_if<credential_t>(&vote->val); c && _drep_state.contains(*c))
                _drep_state.at(*c).delegs.emplace(id);
        }
        for (const auto &pair: ds[1].items) {
            const auto id = credential(pair[0]);
            const auto pid = hash_of(pair[1]);
            _accounts[id].deleg = pid;
            _active_inv_delegs[pid].emplace(id);
            _active_pool_dist.create(pid);
            _active_pool_dist.add(pid, _accounts[id].reward);
        }
    }

    value cert_state::result(std::string_view rule) const
    {
        auto ds = array({ map(), map(), map() });
        for (const auto &[id, acc]: _accounts) {
            if (acc.ptr)
                ds[2].put(encode(id), acc.reward);
            if (acc.deleg)
                ds[1].put(encode(id), id_of(*acc.deleg));
            if (acc.vote_deleg) {
                const auto &vote = acc.vote_deleg->val;
                auto target = array({ vote.index() });
                if (const auto *c = std::get_if<credential_t>(&vote))
                    target.items.push_back(encode(*c));
                ds[0].put(encode(id), target);
            }
        }
        if (rule == "DELEG")
            return ds;
        auto ps = array({ map(), map(), map() });
        for (const auto &[id, info]: _active_pool_params)
            ps[0].put(id_of(id), encode(info.params));
        for (const auto &[id, info]: _future_pool_params)
            ps[1].put(id_of(id), encode(info.params));
        for (const auto &[id, e]: _pools_retiring)
            ps[2].put(id_of(id), e);
        if (rule == "POOL")
            return ps;
        auto gs = array({ map(), map() });
        for (const auto &[id, info]: _drep_state)
            gs[0].put(encode(id), info.expire_epoch);
        for (const auto &[cold, key]: _committee_hot_keys) {
            const auto *hot = std::get_if<credential_t>(&key.val);
            gs[1].put(encode(cold), hot ? encode(*hot) : value {});
        }
        return array({ ds, ps, gs });
    }

    void cert_state::apply(std::string_view rule, const value &v, size_t index)
    {
        using namespace cw::rules;
        auto c = certificate(v);
        const auto group = certs::transition_rule(c);
        if ((rule == "POOL" && group != rule_id::cert_pool)
                || (rule == "GOVCERT" && group != rule_id::cert_vdel)
                || (rule == "DELEG" && group != rule_id::cert_deleg))
            throw rejected {};
        // The certificate rules have no deposit map. Explicit refunds are checked by UTXOS.
        if (const auto *unreg = std::get_if<unreg_cert>(&c.val))
            c.val = stake_dereg_cert { unreg->stake_id };
        if (auto *unreg = std::get_if<unreg_drep_cert>(&c.val)) {
            if (auto it = _drep_state.find(unreg->drep_id); it != _drep_state.end())
                unreg->deposit = it->second.deposited;
        }
        const cert_loc_t loc { slot::from_epoch(_epoch, _cfg), 0, index };
        premise([&] {
            if (v[0].u() == 2 && v[2].null() && v[3].null())
                _register_delegating_stake(credential(v[1]), v[4].u(), loc);
            else
                std::visit([&](const auto &signal) { process_cert(signal, loc); }, c.val);
        });
    }

    value cert_state::run(std::string_view rule, const value &env, const value &st, const value &signal)
    {
        _params = parameters(rule == "POOL" ? env : env[rule == "DELEG" ? 0 : 1]);
        if (rule == "POOL") {
            load(array({ map(), map(), map() }), st, array({ map(), map() }));
        } else if (rule == "DELEG") {
            auto reps = map();
            for (const auto &id: env[2].items)
                reps.put(id, 0);
            load(st, array({ env[1], map(), map() }), array({ reps, map() }));
        } else {
            _epoch = env[0].u();
            load(st[0], st[1], st[2]);
            for (const auto &id: env[4].items)
                _enact_state.committee->members[credential(id)] = _epoch;
        }
        if (rule == "PRE-CERT" || rule == "CERTS") {
            for (const auto &w: env[3].items) {
                const auto id = credential(w[0][1]);
                const auto amount = w[1].u();
                premise([&] { withdraw_reward(id, amount); });
            }
            for (const auto &vote: env[2].items)
                if (vote[1][0].u() == 1)
                    _refresh_voting_drep(credential(vote[1][1]), _epoch);
            for (size_t i = 0; i < signal.items.size(); ++i)
                apply(rule, signal[i], i);
        } else {
            apply(rule, signal, 0);
        }
        finish_transaction();
        return result(rule);
    }

    value certificates(std::string_view rule, const value &env, const value &st, const value &signal)
    {
        static thread_local cert_state ledger;
        ledger.reset();
        return ledger.run(rule, env, st, signal);
    }
}
