// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <oci/repository.h>

TEST_CASE("oci::repository: valid names", "[oci][repository]") {
    for (std::string_view text :
         {"a", "0", "tools", "me/deploy/drafts/tools", "prgenv-gnu", "a.b",
          "a_b", "a__b", "a-b", "a---b", "a.b_c__d-e--f", "26.3",
          "uenv/deploy/prgenv-gnu", "x/y/z/1/2/3"}) {
        INFO(text);
        auto r = oci::repository::parse(text);
        REQUIRE(r);
        REQUIRE(r->string() == text);
        REQUIRE(fmt::format("{}", *r) == text);
    }
    // the longest name
    const std::string longest(255, 'a');
    REQUIRE(oci::repository::parse(longest));
}

TEST_CASE("oci::repository: invalid names", "[oci][repository]") {
    for (auto [text, why, at] :
         std::vector<std::tuple<std::string_view, std::string_view, unsigned>>{
             {"", "empty", 0},
             {"/a", "empty", 0},
             {"a/", "empty", 2},
             {"a//b", "empty", 2},
             {"Foo", "lowercase", 0},
             {"fOo", "lowercase", 1},
             {"a.Bc", "lowercase", 2},
             {".a", "start with '.'", 0},
             {"_a", "start with '_'", 0},
             {"-a", "start with '-'", 0},
             {"a/-b", "start with '-'", 2},
             {"a.", "followed by", 2},
             {"a-", "followed by", 2},
             {"a_/b", "followed by", 2},
             {"a___b", "followed by", 3},
             {"a..b", "followed by", 2},
             {"a.-b", "followed by", 2},
             {"a_-b", "followed by", 2},
             {"a b", "' '", 1},
             {"a:b", "':'", 1},
             {"a@b", "'@'", 1},
             {"a/b c", "' '", 3},
         }) {
        INFO(text);
        auto r = oci::repository::parse(text);
        REQUIRE(!r);
        REQUIRE(r.error().detail.find(why) != std::string::npos);
        REQUIRE(r.error().loc == at);
    }
    const std::string too_long(256, 'a');
    auto r = oci::repository::parse(too_long);
    REQUIRE(!r);
    REQUIRE(r.error().detail.find("255") != std::string::npos);
}

TEST_CASE("oci::repository: append", "[oci][repository]") {
    auto base = oci::repository::parse("me/deploy");
    REQUIRE(base);
    REQUIRE(base->append("tools")->string() == "me/deploy/tools");
    REQUIRE(base->append("drafts/tools")->string() == "me/deploy/drafts/tools");
    // the result is parsed
    REQUIRE(!base->append("Tools"));
    REQUIRE(!base->append(""));
    REQUIRE(!base->append("/tools"));
    REQUIRE(!base->append(std::string(255, 'a')));
    // the base does not change
    REQUIRE(base->string() == "me/deploy");
}
