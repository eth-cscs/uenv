// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <compare>
#include <filesystem>
#include <string>
#include <string_view>

#include <util/expected.h>
#include <util/parse.h>

namespace uenv {

// A mount point: an absolute path in the form that UENV_MOUNT_LIST can hold.
// The only way to make one is parse(), so each mount_point is valid, wherever
// it came from: an image config, an index annotation, a compose file, a v1
// env.json or the command line.
//
// It is not the same as destination_path() in mount.h. That function takes
// the destination that a user gives to squashfs-mount, and makes it absolute
// and removes "." and "..". A mount_point is a value that is stored and
// compared, so it must be in its final form already: a relative path, or a
// "." or ".." component, is an error.
class mount_point {
  public:
    // The characters and limits of parse_path: [A-Za-z0-9_./-], at most
    // PATH_MAX characters, and NAME_MAX for each component. Also: absolute,
    // with no empty, "." or ".." component (thus no trailing '/').
    static util::expected<mount_point, util::parse_error>
    parse(std::string_view text);

    const std::filesystem::path& path() const {
        return path_;
    }
    const std::string& string() const {
        return path_.native();
    }

    // true if this mount point is inside parent, for example
    // /user-environment/tools inside /user-environment
    bool is_inside(const mount_point& parent) const;
    // the path of this mount point relative to parent (is_inside(parent))
    std::string relative_to(const mount_point& parent) const;

    // the byte order of the text
    friend std::strong_ordering operator<=>(const mount_point& a,
                                            const mount_point& b) {
        return a.string() <=> b.string();
    }
    friend bool operator==(const mount_point& a, const mount_point& b) {
        return a.string() == b.string();
    }

  private:
    explicit mount_point(std::filesystem::path p) : path_(std::move(p)) {
    }
    std::filesystem::path path_;
};

inline const std::string& format_as(const mount_point& m) {
    return m.string();
}

} // namespace uenv
