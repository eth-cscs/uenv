// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>

#include <fmt/format.h>

#include <oci/parse.h>
#include <oci/repository.h>

namespace oci {

util::expected<repository, util::parse_error>
repository::parse(std::string_view text) {
    return oci::parse_repository(text);
}

util::expected<repository, util::parse_error>
repository::append(std::string_view text) const {
    return oci::parse_repository(fmt::format("{}/{}", value_, text));
}

const std::string& repository::string() const {
    return value_;
}

} // namespace oci
