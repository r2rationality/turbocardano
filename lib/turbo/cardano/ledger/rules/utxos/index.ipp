/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Utxo.
// Included at class scope by lib/turbo/index/utxo.hpp.

        void index_tx(const cardano::tx_base &tx) override
        {
            cardano::ledger::rules::apply_utxos(tx, static_cast<const cardano::tx_output *>(nullptr),
                [&](const auto &input) { _del_utxo(_data, input); },
                [&](const auto &out, size_t i) { _add_utxo(_data, tx, out, i); });
        }

        void _del_utxo(data_type &idx, const cardano::tx_out_ref &txo_id)
        {
            auto [it, created] = idx.try_emplace(txo_id);
            // If a txo is created and consumed within the same chunk, don't report it.
            if (!created) [[unlikely]] {
                if (!it->second.address_raw.empty()) [[likely]] {
                    idx.erase(it);
                } else {
                    throw error{"found a non-unique TXO in the same chunk {}", txo_id};
                }
            }
        }

        static void _add_utxo(data_type &idx, const cardano::tx_base &tx, const cardano::tx_output &tx_out, const size_t txo_idx)
        {
            if (const auto [it, created] = idx.try_emplace(cardano::tx_out_ref { tx.hash(), txo_idx }, tx_out ); !created) [[unlikely]]
                throw error{"found a non-unique TXO {}#{}", tx.hash(), txo_idx};
        }
