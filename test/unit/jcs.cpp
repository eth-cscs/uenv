// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <nlohmann/json.hpp>

#include <util/jcs.h>

using json = nlohmann::json;

namespace {

struct reference_case {
    std::string name;
    // JSON text
    std::string input;
    // the output of the RFC 8785 reference implementation
    std::string expected;
};

// Made by test/unit/jcs_reference.py, with the Python package rfc8785 0.1.4.
// Do not edit by hand: change the script, and replace the table with its
// output. clang-format is off, so that the table and the output are the same.
// clang-format off
const std::vector<reference_case> reference = {
    {
        "RFC 8785 3.2.2, literals and strings",
        R"json({"literals": [null, true, false], "string": "\u20ac$\u000F\u000aA'\u0042\u0022\u005c\\\"\/"})json",
        R"json({"literals":[null,true,false],"string":")json" "\u20ac" R"json($\u000f\nA'B\"\\\\\"/"})json",
    },
    {
        "RFC 8785 3.2.3, the order of keys",
        R"json({"\u20ac": "Euro Sign", "\r": "Carriage Return", "\ufb33": "Hebrew Letter Dalet With Dagesh", "1": "One", "\ud83d\ude00": "Emoji: Grinning Face", "\u0080": "Control", "\u00f6": "Latin Small Letter O With Diaeresis"})json",
        R"json({"\r":"Carriage Return","1":"One",")json" "\u0080" R"json(":"Control",")json" "\u00f6" R"json(":"Latin Small Letter O With Diaeresis",")json" "\u20ac" R"json(":"Euro Sign",")json" "\U0001f600" R"json(":"Emoji: Grinning Face",")json" "\ufb33" R"json(":"Hebrew Letter Dalet With Dagesh"})json",
    },
    {
        "keys above U+FFFF sort before U+E000 to U+FFFF",
        R"json({"\uffff": 1, "\ud800\udc00": 2, "\ue000": 3, "\ud7ff": 4, "\udbff\udfff": 5, "z": 6})json",
        R"json({"z":6,")json" "\ud7ff" R"json(":4,")json" "\U00010000" R"json(":2,")json" "\U0010ffff" R"json(":5,")json" "\ue000" R"json(":3,")json" "\uffff" R"json(":1})json",
    },
    {
        "keys that are prefixes of other keys",
        R"json({"ab": 1, "a": 2, "": 3, "aa": 4, "b": 5, "A": 6})json",
        R"json({"":3,"A":6,"a":2,"aa":4,"ab":1,"b":5})json",
    },
    {
        "each control character",
        R"json("\u0000\u0001\u0002\u0003\u0004\u0005\u0006\u0007\u0008\u0009\u000a\u000b\u000c\u000d\u000e\u000f\u0010\u0011\u0012\u0013\u0014\u0015\u0016\u0017\u0018\u0019\u001a\u001b\u001c\u001d\u001e\u001f")json",
        R"json("\u0000\u0001\u0002\u0003\u0004\u0005\u0006\u0007\b\t\n\u000b\f\r\u000e\u000f\u0010\u0011\u0012\u0013\u0014\u0015\u0016\u0017\u0018\u0019\u001a\u001b\u001c\u001d\u001e\u001f")json",
    },
    {
        "characters that are not escaped",
        R"json(["\u007f", "\u0080", "\u2028", "\u2029", "\ufeff", "\ud83d\ude00", "/", "'", "<>&"])json",
        R"json([")json" "\177" R"json(",")json" "\u0080" R"json(",")json" "\u2028" R"json(",")json" "\u2029" R"json(",")json" "\ufeff" R"json(",")json" "\U0001f600" R"json(","/","'","<>&"])json",
    },
    {
        "escapes in the input",
        R"json("\"\\\/\b\f\n\r\t\u0041\u00e9")json",
        R"json("\"\\/\b\f\n\r\tA)json" "\u00e9" R"json(")json",
    },
    {
        "integers",
        R"json([0, -0, 1, -1, 4046512128, 9007199254740991, -9007199254740991])json",
        R"json([0,0,1,-1,4046512128,9007199254740991,-9007199254740991])json",
    },
    {
        "floats with an integral value",
        R"json([1.0, -0.0, 1e2, 1E2, 2.5e1, 9007199254740991.0])json",
        R"json([1,0,100,100,25,9007199254740991])json",
    },
    {
        "empty values and nesting",
        R"json({"o": {}, "a": [], "s": "", "n": [[[{"b": {"d": [1], "c": null}}]]]})json",
        R"json({"a":[],"n":[[[{"b":{"c":null,"d":[1]}}]]],"o":{},"s":""})json",
    },
    {
        "whitespace in the input",
        R"json( )json" "\012\011" R"json({ "b" :)json" "\015\012" R"json([ 1 , 2 ] ,)json" "\012" R"json( "a" : { } })json" "\012" R"json( )json",
        R"json({"a":{},"b":[1,2]})json",
    },
    {
        "an OCI image config",
        R"json({"mediaType": "application/vnd.oci.image.config.v1+json", "config": {"Env": ["PATH=/usr/bin"], "Labels": {"org.cscs.uenv.name": "prgenv-gnu", "org.cscs.uenv.version": "24.11"}}, "rootfs": {"type": "layers", "diff_ids": ["sha256:0000000000000000000000000000000000000000000000000000000000000000"]}, "architecture": "arm64", "os": "linux", "size": 4046512128})json",
        R"json({"architecture":"arm64","config":{"Env":["PATH=/usr/bin"],"Labels":{"org.cscs.uenv.name":"prgenv-gnu","org.cscs.uenv.version":"24.11"}},"mediaType":"application/vnd.oci.image.config.v1+json","os":"linux","rootfs":{"diff_ids":["sha256:0000000000000000000000000000000000000000000000000000000000000000"],"type":"layers"},"size":4046512128})json",
    },
};
// clang-format on

