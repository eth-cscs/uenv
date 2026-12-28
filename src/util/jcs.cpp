// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <util/expected.h>
#include <util/jcs.h>

namespace util {

namespace {

// the largest integer n such that every integer in [-n, n] is exact in an
// IEEE 754 double (Number.MAX_SAFE_INTEGER in ECMAScript)
constexpr std::int64_t max_integer = (std::int64_t(1) << 53) - 1;

// The UTF-16 code units of s, or nothing if s is not valid UTF-8 (RFC 3629):
// a truncated or overlong sequence, a surrogate, or a code point above
// U+10FFFF.
std::optional<std::u16string> utf16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char lead = s[i];
        std::size_t n;
        std::uint32_t cp;
        std::uint32_t min;
        if (lead < 0x80) {
            n = 1;
            cp = lead;
            min = 0;
        } else if ((lead & 0xe0) == 0xc0) {
            n = 2;
            cp = lead & 0x1f;
            min = 0x80;
        } else if ((lead & 0xf0) == 0xe0) {
            n = 3;
            cp = lead & 0x0f;
            min = 0x800;
        } else if ((lead & 0xf8) == 0xf0) {
            n = 4;
            cp = lead & 0x07;
            min = 0x10000;
        } else {
            return std::nullopt;
        }
        if (i + n > s.size()) {
            return std::nullopt;
        }
        for (std::size_t k = 1; k < n; ++k) {
            const unsigned char c = s[i + k];
            if ((c & 0xc0) != 0x80) {
                return std::nullopt;
            }
            cp = (cp << 6) | (c & 0x3f);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            return std::nullopt;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(char16_t(0xd800 + (cp >> 10)));
            out.push_back(char16_t(0xdc00 + (cp & 0x3ff)));
        } else {
            out.push_back(char16_t(cp));
        }
        i += n;
    }
    return out;
}

// s must be valid UTF-8. JSON.stringify escapes only '"', '\' and the
// control characters below U+0020, and writes all other characters as they
// are.
void write_string(std::string& out, const std::string& s) {
    out.push_back('"');
    for (const unsigned char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                out += fmt::format("\\u{:04x}", c);
            } else {
                out.push_back(char(c));
            }
        }
    }
    out.push_back('"');
}

util::expected<void, std::string> write_integer(std::string& out,
                                                std::int64_t x) {
    if (x > max_integer || x < -max_integer) {
        return util::unexpected{
            fmt::format("jcs: the integer {} is out of range", x)};
    }
    out += std::to_string(x);
    return {};
}

// Json is nlohmann::json or nlohmann::ordered_json: only the order of the keys
// in memory differs, and the output sorts them.
template <typename Json>
util::expected<void, std::string> write(std::string& out, const Json& v) {
    using t = typename Json::value_t;
    switch (v.type()) {
    case t::null:
        out += "null";
        return {};
    case t::boolean:
        out += v.template get<bool>() ? "true" : "false";
        return {};
    case t::number_integer:
        return write_integer(out, v.template get<std::int64_t>());
    case t::number_unsigned: {
        const auto x = v.template get<std::uint64_t>();
        if (x > std::uint64_t(max_integer)) {
            return util::unexpected{
                fmt::format("jcs: the integer {} is out of range", x)};
        }
        return write_integer(out, std::int64_t(x));
    }
    case t::number_float: {
        // ECMAScript writes a double with an integral value as an integer,
        // and -0 as 0.
        const auto x = v.template get<double>();
        if (!std::isfinite(x) || std::trunc(x) != x ||
            std::fabs(x) > double(max_integer)) {
            return util::unexpected{fmt::format(
                "jcs: the number {} is not supported (integers only)", x)};
        }
        return write_integer(out, std::int64_t(x));
    }
    case t::string: {
        const auto& s = v.template get_ref<const std::string&>();
        if (!utf16(s)) {
            return util::unexpected{
                std::string{"jcs: a string is not valid UTF-8"}};
        }
        write_string(out, s);
        return {};
    }
    case t::array: {
        out.push_back('[');
        bool first = true;
        for (const auto& e : v) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            if (auto r = write(out, e); !r) {
                return r;
            }
        }
        out.push_back(']');
        return {};
    }
    case t::object: {
        // JCS orders keys by their UTF-16 code units. nlohmann::json orders
        // them by their UTF-8 bytes, the order of code points, which differs
        // when a key has a character above U+FFFF. ordered_json keeps the
        // order of insertion.
        std::vector<std::pair<std::u16string, typename Json::const_iterator>>
            items;
        for (auto it = v.begin(); it != v.end(); ++it) {
            auto key = utf16(it.key());
            if (!key) {
                return util::unexpected{
                    std::string{"jcs: a key is not valid UTF-8"}};
            }
            items.emplace_back(std::move(*key), it);
        }
        std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        out.push_back('{');
        bool first = true;
        for (const auto& [_, it] : items) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            write_string(out, it.key());
            out.push_back(':');
            if (auto r = write(out, it.value()); !r) {
                return r;
            }
        }
        out.push_back('}');
        return {};
    }
    default:
        // binary and discarded values have no JSON form
        return util::unexpected{std::string{"jcs: unsupported JSON value"}};
    }
}

template <typename Json>
util::expected<std::string, std::string> encode(const Json& value) {
    std::string out;
    if (auto r = write(out, value); !r) {
        return util::unexpected{r.error()};
    }
    return out;
}

} // namespace

util::expected<std::string, std::string> jcs(const nlohmann::json& value) {
    return encode(value);
}

util::expected<std::string, std::string>
jcs(const nlohmann::ordered_json& value) {
    return encode(value);
}

} // namespace util
