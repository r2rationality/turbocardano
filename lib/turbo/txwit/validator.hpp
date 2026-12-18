#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/chunk-registry.hpp>

namespace turbo::cardano::ledger {
    struct update_undo_t;
}

namespace turbo::txwit {
    enum class witness_type { all, vkey, script, none };
    enum class validation_mode { block, transaction };
    using error_handler_func = std::function<void(const std::string &)>;

    extern witness_type witness_type_from_str(std::string_view);

    struct processor {
        processor(const chunk_registry &, cardano::ledger::state &,
            const error_handler_func &on_error=[](const std::string &what) { throw error(what); });
        ~processor();
        uint64_t end_offset() const;
        using undo_sink_t = std::function<void(cardano::ledger::update_undo_t &&)>;
        void on_undo(undo_sink_t);
        // The caller records undo and seals the segment after all checks have been submitted.
        void apply_incremental(storage::chunk_cptr_list, const validator::validation_group &,
            const std::function<void()> &before_apply);
        void reset();
        void cache(const cardano::block_hash &, buffer);
        // The block supplies transaction bytes and slots; no block accounting or ticks are applied.
        void apply_transactions(const cardano::block_container &, uint32_t transaction_index_offset=0);
        // Run before_apply once, after starting preparation (if any).
        // Transaction mode uses the current ledger environment without block accounting or ticks.
        // transaction_index_offset preserves ledger ordering across separate calls at the same slot.
        void apply(storage::chunk_cptr_list, const cardano::optional_point &from={},
            const cardano::optional_point &to={}, witness_type type=witness_type::all,
            const std::function<void()> &before_apply={}, validation_mode mode=validation_mode::block,
            uint32_t transaction_index_offset=0);
    private:
        struct impl;
        std::unique_ptr<impl> _impl;
    };

    extern cardano::optional_point validate(const chunk_registry &cr, const cardano::optional_point &from={},
          const cardano::optional_point &to={}, witness_type type=witness_type::all,
          const error_handler_func &error_handler=[](const std::string &what) {
              throw error{"txwit: error: {}", what};
          });
}
