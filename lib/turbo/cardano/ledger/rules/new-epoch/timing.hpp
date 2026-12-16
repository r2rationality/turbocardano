#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <cstdint>

namespace turbo::cardano::ledger::rules {
    constexpr bool next_epoch(uint64_t current, uint64_t target)
    {
        return target > current && target - current == 1;
    }

    constexpr bool reward_update_due(uint64_t epoch_slot, uint64_t stability_window, bool pending)
    {
        return !pending && epoch_slot > stability_window;
    }
}
