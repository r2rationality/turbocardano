#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

namespace turbo::cardano::ledger::rules {
    // Events are sorted by ledger location and phase. Finish before processing the next transaction.
    template<typename Updates, typename Location, typename Process, typename Finish>
    void apply_ledger_updates(Updates &updates, Location &&location, Process &&process, Finish &&finish)
    {
        if (!updates.empty()) {
            auto current = location(updates.front());
            for (auto &update: updates) {
                const auto next = location(update);
                if (current.slot != next.slot || current.tx_idx != next.tx_idx) {
                    finish();
                    current = next;
                }
                process(update);
            }
        }
        finish();
    }
}
