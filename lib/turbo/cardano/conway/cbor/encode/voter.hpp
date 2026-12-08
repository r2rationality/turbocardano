#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/cert.hpp>

namespace turbo::cardano {
    inline void value_to_cbor(era_encoder &enc, const voter_t &voter)
    {
        enc.array(2).uint(static_cast<uint8_t>(voter.type)).bytes(voter.hash);
    }
}
