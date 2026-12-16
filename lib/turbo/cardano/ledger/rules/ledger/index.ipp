/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at class scope by lib/turbo/index/timed-update.hpp.

        void index_tx(const cardano::tx_base &tx) override
        {
            collect_ledger_updates(tx, dynamic_cast<const cardano::conway::tx_base *>(&tx),
                { tx.block().slot(), tx.index(), 0 },
                [&](const auto &loc, auto &&update, bool, bool) {
                    _data.emplace_back(loc, std::forward<decltype(update)>(update));
                }, [](const auto &) {});
        }

        void index_invalid_tx(const cardano::tx_base &tx) override
        {
            const auto slot = tx.block().slot();
            if (const auto *babbage_tx = dynamic_cast<const cardano::babbage::tx_base *>(&tx); babbage_tx) {
                if (const auto c_ret = babbage_tx->collateral_return(); c_ret)
                    _data.emplace_back(cardano::cert_loc_t { slot, tx.index(), 0 }, collected_collateral_refund { c_ret->coin });
            }
            tx.foreach_collateral([&](const auto &tx_in) {
                _data.emplace_back(cardano::cert_loc_t { slot, tx.index(), 0 }, collected_collateral_input { tx_in.hash, tx_in.idx });
            });
        }
