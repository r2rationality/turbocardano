/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Included by index/timed-update.hpp. The ordered phase uses item::operator<.
    template<typename Tx, typename Governance, typename Emit, typename Observe>
    void collect_ledger_updates(const Tx &tx, const Governance *gov, const cardano::cert_loc_t &loc,
        Emit &&emit, Observe &&observe)
    {
        const bool valid = !tx.invalid();
        conway_tx_prelude prelude {};
        tx.foreach_withdrawal([&](const cardano::tx_withdrawal &w) {
            const stake_withdraw withdrawal { w.address.stake_id(), w.amount };
            observe(withdrawal);
            if (valid) {
                emit(loc, withdrawal, false, true);
                if (gov)
                    prelude.withdrawals.push_back({ cardano::reward_id_t { w.address.bytes() }, w.amount });
            }
        });
        size_t index = 0;
        tx.foreach_cert([&](const cardano::cert_t &cert) {
            observe(cert);
            std::visit([&](const auto &c) {
                emit(cardano::cert_loc_t { loc.slot, loc.tx_idx, index++ }, c, true, valid);
            }, cert.val);
        });
        if (!gov)
            return;

        prelude.has_proposals = !gov->proposals().empty();
        index = 0;
        for (const auto &p: gov->proposals()) {
            observe(p);
            emit(cardano::cert_loc_t { loc.slot, loc.tx_idx, index++ }, p, true, valid);
        }
        if (!valid)
            return;
        index = 0;
        for (const auto &v: gov->votes()) {
            observe(v);
            if (v.voter.type == cardano::voter_t::drep_key || v.voter.type == cardano::voter_t::drep_script)
                prelude.voting_dreps.emplace(v.voter.hash, v.voter.type == cardano::voter_t::drep_script);
            emit(cardano::cert_loc_t { loc.slot, loc.tx_idx, index++ }, v, false, true);
        }
        if (prelude.has_proposals || !prelude.voting_dreps.empty() || !prelude.withdrawals.empty())
            emit(loc, std::move(prelude), false, true);
    }
