// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/name.h>

using uenv::name;

TEST_CASE("name parse accepts the grammar of a v1 name", "[name]") {
    for (const std::string text :
         {"a", "_", "1", "prgenv-gnu", "24.11", "v2", "a.b-c_d", "_x", "9-"}) {
        auto n = name::parse(text);
        REQUIRE(n);
        REQUIRE(n->string() == text);
        REQUIRE(fmt::format("{}", *n) == text);
    }
}

TEST_CASE("name parse refuses other text", "[name]") {
    struct bad {
        std::string text;
        std::string detail;
        unsigned loc;
    };
    for (const auto& [text, detail, loc] : std::vector<bad>{
             {"", "expected a name", 0},
             {"-a", "found unexpected '-'", 0},
             {".a", "found unexpected '.'", 0},
             {" a", "found unexpected ' '", 0},
             {"a ", "unexpected symbol ' '", 1},
             {"a b", "unexpected symbol ' '", 1},
             {"ab:c", "unexpected symbol ':'", 2},
             {"a/b", "unexpected symbol '/'", 1},
             {"a@b", "unexpected symbol '@'", 1},
             {"a%b", "unexpected symbol '%'", 1},
             {"a+b", "unexpected symbol '+'", 1},
             {"a'b", "unexpected symbol '''", 1},
         }) {
        auto n = name::parse(text);
        REQUIRE_FALSE(n);
        CHECK(n.error().input == text);
        CHECK(n.error().detail == detail);
        CHECK(n.error().loc == loc);
    }
    // a character that is not ASCII
    REQUIRE_FALSE(name::parse("caf\xc3\xa9"));
}

TEST_CASE("name compares by its text", "[name]") {
    const auto a = name::parse("a").value();
    const auto b = name::parse("b").value();
    REQUIRE(a == name::parse("a").value());
    REQUIRE(a != b);
    REQUIRE(a < b);
    // the byte order: digits and upper case before lower case
    REQUIRE(name::parse("Z").value() < a);
    REQUIRE(name::parse("9").value() < name::parse("A").value());
}
