#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#include <turbo/cardano/ledger/rules/deposits/change.hpp>

namespace turbo::cardano::ledger::rules {
    struct tx_balance {
        amount_sum in_coin {}, out_coin {};
        asset_sums in_assets {}, out_assets {};

        void charge(uint64_t fee, uint64_t donation)
        {
            out_coin += fee;
            out_coin += donation;
        }

        void consume(amount_sum coin, const auto &assets)
        {
            in_coin += coin;
            add_assets(in_assets, assets);
        }

        void produce(amount_sum coin, const auto &assets)
        {
            out_coin += coin;
            add_assets(out_assets, assets);
        }

        void validate(const deposit_change &deposits, uint64_t minted_coin=0)
        {
            if (minted_coin) [[unlikely]]
                throw error("cannot mint ADA");
            in_coin += deposits.in_coin;
            out_coin += deposits.out_coin;
            if (in_coin != out_coin || in_assets != out_assets) [[unlikely]]
                throw error{"consumed != produced: in_coin: {} out_coin: {} in_assets: {} out_assets: {}",
                    in_coin, out_coin, in_assets, out_assets};
        }

    private:
        static void add_assets(asset_sums &totals, const auto &assets)
        {
            for (const auto &[policy, entries]: assets)
                for (const auto &[name, quantity]: entries)
                    if (quantity)
                        totals[policy][name] += quantity;
        }
    };
}
