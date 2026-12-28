// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include <util/expected.h>

namespace util {

// Serialise a JSON value in the canonical form of RFC 8785 (JSON
// Canonicalization Scheme, JCS):
//  - object keys are sorted by their UTF-16 code units;
//  - no whitespace;
//  - strings use the minimal escapes of ECMAScript JSON.stringify;
//  - numbers use the ECMAScript Number serialisation.
//
// Two restrictions make the result the same as that of any JCS
// implementation, without an implementation of the ECMAScript number format:
//  - a number must be an integer in [-(2^53-1), 2^53-1], the range of I-JSON
//    (RFC 7493). A float with an integral value in that range is accepted,
//    and written as an integer, as JCS does. uenv writes no other numbers.
//  - each string, and each key, must be valid UTF-8.
// Any other value is an error. The order of the keys of an ordered_json does
// not change the result.
util::expected<std::string, std::string> jcs(const nlohmann::json& value);
util::expected<std::string, std::string>
jcs(const nlohmann::ordered_json& value);

} // namespace util
