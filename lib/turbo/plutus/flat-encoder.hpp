#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/plutus/flat.hpp>

namespace turbo::plutus::flat {
    extern uint8_vector encode(const term &);
    extern uint8_vector encode(const version &, const term &, bls_literals bls=bls_literals::reject);
    extern uint8_vector encode_cbor(const version &, const term &);
}
