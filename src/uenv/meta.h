// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include <util/expected.h>

#include "view.h"

// The meta data of a uenv v1 image: meta/env.json.
//
// This is v1 code. The layer config of a v2 layer is a blob in the store, and
// v1::make_layer_config reads a meta into it. Move each other caller to the
// layer config, and remove this file with the v1 support.
namespace uenv::v1 {

// Stores uenv meta data loaded from the menta/env.json file inside the uenv
// squashfs.
struct meta {
    std::string name;
    // the description is optional: it can be set as null in env.json
    std::optional<std::string> description;
    std::string mount;
    std::unordered_map<std::string, concrete_view> views;
    std::optional<std::string> default_view;
    // the optional fields "relocatable" and "overlay": false if absent
    bool relocatable = false;
    bool overlay = false;
};

// load a meta object from a json meta data file
// typically $mount/meta/env.json
util::expected<meta, std::string> load_meta(const std::filesystem::path&);

// The meta data inside the squashfs file sqfs: its meta/env.json, unpacked to
// a temporary directory. A directory meta next to the file is not read.
util::expected<meta, std::string>
read_squashfs_meta(const std::filesystem::path& sqfs);

} // namespace uenv::v1
