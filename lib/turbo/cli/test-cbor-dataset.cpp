/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <turbo/cardano/common/cert.hpp>
#include <turbo/cardano/common/types.hpp>
#include <turbo/cardano/allegra/block.hpp>
#include <turbo/cardano/conway/block.hpp>
#include <turbo/cardano/dijkstra/block.hpp>
#include <turbo/cbor/encoder.hpp>
#include <turbo/cbor/normalize.hpp>
#include <turbo/cli/common.hpp>
#include <turbo/json.hpp>

namespace turbo::cli::test_cbor_dataset {
    namespace fs = std::filesystem;

    using codec_func = std::string (*)(buffer, bool, const std::optional<uint8_vector> &);
    using codec_map = std::unordered_map<std::string, codec_func>;

    template<cardano::era_t ERA, typename T>
    struct cbor_codec {
        static constexpr auto era = ERA;

        static buffer prepare(buffer source) { return source; }
        static buffer extract(buffer encoded) { return encoded; }
        static T decode(cbor::zero2::value &value) { return cardano::value_from_cbor<T>(value); }
        static uint8_vector encode(const T &value) {
            cardano::era_encoder enc{ERA};
            cardano::value_to_cbor(enc, value);
            return std::move(enc.cbor());
        }
    };

    template<cardano::era_t ERA, typename T>
    struct block_codec: cbor_codec<ERA, T> {
        static T decode(cbor::zero2::value &value) {
            return T { static_cast<uint64_t>(ERA) + 1, 0, 0, value, cardano::config::get() };
        }
    };

    template<cardano::era_t ERA, typename T>
    struct header_codec: cbor_codec<ERA, T> {
        static T decode(cbor::zero2::value &value) {
            return T { static_cast<uint64_t>(ERA) + 1, value, cardano::config::get() };
        }
    };

