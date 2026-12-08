#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/types.hpp>

namespace turbo::cardano {
    struct plutus_language {
        script_type script;

        uint64_t id() const { return static_cast<uint64_t>(script) - 1; }
        void to_cbor(cbor::encoder &enc) const { enc.uint(id()); }
    };
}

namespace turbo::cardano::conway {
    // Cost-model maps preserve unknown Word8 keys for forward compatibility.
    struct cost_model_key {
        uint8_t id;

        static cost_model_key from_cbor(cbor::zero2::value &v)
        {
            const auto key = v.uint();
            if (key > 255) [[unlikely]]
                throw error{"unsupported Conway language: {}", key};
            return { static_cast<uint8_t>(key) };
        }

        std::optional<plutus_language> known_language() const
        {
            if (id > plutus_language { script_type::plutus_v3 }.id())
                return {};
            return plutus_language { static_cast<script_type>(id + 1) };
        }
    };
}
