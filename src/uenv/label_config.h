// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <map>
#include <optional>
#include <string>

#include <uenv/name.h>

namespace uenv {

// What a layer or an image is: the fields that a label describes, and a
// description. A layer config and an image config each have one, and a label
// such as prgenv-gnu/25.6:v1@daint%gh200 is a query on these fields: the
// system and the uarch are keys of meta.
struct label_config {
    uenv::name name;
    // absent only for a squashfs file that a user starts directly: a stored
    // config always has them
    std::optional<uenv::name> version;
    std::optional<uenv::name> release;
    // empty means absent: the stored form omits it
    std::string description;
    // facts that a site defines: the build facts of a layer, for example the
    // uarch, or where an image is deployed, for example the system
    std::map<uenv::name, std::string> meta;

    friend bool operator==(const label_config&, const label_config&) = default;
};

// "name/version:release", or the name if the label has no version or no
// release (a squashfs file that a user starts directly)
std::string format_as(const label_config& c);

} // namespace uenv
