// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <map>
#include <optional>
#include <string>

#include <uenv/name.h>

namespace uenv {

// What a layer or an image is: the fields that a label describes. A layer
// config and an image config each have one, and a label such as
// prgenv-gnu/25.6:v1@daint%gh200 is a query on these fields: the system and
// the uarch are keys of meta.
struct label_config {
    uenv::name name;
    // absent only for a squashfs file that a user starts directly: a stored
    // config always has them
    std::optional<uenv::name> version;
    std::optional<uenv::name> release;
    // facts that a site defines: the build facts of a layer, for example the
    // uarch, or where an image is deployed, for example the system
    std::map<uenv::name, std::string> meta;

    friend bool operator==(const label_config&, const label_config&) = default;
};

// "name/version:release", or the name if the label has no version or no
// release (a squashfs file that a user starts directly)
std::string format_as(const label_config& c);

// Fields that replace the fields of a label_config, for a copy that changes an
// image. Each field that is set replaces the field of the label, and each key
// of meta replaces the value of the key, or adds the key. A key can not be
// removed.
struct label_fields {
    std::optional<uenv::name> name;
    std::optional<uenv::name> version;
    std::optional<uenv::name> release;
    std::map<uenv::name, std::string> meta;

    // no field is set: the label does not change
    bool empty() const;

    friend bool operator==(const label_fields&, const label_fields&) = default;
};

// the label c, with the fields f
label_config with_fields(label_config c, const label_fields& f);

// The meta keys that the '@' and the '%' of a label stand for: in
// prgenv-gnu/25.6:v1@daint%gh200, daint is the value of the key at, and gh200
// the value of the key percent.
struct label_keys {
    uenv::name at = names::system();
    uenv::name percent = names::uarch();
};

} // namespace uenv
