// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/layer.h>
#include <uenv/layer_rules.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>

namespace {

using kind_t = uenv::rule_break::kind_t;

uenv::name n(const char* text) {
    return uenv::name::parse(text).value();
}

uenv::mount_point mp(const char* text) {
    return uenv::mount_point::parse(text).value();
}

struct layer_spec {
    const char* name;
    const char* mount;
    bool relocatable = false;
    bool overlay = false;
    // the digest of the layer manifest: none for a squashfs file
    std::optional<char> digest = {};
    std::optional<std::string> file = {};
    std::vector<const char*> views = {};
};

uenv::layer make_layer(const layer_spec& s) {
    std::map<uenv::name, uenv::layer_view> views;
    for (auto v : s.views) {
        views[n(v)] = {};
    }
    auto cfg = uenv::layer_config::make({.name = n(s.name)}, mp(s.mount),
                                        s.relocatable, s.overlay, views, {})
                   .value();
    uenv::storage store{.size = 1, .file = s.file};
    std::optional<oci::descriptor> manifest;
    if (s.digest) {
        const auto d =
            oci::digest::parse("sha256:" + std::string(64, *s.digest)).value();
        store.digest = d;
        manifest = oci::descriptor{.media_type = "m", .digest = d, .size = 1};
    }
    return uenv::layer::make(cfg, store, manifest).value();
}

// a layer at its build mount point, with its name as its alias
uenv::named_layer at_home(const layer_spec& s) {
    return {.alias = n(s.name), .mount = mp(s.mount), .layer = make_layer(s)};
}

uenv::named_layer at(const char* alias, const char* mount,
                     const layer_spec& s) {
    return {.alias = n(alias), .mount = mp(mount), .layer = make_layer(s)};
}

const layer_spec prgenv{.name = "prgenv-gnu",
                        .mount = "/user-environment",
                        .digest = 'a',
                        .views = {"default", "modules"}};
const layer_spec pyenv{.name = "pyenv",
                       .mount = "/user-environment",
                       .overlay = true,
                       .digest = 'b',
                       .views = {"pyenv"}};
const layer_spec mlenv{.name = "mlenv",
                       .mount = "/user-environment",
                       .overlay = true,
                       .digest = 'c'};
const layer_spec tools{.name = "tools",
                       .mount = "/user-environment/tools",
                       .relocatable = true,
                       .digest = 'd',
                       .views = {"tools"}};

std::vector<uenv::named_layer> sorted(std::vector<uenv::named_layer> layers) {
    uenv::sort_layers(layers);
    return layers;
}

std::vector<std::string> aliases(const std::vector<uenv::named_layer>& v) {
    std::vector<std::string> out;
    for (auto& l : v) {
        out.push_back(l.alias.string());
    }
    return out;
}

} // namespace

TEST_CASE("sort_layers sorts by mount point, and keeps each stack in order",
          "[layer_rules]") {
    using v = std::vector<std::string>;
    // a parent comes before the mount points inside it
    REQUIRE(aliases(sorted({at_home(tools), at_home(prgenv)})) ==
            v{"prgenv-gnu", "tools"});
    // a stack keeps its order: the bottom first
    REQUIRE(aliases(sorted({at_home(tools), at_home(prgenv), at_home(pyenv),
                            at_home(mlenv)})) ==
            v{"prgenv-gnu", "pyenv", "mlenv", "tools"});
    REQUIRE(aliases(sorted({at_home(mlenv), at_home(tools), at_home(pyenv),
                            at_home(prgenv)})) ==
            v{"mlenv", "pyenv", "prgenv-gnu", "tools"});
    // the byte order of the text: '-' is before '/'
    REQUIRE(aliases(sorted({at("x", "/a/b", tools), at("y", "/a-b", tools)})) ==
            v{"y", "x"});
}

