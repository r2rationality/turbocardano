/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Utxo.
// Included at class scope by lib/turbo/index/updates.hpp.

        void _del_utxo(const cardano::tx_out_ref &ref)
        {
            auto [it, created] = utxos.try_emplace(ref);
            if (!created) {
                if (it->second.address_raw.empty()) [[unlikely]]
                    throw error{"duplicate input in chunk {}", ref};
                utxos.erase(it);
            }
        }

        void _add_utxo(const cardano::tx_base &tx, const cardano::tx_output &out, const size_t idx)
        {
            const cardano::tx_out_ref ref { tx.hash(), idx };
            if (!utxos.try_emplace(ref, out).second) [[unlikely]]
                throw error{"duplicate output in chunk {}", ref};
        }
