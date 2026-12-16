/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.BlockBody.
// Included at class scope by lib/turbo/index/block-fees.hpp.

        void _index_epoch(const cardano::block_container &blk, data_type &idx) override
        {
            cardano::ledger::rules::transaction_pots pots;
            blk->foreach_tx([&](const auto &tx) {
                pots.add(!tx.invalid(), blk->era() > 1 ? tx.fee() : 0, tx.donation());
            });
            idx.emplace_back(blk->slot(), blk->issuer_hash(), pots.fees, pots.donations, blk.offset() + blk.size(), numeric_cast<uint8_t>(blk->era()));
        }
