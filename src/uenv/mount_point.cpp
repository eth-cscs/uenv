// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>

#include <fmt/core.h>

#include <uenv/mount_point.h>
#include <uenv/parse.h>
#include <util/expected.h>
#include <util/parse.h>

namespace uenv {

util::expected<mount_point, util::parse_error>
mount_point::parse(std::string_view text) {
    const std::string s(text);
    if (!s.starts_with('/')) {
        return util::unexpected(util::parse_error{
            s, "a mount point must be an absolute path, starting with '/'", 0u,
            1u});
    }
    auto p = parse_path(s);
    if (!p) {
        return util::unexpected(std::move(p.error()));
    }
    if (s == "/") {
        return mount_point(std::filesystem::path(s));
    }

    // each component, after the '/' that starts it
    std::size_t begin = 1;
    while (begin <= s.size()) {
        const auto end = std::min(s.find('/', begin), s.size());
        const auto component = std::string_view(s).substr(begin, end - begin);
        if (component.empty()) {
            return util::unexpected(util::parse_error{
                s, "a mount point can not have an empty component",
                static_cast<unsigned>(begin), 1u});
        }
        if (component == "." || component == "..") {
            return util::unexpected(util::parse_error{
                s,
                fmt::format("a mount point can not have a '{}' component",
                            component),
                static_cast<unsigned>(begin),
                static_cast<unsigned>(component.size())});
        }
        begin = end + 1;
    }
    return mount_point(std::filesystem::path(s));
}

bool mount_point::is_inside(const mount_point& parent) const {
    const auto& c = string();
    const auto& p = parent.string();
    if (p == "/") {
        return c != "/";
    }
    return c.size() > p.size() && c.starts_with(p) && c[p.size()] == '/';
}

std::string mount_point::relative_to(const mount_point& parent) const {
    const auto& p = parent.string();
    return string().substr(p == "/" ? 1 : p.size() + 1);
}

} // namespace uenv