constexpr std::int64_t max_integer = (std::int64_t(1) << 53) - 1;

} // namespace

TEST_CASE("jcs: agrees with the RFC 8785 reference", "[jcs]") {
    for (const auto& c : reference) {
        DYNAMIC_SECTION(c.name) {
            auto out = util::jcs(json::parse(c.input));
            REQUIRE(out);
            REQUIRE(*out == c.expected);
        }
    }
}

TEST_CASE("jcs: an ordered_json gives the same result", "[jcs]") {
    // ordered_json keeps the keys in the order of the input
    for (const auto& c : reference) {
        DYNAMIC_SECTION(c.name) {
            auto out = util::jcs(nlohmann::ordered_json::parse(c.input));
            REQUIRE(out);
            REQUIRE(*out == c.expected);
        }
    }
    nlohmann::ordered_json j;
    j["z"] = 1;
    j["a"] = {{"y", 2}, {"b", 3}};
    REQUIRE(j.dump() == R"({"z":1,"a":{"y":2,"b":3}})");
    REQUIRE(util::jcs(j).value() == R"({"a":{"b":3,"y":2},"z":1})");
    REQUIRE(!util::jcs(nlohmann::ordered_json(1.5)));
}

TEST_CASE("jcs: the output is its own canonical form", "[jcs]") {
    for (const auto& c : reference) {
        DYNAMIC_SECTION(c.name) {
            auto out = util::jcs(json::parse(c.expected));
            REQUIRE(out);
            REQUIRE(*out == c.expected);
        }
    }
}

