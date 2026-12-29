// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// Layers and images in a store, for the tests of the store and of the code
// that uses it. The file system image of a layer is a file of text.

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_all.hpp>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/store.h>

#include "model_fixtures.h"

namespace fixtures {

inline void write(const std::filesystem::path& p, const std::string& text) {
    std::ofstream f{p, std::ios::binary | std::ios::trunc};
    f << text;
}

inline uenv::layer_config layer_config(const char* name, const char* mount) {
    return uenv::layer_config::make({.name = n(name),
                                     .version = n("1.0"),
                                     .release = n("v1"),
                                     .meta = {{n("uarch"), "zen2"}}},
                                    "", mp(mount), false, false, {},
                                    std::nullopt)
        .value();
}

// A layer in the store: its file system image, a file of text, and its
// objects. Returns the layer, as an image refers to it.
inline uenv::layer put_layer(uenv::store& s, const std::filesystem::path& dir,
                             const char* name, const char* mount,
                             const std::string& squashfs) {
    write(dir / name, squashfs);
    const auto d = s.put_file(dir / name).value();
    const uenv::storage st{.size = squashfs.size(), .digest = d};
    const auto cfg = layer_config(name, mount);
    const auto o = uenv::oci_format::make_layer_objects(cfg, st).value();
    REQUIRE(s.put_bytes(o.config));
    REQUIRE(s.put_bytes(o.manifest));
    return uenv::layer::make(cfg, st,
                             uenv::oci_format::layer_descriptor(o.manifest))
        .value();
}

// An image of the layers in the store, with its objects in the store.
// Returns the digest of its index.
inline oci::digest put_image(uenv::store& s, const char* name,
                             std::vector<uenv::named_layer> layers) {
    const auto img =
        uenv::make_composed_image(std::nullopt,
                                  {.name = n(name),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}},
                                  "", std::move(layers), {}, std::nullopt)
            .value();
    const auto o = uenv::oci_format::make_image_objects(img).value();
    REQUIRE(s.put_bytes(o.config));
    REQUIRE(s.put_bytes(o.wrapper));
    REQUIRE(s.put_bytes(o.index));
    REQUIRE(s.put_bytes(oci::blob::make(oci::empty_config_body)));
    return o.index.digest();
}

} // namespace fixtures
