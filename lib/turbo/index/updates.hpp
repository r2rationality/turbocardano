#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/index/vrf.hpp>

namespace turbo::index {
    struct chunk_updates {
        std::vector<vrf::item> leaders;

        void collect(const cardano::block_container &block)
        {
            if (block->era() >= 2) {
                const auto vrf = block->vrf();
                leaders.emplace_back(block->slot(), block->era(), block->kes().counter, block->protocol_ver(),
                    block->issuer_hash(), block->prev_hash(), vrf.vkey, vrf.leader_result, vrf.leader_proof,
                    vrf.nonce_result, vrf.nonce_proof);
            }
        }
    };
}
