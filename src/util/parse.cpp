// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <util/parse.h>
#include <util/strings.h>

namespace util {

namespace {

// s, with each byte that is not printable ASCII written as \xNN
std::string escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c >= ' ' && c <= '~') {
            out += c;
        } else {
            out += fmt::format("\\x{:02x}", static_cast<unsigned char>(c));
        }
    }
    return out;
}

} // namespace

std::string parse_error::message() const {
    const std::string_view in(input);
    const auto begin = std::min<std::size_t>(loc, in.size());
    const auto end = std::min<std::size_t>(begin + width, in.size());
    // the columns of the mark, in the escaped input
    const auto column = escape(in.substr(0, begin)).size();
    const auto marks = escape(in.substr(begin, end - begin)).size();
    return fmt::format("{}\n  {}\n  {}{}", escape(detail), escape(in),
                       std::string(column, ' '),
                       std::string(std::max<std::size_t>(1, marks), '^'));
}

util::expected<void, parse_error> expect_end(lex::lexer& L,
                                             std::string_view what) {
    if (L != lex::tok::end) {
        const auto t = L.peek();
        return util::unexpected(parse_error{
            L.string(), fmt::format("unexpected '{}' in {}", t.spelling, what),
            t});
    }
    return {};
}

util::expected<unsigned, parse_error> parse_unsigned(std::string_view text) {
    const std::string sanitised = util::strip(text);
    lex::lexer L(sanitised);

    const auto t = L.peek();
    if (t != lex::tok::integer) {
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("expected an unsigned integer, found '{}'", t.spelling),
            t});
    }

    unsigned value;
    const auto result = std::from_chars(
        t.spelling.data(), t.spelling.data() + t.spelling.size(), value);
    if (result.ec != std::errc{}) {
        return util::unexpected(parse_error{
            L.string(),
            fmt::format("'{}' is not a valid unsigned integer", t.spelling),
            t});
    }
    L.next();

    if (auto e = expect_end(L, "unsigned integer"); !e) {
        return util::unexpected(e.error());
    }

    return value;
}

} // namespace util
