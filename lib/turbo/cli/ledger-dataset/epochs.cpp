/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "state.hpp"
#include <turbo/cardano/ledger/rules/new-epoch/timing.hpp>

namespace turbo::cli::ledger_dataset {
    static value delta(uint64_t magnitude)
    {
        return magnitude ? value { value::kind::negative, magnitude } : value(0);
    }

    static uint64_t negate(const value &v)
    {
        return v.type == value::kind::negative ? v.number : 0 - v.u();
    }

    struct epoch_state: cert_state {
        void initialize()
        {
            reset();
            _params.protocol_ver = { 10, 0 };
            _num_dormant_epochs = 0;
            _ratify_ready = _rewards_ready = true;
            _epoch_slot = 0;
            _blocks_before.clear();
            _blocks_current.clear();
            _potential_rewards.clear();
            _delta_fees = _delta_reserves = _delta_treasury = 0;
            _mark = _set = _go = {};
            _ratify_state = {};
            _conway_start_epoch.reset();
        }

        void deposits(const value &u)
        {
            for (const auto &pair: u[2].items) {
                if (pair[0][0].u() == 1) {
                    _pool_deposits[hash_of(pair[0][1])] = pair[1].u();
                    _deposited += pair[1].u();
                }
            }
        }

        void project_deposits(value &u) const
        {
            std::erase_if(u[2].items, [&](const auto &pair) {
                const auto &key = pair[0];
                if (key[0].u() == 1)
                    return !_pool_deposits.contains(hash_of(key[1]));
                if (key[0].u() == 3)
                    return !_proposals.contains(action_id(key[1]));
                return false;
            });
        }

        void stake(const value &ls)
        {
            const auto &cs = ls[2];
            load(cs[0], cs[1], cs[2]);
            for (const auto &pair: ls[0][0].items) {
                const auto &out = pair[1], &addr = out[0];
                if (!addr[0].u() && !addr[1][2].null()) {
                    auto &acc = _accounts[credential(addr[1][2])];
                    const auto amount = out[1][0].u();
                    acc.stake += amount;
                    if (acc.deleg && acc.ptr)
                        _active_pool_dist.add(*acc.deleg, amount);
                }
            }
        }

        void load_snapshot(const value &ss, size_t i, ledger::ledger_copy &dest)
        {
            for (const auto &pair: ss[2].items) {
                const auto id = hash_of(pair[0]);
                dest.pool_params.try_emplace(id, pool(pair[1]));
                dest.pool_dist.create(id);
            }
            for (const auto &pair: ss[0].items)
                _accounts[credential(pair[0])].stake_copy(i) = pair[1].u();
            for (const auto &pair: ss[1].items) {
                const auto pid = hash_of(pair[1]);
                auto &acc = _accounts[credential(pair[0])];
                acc.deleg_copy(i) = pid;
                if (dest.pool_params.contains(pid))
                    dest.pool_dist.add(pid, acc.stake_copy(i));
            }
        }

        value snapshot(size_t i, const ledger::ledger_copy &source) const
        {
            auto result = array({ map(), map(), map() });
            for (const auto &[id, acc]: _accounts) {
                const auto &deleg = acc.deleg_copy(i);
                if (deleg) {
                    result[1].put(encode(id), id_of(*deleg));
                    if ((i ? acc.stake_copy(i) != 0 : acc.ptr.has_value()) && source.pool_params.contains(*deleg))
                        result[0].put(encode(id), acc.stake_copy(i));
                }
            }
            for (const auto &[id, info]: source.pool_params)
                result[2].put(id_of(id), encode(info.params));
            return result;
        }

        void load_snapshots(const value &ss)
        {
            load_snapshot(ss[0], 0, _mark);
            load_snapshot(ss[1], 1, _set);
            load_snapshot(ss[2], 2, _go);
        }

        value snapshots() const
        {
            return array({ snapshot(0, _mark), snapshot(1, _set), snapshot(2, _go), _fees_utxo });
        }

        value reap(value st, uint64_t epoch)
        {
            initialize();
            _epoch = epoch;
            _treasury = st[1][0].u();
            load(st[2], st[3], array({ map(), map() }));
            deposits(st[0]);
            _retire_pools();
            auto cs = result("CERT");
            project_deposits(st[0]);
            st[1][0] = _treasury;
            st[2] = std::move(cs[0]);
            st[3] = std::move(cs[1]);
            return st;
        }

        value rewards(const value &blocks, const value &eps, const value &pending, uint64_t slot)
        {
            if (!ledger::rules::reward_update_due(slot % slots_per_epoch, 10, !pending.null()))
                return pending;
            initialize();
            _epoch = slot / slots_per_epoch;
            _params_prev = parameters(eps[3][3][0]);
            _reserves = eps[0][1].u();
            if (_reserves)
                throw unsupported { "nonzero reserves with abstract maximum supply" };
            _delta_fees = eps[1][3].u();
            load_snapshot(eps[1][2], 2, _go);
            for (const auto &pair: blocks.items)
                _blocks_before.add(hash_of(pair[0]), pair[1].u());
            _compute_rewards<false>(1);
            auto amounts = map();
            for (const auto &[id, rewards]: _potential_rewards) {
                uint64_t total = 0;
                for (const auto &r: rewards)
                    total += r.amount;
                amounts.put(encode(id), total);
            }
            return array({ _delta_treasury, 0 - _delta_reserves, delta(_delta_fees), amounts });
        }

        void load_blocks(const value &blocks)
        {
            _blocks_current.clear();
            for (const auto &pair: blocks.items)
                _blocks_current.add(hash_of(pair[0]), pair[1].u());
        }

