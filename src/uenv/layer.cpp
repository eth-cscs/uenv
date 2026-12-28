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

util::expected<layer_config, std::string>
layer_config::make(label_config label, std::string description,
                   mount_point mount, bool relocatable, bool overlay,
                   std::map<uenv::name, layer_view> views,
                   std::optional<uenv::name> default_view) {
    if (default_view && !views.contains(*default_view)) {
        return util::unexpected{fmt::format(
            "the default view '{}' of the layer {} is not one of its views",
            *default_view, label)};
    }
    return layer_config{.label = std::move(label),
                        .description = std::move(description),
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
            cfg.label)};
    }
    return layer{.manifest = std::move(manifest),
                 .store = std::move(store),
                 .label = std::move(cfg.label),
                 .description = std::move(cfg.description),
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
