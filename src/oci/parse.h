// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <oci/auth.h>
#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/tag.h>
#include <util/expected.h>
#include <util/parse.h>

// Lexer-based parsers for the string types used by the OCI client. These mirror
// the interface style of src/uenv/parse.* and share the util parsing
// scaffolding (util::parse_error, the PARSE macro, util::parse_string) so that
// src/oci stays self-contained on src/util. JSON documents are still parsed
// with nlohmann; the parsers here handle the character-level string types only.
namespace oci {

// parse an OCI content digest "<algorithm>:<hex>". rejects an unknown algorithm
// and a value whose length does not match the algorithm or that is not
// lowercase hex.
util::expected<digest, util::parse_error> parse_digest(std::string_view text);

// parse an OCI tag against the tag grammar
// ([a-zA-Z0-9_][a-zA-Z0-9._-]{0,127}). rejects a leading '.' or '-', an empty
// value, an out-of-grammar character, and a value longer than 128 characters.
util::expected<tag, util::parse_error> parse_tag(std::string_view text);

// parse an OCI repository name: components separated by '/', each matching
// [a-z0-9]+((\.|_|__|-+)[a-z0-9]+)*, at most 255 characters in all. See
// oci::repository.
util::expected<repository, util::parse_error>
parse_repository(std::string_view text);

// parse a media type, as an artifactType or a mediaType holds it:
// type "/" subtype, each a restricted name of RFC 6838 (a letter or a digit,
// then at most 126 letters, digits and !#$&-_.+). There are no parameters.
// RFC 6838 also allows '^', which the lexer has no token for: it is an error.
util::expected<std::string, util::parse_error>
parse_media_type(std::string_view text);

// parse a manifest reference: a valid "<algo>:<hex>" becomes a digest
// reference, otherwise the text is validated against the OCI tag grammar and
// becomes a tag.
util::expected<reference, util::parse_error>
parse_reference(std::string_view text);

// parse a "WWW-Authenticate: Bearer ..." challenge. the scheme match is
// case-insensitive; `realm` is required.
util::expected<bearer_challenge, util::parse_error>
parse_bearer_challenge(std::string_view text);

// split a scope value on whitespace (the OCI spec permits a single scope
// parameter carrying a space-separated list). never fails.
std::vector<std::string> parse_scopes(std::string_view value);

} // namespace oci
