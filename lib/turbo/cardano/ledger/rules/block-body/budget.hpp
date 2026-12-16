#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <turbo/cardano/common/types.hpp>

namespace turbo::cardano::ledger::rules {
    template<typename Hash>
    bool body_hash_matches(const Hash &actual, const Hash &declared)
    {
        return actual == declared;
    }

    inline void validate_body_size(uint64_t slot, size_t size, size_t declared)
    {
        if (size != declared) [[unlikely]]
            throw error{"block at slot {} has body size {} but its header declares {}", slot, size, declared};
    }

    inline void validate_block_references(uint64_t slot, size_t bytes, size_t limit)
    {
        if (bytes > limit) [[unlikely]]
            throw error{"slot {} reference scripts have total size {} exceeding the per-block limit {}", slot, bytes, limit};
    }

    struct block_budget {
        ex_units used {};

        void add(const ex_units &budget)
        {
            if (budget.mem > UINT64_MAX - used.mem || budget.steps > UINT64_MAX - used.steps) [[unlikely]]
                throw error("block execution unit overflow");
            used.mem += budget.mem;
            used.steps += budget.steps;
        }

        void validate(const ex_units &limit) const
        {
            if (used.mem > limit.mem || used.steps > limit.steps) [[unlikely]]
                throw error("block exceeds maxBlockExUnits");
        }
    };
}
