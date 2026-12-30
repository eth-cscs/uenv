// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <string>
#include <string_view>

#include <util/expected.h>
#include <util/parse.h>

namespace oci {

class repository;
util::expected<repository, util::parse_error>
parse_repository(std::string_view text);

// An OCI repository name: components separated by '/', for example
// "me/deploy/drafts/tools". Each component matches the grammar of the
// distribution spec:
//
//   [a-z0-9]+((\.|_|__|-+)[a-z0-9]+)*
//
// Lowercase only. A separator is '.', '_', '__' or a run of '-', and it is
// always between two runs of letters and digits: a component does not start
// or end with a separator, and no component is empty. The name has at most
// 255 characters.
//
// A repository is always valid: it can only be obtained by parsing, or by
// appending to a repository, which also parses.
class repository {
  public:
    // parse text against the grammar. A thin forwarder to
    // oci::parse_repository.
    static util::expected<repository, util::parse_error>
    parse(std::string_view text);

    // this repository with the components of text after it:
    // "me/deploy" and "tools" give "me/deploy/tools". text can hold more
    // than one component.
    util::expected<repository, util::parse_error>
    append(std::string_view text) const;

    // the text: "me/deploy/drafts/tools"
    const std::string& string() const;

    friend bool operator==(const repository&, const repository&) = default;
    friend util::expected<repository, util::parse_error>
        parse_repository(std::string_view);

  private:
    explicit repository(std::string value) : value_(std::move(value)) {
    }
    std::string value_;
};

} // namespace oci

#include <fmt/core.h>
template <> class fmt::formatter<oci::repository> {
  public:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    template <typename FmtContext>
    auto format(oci::repository const& r, FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", r.string());
    }
};
