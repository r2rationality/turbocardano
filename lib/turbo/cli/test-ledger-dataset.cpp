/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <cctype>
#include <turbo/cbor/encoder.hpp>
#include <turbo/cbor/zero2.hpp>
#include <turbo/common/cli.hpp>
#include <turbo/common/scheduler.hpp>
#include <turbo/common/scope-exit.hpp>
#include <turbo/file.hpp>
#include <turbo/util.hpp>
#include "ledger-dataset/value.hpp"

namespace turbo::cli::ledger_dataset {
    namespace fs = std::filesystem;

    static value decode(cbor::zero2::value &v)
    {
        using enum cbor::major_type;
        switch (v.type()) {
            case uint: return v.uint();
            case nint: return value { value::kind::negative, v.nint() };
            case simple:
                switch (v.special()) {
                    case cbor::special_val::s_null: return {};
                    case cbor::special_val::s_true: return boolean(true);
                    case cbor::special_val::s_false: return boolean(false);
                    default: break;
                }
                break;
            case text: {
                value result { value::kind::text };
                result.text = v.text();
                return result;
            }
            case tag: {
                auto &t = v.tag();
                if (t.id() == 30) {
                    auto fraction = decode(t.read());
                    if (fraction.type != value::kind::array || fraction.items.size() != 2 || !fraction[1].u())
                        throw error("invalid fraction");
                    fraction.type = value::kind::fraction;
                    return fraction;
                }
                if (t.id() == 2 || t.id() == 3) {
                    value result { value::kind::big, t.id() };
                    result.text = static_cast<std::string_view>(t.read().bytes());
                    return result;
                }
                break;
            }
            case array: {
                auto result = ledger_dataset::array();
                auto &a = v.array();
                while (!a.done())
                    result.items.push_back(decode(a.read()));
                return result;
            }
            case map: {
                auto result = ledger_dataset::map();
                auto &m = v.map();
                while (!m.done()) {
                    auto &k = m.read_key();
                    auto key = decode(k);
                    if (result.contains(key))
                        throw error("duplicate map key");
                    result.append(std::move(key), decode(m.read_val(std::move(k))));
                }
                return result;
            }
            default: break;
        }
        throw error("unexpected CBOR value");
    }

    static void encode(cbor::encoder &enc, const value &v)
    {
        using enum value::kind;
        switch (v.type) {
            case null: enc.s_null(); break;
            case number: enc.uint(v.number); break;
            case negative: enc.nint(v.number - 1); break;
            case boolean: enc.boolean(v.flag()); break;
            case text: enc.text(v.text); break;
            case big: enc.tag(v.number).bytes(buffer { std::string_view { v.text } }); break;
            case fraction: enc.tag(30); [[fallthrough]];
            case array:
                enc.array(v.items.size());
                for (const auto &x: v.items)
                    encode(enc, x);
                break;
            case map:
                enc.map(v.items.size());
                for (const auto &entry: v.items) {
                    encode(enc, entry[0]);
                    encode(enc, entry[1]);
                }
                break;
        }
    }

    static value read_cbor(const fs::path &path)
    {
        const auto bytes = file::read(path.string());
        cbor::zero2::decoder dec { bytes };
        auto result = decode(dec.read());
        if (!dec.done())
            throw error("trailing bytes in {}", path.string());
        return result;
    }

    static value transition(std::string_view rule, const sample &s)
    {
        if (rule == "DELEG" || rule == "POOL" || rule == "CERT" || rule == "CERTS" || rule == "GOVCERT" || rule == "PRE-CERT")
            return certificates(rule, s.env, s.state, s.signal);
        if (rule == "GOV" || rule == "GOVS" || rule == "ENACT" || rule == "RATIFY" || rule == "RATIFIES")
            return governance(rule, s.env, s.state, s.signal);
        if (rule == "UTXOS" || rule == "UTXO" || rule == "UTXOW" || rule == "LEDGER" || rule == "LEDGERS")
            return transactions(rule, s);
        return epochs(rule, s);
    }

