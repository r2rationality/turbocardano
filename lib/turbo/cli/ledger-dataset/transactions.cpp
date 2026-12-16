/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "state.hpp"
#include <turbo/cardano/common/native-script.hpp>
#include <turbo/cardano/ledger/updates.hpp>
#include <turbo/cardano/ledger/rules/fees/environment.hpp>
#include <turbo/cardano/ledger/rules/utxo/balance.hpp>
#include <turbo/cardano/ledger/rules/utxo/collateral.hpp>
#include <turbo/cardano/ledger/rules/utxos/phase2.hpp>
#include <turbo/cardano/ledger/rules/utxow/conway-validation.hpp>
#include <turbo/cardano/ledger/rules/utxow/requirements.hpp>
#include <turbo/plutus/context.hpp>

namespace turbo::cli::ledger_dataset {
    namespace rules = cardano::ledger::rules;

    static std::optional<uint64_t> optional_coin(const value &v)
    {
        return v.null() ? std::nullopt : std::optional { v.u() };
    }

    static rules::amount_sum coins(const value &v)
    {
        if (v.type != value::kind::big)
            return v.u();
        if (v.number != 2 || v.text.size() > 16)
            throw unsupported { "coin outside 128-bit accumulator" };
        rules::amount_sum total;
        for (const uint8_t b: v.text) {
            total.high = (total.high << 8) | (total.low >> 56);
            total.low = (total.low << 8) | b;
        }
        return total;
    }

    struct deposit_view {
        value &entries;

        void add(const value &key, uint64_t amount)
        {
            const auto it = entries.find(key);
            if (it == entries.items.end())
                entries.append(key, amount);
            else
                (*it)[1] = (*it)[1].u() + amount;
        }

        void add_stake(const stake_ident &id, uint64_t amount) { add(array({ 0, encode(id) }), amount); }
        void add_drep(const credential_t &id, uint64_t amount) { add(array({ 2, encode(id) }), amount); }

        std::optional<rules::amount_sum> take(const value &key)
        {
            const auto it = entries.find(key);
            if (it == entries.items.end())
                return {};
            const auto amount = coins((*it)[1]);
            entries.items.erase(it);
            return amount;
        }

        auto take_stake(const stake_ident &id) { return take(array({ 0, encode(id) })); }
        auto take_drep(const credential_t &id) { return take(array({ 2, encode(id) })); }

        bool add_pool(const pool_hash &id, uint64_t amount)
        {
            auto key = array({ 1, id_of(id) });
            if (entries.contains(key))
                return false;
            entries.append(std::move(key), amount);
            return true;
        }

        void add_proposal(const gov_action_id_t &id, uint64_t amount)
        {
            add(array({ 3, array({ id_of(id.tx_id), id.idx }) }), amount);
        }
    };

    static void timelock(cbor::encoder &enc, const value &v)
    {
        const auto tag = v[0].u();
        enc.array(v.items.size()).uint(tag);
        if (!tag) {
            enc.bytes(hash_of(v[1]));
        } else if (tag <= 3) {
            if (tag == 3)
                enc.uint(v[1].u());
            const auto &children = v[tag == 3 ? 2 : 1].items;
            enc.array(children.size());
            for (const auto &child: children)
                timelock(enc, child);
        } else {
            enc.uint(v[1].u());
        }
    }

    static tx_out_data output(const value &v)
    {
        tx_out_data out {};
        const auto &addr = v[0];
        if (addr[0].u()) {
            cbor::encoder enc;
            enc.array(3).bytes(hash_of(addr[1][1])).map(0).uint(0);
            out.address_raw = std::move(enc.cbor());
        } else {
            const auto c = credential(addr[1][1]);
            out.address_raw.push_back(c.script ? 0x70 : 0x60);
            out.address_raw.insert(out.address_raw.end(), c.hash.begin(), c.hash.end());
        }
        const auto &datum = v[1][1][0];
        if (!datum.null()) {
            if (datum[0].u())
                out.datum.emplace().val = hash_of<datum_hash>(datum[1]);
            else
                out.datum.emplace().val = uint8_vector {};
        }
        return out;
    }

    static tx_redeemer_map redeemers(const value &wits)
    {
        tx_redeemer_map result;
        for (const auto &pair: wits[3].items) {
            const auto &budget = pair[1][1];
            tx_redeemer r { static_cast<redeemer_tag>(pair[0][0].u()), numeric_cast<uint32_t>(pair[0][1].u()),
                {}, { budget[0].u(), budget[1].u() } };
            result.emplace(r.id(), std::move(r));
        }
        return result;
    }

