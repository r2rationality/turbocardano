#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/types.hpp>
#include <turbo/cardano/common/common.hpp>

namespace turbo::index::vrf {
    struct item {
        uint64_t slot = 0;
        uint64_t era = 0;
        uint64_t kes_counter = 0;
        cardano::protocol_version protocol_ver {};
        cardano::pool_hash pool_id {};
        cardano::block_hash prev_hash {};
        cardano::vrf_vkey vkey {};
        cardano::vrf_result leader_result {};
        cardano::vrf_proof leader_proof {};
        cardano::vrf_result nonce_result {};
        cardano::vrf_proof nonce_proof {};
    };
}
