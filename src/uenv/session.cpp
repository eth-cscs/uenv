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

// The uenvs of a list in one list of layers and views, before the checks.
struct unchecked_session {
    // in the order of the list
    std::vector<named_layer> layers;
    std::map<image_view_name, image_view> views;
    // the default view of each uenv, in the order of the list
    std::vector<image_view_name> default_views;
    // for the user to read: each alias that the merge renamed
    std::vector<std::string> warnings;
    // in the order of the list
    std::vector<session_uenv> uenvs;
};

// the layer of an earlier uenv that is the same layer (the same layer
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

// one uenv with no alias and no mount point: the uenv as it is, and its views
// keep their names, with no uenv
unchecked_session merge_one(const resolved_uenv& r) {
    const auto& src = r.source;
    unchecked_session out;
    out.layers = src.layers();
    session_uenv u{.name = src.label().name};
    for (const auto& l : out.layers) {
        u.layers.push_back(l.alias);
    }
    out.uenvs.push_back(std::move(u));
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
util::expected<unchecked_session, std::string>
merge(std::vector<resolved_uenv> uenvs) {
    if (uenvs.empty()) {
        return util::unexpected{"no image to start"};
    }
    if (uenvs.size() == 1u && !uenvs[0].alias && !uenvs[0].mount) {
        return merge_one(uenvs[0]);
    }

    unchecked_session out;
    for (const auto& r : uenvs) {
        const auto& src = r.source;
        const auto& label = src.label();
        const uenv::name uenv_name = r.alias.value_or(label.name);

        for (const auto& other : out.uenvs) {
            if (other.name == uenv_name) {
                return util::unexpected{fmt::format(
                    "two uenvs of the list have the name '{}': give one of "
                    "them an alias, for example x={}",
                    uenv_name, label)};
            }
        }

        auto layers = src.layers();
        // only a layer can move: an image stays at the mount points of its
        // image config
        if (r.mount && !src.is_layer() &&
            (layers.size() != 1u || *r.mount != layers.front().mount)) {
            return util::unexpected{fmt::format(
                "the image {} can not be mounted at {}: only a layer can be "
                "mounted at a different mount point. Give the layer, with the "
                "layer marker '+', instead.",
                label, *r.mount)};
        }

        // the alias in the session of each layer of the uenv, by its alias in
        // the uenv
        std::map<uenv::name, uenv::name> rename;
        session_uenv u{.name = uenv_name};
        for (auto nl : layers) {
            const uenv::name source_alias = nl.alias;
            // the one layer of a uenv takes the name of the uenv
            if (layers.size() == 1u) {
                nl.alias = uenv_name;
                if (r.mount) {
                    nl.mount = *r.mount;
                }
            }
            if (const auto* same = find_same(out.layers, nl)) {
                // a layer of an earlier uenv: it is mounted one time, with
                // the alias that the earlier uenv gave it
                rename.insert_or_assign(source_alias, same->alias);
                u.layers.push_back(same->alias);
                continue;
            }
            if (has_alias(out.layers, nl.alias)) {
                // a clash with the alias of a layer of an earlier uenv. Two
                // names joined by '.' are a name, so the parse can not fail.
                auto renamed = uenv::name::parse(
                    fmt::format("{}.{}", uenv_name, nl.alias));
                if (!renamed) {
                    return util::unexpected{renamed.error().message()};
                }
                out.warnings.push_back(
                    fmt::format("the layer '{}' of {} has the alias of a layer "
                                "of an earlier uenv: it is renamed '{}'",
                                nl.alias, uenv_name, *renamed));
                nl.alias = *renamed;
            }
            rename.insert_or_assign(source_alias, nl.alias);
            u.layers.push_back(nl.alias);
            out.layers.push_back(std::move(nl));
        }
        out.uenvs.push_back(std::move(u));

        // the image views of the uenv, with the name of the uenv. Each
        // include names a layer of the uenv: the checks of an image, and
        // image_or_layer::views() for a layer, make sure of it.
        for (auto& [name, v] : src.views()) {
            for (auto& inc : v.include) {
                inc.alias = rename.at(inc.alias);
            }
            out.views[{.uenv = uenv_name, .name = name}] = std::move(v);
        }
        if (auto d = src.default_view()) {
            out.default_views.push_back({.uenv = uenv_name, .name = *d});
        }
    }
    return out;
}

// Sort the layers, and apply the checks. A relaxed break is a warning.
util::expected<unchecked_session, std::string> check(unchecked_session m,
                                                     const rule_set& rules) {
    using kind_t = rule_break::kind_t;
    auto checked = checked_layers::make(std::move(m.layers));

    auto breaks = checked.breaks();
    for (auto& b : check_views(checked.layers(), m.views, m.default_views)) {
        breaks.push_back(std::move(b));
    }
    m.layers = std::move(checked).take();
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
make_session(std::vector<resolved_uenv> uenvs, const rule_set& rules) {
    auto m = merge(std::move(uenvs));
    if (!m) {
        return util::unexpected{std::move(m.error())};
    }
    auto c = check(std::move(*m), rules);
    if (!c) {
        return util::unexpected{std::move(c.error())};
    }
    return session(std::move(c->layers), std::move(c->views),
                   std::move(c->default_views), std::move(c->warnings),
                   std::move(c->uenvs));
}

session::session(std::vector<named_layer> layers,
                 std::map<image_view_name, image_view> views,
                 std::vector<image_view_name> default_views,
                 std::vector<std::string> warnings,
                 std::vector<session_uenv> uenvs)
    : layers_(std::move(layers)), views_(std::move(views)),
      default_views_(std::move(default_views)), warnings_(std::move(warnings)),
      uenvs_(std::move(uenvs)) {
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
const std::vector<session_uenv>& session::uenvs() const {
    return uenvs_;
}

} // namespace uenv
