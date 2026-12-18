/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at class scope by lib/turbo/txwit/validator.cpp.

            void _validate_witnesses_and_invariants(batch_info &part, const std::shared_ptr<deferred_batch> &deferred)
            {
                _validate_max_stats(part);
                _validate_reference_scripts(part);
                _validate_witnesses(part, deferred);
            }