        static value blocks_made(const auto &counts)
        {
            auto result = map();
            for (const auto &[id, n]: counts)
                result.put(id_of(id), n);
            return result;
        }

        void block(const value &es, const value &account, value &ls, value &blocks, const value &b, const value &answers, bool chain)
        {
            block_transactions(es, account, ls, b, answers, chain);
            const auto &version = es[3][0][7];
            _params.protocol_ver = { version[0].u(), version[1].u() };
            load_blocks(blocks);
            add_pool_blocks(hash_of(b[0][0][0][1]), 1);
            blocks = blocks_made(_blocks_current);
        }

        void boundary(value &eps, uint64_t epoch, const value &update, const value &blocks={})
        {
            initialize();
            load_blocks(blocks);
            auto &ls = eps[2], &u = ls[0];
            const auto &future = eps[4];
            _epoch = epoch - 1;
            _treasury = eps[0][0].u();
            _reserves = eps[0][1].u();
            _params_prev = _params = parameters(eps[3][3][0]);
            _fees_utxo = u[1].u();
            _donations = u[3].u();
            stake(ls);
            load_snapshots(eps[1]);
            deposits(u);
            _enact_state = enacted(eps[3], _treasury);
            _ratify_state.new_state = enacted(future[0], _treasury);
            _ratify_state.delayed = future[2].flag();
            for (const auto &entry: ls[1].items) {
                auto p = proposal(entry[1]);
                const auto dep = u[2].find(array({ 3, entry[0] }));
                if (dep == u[2].items.end())
                    throw unsupported { "no deposit for proposal" };
                p.proposal.deposit = (*dep)[1].u();
                _deposited += p.proposal.deposit;
                _proposals.emplace(action_id(entry[0]), p);
            }
            for (const auto &entry: future[1].items) {
                const auto gid = action_id(entry[0]);
                _ratify_state.enacted.emplace_back(gid, _proposals.at(gid));
            }
            if (!update.null()) {
                _delta_treasury = update[0].u();
                _delta_reserves = negate(update[1]);
                _delta_fees = negate(update[2]);
                for (const auto &pair: update[3].items)
                    _potential_rewards[credential(pair[0])].emplace(ledger::reward_type::member, pool_hash {}, pair[1].u());
            }
            start_epoch(epoch);
            _gov_finalize();
            eps[0] = array({ _treasury, _reserves });
            eps[1] = snapshots();
            u[1] = _fees_utxo;
            u[3] = _donations;
            project_deposits(u);
            std::erase_if(ls[1].items, [&](const auto &entry) { return !_proposals.contains(action_id(entry[0])); });
            ls[2] = result("CERT");
            for (auto &pair: ls[2][2][0].items)
                pair[1] = pair[1].u() + _num_dormant_epochs;
            eps[3] = encode(_enact_state, future[0]);
            auto removed = array();
            for (const auto &entry: ls[1].items) {
                const auto id = action_id(entry[0]);
                if (_ratify_state.expired.contains(id) || std::ranges::any_of(_ratify_state.enacted,
                        [&](const auto &item) { return item.first == id; }))
                    removed.items.push_back(entry);
            }
            eps[4] = array({ encode(_ratify_state.new_state, eps[3]), removed, boolean(_ratify_state.delayed) });
        }

        void new_epoch(value &nes, uint64_t epoch)
        {
            if (!ledger::rules::next_epoch(nes[0].u(), epoch))
                return;
            boundary(nes[3], epoch, nes[4], nes[2]);
            nes[0] = _epoch;
            nes[1] = blocks_made(_blocks_before);
            nes[2] = blocks_made(_blocks_current);
            nes[4] = {};
            nes[5] = map();
            for (const auto &[pid, amount]: _set.pool_dist)
                nes[5].put(id_of(pid), amount);
        }

        void tick(value &nes, uint64_t slot)
        {
            // TICK takes blocks and epoch state from before NEWEPOCH, but the pending update from after it.
            const auto epoch = slot / slots_per_epoch;
            const auto next = rewards(nes[1], nes[3], ledger::rules::next_epoch(nes[0].u(), epoch) ? value {} : nes[4], slot);
            new_epoch(nes, epoch);
            nes[4] = next;
        }
    };

    value epochs(std::string_view rule, const sample &s)
    {
        static thread_local epoch_state ledger;
        auto st = s.state;
        if (rule == "POOLREAP")
            return ledger.reap(st, s.signal.u());
        if (rule == "SNAP") {
            ledger.initialize();
            ledger.stake(s.env);
            ledger.load_snapshots(st);
            ledger.rotate_snapshots();
            auto ss = ledger.snapshots();
            ss[3] = s.env[0][1];
            return ss;
        }
        if (rule == "RUPD")
            return ledger.rewards(s.env[0], s.env[1], st, s.signal.u());
        if (rule == "EPOCH")
            ledger.boundary(st, s.signal.u(), {});
        else if (rule == "NEWEPOCH")
            ledger.new_epoch(st, s.signal.u());
        else if (rule == "TICK")
            ledger.tick(st, s.signal.u());
        else if (rule == "BBODY")
            ledger.block(s.env[0], s.env[1], st[0], st[1], s.signal, s.external, false);
        else if (rule == "CHAIN" || rule == "CHAINS") {
            const auto apply = [&](const value &block) {
                auto &nes = st[0];
                ledger.tick(nes, block[0][0][2].u());
                auto &eps = nes[3];
                ledger.block(eps[3], eps[0], eps[2], nes[2], block, s.external, true);
            };
            if (rule == "CHAIN")
                apply(s.signal);
            else
                for (const auto &block: s.signal.items)
                    apply(block);
        } else {
            throw unsupported { "unknown ledger rule" };
        }
        return st;
    }
}
