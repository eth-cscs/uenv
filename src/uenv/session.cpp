// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/core.h>

#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/layer_rules.h>
#include <uenv/session.h>
#include <util/expected.h>

namespace uenv {

namespace {

// The items of a list in one list of layers and views, before the checks.
struct merged_items {
    // in the order of the list
    std::vector<named_layer> layers;
    std::map<image_view_name, image_view> views;
    // the default view of each item, in the order of the list
    std::vector<image_view_name> default_views;
    // for the user to read: each alias that the merge renamed
    std::vector<std::string> warnings;
    // in the order of the list
    std::vector<session_item> session_items;
};

// the layer of an earlier item that is the same layer (the same layer
// manifest) at the same mount point: it is mounted one time
const named_layer* find_same(const std::vector<named_layer>& layers,
                             const named_layer& l) {
    if (!l.layer.digest()) {
        return nullptr;
    }
    for (const auto& o : layers) {
        if (o.layer.digest() == l.layer.digest() && o.mount == l.mount) {
            return &o;
        }
    }
    return nullptr;
}

bool has_alias(const std::vector<named_layer>& layers,
               const uenv::name& alias) {
    return std::any_of(layers.begin(), layers.end(),
                       [&](const named_layer& l) { return l.alias == alias; });
}

// one item with no alias and no mount point: the item as it is, and its views
// keep their names, with no item
merged_items merge_one(const resolved_uenv& it) {
    const auto& src = it.source;
    merged_items out;
    out.layers = src.layers();
    session_item si{.name = src.config().name};
    for (const auto& l : out.layers) {
        si.layers.push_back(l.alias);
    }
    out.session_items.push_back(std::move(si));
    for (auto& [name, v] : src.views()) {
        out.views.emplace(image_view_name{.name = name}, std::move(v));
    }
    if (auto d = src.default_view()) {
        out.default_views.push_back({.name = *d});
    }
    return out;
}

// The runtime merge. The errors are those of the list itself: the checks of
// the layers and the views come after it.
util::expected<merged_items, std::string>
merge(std::vector<resolved_uenv> items) {
    if (items.empty()) {
        return util::unexpected{"no image to start"};
    }
    if (items.size() == 1u && !items[0].alias && !items[0].mount) {
        return merge_one(items[0]);
    }

    merged_items out;
    for (const auto& it : items) {
        const auto& src = it.source;
        const auto& cfg = src.config();
        const uenv::name item_name = it.alias.value_or(cfg.name);

        for (const auto& other : out.session_items) {
            if (other.name == item_name) {
                return util::unexpected{fmt::format(
                    "two items of the list have the name '{}': give one of "
                    "them an alias, for example x={}",
                    item_name, cfg)};
            }
        }

        auto item_layers = src.layers();
        // only a layer can move: an image stays at the mount points of its
        // image config
        if (it.mount && !src.is_layer() &&
            (item_layers.size() != 1u ||
             *it.mount != item_layers.front().mount)) {
            return util::unexpected{fmt::format(
                "the image {} can not be mounted at {}: only a layer can be "
                "mounted at a different mount point. Give the layer, with the "
                "layer marker '+', instead.",
                cfg, *it.mount)};
        }

        // the alias in the session of each layer of the item, by its alias in
        // the item
        std::map<uenv::name, uenv::name> rename;
        session_item si{.name = item_name};
        for (auto nl : item_layers) {
            const uenv::name source_alias = nl.alias;
            // the one layer of an item takes the name of the item
            if (item_layers.size() == 1u) {
                nl.alias = item_name;
                if (it.mount) {
                    nl.mount = *it.mount;
                }
            }
            if (const auto* same = find_same(out.layers, nl)) {
                // a layer of an earlier item: it is mounted one time, with
                // the alias that the earlier item gave it
                rename.insert_or_assign(source_alias, same->alias);
                si.layers.push_back(same->alias);
                continue;
            }
            if (has_alias(out.layers, nl.alias)) {
                // a clash with the alias of a layer of an earlier item. Two
                // names joined by '.' are a name, so the parse can not fail.
                auto renamed = uenv::name::parse(
                    fmt::format("{}.{}", item_name, nl.alias));
                if (!renamed) {
                    return util::unexpected{renamed.error().message()};
                }
                out.warnings.push_back(
                    fmt::format("the layer '{}' of {} has the alias of a layer "
                                "of an earlier item: it is renamed '{}'",
                                nl.alias, item_name, *renamed));
                nl.alias = *renamed;
            }
            rename.insert_or_assign(source_alias, nl.alias);
            si.layers.push_back(nl.alias);
            out.layers.push_back(std::move(nl));
        }
        out.session_items.push_back(std::move(si));

        // the image views of the item, with the name of the item. Each
        // include names a layer of the item: the checks of an image, and
        // image_or_layer::views() for a layer, make sure of it.
        for (auto& [name, v] : src.views()) {
            for (auto& inc : v.include) {
                inc.alias = rename.at(inc.alias);
            }
            out.views[{.item = item_name, .name = name}] = std::move(v);
        }
        if (auto d = src.default_view()) {
            out.default_views.push_back({.item = item_name, .name = *d});
        }
    }
    return out;
}

// Sort the layers, and apply the checks. A relaxed break is a warning.
util::expected<merged_items, std::string> check(merged_items m,
                                                const rule_set& rules) {
    using kind_t = rule_break::kind_t;
    sort_layers(m.layers);

    auto breaks = check_layers(m.layers);
    for (auto& b : check_views(m.layers, m.views, m.default_views)) {
        breaks.push_back(std::move(b));
    }
    for (auto& b : breaks) {
        const bool relaxed =
            (b.kind == kind_t::overlay && rules.ignore_overlay) ||
            (b.kind == kind_t::move && rules.force);
        if (relaxed) {
            m.warnings.push_back(std::move(b.warning));
            continue;
        }
        if (b.hint.empty()) {
            return util::unexpected{std::move(b.error)};
        }
        return util::unexpected{fmt::format("{}; {}", b.error, b.hint)};
    }
    return m;
}

} // namespace

util::expected<session, std::string>
make_session(std::vector<resolved_uenv> items, const rule_set& rules) {
    auto m = merge(std::move(items));
    if (!m) {
        return util::unexpected{std::move(m.error())};
    }
    auto c = check(std::move(*m), rules);
    if (!c) {
        return util::unexpected{std::move(c.error())};
    }
    return session(std::move(c->layers), std::move(c->views),
                   std::move(c->default_views), std::move(c->warnings),
                   std::move(c->session_items));
}

session::session(std::vector<named_layer> layers,
                 std::map<image_view_name, image_view> views,
                 std::vector<image_view_name> default_views,
                 std::vector<std::string> warnings,
                 std::vector<session_item> session_items)
    : layers_(std::move(layers)), views_(std::move(views)),
      default_views_(std::move(default_views)), warnings_(std::move(warnings)),
      session_items_(std::move(session_items)) {
}

const std::vector<named_layer>& session::layers() const {
    return layers_;
}
const std::map<image_view_name, image_view>& session::views() const {
    return views_;
}
const std::vector<image_view_name>& session::default_views() const {
    return default_views_;
}
const std::vector<std::string>& session::warnings() const {
    return warnings_;
}
const std::vector<session_item>& session::session_items() const {
    return session_items_;
}

} // namespace uenv
