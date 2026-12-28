// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// Layers and images for the tests of the model: layer_rules, image, session
// and concretise. prgenv-gnu is a base at /user-environment, pyenv, mlenv and
// gdb are overlay layers on it, and tools is a relocatable layer inside it.

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/layer_rules.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/envvars.h>

namespace fixtures {

inline uenv::name n(const char* text) {
    return uenv::name::parse(text).value();
}

inline uenv::mount_point mp(const char* text) {
    return uenv::mount_point::parse(text).value();
}

inline oci::digest digest(char c) {
    return oci::digest::parse("sha256:" + std::string(64, c)).value();
}

// a layer view that prepends `path` to PATH
inline uenv::layer_view path_view(const std::string& path) {
    envvars::patch p;
    p.update_prefix_path("PATH", {envvars::update_kind::prepend, {path}});
    return {.description = "", .env = p};
}

struct layer_spec {
    const char* name;
    const char* mount;
    bool relocatable = false;
    bool overlay = false;
    // the digest of the layer manifest: none for a squashfs file
    std::optional<char> digest = {};
    // the squashfs file: "/images/<name>.squashfs" if none is given
    std::optional<std::string> file = {};
    // false: the layer has no local file (it is not pulled)
    bool pulled = true;
    // each view prepends "@uenv-root@/<view>/bin" to PATH
    std::vector<const char*> views = {};
    std::optional<const char*> default_view = {};
    std::map<uenv::name, std::string> meta = {};
    const char* description = "";
};

inline uenv::layer make_layer(const layer_spec& s) {
    std::map<uenv::name, uenv::layer_view> views;
    for (auto v : s.views) {
        views[n(v)] = path_view(std::string("@uenv-root@/") + v + "/bin");
    }
    std::optional<uenv::name> default_view;
    if (s.default_view) {
        default_view = n(*s.default_view);
    }
    auto cfg =
        uenv::layer_config::make({.name = n(s.name),
                                  .version = n("1.0"),
                                  .release = n("v1"),
                                  .meta = s.meta},
                                 s.description, mp(s.mount), s.relocatable,
                                 s.overlay, views, default_view)
            .value();
    uenv::storage store{.size = 1};
    if (s.pulled) {
        store.file =
            s.file.value_or(std::string("/images/") + s.name + ".squashfs");
    }
    std::optional<oci::descriptor> manifest;
    if (s.digest) {
        store.digest = digest(*s.digest);
        manifest = oci::descriptor{
            .media_type = "m", .digest = digest(*s.digest), .size = 1};
    }
    return uenv::layer::make(cfg, store, manifest).value();
}

// a layer at its build mount point, with its name as its alias
inline uenv::named_layer at_home(const layer_spec& s) {
    return {.alias = n(s.name), .mount = mp(s.mount), .layer = make_layer(s)};
}

inline uenv::named_layer at(const char* alias, const char* mount,
                            const layer_spec& s) {
    return {.alias = n(alias), .mount = mp(mount), .layer = make_layer(s)};
}

inline std::vector<uenv::named_layer>
sorted(std::vector<uenv::named_layer> layers) {
    return uenv::checked_layers::make(std::move(layers)).take();
}

inline std::vector<std::string>
aliases(const std::vector<uenv::named_layer>& v) {
    std::vector<std::string> out;
    for (auto& l : v) {
        out.push_back(l.alias.string());
    }
    return out;
}

// the layers of the examples
inline const layer_spec prgenv{.name = "prgenv-gnu",
                               .mount = "/user-environment",
                               .digest = 'a',
                               .views = {"prgenv", "modules"},
                               .default_view = "prgenv"};
inline const layer_spec pyenv{.name = "pyenv",
                              .mount = "/user-environment",
                              .overlay = true,
                              .digest = 'b',
                              .views = {"pyenv"}};
inline const layer_spec mlenv{.name = "mlenv",
                              .mount = "/user-environment",
                              .overlay = true,
                              .digest = 'c'};
inline const layer_spec tools{.name = "tools",
                              .mount = "/user-environment/tools",
                              .relocatable = true,
                              .digest = 'd',
                              .views = {"tools"},
                              .default_view = "tools",
                              .meta = {{n("uarch"), "zen2"}}};

inline const layer_spec gdb{.name = "gdb",
                            .mount = "/user-environment",
                            .overlay = true,
                            .digest = 'e',
                            .views = {"gdb"},
                            .default_view = "gdb"};

// an image view that includes the layer views in inc, as (alias, view)
inline uenv::image_view
view_of(std::vector<std::pair<const char*, const char*>> inc) {
    uenv::image_view v;
    for (auto [alias, name] : inc) {
        v.include.push_back({n(alias), n(name)});
    }
    return v;
}

// an image with the layers, at their build mount points, and the views
inline uenv::composed_image
make_image(const char* name, std::vector<layer_spec> layers,
           std::map<uenv::name, uenv::image_view> views = {},
           std::optional<const char*> default_view = {}) {
    std::vector<uenv::named_layer> nl;
    for (const auto& l : layers) {
        nl.push_back(at_home(l));
    }
    std::optional<uenv::name> d;
    if (default_view) {
        d = n(*default_view);
    }
    return uenv::make_composed_image(
               std::nullopt,
               {.name = n(name), .version = n("1.0"), .release = n("v1")}, "",
               std::move(nl), std::move(views), d)
        .value();
}

// an image of a base and a tool: a view of both, and a view of the base
inline uenv::composed_image my_env() {
    return make_image(
        "my-env", {prgenv, tools},
        {{n("dev"), view_of({{"prgenv-gnu", "prgenv"}, {"tools", "tools"}})},
         {n("modules"), view_of({{"prgenv-gnu", "modules"}})}},
        "dev");
}

// two images that each put an overlay layer on prgenv-gnu: in one session,
// they share the base
inline uenv::composed_image py_env() {
    return make_image(
        "py-env", {prgenv, pyenv},
        {{n("py"), view_of({{"prgenv-gnu", "prgenv"}, {"pyenv", "pyenv"}})}},
        "py");
}
inline uenv::composed_image dbg_env() {
    return make_image("dbg-env", {prgenv, gdb},
                      {{n("dbg"), view_of({{"gdb", "gdb"}})}}, "dbg");
}

} // namespace fixtures
