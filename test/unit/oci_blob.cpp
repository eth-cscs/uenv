// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_all.hpp>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/types.h>

namespace {

oci::digest sha256_of_hex(std::string_view hex) {
    return oci::digest::parse(std::string{"sha256:"} + std::string{hex})
        .value();
}

std::vector<std::byte> bytes_of(std::string_view s) {
    const auto b = std::as_bytes(std::span{s});
    return {b.begin(), b.end()};
}

} // namespace

TEST_CASE("blob: the digest is the sha256 of the bytes", "[oci][blob]") {
    // the sha256 of "abc", from FIPS 180-2
    const auto b = oci::blob::make("abc");
    REQUIRE(b.digest() == sha256_of_hex("ba7816bf8f01cfea414140de5dae2223"
                                        "b00361a396177a9cb410ff61f20015ad"));
    REQUIRE(b.size() == 3u);

    // the empty config, whose digest is a constant
    REQUIRE(oci::blob::make(oci::empty_config_body).digest() ==
            oci::empty_config_descriptor().digest);
}

TEST_CASE("blob: text and bytes make the same blob", "[oci][blob]") {
    // a NUL is a byte like any other: it is part of the content, and of the
    // digest
    const std::string_view text{"a\0b", 3};
    const auto from_text = oci::blob::make(text);
    const auto raw = bytes_of(text);
    const auto from_bytes = oci::blob::make(std::span{raw});
    REQUIRE(from_text.size() == 3u);
    REQUIRE(from_text.digest() == from_bytes.digest());
    REQUIRE(std::vector<std::byte>(from_text.bytes().begin(),
                                   from_text.bytes().end()) == bytes_of(text));
    REQUIRE(from_text.digest() != oci::blob::make("ab").digest());

    // no content
    const auto empty = oci::blob::make("");
    REQUIRE(empty.size() == 0u);
    REQUIRE(empty.bytes().empty());
    REQUIRE(empty.digest() ==
            sha256_of_hex("e3b0c44298fc1c149afbf4c8996fb924"
                          "27ae41e4649b934ca495991b7852b855"));
}

TEST_CASE("blob: a copy of the content", "[oci][blob]") {
    std::string text = "{\"a\":1}";
    const auto b = oci::blob::make(text);
    text[2] = 'b';
    REQUIRE(b.digest() == oci::blob::make("{\"a\":1}").digest());
    REQUIRE(std::vector<std::byte>(b.bytes().begin(), b.bytes().end()) ==
            bytes_of("{\"a\":1}"));
    // the text is the bytes
    REQUIRE(b.text() == "{\"a\":1}");
    REQUIRE(oci::blob::make(std::string_view{}).text().empty());
}

TEST_CASE("blob: the descriptor of a blob", "[oci][blob]") {
    const auto b = oci::blob::make("{}");
    const auto d = b.descriptor_of("application/vnd.oci.empty.v1+json");
    REQUIRE(d.media_type == "application/vnd.oci.empty.v1+json");
    REQUIRE(d.digest == b.digest());
    REQUIRE(d.size == 2u);
    REQUIRE_FALSE(d.artifact_type);
    REQUIRE_FALSE(d.data);
    REQUIRE(d.annotations.empty());
}