    static void replay(std::string_view rule, const fs::path &dir, const fs::path &destination)
    {
        sample s;
        fs::path state_file;
        for (const auto &file: fs::directory_iterator(dir / "input")) {
            const auto name = file.path().filename().string();
            if (name.starts_with("state.")) {
                state_file = file.path().filename();
                s.state = read_cbor(file.path());
            } else if (name.starts_with("environment."))
                s.env = read_cbor(file.path());
            else if (name.starts_with("signal."))
                s.signal = read_cbor(file.path());
            else if (name.starts_with("external."))
                s.external = read_cbor(file.path());
            else
                throw error("unexpected ledger input {}", file.path());
        }
        if (state_file.empty())
            throw error("missing ledger state in {}", dir);

        cbor::encoder enc;
        try {
            encode(enc, transition(rule, s));
        } catch (const rejected &) {
            return file::write(destination / "rejected", buffer {});
        } catch (const unsupported &ex) {
            return file::write(destination / "unsupported", std::string_view { ex.reason });
        } catch (const std::exception &ex) {
            return file::write(destination / "error", std::string_view { ex.what() });
        }
        file::write(destination / state_file, enc.cbor());
    }

    struct cmd: command {
        void configure(config &c) const override
        {
            c.name = "test-ledger-dataset";
            c.desc = "write Conway ledger transition outcomes for the dataset verifier";
            c.args.expect({ "<dataset-dir>", "<actual-dir>", "[<rule>...]" });
            c.usage = "test-ledger-dataset <dataset-dir> <actual-dir> [<rule>...]";
        }

        void run(const arguments &args) const override
        {
            const fs::path root { args.at(0) }, actual { args.at(1) };
            std::vector<std::string> filter;
            for (const auto &arg: args | std::views::drop(2)) {
                if (arg.empty() || arg.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-") != arg.npos)
                    throw error("invalid ledger rule {}", arg);
                const auto &name = filter.emplace_back(to_lower(arg));
                if (name == "proofs" || !fs::is_directory(root / name))
                    throw error("unknown ledger rule {}", arg);
            }
            const auto relative = fs::weakly_canonical(fs::absolute(actual)).lexically_relative(fs::canonical(root));
            if (!relative.empty() && *relative.begin() != "..")
                throw error("output directory must be outside the dataset");
            if (!fs::create_directories(actual))
                throw error("expected a new output directory: {}", actual);

            const auto level = logger::get().level();
            scope_exit restore { [level] { logger::get().set_level(level); } };
            if (!logger::tracing_enabled())
                logger::get().set_level(logger::level::err);
            scheduler sched {};
            sched.on_error("ledger-case", [](const auto &ex) { logger::error("{}", ex.what()); });
            size_t count = 0;
            for (const auto &folder: fs::directory_iterator(root)) {
                const auto name = folder.path().filename().string();
                if (!folder.is_directory() || name == "proofs" || (!filter.empty() && !std::ranges::contains(filter, name)))
                    continue;
                auto rule = name;
                for (auto &ch: rule)
                    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                const auto output = actual / name;
                fs::create_directory(output);
                for (const auto &group: fs::directory_iterator(folder)) {
                    for (const auto &entry: fs::directory_iterator(group)) {
                        const auto dest = output / entry.path().filename();
                        if (!fs::create_directory(dest)) [[unlikely]]
                            throw error("duplicate output directory {}", dest);
                        sched.submit("ledger-case", 0, [rule, dir=entry.path(), dest] {
                            replay(rule, dir, dest);
                        });
                        ++count;
                    }
                }
            }
            if (!count) [[unlikely]]
                throw error("no ledger cases in {}", root);
            sched.process(true);
            logger::get().set_level(level);
            logger::info("wrote {} ledger outcomes to {}", count, actual);
        }
    };

    static auto instance = command::reg(std::make_shared<cmd>());
}
