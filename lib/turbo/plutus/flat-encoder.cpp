/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cbor/encoder.hpp>
#include <turbo/plutus/flat-encoder.hpp>

namespace turbo::plutus::flat {
    struct encoder {
        explicit encoder(bls_literals bls=bls_literals::reject): _bls { bls }
        {
        }

        void var_uint(const cpp_int &u)
        {
            if (u < 0) [[unlikely]]
                throw error("var_uint can encode only non-negative values!");
            uint8_vector tmp {};
            boost::multiprecision::export_bits(u, std::back_inserter(tmp), 7, false);
            for (size_t j = 0; j < tmp.size(); ++j)
                put_byte((j + 1 < tmp.size() ? 0x80 : 0) | tmp[j]);
        }

        void fixed_uint(const size_t num_bits, const uint64_t v)
        {
            if (num_bits == 0) [[unlikely]]
                throw error("the number of bits must be greater than 0!");
            uint64_t mask = 1ULL << (num_bits - 1);
            for (size_t i = 0; i < num_bits; ++i) {
                put_bit(v & mask);
                mask >>= 1;
            }
        }

        void bytestring(const buffer b)
        {
            put_padding();
            for (size_t pos = 0; pos < b.size(); pos += 255) {
                const auto chunk_size = std::min(b.size() - pos, size_t { 255 });
                put_byte(chunk_size);
                for (size_t i = pos, end = pos + chunk_size; i < end; ++i)
                    _bytes << b[i];
            }
            put_byte(0);
        }

        void encode(const version &v)
        {
            var_uint(v.major);
            var_uint(v.minor);
            var_uint(v.patch);
        }

        void encode(const term_tag tag)
        {
            fixed_uint(4, static_cast<uint64_t>(tag));
        }

        void encode(const type_tag tag)
        {
            fixed_uint(4, static_cast<uint64_t>(tag));
        }

        void encode(const builtin_tag tag)
        {
            fixed_uint(7, static_cast<uint64_t>(tag));
        }

        void encode(const variable &v)
        {
            encode(term_tag::variable);
            if (v.idx >= _num_vars) [[unlikely]]
                throw scope_error("variable index out of range!");
            var_uint(v.idx + 1);
        }

        void encode(const t_delay &d)
        {
            encode(term_tag::delay);
            encode(d.expr);
        }

        void encode(const force &f)
        {
            encode(term_tag::force);
            encode(f.expr);
        }

        void encode(const t_lambda &v)
        {
            encode(term_tag::lambda);
            ++_num_vars;
            encode(v.expr);
            --_num_vars;
        }

        void encode(const apply &a)
        {
            encode(term_tag::apply);
            encode(a.func);
            encode(a.arg);
        }

        void encode(const t_builtin_spine &s)
        {
            for (size_t i = 0; i < s.args.size(); ++i)
                encode(term_tag::apply);
            for (size_t i = 0; i < s.forces; ++i)
                encode(term_tag::force);
            encode(s.b);
            for (const auto &arg: s.args)
                encode(arg);
        }

        void encode_type(const bint_type &)
        {
            encode(type_tag::integer);
        }

        void encode_type(const bstr_type &)
        {
            encode(type_tag::bytestring);
        }

        void encode_type(const str_type &)
        {
            encode(type_tag::string);
        }

        void encode_type(const bool)
        {
            encode(type_tag::boolean);
        }

        void encode_type(const constant_type &t)
        {
            switch (t->typ) {
                case type_tag::pair: {
                    encode(type_tag::application);
                    put_bit(true);
                    encode(type_tag::application);
                    put_bit(true);
                    encode(type_tag::pair);
                    for (const auto &tt: t->nested) {
                        put_bit(true);
                        encode_type(tt);
                    }
                    break;
                }
                case type_tag::list:
                case type_tag::array: {
                    encode(type_tag::application);
                    put_bit(true);
                    encode(t->typ);
                    for (const auto &tt: t->nested) {
                        put_bit(true);
                        encode_type(tt);
                    }
                    break;
                }
                default:
                    encode(t->typ);
                    break;
            }
        }

