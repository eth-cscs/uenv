// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>

#include <uenv/name.h>
#include <uenv/parse.h>
#include <util/expected.h>
#include <util/parse.h>

namespace uenv {

util::expected<name, util::parse_error> name::parse(std::string_view text) {
    auto n = parse_name(std::string(text));
    if (!n) {
        return util::unexpected(std::move(n.error()));
    }
    return name(std::move(*n));
}

namespace names {

// value() throws if a literal is not a name: a bug that each test finds
const name& system() {
    static const name n = name::parse("system").value();
    return n;
}

const name& uarch() {
    static const name n = name::parse("uarch").value();
    return n;
}

} // namespace names

} // namespace uenv
