// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <util/expected.h>

namespace uenv {

// Where the meta data of a squashfs file is: the directory meta next to the
// file, else the directory meta in the file, unpacked to a temporary
// directory. Each path is absent if it is not there.
struct meta_info {
    // the directory meta
    std::optional<std::filesystem::path> path;
    // meta/env.json
    std::optional<std::filesystem::path> env;
};
meta_info find_meta_path(const std::filesystem::path& sqfs_path);

// A squashfs file that a user starts or inspects directly, as a layer: its
// layer config comes from its meta/env.json. The layer is not hashed: it has
// no digest and no layer manifest, and uenv does not store it.
//
// A mount point that the user gives replaces the mount point of the layer
// config, with a warning. A file with no meta/env.json, or one that can not be
// read, is a layer with no views, with a warning: the user must then give the
// mount point. Its name is the name of the file without the extension, or
// anonymous if that is not a name.
util::expected<layer, std::string>
layer_from_squashfs(const std::filesystem::path& sqfs,
                    std::optional<mount_point> mount);

} // namespace uenv
