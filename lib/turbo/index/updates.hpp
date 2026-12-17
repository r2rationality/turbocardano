#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <memory>
#include <turbo/cardano/ledger/rules/utxos/transition.hpp>
#include <turbo/index/block-fees.hpp>
#include <turbo/index/timed-update.hpp>
#include <turbo/index/vrf.hpp>

namespace turbo::index {
    struct ledger_updates {
        std::vector<block_fees::item> blocks;
        std::vector<timed_update::item> timed;
        cardano::txo_map utxos;

        static constexpr auto serialize(auto &archive, auto &self)
        {
            return archive(self.blocks, self.timed, self.utxos);
        }

#include <turbo/cardano/ledger/rules/block-body/index.ipp>
    private:
#include <turbo/cardano/ledger/rules/ledger/index.ipp>
#include <turbo/cardano/ledger/rules/utxos/index.ipp>
    };

    struct chunk_updates {
        std::vector<vrf::item> leaders;
        std::unique_ptr<ledger_updates> ledger;

        void collect(const cardano::block_container &block)
        {
            if (block->era() >= 2) {
                const auto vrf = block->vrf();
                leaders.emplace_back(block->slot(), block->era(), block->kes().counter, block->protocol_ver(),
                    block->issuer_hash(), block->prev_hash(), vrf.vkey, vrf.leader_result, vrf.leader_proof,
                    vrf.nonce_result, vrf.nonce_proof);
            }
            if (ledger)
                ledger->collect(block);
        }
    };
}
