// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>

#include <fmt/format.h>

#include <oci/repository.h>
#include <util/url.h>

namespace uenv {

// The url of a registry, in two parts: the origin, to which uenv sends the
// requests, and the path, which is the start of the name of each repository.
// https://jfrog.svc.cscs.ch/uenv gives https://jfrog.svc.cscs.ch and uenv.
struct registry_url {
    // scheme://host[:port]
    util::url origin;
    // the path, without the '/' around it, if the url has one
    std::optional<oci::repository> path;

    // the url: origin[/path]
    std::string string() const {
        return path ? fmt::format("{}/{}", origin.string(), *path)
                    : origin.string();
    }

    friend bool operator==(const registry_url&, const registry_url&) = default;
};

} // namespace uenv
