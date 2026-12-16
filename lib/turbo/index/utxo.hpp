#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/index/common.hpp>
#include <turbo/cardano/ledger/rules/utxos/transition.hpp>

namespace turbo::index::utxo {
    struct chunk_indexer: chunk_indexer_one_epoch_base<cardano::txo_map> {
        using chunk_indexer_one_epoch_base::chunk_indexer_one_epoch_base;
    protected:
#include <turbo/cardano/ledger/rules/utxos/index.ipp>

        void index_invalid_tx(const cardano::tx_base &tx) override;
    private:

    };
    using indexer = indexer_one_epoch<chunk_indexer>;
}