    template<cardano::era_t ERA, typename T>
    struct header_body_codec: header_codec<ERA, T> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.array(2).raw_cbor(source).bytes(cardano::cardano_kes_signature_data {});
            return std::move(enc.cbor());
        }
        static buffer extract(buffer encoded) {
            cbor::zero2::decoder dec { encoded };
            return dec.read().array().read().data_raw();
        }
    };

    template<uint64_t FIELD>
    struct conway_witness_codec: cbor_codec<cardano::era_t::conway, cardano::conway::transaction_witness_set_t> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.map(1).uint(FIELD).tag(258).array(1).raw_cbor(source);
            return std::move(enc.cbor());
        }
        static buffer extract(buffer encoded) {
            cbor::zero2::decoder dec { encoded };
            auto &it = dec.read().map();
            auto &key = it.read_key();
            return it.read_val(std::move(key)).tag().read().array().read().data_raw();
        }
    };

    struct conway_multiasset_codec: cbor_codec<cardano::era_t::conway, cardano::conway::value_t> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.array(2).uint(0).raw_cbor(source);
            return std::move(enc.cbor());
        }
        static uint8_vector encode(const cardano::conway::value_t &value) {
            cardano::era_encoder enc { cardano::era_t::conway };
            value.value.assets.to_cbor(enc);
            return std::move(enc.cbor());
        }
    };

    struct conway_auxiliary_data_array_codec: cbor_codec<cardano::era_t::conway, cardano::conway::auxiliary_data_t> {
        static cardano::conway::auxiliary_data_t decode(cbor::zero2::value &value) {
            return { cardano::conway::auxiliary_data_array_t::from_cbor(value) };
        }
    };

    struct conway_auxiliary_scripts_codec: conway_auxiliary_data_array_codec {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.array(2).map(0).raw_cbor(source);
            return std::move(enc.cbor());
        }
        static buffer extract(buffer encoded) {
            cbor::zero2::decoder dec { encoded };
            auto &it = dec.read().array();
            static_cast<void>(it.read().data_raw());
            return it.read().data_raw();
        }
    };

    struct dijkstra_proposal_codec: cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::proposal_procedures_t> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.tag(258).array(1).raw_cbor(source);
            return std::move(enc.cbor());
        }
        static buffer extract(buffer encoded) {
            cbor::zero2::decoder dec { encoded };
            return dec.read().tag().read().array().read().data_raw();
        }
    };

    template<uint64_t FIELD>
    struct dijkstra_body_field_codec: cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::transaction_body_t> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.map(4)
                .uint(0).array(0)
                .uint(1).array(0)
                .uint(2).uint(0)
                .uint(FIELD).raw_cbor(source);
            return std::move(enc.cbor());
        }
        static buffer extract(buffer encoded) {
            cbor::zero2::decoder dec { encoded };
            auto &it = dec.read().map();
            while (!it.done()) {
                auto &key = it.read_key();
                const auto field = key.uint();
                auto &value = it.read_val(std::move(key));
                if (field == FIELD)
                    return value.data_raw();
            }
            throw error{"reserialized Dijkstra transaction body omitted field {}", FIELD};
        }
    };

    void encode_dijkstra_test_header(cbor::encoder &enc, const bool contains_leios_certificate) {
        enc.array(2).array(12)
            .uint(0)
            .uint(0)
            .s_null()
            .bytes(cardano::vkey {})
            .bytes(cardano::vrf_vkey {})
            .array(2).bytes(cardano::vrf_result {}).bytes(cardano::vrf_proof {})
            .uint(0)
            .bytes(cardano::block_hash {})
            .array(4)
                .bytes(cardano::kes_vkey {})
                .uint(0)
                .uint(0)
                .bytes(cardano::signature {})
            .array(2).uint(13).uint(0)
            .boolean(contains_leios_certificate)
            .s_null()
            .bytes(cardano::cardano_kes_signature_data {});
    }

    struct dijkstra_block_body_codec: block_codec<cardano::era_t::dijkstra, cardano::dijkstra::block> {
        static uint8_vector prepare(buffer source) {
            cbor::zero2::decoder dec { source };
            auto &body = dec.read().array();
            static_cast<void>(body.read().data_raw());
            const bool contains_leios_certificate = !body.read().is_null();
            cbor::encoder enc {};
            enc.array(2);
            encode_dijkstra_test_header(enc, contains_leios_certificate);
            enc.raw_cbor(source);
            return std::move(enc.cbor());
        }
        static uint8_vector encode(const cardano::dijkstra::block &value) {
            cardano::era_encoder enc { cardano::era_t::dijkstra };
            value.body_to_cbor(enc);
            return std::move(enc.cbor());
        }
    };

    struct dijkstra_block_transaction_codec: block_codec<cardano::era_t::dijkstra, cardano::dijkstra::block> {
        static uint8_vector prepare(buffer source) {
            cbor::encoder enc {};
            enc.array(2);
            encode_dijkstra_test_header(enc, false);
            enc.array(3).array(1).raw_cbor(source).s_null().s_null();
            return std::move(enc.cbor());
        }
        static uint8_vector encode(const cardano::dijkstra::block &value) {
            cardano::era_encoder enc { cardano::era_t::dijkstra };
            static_cast<const cardano::dijkstra::tx &>(*value.txs().at(0)).to_cbor_for_block(enc);
            return std::move(enc.cbor());
        }
    };

    // Match the corpus's byteExactRuleNames: memoized ledger values preserve their
    // original encoding; other rules compare the normalized enclosing structure.
    template<typename CODEC, bool BYTE_EXACT = false>
    std::string check_sample(buffer source, bool decode_only, const std::optional<uint8_vector> &expected) {
        try {
            CODEC codec{};
            const auto prepared = codec.prepare(source);
            cbor::zero2::decoder dec {
                prepared,
                CODEC::era == cardano::era_t::dijkstra ? cbor::zero2::decoder::create_chunk_storage() : nullptr
            };
            const auto value = codec.decode(dec.read());
            if (!dec.done()) [[unlikely]]
                throw error("decode: the sample contains more than one top-level CBOR value");
            if (!expected)
                return "decode: succeeded when expected to fail";
            if (!decode_only) {
                try {
                    const auto encoded = codec.encode(value);
                    const auto output = codec.extract(encoded);
                    const bool matches = [&] {
                        if constexpr (BYTE_EXACT)
                            return output == static_cast<buffer>(*expected);
                        else
                            return cbor::normalize(output) == static_cast<buffer>(*expected);
                    }();
                    if (!matches) [[unlikely]]
                        return "encode: reserialization differs from the expected output";
                } catch (const std::exception &ex) {
                    return fmt::format("encode: {}", ex.what());
                }
            }
        } catch (const std::exception &ex) {
            if (expected)
                return fmt::format("decode: {}", ex.what());
        }
        return {};
    }

    template<cardano::era_t ERA>
    codec_map with_common_codecs(codec_map codecs) {
        codecs.insert({
            {"addr_keyhash", check_sample<cbor_codec<ERA, cardano::key_hash>>},
            {"asset_name", check_sample<cbor_codec<ERA, cardano::asset_name_t>>},
            {"auxiliary_data_hash", check_sample<cbor_codec<ERA, cardano::hash_32>>},
            {"block_number", check_sample<cbor_codec<ERA, uint64_t>>},
            {"coin", check_sample<cbor_codec<ERA, uint64_t>>},
            {"committee_cold_credential", check_sample<cbor_codec<ERA, cardano::credential_t>>},
            {"committee_hot_credential", check_sample<cbor_codec<ERA, cardano::credential_t>>},
            {"drep_credential", check_sample<cbor_codec<ERA, cardano::credential_t>>},
            {"drep_voting_thresholds", check_sample<cbor_codec<ERA, cardano::drep_voting_thresholds_t>>},
            {"epoch", check_sample<cbor_codec<ERA, uint64_t>>},
            {"ex_unit_prices", check_sample<cbor_codec<ERA, cardano::ex_unit_prices>>},
            {"ex_units", check_sample<cbor_codec<ERA, cardano::ex_units>>},
            {"guardrails_script_hash", check_sample<cbor_codec<ERA, cardano::script_hash>>},
            {"hash28", check_sample<cbor_codec<ERA, cardano::key_hash>>},
            {"hash32", check_sample<cbor_codec<ERA, cardano::hash_32>>},
            {"ipv4", check_sample<cbor_codec<ERA, cardano::ipv4_addr>>},
            {"ipv6", check_sample<cbor_codec<ERA, cardano::ipv6_addr>>},
            {"kes_period", check_sample<cbor_codec<ERA, uint64_t>>},
            {"kes_vkey", check_sample<cbor_codec<ERA, cardano::kes_vkey>>},
            {"metadata", check_sample<cbor_codec<ERA, cardano::shelley::metadata_t>>},
            {"metadatum", check_sample<cbor_codec<ERA, cardano::shelley::metadatum_t>>},
            {"policy_id", check_sample<cbor_codec<ERA, cardano::script_hash>>},
            {"pool_keyhash", check_sample<cbor_codec<ERA, cardano::pool_hash>>},
            {"pool_metadata", check_sample<cbor_codec<ERA, cardano::pool_metadata>>},
            {"pool_voting_thresholds", check_sample<cbor_codec<ERA, cardano::pool_voting_thresholds_t>>},
            {"reward_account", check_sample<cbor_codec<ERA, cardano::reward_id_t>>},
            {"script_data_hash", check_sample<cbor_codec<ERA, cardano::hash_32>>},
            {"script_hash", check_sample<cbor_codec<ERA, cardano::script_hash>>},
            {"signature", check_sample<cbor_codec<ERA, cardano::signature>>},
            {"slot", check_sample<cbor_codec<ERA, uint64_t>>},
            {"stake_credential", check_sample<cbor_codec<ERA, cardano::credential_t>>},
            {"transaction_id", check_sample<cbor_codec<ERA, cardano::tx_hash>>},
            {"vkey", check_sample<cbor_codec<ERA, cardano::vkey>>},
            {"vrf_keyhash", check_sample<cbor_codec<ERA, cardano::hash_32>>},
            {"vrf_vkey", check_sample<cbor_codec<ERA, cardano::vrf_vkey>>},
            {"withdrawals", check_sample<cbor_codec<ERA, cardano::shelley::withdrawals_t>>}
        });
        return codecs;
    }

    const codec_map &codecs_for(const fs::path &sample_dir) {
        static const codec_map conway_codecs = with_common_codecs<cardano::era_t::conway>({
            {"%constr<plutus_data>", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::plutus_data_t>>},
            {"%multiasset<positive_coin>", check_sample<conway_multiasset_codec>},
            {"anchor", check_sample<cbor_codec<cardano::era_t::conway, cardano::anchor_t>>},
            {"auxiliary_data", check_sample<cbor_codec<cardano::era_t::conway, cardano::decoded_cbor_t<cardano::conway::auxiliary_data_t>>, true>},
            {"auxiliary_data_array", check_sample<conway_auxiliary_data_array_codec>},
            {"auxiliary_data_map", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::auxiliary_data_map_t>>},
            {"auxiliary_scripts", check_sample<conway_auxiliary_scripts_codec>},
            {"babbage_transaction_output", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::transaction_output_t>>},
            {"block", check_sample<block_codec<cardano::era_t::conway, cardano::conway::block>>},
            {"bootstrap_witness", check_sample<conway_witness_codec<2>>},
            {"certificate", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::certificate_t>>},
            {"certificates", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::certificates_t>>},
            {"constitution", check_sample<cbor_codec<cardano::era_t::conway, cardano::constitution_t>>},
            {"cost_models", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::cost_models_t>>},
            {"credential", check_sample<cbor_codec<cardano::era_t::conway, cardano::credential_t>>},
            {"datum_option", check_sample<cbor_codec<cardano::era_t::conway, cardano::datum_option_t>>},
            {"drep", check_sample<cbor_codec<cardano::era_t::conway, cardano::drep_t>>},
            {"gov_action", check_sample<cbor_codec<cardano::era_t::conway, cardano::gov_action_t>>},
            {"gov_action_id", check_sample<cbor_codec<cardano::era_t::conway, cardano::gov_action_id_t>>},
            {"header", check_sample<header_codec<cardano::era_t::conway, cardano::conway::block_header>, true>},
            {"header_body", check_sample<header_body_codec<cardano::era_t::conway, cardano::conway::block_header>>},
            {"mint", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::mint_t>>},
            {"native_script", check_sample<cbor_codec<cardano::era_t::conway, cardano::decoded_cbor_t<cardano::allegra::native_script_t>>, true>},
            {"nonnegative_interval", check_sample<cbor_codec<cardano::era_t::conway, rational_u64>>},
            {"plutus_data", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::plutus_data_t>, true>},
            {"plutus_v1_script", check_sample<conway_witness_codec<3>>},
            {"plutus_v2_script", check_sample<conway_witness_codec<6>>},
            {"plutus_v3_script", check_sample<conway_witness_codec<7>>},
            {"proposal_procedure", check_sample<cbor_codec<cardano::era_t::conway, cardano::proposal_procedure_t>>},
            {"proposal_procedures", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::proposal_procedures_t>>},
            {"protocol_param_update", check_sample<cbor_codec<cardano::era_t::conway, cardano::param_update_t>>},
            {"protocol_version", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::protocol_version_t>>},
            {"redeemer", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::redeemer_t>>},
            {"redeemers", check_sample<cbor_codec<cardano::era_t::conway, cardano::decoded_cbor_t<cardano::conway::redeemers_t>>, true>},
            {"relay", check_sample<cbor_codec<cardano::era_t::conway, cardano::relay_info>>},
            {"script", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::script_t>>},
            {"transaction", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::transaction_t>>},
            {"transaction_body", check_sample<cbor_codec<cardano::era_t::conway, cardano::decoded_cbor_t<cardano::conway::transaction_body_t>>, true>},
            {"transaction_input", check_sample<cbor_codec<cardano::era_t::conway, cardano::shelley::transaction_input_t>>},
            {"transaction_output", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::transaction_output_t>>},
            {"transaction_witness_set", check_sample<cbor_codec<cardano::era_t::conway, cardano::decoded_cbor_t<cardano::conway::transaction_witness_set_t>>, true>},
            {"value", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::value_t>>},
            {"vkeywitness", check_sample<conway_witness_codec<0>>},
            {"voting_procedure", check_sample<cbor_codec<cardano::era_t::conway, cardano::voting_procedure_t>>},
            {"voting_procedures", check_sample<cbor_codec<cardano::era_t::conway, cardano::conway::voting_procedures_t>>}
        });
        static const codec_map dijkstra_codecs = with_common_codecs<cardano::era_t::dijkstra>({
            {"%constr<plutus_data>", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::plutus_data_t>>},
            {"account_balance_interval", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::account_balance_interval_t>>},
            {"account_balance_intervals", check_sample<dijkstra_body_field_codec<26>>},
            {"auxiliary_data", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::auxiliary_data_t>>, true>},
            {"block", check_sample<block_codec<cardano::era_t::dijkstra, cardano::dijkstra::block>>},
            {"block_body", check_sample<dijkstra_block_body_codec>},
            {"block_transaction", check_sample<dijkstra_block_transaction_codec>},
            {"certificate", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::certificate_t>>},
            {"certificates", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::certificates_t>>},
            {"cost_models", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::conway::cost_models_t>>},
            {"credential", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::credential_t>>},
            {"datum_option", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::datum_option_t>>},
            {"drep", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::drep_t>>},
            {"gov_action", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::governance_action_t>>},
            {"header", check_sample<header_codec<cardano::era_t::dijkstra, cardano::dijkstra::block_header>, true>},
            {"header_body", check_sample<header_body_codec<cardano::era_t::dijkstra, cardano::dijkstra::block_header>>},
            {"header_version_info", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::header_version_info_t>>},
            {"eb_references_announcement", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::eb_announcement_t>>},
            {"leios_certificate", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::leios_certificate_t>>},
            {"mempool_transaction", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::transaction_t>>},
            {"native_script", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::native_script_t>>, true>},
            {"plutus_data", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::plutus_data_t>, true>},
            {"proposal_procedure", check_sample<dijkstra_proposal_codec>},
            {"proposal_procedures", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::proposal_procedures_t>>},
            {"protocol_param_update", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::protocol_param_update_t>>},
            {"redeemers", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::redeemers_t>>, true>},
            {"relay", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::relay_info>>},
            {"script", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::script_t>>},
            {"sub_transaction_body", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::sub_transaction_body_t>>>},
            {"transaction", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::transaction_t>>},
            {"transaction_body", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::transaction_body_t>>, true>},
            {"transaction_input", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::shelley::transaction_input_t>>},
            {"transaction_output", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::transaction_output_t>>},
            {"transaction_witness_set", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::decoded_cbor_t<cardano::dijkstra::transaction_witness_set_t>>, true>},
            {"value", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::value_t>>},
            {"voting_procedure", check_sample<cbor_codec<cardano::era_t::dijkstra, cardano::dijkstra::voting_procedure_t>>},
            {"voting_procedures", check_sample<dijkstra_body_field_codec<19>>}
        });

        auto dataset_path = sample_dir;
        if (!dataset_path.has_filename())
            dataset_path = dataset_path.parent_path();
        const auto era_name = dataset_path.filename().string();
        if (era_name == "conway")
            return conway_codecs;
        if (era_name == "dijkstra")
            return dijkstra_codecs;
        throw error{"can't determine a supported era from dataset directory {}", sample_dir};
    }

    struct cmd: command {
        void configure(config &cmd) const override {
            cmd.name = "test-cbor-dataset";
            cmd.desc = "evaluate era-specific CBOR codecs against a generated dataset";
            cmd.args.expect({ "<dataset-dir>", "[<type>...]" });
            cmd.opts.try_emplace("decode-only", "only deserialize samples; skip reserialization and expected-output comparison");
            cmd.opts.try_emplace("results-file", "write JSON results to the specified file");
            cmd.usage = "test-cbor-dataset [--decode-only] [--results-file=<file>] <dataset-dir> [<type>...]";
        }

        void run(const arguments &args, const options &opts) const override {
            const bool decode_only = opts.contains("decode-only");
            const auto results_file = opts.find("results-file");
            if (results_file != opts.end() && (!results_file->second || results_file->second->empty()))
                throw error("--results-file requires a non-empty filename");
            const fs::path requested_sample_dir { args.at(0) };
            if (!fs::is_directory(requested_sample_dir)) [[unlikely]]
                throw error{"expected a dataset directory: {}", requested_sample_dir};
            const auto sample_dir = fs::canonical(requested_sample_dir);
            const auto &codecs = codecs_for(sample_dir);

            const auto types = args | std::views::drop(1);

            std::map<std::string, std::string> res{};
            for (const auto &e: fs::recursive_directory_iterator(sample_dir)) {
                static constexpr std::string_view in_ext{".input.cbor"};
                static constexpr std::string_view exp_ext{".expected.cbor"};
                const auto path = e.path().string();
                if (!e.is_regular_file() || !path.ends_with(in_ext))
                    continue;
                const auto relative_path = e.path().lexically_relative(sample_dir);
                const auto relative_dir = relative_path.parent_path();
                auto part_it = relative_dir.begin();
                if (part_it == relative_dir.end()) [[unlikely]]
                    throw error{"can't determine the type name from path {}", relative_path};
                const auto type_name = (part_it++)->string();
                if (part_it == relative_dir.end()) [[unlikely]]
                    throw error{"can't determine the test name from path {}", relative_path};
                auto test_name = (part_it++)->string();
                if (part_it != relative_dir.end()) [[unlikely]]
                    throw error{"test-case's path is too depp: {}", relative_path};
                if (!types.empty() && std::find(types.begin(), types.end(), type_name) == types.end())
                    continue;

                auto &result = res[relative_path.generic_string()];
                const auto codec_it = codecs.find(type_name);
                if (codec_it == codecs.end()) {
                    result = fmt::format("decode: dataset codec not registered: {}", type_name);
                    continue;
                }
                std::string_view error_category = "decode";
                try {
                    const auto original = file::read(path);
                    std::optional<uint8_vector> expected{};
                    if (test_name == "valid" || test_name == "manual-valid") {
                        error_category = "encode";
                        expected = file::read(std::string{path}.replace(path.size() - in_ext.size(), in_ext.size(), exp_ext));
                    }
                    error_category = "decode";
                    result = codec_it->second(original, decode_only, expected);
                } catch (const std::exception &ex) {
                    result = fmt::format("{}: {}", error_category, ex.what());
                }
            }
            if (res.empty()) [[unlikely]]
                throw error{"dataset has no samples: {} type-filters: {}", sample_dir, types.size()};
            if (results_file != opts.end()) {
                json::object results{};
                for (const auto &[path, message]: res)
                    results.emplace(path, message.empty() ? static_cast<json::value>(true) : static_cast<json::value>(message));
                json::save_pretty(*results_file->second, results);
                logger::info("results file written: {}", *results_file->second);
            }
            const auto failed = std::ranges::count_if(res, [](const auto &it) {
                return !it.second.empty();
            });
            logger::log(failed ? logger::level::err : logger::level::info,
                "failed: {} out of: {} pass rate: {:0.3f}%",
                failed, res.size(), static_cast<double>(res.size() - failed) * 100 / res.size());
            {
                std::map<std::string, size_t> error_counts {};
                for (const auto &[path, err]: res) {
                    if (!err.empty())
                        ++error_counts[err];
                }
                std::vector<std::pair<std::string, size_t>> error_stats { error_counts.begin(), error_counts.end() };
                std::ranges::stable_sort(error_stats, std::ranges::greater {}, &decltype(error_stats)::value_type::second);
                for (const auto &[err, count]: error_stats)
                    logger::error("\t{}: {}", count, err);
            }
        }
    };

    static auto instance = command::reg(std::make_shared<cmd>());
}
