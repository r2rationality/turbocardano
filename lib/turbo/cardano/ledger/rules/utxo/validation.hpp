#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <turbo/cardano/common/types.hpp>

namespace turbo::cardano::ledger::rules {
    inline void validate_network(uint64_t actual, uint8_t expected)
    {
        if (actual != expected) [[unlikely]]
            throw error{"network id {} does not match the ledger network {}", actual, expected};
    }

    inline void validate_output_address(uint64_t network, uint8_t expected, size_t bootstrap_attrs)
    {
        validate_network(network, expected);
        if (bootstrap_attrs > 64) [[unlikely]]
            throw error("bootstrap address attributes exceed 64 bytes");
    }

    void validate_bootstrap_address(const byron_addr &, uint8_t network);

    inline void validate_output_address(const address &addr, uint8_t network)
    {
        if (addr.is_byron()) [[unlikely]]
            validate_bootstrap_address(addr.byron(), network);
        else
            validate_network(addr.network(), network);
    }

    inline void validate_tx_size(size_t size, const protocol_params &pp)
    {
        if (size > pp.max_transaction_size) [[unlikely]]
            throw error{"tx size of {} exceeded the limit of {}", size, pp.max_transaction_size};
    }

    inline void validate_reference_inputs(uint64_t version, bool overlap, size_t bytes, size_t limit)
    {
        if (version < 11 && overlap) [[unlikely]]
            throw error("an input is both a regular and a reference input");
        if (bytes > limit) [[unlikely]]
            throw error{"reference scripts have size {} exceeding the per-transaction limit {}", bytes, limit};
    }

    inline void validate_inputs(size_t count)
    {
        if (!count) [[unlikely]]
            throw error("transaction does not have any inputs");
    }

    inline void validate_collateral_inputs(const protocol_params &pp, size_t count, bool valid, bool has_redeemers)
    {
        if (count > pp.max_collateral_inputs) [[unlikely]]
            throw error("too many collateral inputs");
        if (!valid && !has_redeemers) [[unlikely]]
            throw error("invalid flag on a transaction without phase-2 scripts");
    }

    inline void validate_treasury(std::optional<uint64_t> declared, uint64_t actual)
    {
        if (declared && *declared != actual) [[unlikely]]
            throw error("current treasury assertion does not match the ledger");
    }
}
