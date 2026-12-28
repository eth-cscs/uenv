// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <compare>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/core.h>

#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <util/envvars.h>

namespace uenv {

// To be removed: view_request replaces it. It goes in step 1.6 of the plan
// for the composable uenv, with the code in env.* that uses it.
/// The result of parsing a uenv description from the command line.
struct view_description {
    /// name of the uenv that provides the view -
    /// optional because view descriptions are in one of two forms:
    /// - view_name
    /// - uenv_name:view_name
    std::optional<std::string> uenv;
    /// name of the view
    std::string name;
};

// To be removed: view_request replaces it. It goes in step 1.6 of the plan
// for the composable uenv, with the code in env.* that uses it.
/// A fully qualified uenv view
struct qualified_view_description {
    /// name of the uenv that provides the view
    std::string uenv;
    /// name of the view
    std::string name;
};

/// A fully qualified uenv view
struct env_view_description {
    /// the mount point of the uenv that provides the view
    std::string mount;
    /// name of the uenv that provides the view
    std::string uenv;
    /// name of the view
    std::string name;
};

/// A reference to a view of a layer of an image: the alias of the layer, and
/// the name of the view in that layer. The stored form is "alias:view".
struct layer_view_ref {
    uenv::name alias;
    uenv::name view;
    auto operator<=>(const layer_view_ref&) const = default;
};

/// The name of a view of an image. The views of a stored image have no uenv.
/// A runtime merge keeps the image views of each uenv of the list: uenv is
/// the name in the session of the uenv that gave the view.
struct image_view_name {
    std::optional<uenv::name> uenv;
    uenv::name name;
    auto operator<=>(const image_view_name&) const = default;
};

/// A view that the user names, in --view or UENV_VIEW: "[prefix:]view". The
/// prefix is the name of a uenv of the session, for an image view, or the
/// alias of a layer, for a layer view.
struct view_request {
    std::optional<uenv::name> prefix;
    uenv::name name;
    auto operator<=>(const view_request&) const = default;
};

inline std::string format_as(const layer_view_ref& r) {
    return fmt::format("{}:{}", r.alias, r.view);
}

inline std::string format_as(const image_view_name& n) {
    return n.uenv ? fmt::format("{}:{}", *n.uenv, n.name) : n.name.string();
}

inline std::string format_as(const view_request& v) {
    return v.prefix ? fmt::format("{}:{}", *v.prefix, v.name) : v.name.string();
}

/// The placeholder for the root of a layer, in the values of a layer view.
/// The mount point of a relocatable layer is not known when it is built:
/// replace_root puts the mount point of the layer in its place.
inline constexpr std::string_view uenv_root_placeholder = "@uenv-root@";

/// A view of a layer: a description, and the patch to apply. The values of
/// the patch can contain uenv_root_placeholder.
struct layer_view {
    std::string description;
    envvars::patch env;
};

/// A view of an image: the layer views in include, and then env, are applied
/// in order. env holds concrete paths: it has no placeholder.
struct image_view {
    std::string description;
    std::vector<layer_view_ref> include;
    envvars::patch env;
};

/// The patch p with each uenv_root_placeholder in a value replaced by mount:
/// an exact replacement of the text. It does not change ${@NAME@}, which is
/// read from the environment when the patch is applied.
envvars::patch replace_root(const envvars::patch& p, const mount_point& mount);

// To be removed: layer_view replaces it. It goes in step 1.6 of the plan for
// the composable uenv, when the reader of a v1 env.json makes layer views.
struct concrete_view {
    /// the name of the view
    std::string name;
    /// the string description of the view: loaded from env.json meta data
    std::string description;
    /// the environment variable updates to be applied when the view is loaded:
    /// loaded from env.json meta data
    envvars::patch environment;
};

} // namespace uenv

#include <fmt/core.h>
template <> class fmt::formatter<uenv::view_description> {
  public:
    // parse format specification and store it:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    // format a value using stored specification:
    template <typename FmtContext>
    constexpr auto format(uenv::view_description const& d,
                          FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "(name={}, uenv={})", d.name,
                              (d.uenv ? *d.uenv : "none"));
    }
};
