/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */
#pragma once
#include "value.hpp"
#include <turbo/cardano/ledger/rules/conway.hpp>

namespace turbo::cli::ledger_dataset {
    using namespace cardano;
    namespace cw = cardano::ledger::conway;
    inline constexpr uint64_t slots_per_epoch = 4320;

    template<typename Hash=key_hash>
    Hash hash_of(const value &v)
    {
        Hash result {};
        auto n = v.u();
        for (size_t i = 0; i < sizeof(n); ++i, n >>= 8)
            result[result.size() - i - 1] = static_cast<uint8_t>(n);
        return result;
    }

    inline value id_of(const auto &hash)
    {
        uint64_t n = 0;
        for (auto b: hash)
            n = n * 256 + b;
        return n;
    }

    inline credential_t credential(const value &v) { return { hash_of(v[1]), v[0].u() == 1 }; }
    inline value encode(const credential_t &c) { return array({ c.script, id_of(c.hash) }); }

    inline reward_id_t reward(const value &v)
    {
        const auto c = credential(v[1]);
        reward_id_t result {};
        result[0] = numeric_cast<uint8_t>((c.script ? 0xf0 : 0xe0) + v[0].u());
        std::ranges::copy(c.hash, result.begin() + 1);
        return result;
    }

    inline unit_interval ratio(const value &v) { return { v[0].u(), v[1].u() }; }
    inline value encode(const rational_u64 &r)
    {
        auto result = array({ r.numerator, r.denominator });
        result.type = value::kind::fraction;
        return result;
    }

    inline anchor_t anchor(const value &v) { return { v[0].text, hash_of<datum_hash>(v[1]) }; }
    protocol_params parameters(const value &);
    pool_params pool(const value &);
    drep_t drep(const value &);
    conway::vote_info_t vote_info(const value &);
    proposal_t proposal_info(const value &, const value &, uint8_t network=0);
    cert_t certificate(const value &);
    cw::committee_t::member_key_map hot_keys(const value &);
}
