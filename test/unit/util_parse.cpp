// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <catch2/catch_all.hpp>

#include <util/parse.h>

TEST_CASE("parse unsigned", "[util_parse]") {
    {
        auto result = util::parse_unsigned("0");
        REQUIRE(result);
        REQUIRE(*result == 0u);
    }
    {
        auto result = util::parse_unsigned("42");
        REQUIRE(result);
        REQUIRE(*result == 42u);
    }
    {
        // leading/trailing whitespace is tolerated
        auto result = util::parse_unsigned("  7  ");
        REQUIRE(result);
        REQUIRE(*result == 7u);
    }
}

TEST_CASE("parse unsigned errors", "[util_parse]") {
    REQUIRE_FALSE(util::parse_unsigned(""));
    REQUIRE_FALSE(util::parse_unsigned("a"));
    REQUIRE_FALSE(util::parse_unsigned("-1"));
    REQUIRE_FALSE(util::parse_unsigned("1.5"));
    REQUIRE_FALSE(util::parse_unsigned("1 2"));
    REQUIRE_FALSE(util::parse_unsigned("1garbage"));
}

// a NUL or an invalid byte after the digits is trailing garbage, not the end
// of the input
TEST_CASE("parse unsigned rejects invalid bytes", "[util_parse]") {
    using namespace std::string_literals;
    REQUIRE_FALSE(util::parse_unsigned("12\0"s));
    REQUIRE_FALSE(util::parse_unsigned("12\0garbage"s));
    REQUIRE_FALSE(util::parse_unsigned("12\x80"));
    REQUIRE_FALSE(util::parse_unsigned("\x80"));
}

TEST_CASE("parse_error message", "[util_parse]") {
    // ASCII input: the mark is under the error
    REQUIRE(
        util::parse_error("ab:c", "unexpected symbol ':'", 2u, 1u).message() ==
        "unexpected symbol ':'\n"
        "  ab:c\n"
        "    ^");
    // a width of 0 is marked with one '^', also at the end of the input
    REQUIRE(util::parse_error("ab", "expected a name", 2u, 0u).message() ==
            "expected a name\n"
            "  ab\n"
            "    ^");
    REQUIRE(util::parse_error("", "expected a name", 0u, 0u).message() ==
            "expected a name\n"
            "  \n"
            "  ^");
}

TEST_CASE("parse_error message escapes bytes that are not printable ASCII",
          "[util_parse]") {
    // the error is at the first byte of a two-byte character
    REQUIRE(util::parse_error("caf\xc3\xa9", "found unexpected '\xc3'", 3u, 1u)
                .message() == "found unexpected '\\xc3'\n"
                              "  caf\\xc3\\xa9\n"
                              "     ^^^^");
    // a character before the error moves the mark
    REQUIRE(util::parse_error("\xc3\xa9:x", "unexpected symbol ':'", 2u, 1u)
                .message() == "unexpected symbol ':'\n"
                              "  \\xc3\\xa9:x\n"
                              "          ^");
    // control characters are escaped too
    REQUIRE(
        util::parse_error("a\tb", "unexpected symbol '\t'", 1u, 1u).message() ==
        "unexpected symbol '\\x09'\n"
        "  a\\x09b\n"
        "   ^^^^");
    // the error from a parser
    auto n = util::parse_unsigned("12\x80");
    REQUIRE_FALSE(n);
    REQUIRE(n.error().message().find('\x80') == std::string::npos);
}
