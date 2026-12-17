/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.BlockBody.
// Included at class scope by lib/turbo/index/updates.hpp.

        void collect(const cardano::block_container &blk)
        {
            blk->foreach_update_proposal([&](const auto &prop) {
                timed.emplace_back(cardano::cert_loc_t { blk->slot(), 0, 0 }, prop);
            });
            blk->foreach_update_vote([&](const auto &vote) {
                timed.emplace_back(cardano::cert_loc_t { blk->slot(), 0, 0 }, vote);
            });
            cardano::ledger::rules::transaction_pots pots;
            for (const auto *tx: blk->txs()) {
                if (tx->invalid()) [[unlikely]] {
                    _collect_collateral(*tx);
                } else {
                    pots.add(true, blk->era() > 1 ? tx->fee() : 0, tx->donation());
                    _collect_tx(*tx);
                }
            }
            blocks.emplace_back(blk->slot(), blk->issuer_hash(), pots.fees, pots.donations, blk.end_offset(), numeric_cast<uint8_t>(blk->era()));
        }
