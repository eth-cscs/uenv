// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <compare>
#include <string>
#include <string_view>

#include <util/expected.h>
#include <util/parse.h>

namespace uenv {

// A name, with the grammar of a name in a v1 label:
// [A-Za-z0-9_][A-Za-z0-9_.-]*. It is the type of the name, version and release
// of an image, and of an alias, a view name and a meta key. The only way to
// make one is parse(), so each name is valid, wherever it came from.
class name {
  public:
    static util::expected<name, util::parse_error> parse(std::string_view text);

    const std::string& string() const {
        return value_;
    }

    friend std::strong_ordering operator<=>(const name&, const name&) = default;
    friend bool operator==(const name&, const name&) = default;

  private:
    explicit name(std::string s) : value_(std::move(s)) {
    }
    std::string value_;
};

inline const std::string& format_as(const name& n) {
    return n.string();
}

// the names that the code uses as constants
namespace names {
// the meta key of the system where an image is deployed
const name& system();
// the meta key of the micro-architecture that a layer was built for
const name& uarch();
} // namespace names

} // namespace uenv