TEST_CASE("jcs: the range of numbers", "[jcs]") {
    SECTION("accepted") {
        REQUIRE(util::jcs(json(max_integer)).value() == "9007199254740991");
        REQUIRE(util::jcs(json(-max_integer)).value() == "-9007199254740991");
        REQUIRE(util::jcs(json(std::uint64_t(max_integer))).value() ==
                "9007199254740991");
        REQUIRE(util::jcs(json(double(max_integer))).value() ==
                "9007199254740991");
        REQUIRE(util::jcs(json(-0.0)).value() == "0");
        REQUIRE(util::jcs(json(4046512128u)).value() == "4046512128");
    }
    SECTION("refused") {
        REQUIRE(!util::jcs(json(max_integer + 1)));
        REQUIRE(!util::jcs(json(-max_integer - 1)));
        REQUIRE(!util::jcs(json(std::uint64_t(max_integer) + 1)));
        REQUIRE(!util::jcs(json(std::numeric_limits<std::int64_t>::min())));
        REQUIRE(!util::jcs(json(std::numeric_limits<std::uint64_t>::max())));
        REQUIRE(!util::jcs(json(double(max_integer) + 1)));
        REQUIRE(!util::jcs(json(1.5)));
        REQUIRE(!util::jcs(json(-0.5)));
        REQUIRE(!util::jcs(json(1e300)));
        REQUIRE(!util::jcs(json(std::nan(""))));
        REQUIRE(!util::jcs(json(std::numeric_limits<double>::infinity())));
        REQUIRE(!util::jcs(json(-std::numeric_limits<double>::infinity())));
    }
    SECTION("refused inside an array and an object") {
        REQUIRE(!util::jcs(json::parse(R"([1, [2, 1.5]])")));
        REQUIRE(!util::jcs(json::parse(R"({"a": {"b": 9007199254740992}})")));
    }
}

TEST_CASE("jcs: strings must be valid UTF-8", "[jcs]") {
    // nlohmann::json refuses invalid UTF-8 when it parses, but a value made in
    // C++ can hold any bytes
    SECTION("accepted") {
        for (std::string s : {
                 "\x7f",             // U+007F, the last 1-byte character
                 "\xc2\x80",         // U+0080, the first 2-byte character
                 "\xed\x9f\xbf",     // U+D7FF, below the surrogates
                 "\xee\x80\x80",     // U+E000, above the surrogates
                 "\xef\xbf\xbf",     // U+FFFF, the last 3-byte character
                 "\xf0\x90\x80\x80", // U+10000, the first 4-byte character
                 "\xf4\x8f\xbf\xbf", // U+10FFFF, the last character
             }) {
            CAPTURE(s);
            REQUIRE(util::jcs(json(s)).value() == "\"" + s + "\"");
            REQUIRE(util::jcs(json{{s, 1}}).value() == "{\"" + s + "\":1}");
        }
    }
    SECTION("refused") {
        for (std::string s : {
                 "\x80",                 // a continuation byte with no lead
                 "\xff",                 // not a byte of UTF-8
                 "\xc3",                 // a truncated 2-byte sequence
                 "\xe2\x82",             // a truncated 3-byte sequence
                 "\xc3(",                // a lead byte without its continuation
                 "\xc0\x80",             // an overlong U+0000
                 "\xe0\x80\xaf",         // an overlong '/'
                 "\xf0\x8f\xbf\xbf",     // an overlong U+FFFF
                 "\xed\xa0\x80",         // U+D800, a surrogate
                 "\xed\xbf\xbf",         // U+DFFF, a surrogate
                 "\xf4\x90\x80\x80",     // U+110000, above the last character
                 "\xf8\x88\x80\x80\x80", // a 5-byte sequence
             }) {
            CAPTURE(s);
            REQUIRE(!util::jcs(json(s)));
            REQUIRE(!util::jcs(json{{s, 1}}));
            REQUIRE(!util::jcs(json::array({"ok", s})));
            REQUIRE(!util::jcs(json{{"a", {{"b", s}}}}));
        }
    }
}

TEST_CASE("jcs: a value with no JSON form", "[jcs]") {
    REQUIRE(!util::jcs(json::binary({1, 2, 3})));
    REQUIRE(!util::jcs(json{{"a", json::binary({1})}}));
}
