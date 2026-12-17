/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at class scope by lib/turbo/index/updates.hpp.

        void _collect_tx(const cardano::tx_base &tx)
        {
            timed_update::collect_ledger_updates(tx, dynamic_cast<const cardano::conway::tx_base *>(&tx),
                { tx.block().slot(), tx.index(), 0 },
                [&](const auto &loc, auto &&update, bool, bool) {
                    timed.emplace_back(loc, std::forward<decltype(update)>(update));
                }, [](const auto &) {});
            cardano::ledger::rules::apply_utxos(tx, static_cast<const cardano::tx_output *>(nullptr),
                [&](const auto &input) { _del_utxo(input); },
                [&](const auto &out, size_t i) { _add_utxo(tx, out, i); });
        }

        void _collect_collateral(const cardano::tx_base &tx)
        {
            const cardano::cert_loc_t loc { tx.block().slot(), tx.index(), 0 };
            if (const auto *babbage = dynamic_cast<const cardano::babbage::tx_base *>(&tx)) {
                if (const auto &refund = babbage->collateral_return()) {
                    timed.emplace_back(loc, timed_update::collected_collateral_refund { refund->coin });
                    _add_utxo(tx, *refund, tx.outputs().size());
                }
            }
            tx.foreach_collateral([&](const auto &input) {
                timed.emplace_back(loc, timed_update::collected_collateral_input { input.hash, input.idx });
            });
        }
