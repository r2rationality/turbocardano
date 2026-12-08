#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/types.hpp>

namespace turbo::cardano {
    inline void value_to_cbor(era_encoder &enc, const operational_cert &cert)
    {
        enc.array(4).bytes(cert.hot_key).uint(cert.seq_no).uint(cert.period).bytes(cert.sig);
    }
}
