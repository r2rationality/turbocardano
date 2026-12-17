/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/subchain.hpp>
#include <turbo/common/test.hpp>

using namespace turbo;
using namespace turbo::cardano::ledger;

suite cardano_ledger_subchain_suite = [] {
    using boost::ext::ut::v2_1_0::nothrow;
    "cardano::ledger::subchain"_test = [] {
        const auto hash1 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "1" });
        const auto hash2 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "2" });
        const auto hash3 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "3" });
        const auto hash4 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "4" });
        const auto hash5 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "5" });
        const auto hash6 = crypto::blake2b::digest<cardano::block_hash>(std::string_view { "6" });
        "check_coherency"_test = [&] {
            expect(nothrow([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=1, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=0, .last_block_hash=hash1 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=0, .num_blocks=1, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=0, .last_block_hash=hash1 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=0, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=0, .last_block_hash=hash2 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=2, .valid_blocks=0,
                    .first_block_slot=1, .first_block_hash=hash1, .last_block_slot=0, .last_block_hash=hash2 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=1, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=0, .last_block_hash=hash2 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=1, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=1, .last_block_hash=hash1 }.check_coherency();
            }));
            expect(throws([&] {
                subchain { .offset=0, .num_bytes=100, .num_blocks=2, .valid_blocks=0,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=1, .last_block_hash=hash1 }.check_coherency();
            }));
        };
        "merge"_test = [&] {
            subchain sc1 { 100, 200, 1, 0, 5, hash1, 5, hash1 };
            expect(nothrow([&]{ sc1.check_coherency(); }));
            expect(!sc1);
            expect(sc1.end_offset() == 300ULL);
            subchain sc2 { 300, 200, 1, 1, 10, hash2, 10, hash2 };
            expect(!!sc2);
            expect(sc1 < sc2);
            sc1.merge(sc2);
            expect_equal(100, sc1.offset);
            expect_equal(400, sc1.num_bytes );
            expect_equal(500, sc1.end_offset());
            expect_equal(2, sc1.num_blocks);
            expect_equal(1, sc1.valid_blocks);
            expect(!sc1);
            expect(throws([&] {
                sc1.merge(subchain { 1000, 100, 1, 0, 10, hash2, 10, hash2 });
            }));
            expect(throws([&] {
                sc1.merge(subchain { 300, 100, 2, 0, 4, hash2, 10, hash2 });
            }));
        };
        "incorrect subchain"_test = [&] {
            subchain_list sl {};
            // invalid slot range
            expect(throws([&] {
                sl.add(subchain { .offset=0, .num_bytes=100, .num_blocks=1, .valid_blocks=1,
                    .first_block_slot=100, .last_block_slot=0 });
            }));
            sl.add(subchain { .offset=0, .num_bytes=100, .num_blocks=2, .valid_blocks=2,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=100, .last_block_hash=hash2 });
            // intersecting chunks
            expect(throws([&] {
                sl.add(subchain { .offset=99, .num_bytes=100, .num_blocks=2, .valid_blocks=2,
                    .first_block_slot=101, .first_block_hash=hash3, .last_block_slot=200, .last_block_hash=hash4 });
            }));
            // duplicate
            expect(throws([&] {
                sl.add(subchain { .offset=0, .num_bytes=100, .num_blocks=2, .valid_blocks=2,
                    .first_block_slot=0, .first_block_hash=hash1, .last_block_slot=100, .last_block_hash=hash2 });
            }));
        };
        "subchain_list"_test = [&]
        {
            "merge_valid"_test = [&] {
                subchain_list sl {};
                sl.add(subchain { 200, 200, 2, 2, 1'000, hash3, 1'500, hash4 });
                sl.add(subchain { 1000, 200, 2, 2, 10'000, hash5, 10'500, hash6 });
                expect_equal(0, sl.valid_size());
                expect_equal(cardano::optional_point {}, sl.max_valid_point());
                sl.add(subchain { 0, 200, 2, 2, 0, hash1, 900, hash2 });
                expect_equal( 400, sl.valid_size());
                expect_equal(cardano::optional_point { cardano::point { hash4, 1'500 } }, sl.max_valid_point());
                expect(sl.size() == 2ULL);
            };
            "a later proof range waits for all ancestors"_test = [&] {
                subchain_list sl{};
                sl.add(subchain{ 0, 100, 2, 2, 0, hash1, 10, hash2 });
                sl.add(subchain{ 200, 100, 2, 2, 40, hash5, 50, hash6 });
                expect_equal(sl.valid_size(), 100);
                sl.add(subchain{ 100, 100, 2, 2, 20, hash3, 30, hash4 });
                expect_equal(sl.valid_size(), 300);
                expect_equal(sl.size(), 1);
                expect_equal(sl.max_valid_point()->hash, hash6);
            };
        };
    };
};