    struct transaction {
        const value &tx, &body, &wits, &external;
        const protocol_params &pp;
        const value &utxo;
        tx_redeemer_map invocations;
        rules::conway_validation checks {};
        conway::transaction_body_t projected {};
        flat_set<script_hash> supplied {}, references {};
        flat_map<script_hash, const value *> locks {};
        size_t ref_bytes = 0;
        bool overlap = false;
        native_script::validity_interval interval;

        transaction(const value &t, const value &answers, const protocol_params &params, const value &inputs):
            tx { t }, body { t[0] }, wits { t[1] }, external { answers }, pp { params }, utxo { inputs },
            invocations { redeemers(wits) }, interval { optional_coin(body[5][0]), optional_coin(body[5][1]) }
        {
            for (const auto &s: wits[1].items)
                script(s, false);
            for (const auto &id: wits[2].items)
                checks.datums.emplace(hash_of<datum_hash>(id));
            for (const auto &[id, r]: invocations)
                checks.redeemers.emplace(id);
            for (const auto &pair: utxo.items) {
                const bool spent = std::ranges::find(body[0].items, pair[0]) != body[0].items.end();
                const bool ref = std::ranges::find(body[1].items, pair[0]) != body[1].items.end();
                overlap |= spent && ref;
                if (ref || spent) {
                    const auto &s = pair[1][1][1][1];
                    if (!s.null())
                        script(s, true);
                }
            }
        }

        void script(const value &v, bool reference)
        {
            const bool native = v[0].u() == 0;
            const auto &s = v[1];
            const auto hash = hash_of(s[native ? 1 : 0]);
            (reference ? references : supplied).emplace(hash);
            if (reference)
                ref_bytes += s[native ? 2 : 1].u();
            if (native)
                locks.emplace(hash, &s[0]);
            checks.scripts.emplace(hash, native ? script_type::native : static_cast<script_type>(1 + s[2].u()));
        }

        const value &input(const value &key) const
        {
            const auto it = utxo.find(key);
            if (it == utxo.items.end())
                throw rejected {};
            return (*it)[1];
        }

        bool invalid() const { return !tx[2].flag(); }
        const auto &outputs() const { return body[2].items; }
        const auto &votes() const { return projected.votes; }
        const auto &proposals() const { return projected.proposals; }

        void foreach_input(const auto &visit) const
        {
            for (const auto &key: body[0].items)
                visit(key);
        }

        void foreach_collateral(const auto &visit) const
        {
            for (const auto &key: body[15].items)
                visit(key);
        }

        void foreach_withdrawal(const auto &visit) const
        {
            for (const auto &[id, amount]: projected.withdrawals)
                visit(tx_withdrawal { address { id }, { amount } });
        }

        void foreach_cert(const auto &visit) const
        {
            for (size_t i = 0; i < projected.certs.size(); ++i) {
                const auto &v = body[6][i];
                if (v[0].u() == 2 && v[2].null() && v[3].null())
                    visit(cert_t { stake_reg_deleg_cert { credential(v[1]), {}, v[4].u() } });
                else
                    visit(projected.certs[i]);
            }
        }

        void project(bool ledger)
        {
            for (const auto &c: body[6].items)
                projected.certs.emplace_back(certificate(c));
            for (const auto &pair: body[7].items)
                projected.withdrawals.emplace(reward(pair[0]), pair[1].u());
            for (const auto &vote: body[8].items)
                projected.votes.emplace(vote_info(vote));
            const auto network = ledger ? cardano::config::get().shelley_network_id : 0;
            for (const auto &p: body[9].items)
                projected.proposals.emplace(proposal_info(array({ body[14], projected.proposals.size() }), p, network));
        }

