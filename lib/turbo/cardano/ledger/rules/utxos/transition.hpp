#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <turbo/common/error.hpp>

namespace turbo::cardano::ledger::rules {
    // The batch validator records a delta. A materialized UTxO can apply it directly.
    template<typename Tx, typename Output, typename Spend, typename Create>
    void apply_utxos(const Tx &tx, const Output *returned, Spend &&spend, Create &&create)
    {
        if (tx.invalid()) {
            tx.foreach_collateral(spend);
            if (returned)
                create(*returned, tx.outputs().size());
        } else {
            tx.foreach_input(spend);
            size_t index = 0;
            for (const auto &out: tx.outputs())
                create(out, index++);
        }
    }

    struct transaction_pots {
        uint64_t fees = 0, donations = 0;

        void add(bool valid, uint64_t fee, uint64_t donation)
        {
            if (valid) {
                fees += fee;
                donations += donation;
            }
        }
    };

    inline uint64_t collateral_fees(uint64_t inputs, uint64_t refund)
    {
        return inputs > refund ? inputs - refund : 0;
    }
}
