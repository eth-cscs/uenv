// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_all.hpp>

#include <util/strings.h>

TEST_CASE("trim", "[strings]") {
    REQUIRE(util::trim("wombat") == "wombat");
    REQUIRE(util::trim("wombat soup") == "wombat soup");
    REQUIRE(util::trim("wombat-soup") == "wombat-soup");
    REQUIRE(util::trim("wombat \nsoup") == "wombat \nsoup");
    REQUIRE(util::trim("") == "");
    REQUIRE(util::trim(" ") == "");
    REQUIRE(util::trim(" x") == "x");
    REQUIRE(util::trim("x ") == "x");
    REQUIRE(util::trim(" x ") == "x");
    REQUIRE(util::trim(" \n\f  ") == "");
    REQUIRE(util::trim(" wombat") == "wombat");
    REQUIRE(util::trim("wombat \n") == "wombat");
    REQUIRE(util::trim("\t\f\vwombat \n") == "wombat");
    // the result is a view into the input
    const std::string_view in = "  wombat ";
    REQUIRE(util::trim(in).data() == in.data() + 2);
}

TEST_CASE("split", "[strings]") {
    using v = std::vector<std::string>;
    REQUIRE(util::split("", ',') == v{""});
    REQUIRE(util::split(",", ',') == v{"", ""});
    REQUIRE(util::split(",,", ',') == v{"", "", ""});
    REQUIRE(util::split(",a", ',') == v{"", "a"});
    REQUIRE(util::split("a,", ',') == v{"a", ""});
    REQUIRE(util::split("a", ',') == v{"a"});
    REQUIRE(util::split("a,b", ',') == v{"a", "b"});
    REQUIRE(util::split("a,b,c", ',') == v{"a", "b", "c"});
    REQUIRE(util::split("a,b,,c", ',') == v{"a", "b", "", "c"});

    REQUIRE(util::split("", ',', true) == v{});
    REQUIRE(util::split(",", ',', true) == v{});
    REQUIRE(util::split(",,", ',', true) == v{});
    REQUIRE(util::split(",a", ',', true) == v{"a"});
    REQUIRE(util::split("a,", ',', true) == v{"a"});
    REQUIRE(util::split("a", ',', true) == v{"a"});
    REQUIRE(util::split("a,b", ',', true) == v{"a", "b"});
    REQUIRE(util::split("a,b,c", ',', true) == v{"a", "b", "c"});
    REQUIRE(util::split("a,b,,c", ',', true) == v{"a", "b", "c"});
}

TEST_CASE("replace_all", "[strings]") {
    using util::replace_all;
    REQUIRE(replace_all("a-b-c", "-", "+") == "a+b+c");
    REQUIRE(replace_all("@root@/bin:@root@/lib", "@root@", "/opt") ==
            "/opt/bin:/opt/lib");
    REQUIRE(replace_all("", "x", "y") == "");
    REQUIRE(replace_all("abc", "x", "y") == "abc");
    REQUIRE(replace_all("abc", "abc", "") == "");
    // left to right, and no overlap
    REQUIRE(replace_all("aaa", "aa", "b") == "ba");
    // the text that a replacement adds is not searched again
    REQUIRE(replace_all("a", "a", "aa") == "aa");
    REQUIRE(replace_all("ab", "a", "ba") == "bab");
    // an empty from changes nothing
    REQUIRE(replace_all("abc", "", "x") == "abc");
}

TEST_CASE("base64_decode", "[strings]") {
    auto dec = [](std::string_view s) { return util::base64_decode(s); };

    // RFC 4648 test vectors
    REQUIRE(dec("") == std::optional<std::string>{""});
    REQUIRE(dec("Zg==") == std::optional<std::string>{"f"});
    REQUIRE(dec("Zm8=") == std::optional<std::string>{"fo"});
    REQUIRE(dec("Zm9v") == std::optional<std::string>{"foo"});
    REQUIRE(dec("Zm9vYg==") == std::optional<std::string>{"foob"});
    REQUIRE(dec("Zm9vYmE=") == std::optional<std::string>{"fooba"});
    REQUIRE(dec("Zm9vYmFy") == std::optional<std::string>{"foobar"});

    // a docker-style user:pass token
    REQUIRE(dec("YWxpY2U6czNjcmV0") ==
            std::optional<std::string>{"alice:s3cret"});

    // padding is optional; embedded whitespace/newlines are ignored
    REQUIRE(dec("Zm9v\n") == std::optional<std::string>{"foo"});
    REQUIRE(dec("Zg") == std::optional<std::string>{"f"});

    // characters outside the standard alphabet are rejected
    REQUIRE(dec("****") == std::nullopt);
    REQUIRE(dec("ab_c") == std::nullopt); // url-safe alphabet is not accepted
}
