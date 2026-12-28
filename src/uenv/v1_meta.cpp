// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <fmt/core.h>

#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/meta.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/v1_meta.h>
#include <uenv/view.h>
#include <util/expected.h>

namespace uenv::v1 {

using util::unexpected;

util::expected<layer_config, std::string> make_layer_config(const meta& m) {
    auto field =
        [](std::string_view what,
           const std::string& text) -> util::expected<uenv::name, std::string> {
        auto n = uenv::name::parse(text);
        if (!n) {
            return unexpected{fmt::format("meta/env.json: the {} {}", what,
                                          n.error().message())};
        }
        return *n;
    };
    auto n = field("name", m.name);
    if (!n) {
        return unexpected{std::move(n.error())};
    }
    auto mount = mount_point::parse(m.mount);
    if (!mount) {
        return unexpected{
            fmt::format("meta/env.json: {}", mount.error().message())};
    }
    std::map<uenv::name, layer_view> views;
    for (const auto& [view_name, v] : m.views) {
        auto key = field("view name", view_name);
        if (!key) {
            return unexpected{std::move(key.error())};
        }
        views[*key] =
            layer_view{.description = v.description, .env = v.environment};
    }
    std::optional<uenv::name> default_view;
    if (m.default_view) {
        auto d = field("default view", *m.default_view);
        if (!d) {
            return unexpected{std::move(d.error())};
        }
        default_view = *d;
    }
    auto cfg = layer_config::make(label_config{.name = *n},
                                  m.description.value_or(""), *mount, false,
                                  false, std::move(views), default_view);
    if (!cfg) {
        return unexpected{fmt::format("meta/env.json: {}", cfg.error())};
    }
    return cfg;
}

} // namespace uenv::v1