        void witnesses(uint64_t treasury)
        {
            signer_set keys;
            for (const auto &pair: wits[0].items) {
                if (!external[0].flag())
                    throw rejected {};
                keys.emplace(hash_of(pair[0][1]));
            }
            for (const auto &out: body[2].items)
                checks.observe_output(output(out));
            for (const auto &key: body[1].items)
                checks.observe_output(output(input(key)));
            uint32_t index = 0;
            for (const auto &key: body[0].items) {
                auto out = output(input(key));
                premise([&] { checks.observe_input(out, index); });
                ++index;
            }
            for (const auto &key: body[15].items)
                checks.credentials.observe_collateral(output(input(key)).addr());
            const auto commitment = [](const value &v) -> std::optional<hash_32> {
                if (v.null())
                    return {};
                return hash_of<hash_32>(v);
            };
            projected.donation = body[10].u();
            projected.current_treasury = optional_coin(body[11]);
            projected.auxiliary_data_hash = commitment(body[12]);
            if (!body[13].null())
                projected.network_id = numeric_cast<uint8_t>(body[13].u());
            projected.script_data_hash = commitment(body[19]);
            for (const auto &key: body[18].items)
                projected.required_signers.emplace(hash_of(key));
            const auto auxiliary_hash = commitment(tx[3]);
            const auto validate_native = [&](const auto &hash) {
                cbor::encoder enc;
                timelock(enc, *locks.at(hash));
                return !native_script::validate(cbor::zero2::parse(enc.cbor()).get(), interval, keys);
            };
            premise([&] {
                checks.collect_body(projected, 0, auxiliary_hash);
                txwit::validate_witnesses(checks, references, supplied,
                    [&](const auto &hash) { return keys.contains(hash); }, validate_native);
                checks.validate_with(pp, treasury, overlap, [](const auto &languages, bool has_data) -> std::optional<hash_32> {
                    if (has_data || !languages.empty())
                        return hash_32 {};
                    return {};
                });
            });
        }

        void check_output(const value &out)
        {
            const auto &addr = out[0];
            const auto network = addr[1][0].u();
            const auto attrs = addr[0].u() ? addr[1][2].u() : 0;
            premise([&] { rules::validate_output_address(network, 0, attrs); });
            checks.outputs.observe(out[1][0].u(), numeric_cast<uint32_t>(external[2].u()), 1);
        }

        void validate(uint64_t slot, uint64_t treasury, rules::tx_balance &balance, const rules::deposit_change &deposits)
        {
            const auto minted = body[4].u();
            if (pp.ref_script_cost_stride != 5 || pp.ref_script_cost_multiplier != rational_u64 { 6, 5 })
                throw unsupported { "reference tariff" };
            const auto fee = body[3].u();
            const auto size = numeric_cast<uint32_t>(tx[4].u());
            const auto network = optional_coin(body[13]);
            const auto declared = optional_coin(body[11]);
            premise([&] {
                rules::validate_inputs(body[0].items.size());
                if (!rules::in_interval(slot, interval.first, interval.second))
                    throw error("outside validity interval");
                rules::validate_network(network.value_or(0), 0);
                rules::validate_treasury(declared, treasury);
                rules::validate_tx_size(size, pp);
                rules::validate_reference_inputs(pp.protocol_ver.major, overlap, ref_bytes, pp.max_ref_script_size_per_tx);
                rules::validate_collateral_inputs(pp, body[15].items.size(), !invalid(), !invocations.empty());
                for (const auto &[id, amount]: projected.withdrawals)
                    rules::validate_network(id.network_id(), 0);
            });
            for (const auto &id: body[0].items)
                balance.consume(coins(input(id)[1][0]), multi_asset_map {});
            for (const auto &id: body[1].items)
                input(id);
            for (const auto &out: outputs()) {
                check_output(out);
                balance.produce(coins(out[1][0]), multi_asset_map {});
            }
            balance.charge(fee, body[10].u());
            std::optional<tx_output> returned;
            if (!body[16].null()) {
                check_output(body[16]);
                returned.emplace().coin = body[16][1][0].u();
            }
            rules::collateral_balance collateral;
            foreach_collateral([&](const auto &id) {
                const auto &v = input(id);
                if (!invocations.empty()) {
                    auto out = output(v);
                    out.coin = v[1][0].u();
                    premise([&] { collateral.add(out); });
                }
            });
            const auto total = optional_coin(body[17]);
            premise([&] {
                balance.validate(deposits, minted);
                checks.outputs.validate(pp);
                if (!invocations.empty())
                    collateral.validate(returned, total, fee, pp.max_collateral_pct);
                const auto units = plutus::context::validate_redeemer_budgets(invocations, pp.max_tx_ex_units);
                rules::tiered_fee_environment<5> { pp }.validate(fee, size, 7, units, ref_bytes);
            });
        }

