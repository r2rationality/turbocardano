#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <turbo/cardano/common/cert.hpp>

namespace turbo::cardano::ledger::rules {
    inline std::optional<script_hash> proposal_policy(const gov_action_t &action)
    {
        return std::visit([](const auto &a) -> std::optional<script_hash> {
            if constexpr (requires { a.policy_id; })
                return a.policy_id;
            return {};
        }, action.val);
    }
}