TEST_CASE("check_layers accepts layers that obey the rules", "[layer_rules]") {
    // a stack, a layer inside it, and an overlay layer on an overlay layer
    REQUIRE(uenv::check_layers(sorted({at_home(prgenv), at_home(pyenv),
                                       at_home(mlenv), at_home(tools)}))
                .empty());
    // a relocatable layer moves
    REQUIRE(uenv::check_layers({at("tools", "/opt/tools", tools)}).empty());
    // one layer at two mount points, with two aliases: not a stack
    REQUIRE(uenv::check_layers(sorted({at("t1", "/opt/t1", tools),
                                       at("t2", "/opt/t2", tools)}))
                .empty());
    // no layers
    REQUIRE(uenv::check_layers({}).empty());
}

TEST_CASE("check_layers: two layers with the same alias", "[layer_rules]") {
    auto b = uenv::check_layers(
        sorted({at("x", "/opt/a", tools), at("x", "/opt/b", tools)}));
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::hard);
    REQUIRE(b[0].error == "two layers have the same alias 'x'");
}

TEST_CASE("check_layers: a layer that is not relocatable moves",
          "[layer_rules]") {
    auto b = uenv::check_layers({at("prgenv-gnu", "/opt/gnu", prgenv)});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::move);
    REQUIRE(b[0].error == "the layer 'prgenv-gnu' is not relocatable: it can "
                          "only be mounted at /user-environment, not /opt/gnu");
    REQUIRE(b[0].hint == "use --force to mount it there");
    REQUIRE(b[0].warning ==
            "the layer 'prgenv-gnu' is not relocatable: --force mounts it at "
            "/opt/gnu, and its views can have wrong paths");
}

TEST_CASE("check_layers: an overlay layer alone", "[layer_rules]") {
    auto b = uenv::check_layers({at_home(pyenv)});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::overlay);
    REQUIRE(b[0].error == "the layer 'pyenv' is an overlay layer: it needs a "
                          "base below it at /user-environment");
    REQUIRE(b[0].hint == "give the base first in the list, or use "
                         "--ignore-overlay to inspect the layer alone");
    REQUIRE(b[0].warning == "the layer 'pyenv' is an overlay layer: "
                            "--ignore-overlay mounts it alone at "
                            "/user-environment");
}

TEST_CASE("check_layers: an overlay layer at the bottom of a stack",
          "[layer_rules]") {
    auto b = uenv::check_layers(sorted({at_home(pyenv), at_home(mlenv)}));
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::overlay);
    REQUIRE(b[0].error == "the layer 'pyenv' is an overlay layer: it must go "
                          "on top of a different layer at /user-environment, "
                          "not at the bottom");
    REQUIRE(b[0].warning == "the layer 'pyenv' is an overlay layer: "
                            "--ignore-overlay mounts it at the bottom of "
                            "/user-environment");
}

TEST_CASE("check_layers: a layer on top that is not an overlay layer",
          "[layer_rules]") {
    const layer_spec other{
        .name = "other", .mount = "/user-environment", .digest = 'e'};
    auto b = uenv::check_layers(sorted({at_home(prgenv), at_home(other)}));
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::overlay);
    REQUIRE(b[0].error ==
            "the layers 'prgenv-gnu' and 'other' have the same mount point "
            "/user-environment, but 'other' is not an overlay layer: only an "
            "overlay layer can go on top of a different layer");
    REQUIRE(b[0].warning == "the layer 'other' is not an overlay layer: "
                            "--ignore-overlay mounts it on top of 'prgenv-gnu' "
                            "at /user-environment");
}