        void encode_type(const constant_list &l)
        {
            encode(type_tag::application);
            put_bit(true);
            encode(type_tag::list);
            put_bit(true);
            encode_type(l.typ());
        }

        void encode_type(const constant_array &a)
        {
            encode(type_tag::application);
            put_bit(true);
            encode(type_tag::array);
            put_bit(true);
            encode_type(a.typ());
        }

        void encode_type(const constant_pair &p)
        {
            encode(type_tag::application);
            put_bit(true);
            encode(type_tag::application);
            put_bit(true);
            encode(type_tag::pair);
            put_bit(true);
            std::visit([&](const auto &v) {
                encode_type(v);
            }, *p->first);
            put_bit(true);
            std::visit([&](const auto &v) {
                encode_type(v);
            }, *p->second);
        }

        void encode_type(const data &)
        {
            encode(type_tag::data);
        }

        void encode_type(const bls12_381_g1_element &)
        {
            encode(type_tag::bls12_381_g1_element);
        }

        void encode_type(const bls12_381_g2_element &)
        {
            encode(type_tag::bls12_381_g2_element);
        }

        void encode_type(const bls12_381_ml_result &)
        {
            encode(type_tag::bls12_381_ml_result);
        }

        void encode_type(const asset_value &)
        {
            encode(type_tag::value);
        }

        void encode_type(const std::monostate)
        {
            encode(type_tag::unit);
        }

        void encode_integer_val(const cpp_int &i)
        {
            cpp_int u;
            if (i >= 0) {
                u = i << 1;
            } else {
                u = i;
                u += 1;
                u = boost::multiprecision::abs(u);
                u = u << 1;
                u |= 1;
            }
            var_uint(u);
        }

        void encode_val(const bint_type &i)
        {
            encode_integer_val(*i);
        }

        void encode_val(const bstr_type &b)
        {
            bytestring(*b);
        }

        void encode_val(const str_type &s)
        {
            bytestring(buffer { *s });
        }

        void encode_val(const bool b)
        {
            put_bit(b);
        }

        template<typename Sequence>
        void encode_sequence_val(const Sequence &seq)
        {
            seq.for_each([&](const auto &v) {
                put_bit(true);
                std::visit([&](const auto &vv) {
                    encode_val(vv);
                }, *v);
            });
            put_bit(false);
        }

        void encode_val(const constant_list &l)
        {
            encode_sequence_val(l);
        }

        void encode_val(const constant_array &a)
        {
            encode_sequence_val(a);
        }

        void encode_val(const constant_pair &p)
        {
            std::visit([&](const auto &vv) {
                encode_val(vv);
            }, *p->first);
            std::visit([&](const auto &vv) {
                encode_val(vv);
            }, *p->second);
        }

        void encode_val(const data &d)
        {
            cbor::encoder enc {};
            d.to_cbor(enc);
            bytestring(enc.cbor());
        }

        void encode_val(const asset_value &v)
        {
            for (const auto &[currency, tokens]: *v) {
                put_bit(true);
                bytestring(buffer { currency.data(), currency.size() });
                for (const auto &[token, quantity]: tokens) {
                    put_bit(true);
                    bytestring(buffer { token.data(), token.size() });
                    encode_integer_val(quantity);
                }
                put_bit(false);
            }
            put_bit(false);
        }

        void encode_val(const bls12_381_g1_element &v)
        {
            if (_bls == bls_literals::reject) [[unlikely]]
                throw error{"unsupported Flat constant value: {}", type_tag::bls12_381_g1_element};
            byte_array<48> comp {};
            blst_p1_compress(reinterpret_cast<byte *>(comp.data()), &v.get());
            bytestring(comp);
        }

        void encode_val(const bls12_381_g2_element &v)
        {
            if (_bls == bls_literals::reject) [[unlikely]]
                throw error{"unsupported Flat constant value: {}", type_tag::bls12_381_g2_element};
            byte_array<96> comp {};
            blst_p2_compress(reinterpret_cast<byte *>(comp.data()), &v.get());
            bytestring(comp);
        }

        void encode_val(const bls12_381_ml_result &)
        {
            throw error{"unsupported Flat constant value: {}", type_tag::bls12_381_ml_result};
        }

        void encode_val(const std::monostate)
        {
            // do nothing
        }

