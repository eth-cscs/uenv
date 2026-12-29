// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include <fmt/core.h>

#include <oci/manifest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/image_write.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/store.h>
#include <util/expected.h>

namespace uenv {

namespace fs = std::filesystem;
using util::unexpected;

util::expected<oci::digest, std::string>
write_image(store& s, const composed_image& img) {
    auto objs = oci_format::make_image_objects(img);
    if (!objs) {
        return unexpected{std::move(objs.error())};
    }
    // the blobs first, and the record last
    auto empty = oci::blob::make(oci::empty_config_body);
    for (const auto* b :
         {&empty, &objs->config, &objs->wrapper, &objs->index}) {
        if (auto r = s.put_bytes(*b); !r) {
            return unexpected{std::move(r.error())};
        }
    }
    if (auto r = s.record(objs->index.digest()); !r) {
        return unexpected{std::move(r.error())};
    }
    return objs->index.digest();
}

util::expected<oci::digest, std::string>
add_squashfs(store& s, const fs::path& sqfs, const layer_config& cfg,
             const std::map<uenv::name, std::string>& image_meta, bool as_layer,
             std::function<void(std::uint64_t)> progress) {
    // checked before the file is copied: a stored config has a version and a
    // release
    if (!cfg.label.version || !cfg.label.release) {
        return unexpected{std::string{
            "a layer needs a name, a version and a release, for example "
            "prgenv-gnu/24.11:v1"}};
    }

    // the file system image, then the layer config and the layer manifest
    auto sqfs_digest = s.put_file(sqfs, std::move(progress));
    if (!sqfs_digest) {
        return unexpected{std::move(sqfs_digest.error())};
    }
    std::error_code ec;
    const auto blob = s.blob_path(*sqfs_digest);
    const auto size = fs::file_size(blob, ec);
    if (ec) {
        return unexpected{
            fmt::format("unable to read {}: {}", blob.string(), ec.message())};
    }
    storage store{.size = size, .digest = *sqfs_digest};
    auto objs = oci_format::make_layer_objects(cfg, store);
    if (!objs) {
        return unexpected{std::move(objs.error())};
    }
    for (const auto* b : {&objs->config, &objs->manifest}) {
        if (auto r = s.put_bytes(*b); !r) {
            return unexpected{std::move(r.error())};
        }
    }

    const auto l = layer::make(cfg, std::move(store),
                               oci_format::layer_descriptor(objs->manifest));
    if (!l) {
        return unexpected{l.error()};
    }

    if (as_layer) {
        if (auto r = s.record(objs->manifest.digest()); !r) {
            return unexpected{std::move(r.error())};
        }
        return objs->manifest.digest();
    }

    // promote the layer to an image
    auto img = promote(*l, image_meta);
    if (!img) {
        return unexpected{std::move(img.error())};
    }
    return write_image(s, *img);
}

} // namespace uenv
