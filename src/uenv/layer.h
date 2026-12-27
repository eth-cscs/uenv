// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/expected.h>

namespace uenv {

// The fields that a layer config and an image config share: what the layer
// or the image is.
struct config {
    uenv::name name;
    // absent only for a squashfs file that a user starts directly: a stored
    // config always has them
    std::optional<uenv::name> version;
    std::optional<uenv::name> release;
    // empty means absent: the stored form omits it
    std::string description;
    // build facts, for example the uarch
    std::map<uenv::name, std::string> meta;

    friend bool operator==(const config&, const config&) = default;
};

// "name/version:release", or the name if the config has no version or no
// release (a squashfs file that a user starts directly)
std::string format_as(const config& c);

// The file system image of a layer.
struct storage {
    enum class kind_t { squashfs, erofs };
    kind_t kind = kind_t::squashfs;
    std::uint64_t size = 0;
    // absent for a squashfs file that a user starts directly: it is not hashed
    std::optional<oci::digest> digest;
    // the local file, if the file system image is on this system
    std::optional<std::filesystem::path> file;
};

// The layer config: what the layer is, where to mount it, and how to use it.
//
// Make one with make(), which checks the rules that cross the fields, and do
// not change it after: a layer config is immutable.
struct layer_config {
    // a layer config, if default_view is one of views
    static util::expected<layer_config, std::string>
    make(config shared, mount_point mount, bool relocatable, bool overlay,
         std::map<uenv::name, layer_view> views,
         std::optional<uenv::name> default_view);

    config shared;
    // the build mount point
    mount_point mount;
    // the layer can be mounted at a different mount point
    bool relocatable = false;
    // the layer goes above the bottom of an overlay stack, never at the bottom
    bool overlay = false;
    std::map<uenv::name, layer_view> views;
    std::optional<uenv::name> default_view;
};

// A layer: a file system image and its layer config. The digest of the layer
// manifest, which binds the two, is the identity of the layer.
//
// Make one with make(), from parts that were parsed, and do not change it
// after: a layer is immutable. A change to the file system image or to the
// layer config is a different layer.
struct layer {
    // a layer from its parts: the layer config, the file system image, and
    // the descriptor of the layer manifest. The manifest is absent if and
    // only if the file system image has no digest: a squashfs file that a
    // user starts directly.
    static util::expected<layer, std::string>
    make(layer_config cfg, storage store,
         std::optional<oci::descriptor> manifest = std::nullopt);

    // the descriptor of the layer manifest, as an index entry refers to it.
    // Absent for a squashfs file that a user starts directly.
    std::optional<oci::descriptor> manifest;
    // the file system image
    storage store;

    // the fields of the layer config
    uenv::config config;
    mount_point mount;
    bool relocatable = false;
    bool overlay = false;
    std::map<uenv::name, layer_view> views;
    std::optional<uenv::name> default_view;

    // the identity of the layer: the digest of its layer manifest
    std::optional<oci::digest> digest() const;
};

// A layer in an image or a session: the alias, which is the name of the layer
// in the image, and the mount point of the layer in the image.
struct named_layer {
    uenv::name alias;
    mount_point mount;
    struct layer layer;
};

} // namespace uenv
