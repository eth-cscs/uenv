// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <utility>

#include <fmt/core.h>

#include <uenv/layer.h>
#include <util/expected.h>

namespace uenv {

std::string format_as(const config& c) {
    if (!c.version || !c.release) {
        return c.name.string();
    }
    return fmt::format("{}/{}:{}", c.name, *c.version, *c.release);
}

util::expected<layer_config, std::string>
layer_config::make(config shared, mount_point mount, bool relocatable,
                   bool overlay, std::map<uenv::name, layer_view> views,
                   std::optional<uenv::name> default_view) {
    if (default_view && !views.contains(*default_view)) {
        return util::unexpected{fmt::format(
            "the default view '{}' of the layer {} is not one of its views",
            *default_view, shared)};
    }
    return layer_config{.shared = std::move(shared),
                        .mount = std::move(mount),
                        .relocatable = relocatable,
                        .overlay = overlay,
                        .views = std::move(views),
                        .default_view = std::move(default_view)};
}

util::expected<layer, std::string>
layer::make(layer_config cfg, storage store,
            std::optional<oci::descriptor> manifest) {
    if (manifest.has_value() != store.digest.has_value()) {
        return util::unexpected{fmt::format(
            "the layer {} must have a layer manifest if and only if its file "
            "system image has a digest",
            cfg.shared)};
    }
    return layer{.manifest = std::move(manifest),
                 .store = std::move(store),
                 .config = std::move(cfg.shared),
                 .mount = std::move(cfg.mount),
                 .relocatable = cfg.relocatable,
                 .overlay = cfg.overlay,
                 .views = std::move(cfg.views),
                 .default_view = std::move(cfg.default_view)};
}

std::optional<oci::digest> layer::digest() const {
    if (!manifest) {
        return std::nullopt;
    }
    return manifest->digest;
}

} // namespace uenv
