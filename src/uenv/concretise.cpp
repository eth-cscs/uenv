// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>

#include <uenv/concretise.h>
#include <uenv/session.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>

namespace uenv {

namespace {

using layer_patches =
    std::map<uenv::name, std::map<uenv::name, envvars::patch>>;

// A view of the session, with the patches that it loads.
struct found_view {
    loaded_view view;
    std::vector<envvars::patch> patches;
};

// the first uenv of the session that has the layer with the alias alias. A
// layer that two uenvs share has the alias that the first uenv gave it.
std::optional<uenv::name> owner_of_layer(const session& s,
                                         const uenv::name& alias) {
    for (const auto& u : s.uenvs()) {
        if (std::find(u.layers.begin(), u.layers.end(), alias) !=
            u.layers.end()) {
            return u.name;
        }
    }
    return std::nullopt;
}

// the uenv of an image view: for one uenv, the views have no uenv
uenv::name owner_of_view(const session& s, const image_view_name& v) {
    return v.uenv ? *v.uenv : s.uenvs().front().name;
}

std::string not_a_view(const session& s, const view_request& v) {
    std::vector<std::string> views;
    for (const auto& [name, _] : s.views()) {
        views.push_back(format_as(name));
    }
    for (const auto& l : s.layers()) {
        for (const auto& [name, _] : l.layer.views) {
            views.push_back(format_as(layer_view_ref{l.alias, name}));
        }
    }
    return fmt::format("'{}' is not a view of the session. The views are: {}",
                       v, fmt::join(views, ", "));
}

// Find the view v: an image view first, else a layer view.
util::expected<found_view, std::string>
find_view(const session& s, const layer_patches& lp, const view_request& v) {
    const auto& views = s.views();
    auto it = views.find(image_view_name{.uenv = v.prefix, .name = v.name});

    // a name with no prefix is the view of the one uenv that has a view with
    // that name
    if (it == views.end() && !v.prefix) {
        std::vector<std::string> found;
        for (auto i = views.begin(); i != views.end(); ++i) {
            if (i->first.name == v.name) {
                it = i;
                found.push_back(format_as(i->first));
            }
        }
        if (found.size() > 1u) {
            return util::unexpected{fmt::format(
                "more than one uenv has the view '{}': give one of {}", v.name,
                fmt::join(found, ", "))};
        }
    }

    if (it != views.end()) {
        found_view out{.view = {.name = {it->first.uenv, it->first.name},
                                .uenv = owner_of_view(s, it->first),
                                .layer_views = it->second.include}};
        // the checks of the session make sure that each include is a view of
        // a layer of the session
        for (const auto& inc : it->second.include) {
            out.patches.push_back(lp.at(inc.alias).at(inc.view));
        }
        out.patches.push_back(it->second.env);
        return out;
    }

    // a layer view, as alias:view
    if (v.prefix) {
        if (auto l = lp.find(*v.prefix); l != lp.end()) {
            if (auto lv = l->second.find(v.name); lv != l->second.end()) {
                return found_view{
                    .view = {.name = v,
                             .uenv = *owner_of_layer(s, *v.prefix),
                             .layer_views = {{*v.prefix, v.name}}},
                    .patches = {lv->second}};
            }
        }
    }
    return util::unexpected{not_a_view(s, v)};
}

void add(concrete_image& c, found_view f) {
    c.views.push_back(std::move(f.view));
    for (auto& p : f.patches) {
        c.patches.push_back(std::move(p));
    }
}

} // namespace

util::expected<concrete_image, std::string>
concretise(const session& s, const std::vector<view_request>& views,
           bool use_default_views) {
    concrete_image c;

    // 1. the mount list
    for (const auto& l : s.layers()) {
        if (!l.layer.store.file) {
            return util::unexpected{fmt::format(
                "the layer '{}' has no local file system image: pull the image "
                "first",
                l.alias)};
        }
        c.mounts.emplace_back(*l.layer.store.file, l.mount);
    }

    // 2. replace @uenv-root@ in each layer view with the mount point of the
    // layer in the session
    layer_patches lp;
    for (const auto& l : s.layers()) {
        for (const auto& [name, v] : l.layer.views) {
            lp[l.alias][name] = replace_root(v.env, l.mount);
        }
    }

    // 3. and 4. the views that the user names, in the order of views
    std::set<uenv::name> named;
    for (const auto& v : views) {
        auto f = find_view(s, lp, v);
        if (!f) {
            return util::unexpected{std::move(f.error())};
        }
        named.insert(f->view.uenv);
        add(c, std::move(*f));
    }

    // then the default view of each uenv that has no view in views, in the
    // order of the list
    if (use_default_views) {
        for (const auto& d : s.default_views()) {
            if (named.contains(owner_of_view(s, d))) {
                continue;
            }
            auto f = find_view(s, lp, {d.uenv, d.name});
            if (!f) {
                return util::unexpected{std::move(f.error())};
            }
            add(c, std::move(*f));
        }
    }
    return c;
}

} // namespace uenv