        void apply(std::string_view rule, value &st, uint64_t slot, uint64_t treasury,
            ledger::timed_update_list &updates, const cert_loc_t &loc)
        {
            const bool ledger = rule.starts_with("LEDGER");
            const bool valid = !invalid();
            project(ledger);
            if (rule == "UTXOW" || ledger)
                witnesses(treasury);
            rules::tx_balance balance;
            rules::deposit_change deposits;
            value hypothetical;
            if (!valid)
                hypothetical = st[2];
            deposit_view view { valid ? st[2] : hypothetical };
            index::timed_update::collect_ledger_updates(*this, this, loc,
                [&](const auto &where, auto &&item, bool deposit, bool apply) {
                    if (deposit)
                        premise([&] { deposits += rules::certificate_deposits(item, pp, view, apply); });
                    if (ledger && apply) {
                        auto &upd = updates.emplace_back();
                        upd.loc = where;
                        upd.update = std::forward<decltype(item)>(item);
                    }
                }, [&](const auto &item) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(item)>, index::timed_update::stake_withdraw>)
                        balance.in_coin += item.amount;
                });
            if (rule != "UTXOS")
                validate(slot, treasury, balance, deposits);
            premise([&] {
                rules::validate_phase2_result(invocations, valid, [](const auto &) { return 0; }, [&](int) {
                    if (!external[1].flag())
                        throw error("Plutus rejected");
                });
            });
            rules::transaction_pots pots { st[1].u(), st[3].u() };
            pots.add(valid, body[3].u(), body[10].u());
            const auto *returned = body[16].null() ? nullptr : &body[16];
            uint64_t collateral = 0;
            rules::apply_utxos(*this, returned, [&](const value &key) {
                if (!valid)
                    collateral += input(key)[1][0].u();
                st[0].erase(key);
            }, [&](const value &out, size_t index) {
                auto key = array({ body[14], index });
                if (!st[0].contains(key))
                    st[0].append(std::move(key), out);
            });
            if (!valid)
                pots.fees += rules::collateral_fees(collateral, returned ? (*returned)[1][0].u() : 0);
            st[1] = pots.fees;
            st[3] = pots.donations;
        }
    };

    void block_transactions(const value &es, const value &account, value &ledger,
        const value &block, const value &answers, bool chain)
    {
        const auto &h = block[0][0];
        premise([&] { rules::validate_body_size(h[2].u(), block[2].u(), h[4].u()); });
        if (!rules::body_hash_matches(block[3], h[3]))
            throw rejected {};
        const auto &params = es[3][0];
        const auto pp = parameters(params);
        rules::block_budget budget;
        size_t bytes = 0;
        for (const auto &tx: block[1].items) {
            const transaction t { tx, answers, pp, ledger[0][0] };
            bytes += t.ref_bytes;
            for (const auto &[id, r]: t.invocations)
                premise([&] { budget.add(r.budget); });
        }
        premise([&] { budget.validate(pp.max_block_ex_units); });
        if (chain)
            premise([&] { rules::validate_block_references(h[2].u(), bytes, pp.max_ref_script_size_per_block); });
        const auto env = array({ h[2], es[1][0][1], params, es, account[0] });
        ledger = transactions("LEDGERS", { env, ledger, block[1], answers });
    }

    value transactions(std::string_view rule, const sample &s)
    {
        auto result = s.state;
        const auto &env = s.env;
        const bool ledger = rule.starts_with("LEDGER");
        const auto &params = env[ledger ? 2 : 1];
        auto pp = parameters(params);
        for (const auto &model: params[26][0].items)
            pp.plutus_cost_models.items.try_emplace(model[0].u());
        const auto slot = env[0].u();
        const auto txs = rule == "LEDGERS" ? std::span { s.signal.items } : std::span { &s.signal, 1 };
        static thread_local gov_state native;
        if (ledger)
            native.load_ledger(env, result, pp);
        ledger::timed_update_list updates;
        auto &u = ledger ? result[0] : result;
        const auto tx_slot = cardano::slot::from_epoch(slot / slots_per_epoch, cardano::config::get());
        for (size_t i = 0; i < txs.size(); ++i)
            transaction { txs[i], s.external, pp, u[0] }.apply(rule, u, slot, env[ledger ? 4 : 2].u(), updates, { tx_slot, i, 0 });
        if (ledger) {
            native.apply_ledger(result[1], txs, updates);
            result[2] = native.result("CERT");
        }
        return result;
    }
}
