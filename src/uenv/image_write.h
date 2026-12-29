// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include <oci/digest.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/name.h>
#include <uenv/store.h>
#include <util/expected.h>

namespace uenv {

// Write an image to a store: its image config, its wrapper manifest, its index
// and the empty blob {}, then its record. Each layer of the image must be in
// the store. Gives the digest of the index.
util::expected<oci::digest, std::string> write_image(store& s,
                                                     const composed_image& img);

// Add the squashfs file sqfs to a store, as a layer with the layer config cfg.
// The label of cfg must have a version and a release. With as_layer, the layer
// is recorded on its own, and the digest of its layer manifest is given. Else
// the layer is promoted to an image, with image_meta added to the meta of the
// layer, and the digest of the index of the image is given. `progress` is
// called with the number of bytes of sqfs copied.
util::expected<oci::digest, std::string>
add_squashfs(store& s, const std::filesystem::path& sqfs,
             const layer_config& cfg,
             const std::map<uenv::name, std::string>& image_meta, bool as_layer,
             std::function<void(std::uint64_t)> progress = {});

} // namespace uenv
