/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include "validation.hpp"
#include <turbo/cbor/zero2.hpp>

namespace turbo::cardano::ledger::rules {
    void validate_bootstrap_address(const byron_addr &byron, uint8_t network)
    {
        auto attrs = cbor::zero2::parse(byron.attrs());
        auto &it = attrs.get().map();
        size_t size = 0;
        uint8_t id = 1;
        while (!it.done()) {
            auto &key = it.read_key();
            const auto tag = key.uint();
            const auto bytes = it.read_val(std::move(key)).bytes();
            switch (tag) {
                case 1: size += cbor::zero2::parse(bytes).get().bytes().size(); break;
                case 2: id = 0; break; // Byron network magic is present on testnets.
                default: size += bytes.size(); break;
            }
        }
        validate_output_address(id, network, size);
    }
}