        void encode(const bint_type &i)
        {
            put_bit(true);
            encode_type(i);
            put_bit(false);
            encode_val(i);
        }

        void encode(const bstr_type &b)
        {
            put_bit(true);
            encode_type(b);
            put_bit(false);
            encode_val(b);
        }

        void encode(const str_type &s)
        {
            put_bit(true);
            encode_type(s);
            put_bit(false);
            encode_val(s);
        }

        void encode(const bool b)
        {
            put_bit(true);
            encode_type(b);
            put_bit(false);
            encode_val(b);
        }

        void encode(const constant_list &l)
        {
            put_bit(true);
            encode_type(l);
            put_bit(false);
            encode_val(l);
        }

        void encode(const constant_array &a)
        {
            put_bit(true);
            encode_type(a);
            put_bit(false);
            encode_val(a);
        }

        void encode(const constant_pair &p)
        {
            put_bit(true);
            encode_type(p);
            put_bit(false);
            encode_val(p);
        }

        void encode(const data &d)
        {
            put_bit(true);
            encode_type(d);
            put_bit(false);
            encode_val(d);
        }

        void encode(const asset_value &v)
        {
            put_bit(true);
            encode_type(v);
            put_bit(false);
            encode_val(v);
        }

        void encode(const bls12_381_g1_element &v)
        {
            put_bit(true);
            encode_type(v);
            put_bit(false);
            encode_val(v);
        }

        void encode(const bls12_381_g2_element &v)
        {
            put_bit(true);
            encode_type(v);
            put_bit(false);
            encode_val(v);
        }

        void encode(const bls12_381_ml_result &v)
        {
            put_bit(true);
            encode_type(v);
            put_bit(false);
            encode_val(v);
        }

        void encode(const std::monostate v)
        {
            put_bit(true);
            encode_type(v);
            put_bit(false);
            encode_val(v);
        }

        void encode(const constant &c)
        {
            encode(term_tag::constant);
            std::visit([&](const auto &v) {
                encode(v);
            }, *c);
        }

        void encode(const failure &)
        {
            encode(term_tag::error);
        }

        void encode(const t_builtin &b)
        {
            encode(term_tag::builtin);
            encode(b.tag);
        }

        void encode(const t_constr &c)
        {
            encode(term_tag::constr);
            var_uint(c.tag);
            for (const auto &t: *c.args) {
                put_bit(true);
                encode(t);
            }
            put_bit(false);
        }

        void encode(const t_case &c)
        {
            encode(term_tag::acase);
            encode(c.arg);
            for (const auto &t: *c.cases) {
                put_bit(true);
                encode(t);
            }
            put_bit(false);
        }

        void encode(const term &t)
        {
            t.visit([&](const auto &v) {
                encode(v);
            });
        }

        void put_bit(const bool bit)
        {
            _next_byte |= bit * _next_bit_mask;
            _next_bit_mask >>= 1;
            if (!_next_bit_mask) {
                _bytes << _next_byte;
                _next_byte = 0;
                _next_bit_mask = 0x80;
            }
        }

        void put_padding()
        {
            while (_next_bit_mask > 1)
                put_bit(false);
            put_bit(true);
        }

        void put_byte(const uint8_t byte)
        {
            size_t mask = 0x80;
            for (size_t i = 0; i < 8; ++i, mask >>= 1) {
                put_bit(byte & mask);
            }
        }

        uint8_vector &bytes()
        {
            if (_next_bit_mask != 0x80) [[unlikely]]
                throw error("bytes() called on an unpadded output!");
            return _bytes;
        }
    private:
        uint8_vector _bytes {};
        size_t _num_vars = 0;
        bls_literals _bls;
        uint8_t _next_byte = 0;
        uint8_t _next_bit_mask = 0x80;
    };

    uint8_vector encode(const term &s)
    {
        encoder enc {};
        enc.encode(s);
        enc.put_padding();
        return std::move(enc.bytes());
    }

    uint8_vector encode(const version &v, const term &t, const bls_literals bls)
    {
        encoder enc { bls };
        enc.encode(v);
        enc.encode(t);
        enc.put_padding();
        return std::move(enc.bytes());
    }

}
