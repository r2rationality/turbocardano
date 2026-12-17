/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#pragma once
#include "native.hpp"
#include <span>
#include <turbo/common/scheduler.hpp>

namespace turbo::cli::ledger_dataset {
    struct case_state: cw::state {
        case_state(): cw::state{ cardano::config::get(), test_partitions(), ledger::shelley::state_init_mode::empty } {}

    private:
        // Cases run in parallel. Each case executes its partition barriers inline.
        static scheduler &test_partitions()
        {
            static thread_local scheduler sched{ 1 };
            return sched;
        }
    };

    struct cert_state: case_state {
        void reset();
        void load(const value &, const value &, const value &);
        value result(std::string_view) const;
        void apply(std::string_view, const value &, size_t);
        value run(std::string_view, const value &, const value &, const value &);
    };

    struct gov_state: cert_state {
        value run(const value &, value, const value &, uint64_t);
        void load_ledger(const value &, const value &, const protocol_params &);
        void apply_ledger(value &, std::span<const value>, ledger::timed_update_list &);
        void project_proposal(value &, const value &, const value &) const;
        void project_votes(value &) const;
    };

    value encode(const pool_params &);
    gov_action_id_t action_id(const value &);
    cw::gov_action_state_t proposal(const value &);
    cw::enact_state_t enacted(const value &, uint64_t);
    value encode(const cw::enact_state_t &, value);
}