TEST_CASE("check_layers: the same layer two times in a stack",
          "[layer_rules]") {
    // the same layer manifest
    {
        auto b = uenv::check_layers(
            sorted({at_home(prgenv), at("py1", "/user-environment", pyenv),
                    at("py2", "/user-environment", pyenv)}));
        REQUIRE(b.size() == 1u);
        REQUIRE(b[0].kind == kind_t::hard);
        REQUIRE(b[0].error ==
                "the layers 'py1' and 'py2' are the same layer: one layer can "
                "be in the overlay stack at /user-environment only one time");
    }
    // the same squashfs file, with no manifest
    {
        const layer_spec base{.name = "base", .mount = "/ue", .file = "/b.sq"};
        const layer_spec top{
            .name = "top", .mount = "/ue", .overlay = true, .file = "/t.sq"};
        REQUIRE(uenv::check_layers(sorted({at_home(base), at("t1", "/ue", top),
                                           at("t2", "/ue", top)}))
                    .size() == 1u);
        // different files
        const layer_spec top2{
            .name = "top2", .mount = "/ue", .overlay = true, .file = "/t2.sq"};
        REQUIRE(uenv::check_layers(
                    sorted({at_home(base), at_home(top), at_home(top2)}))
                    .empty());
    }
}

TEST_CASE("check_layers reports each break", "[layer_rules]") {
    // an overlay layer alone, and a layer that is not relocatable away from
    // its build mount point, with the same alias
    auto b = uenv::check_layers(
        sorted({at("x", "/opt/gnu", prgenv), at("x", "/opt/py", pyenv)}));
    REQUIRE(b.size() == 4u);
    REQUIRE(b[0].kind == kind_t::move);
    REQUIRE(b[1].kind == kind_t::hard);
    REQUIRE(b[2].kind == kind_t::move);
    REQUIRE(b[3].kind == kind_t::overlay);
}

TEST_CASE("check_views: the includes and the default views", "[layer_rules]") {
    const auto layers = sorted({at_home(prgenv), at_home(tools)});
    auto view = [](std::vector<std::pair<const char*, const char*>> inc) {
        uenv::image_view v;
        for (auto [alias, name] : inc) {
            v.include.push_back({n(alias), n(name)});
        }
        return v;
    };

    std::map<uenv::name, uenv::image_view> views{
        {n("dev"), view({{"prgenv-gnu", "default"}, {"tools", "tools"}})},
        {n("plain"), {}}};
    REQUIRE(uenv::check_views(layers, views, {n("dev")}).empty());
    REQUIRE(uenv::check_views(layers, views, {}).empty());

    // an alias that is not in the image
    views[n("bad")] = view({{"pyenv", "pyenv"}});
    auto b = uenv::check_views(layers, views, {});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::hard);
    REQUIRE(b[0].error == "the image view 'bad' includes 'pyenv:pyenv', but "
                          "there is no layer with the alias 'pyenv'");

    // a view that the layer does not have
    views[n("bad")] = view({{"tools", "dev"}});
    b = uenv::check_views(layers, views, {});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].error == "the image view 'bad' includes 'tools:dev', but the "
                          "layer 'tools' has no view 'dev'");

    // a default view that is not a view
    views.erase(n("bad"));
    b = uenv::check_views(layers, views, {n("dev"), n("missing")});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].kind == kind_t::hard);
    REQUIRE(b[0].error ==
            "the default view 'missing' is not a view of the image");
}

TEST_CASE("check_views: the views of a session", "[layer_rules]") {
    const auto layers = sorted({at_home(prgenv), at_home(tools)});
    uenv::image_view dev;
    dev.include.push_back({n("tools"), n("tools")});
    std::map<uenv::image_view_name, uenv::image_view> views{
        {{n("app"), n("dev")}, dev}};

    REQUIRE(uenv::check_views(layers, views, {{n("app"), n("dev")}}).empty());

    auto b = uenv::check_views(layers, views, {{{}, n("dev")}});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].error == "the default view 'dev' is not a view of the image");

    views[{n("app"), n("bad")}] = {.include = {{n("tools"), n("x")}}};
    b = uenv::check_views(layers, views, {});
    REQUIRE(b.size() == 1u);
    REQUIRE(b[0].error == "the image view 'app:bad' includes 'tools:x', but "
                          "the layer 'tools' has no view 'x'");
}
