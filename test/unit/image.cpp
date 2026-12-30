// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>

#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/view.h>

#include "model_fixtures.h"

using namespace fixtures;

namespace {

uenv::label_config my_env_label() {
    return {.name = n("my-env"),
            .version = n("1.0"),
            .release = n("v1"),
            .meta = {{n("uarch"), "zen2"}, {n("system"), "eiger"}}};
}

// the views of the image my-env
std::map<uenv::name, uenv::image_view> my_env_views() {
    return {{n("dev"), view_of({{"prgenv-gnu", "prgenv"}, {"tools", "tools"}})},
            {n("modules"), view_of({{"prgenv-gnu", "modules"}})}};
}

} // namespace

TEST_CASE("make_composed_image: the image my-env", "[image]") {
    // the layers in any order: the image sorts them
    auto img = uenv::make_composed_image(
        digest('f'), my_env_label(), "compilers and my tools",
        {at_home(tools), at_home(prgenv)}, my_env_views(), n("dev"));
    REQUIRE(img);
    REQUIRE(img->digest() == digest('f'));
    REQUIRE(aliases(img->layers()) ==
            std::vector<std::string>{"prgenv-gnu", "tools"});
    REQUIRE(img->label() == my_env_label());
    REQUIRE(img->description() == "compilers and my tools");
    REQUIRE(img->views().size() == 2u);
    REQUIRE(img->default_view() == n("dev"));

    // not stored yet: no digest
    auto unstored = uenv::make_composed_image(std::nullopt, my_env_label(),
                                              "compilers and my tools",
                                              {at_home(prgenv)}, {}, {});
    REQUIRE(unstored);
    REQUIRE_FALSE(unstored->digest());
}

TEST_CASE("make_composed_image: an overlay stack keeps its order", "[image]") {
    auto img = uenv::make_composed_image(
        std::nullopt, my_env_label(), "compilers and my tools",
        {at_home(tools), at_home(prgenv), at_home(pyenv), at_home(mlenv)}, {},
        {});
    REQUIRE(img);
    REQUIRE(aliases(img->layers()) ==
            std::vector<std::string>{"prgenv-gnu", "pyenv", "mlenv", "tools"});
}

TEST_CASE("make_composed_image: each check of an image is an error",
          "[image]") {
    auto error = [](std::vector<uenv::named_layer> layers,
                    std::map<uenv::name, uenv::image_view> views = {},
                    std::optional<uenv::name> default_view = {}) {
        auto img = uenv::make_composed_image(
            std::nullopt, my_env_label(), "compilers and my tools",
            std::move(layers), std::move(views), std::move(default_view));
        REQUIRE_FALSE(img);
        return img.error();
    };

    REQUIRE(error({}) == "an image must have at least one layer");
    REQUIRE(error({at("x", "/a", tools), at("x", "/b", tools)}) ==
            "two layers have the same alias 'x'");
    // a break that a session can relax is an error in an image, with no hint
    REQUIRE(error({at("prgenv-gnu", "/opt/gnu", prgenv)}) ==
            "the layer 'prgenv-gnu' is not relocatable: it can only be mounted "
            "at /user-environment, not /opt/gnu");
    REQUIRE(error({at_home(pyenv)}) ==
            "the layer 'pyenv' is an overlay layer: it needs a base below it "
            "at /user-environment");
    REQUIRE(error({at_home(prgenv)}, my_env_views()) ==
            "the image view 'dev' includes 'tools:tools', but there is no "
            "layer with the alias 'tools'");
    REQUIRE(error({at_home(prgenv)}, {}, n("dev")) ==
            "the default view 'dev' is not a view of the image");
}

TEST_CASE("raise_layer: the raise of the layer tools", "[image]") {
    auto spec = tools;
    spec.description = "uv-based Python tools";
    const auto l = make_layer(spec);
    auto img = uenv::raise_layer(l);
    REQUIRE(img);
    REQUIRE_FALSE(img->digest());
    REQUIRE(img->label() == l.label);
    REQUIRE(img->description() == "uv-based Python tools");
    REQUIRE(img->layers().size() == 1u);
    REQUIRE(img->layers()[0].alias == n("tools"));
    REQUIRE(img->layers()[0].mount == mp("/user-environment/tools"));
    REQUIRE(img->layers()[0].layer.digest() == digest('d'));
    // an image view for each layer view
    REQUIRE(img->views().size() == 1u);
    const auto& v = img->views().at(n("tools"));
    REQUIRE(v.include ==
            std::vector<uenv::layer_view_ref>{{n("tools"), n("tools")}});
    REQUIRE(v.env.scalars().empty());
    REQUIRE(v.env.prefix_paths().empty());
    REQUIRE(img->default_view() == n("tools"));

    // a layer with no views and no default view
    auto bare = uenv::raise_layer(
        make_layer({.name = "bare", .mount = "/bare", .digest = 'e'}));
    REQUIRE(bare);
    REQUIRE(bare->views().empty());
    REQUIRE_FALSE(bare->default_view());
}

TEST_CASE("raise_layer: an overlay layer can not be raised", "[image]") {
    auto img = uenv::raise_layer(make_layer(pyenv));
    REQUIRE_FALSE(img);
    REQUIRE(img.error() == "the layer 'pyenv' is an overlay layer: it needs a "
                           "base below it at /user-environment");
}

TEST_CASE("promote: the raise, with more meta", "[image]") {
    auto spec = tools;
    spec.description = "uv-based Python tools";
    const auto l = make_layer(spec);
    auto img =
        uenv::promote(l, {{n("system"), "daint"}, {n("uarch"), "gh200"}});
    REQUIRE(img);
    REQUIRE_FALSE(img->digest());
    // a new key is added, and a key of the layer gets the new value
    REQUIRE(img->label().meta ==
            std::map<uenv::name, std::string>{{n("system"), "daint"},
                                              {n("uarch"), "gh200"}});
    REQUIRE(img->label().name == n("tools"));
    REQUIRE(img->description() == "uv-based Python tools");
    // the layers and the views are those of the raise
    auto raised = uenv::raise_layer(l);
    REQUIRE(aliases(img->layers()) == aliases(raised->layers()));
    REQUIRE(img->views().size() == raised->views().size());
    REQUIRE(img->default_view() == raised->default_view());
    // the layer is not changed
    REQUIRE(img->layers()[0].layer.label.meta == l.label.meta);

    REQUIRE_FALSE(uenv::promote(make_layer(pyenv), {}));
}

TEST_CASE("relabel: the image with new fields in its label", "[image]") {
    const auto img = my_env();
    auto r = uenv::relabel(
        img, {.release = n("v2"), .meta = {{n("system"), "santis"}}});
    REQUIRE(r);
    // a new image: no digest
    REQUIRE_FALSE(r->digest());
    REQUIRE(r->label().name == n("my-env"));
    REQUIRE(r->label().version == n("1.0"));
    REQUIRE(r->label().release == n("v2"));
    REQUIRE(r->label().meta ==
            std::map<uenv::name, std::string>{{n("system"), "santis"}});
    // the rest of the image is the same
    REQUIRE(aliases(r->layers()) == aliases(img.layers()));
    REQUIRE(r->views().size() == img.views().size());
    REQUIRE(r->default_view() == img.default_view());
    REQUIRE(r->description() == img.description());
    // no fields: the same label
    REQUIRE(uenv::relabel(img, {})->label() == img.label());

    // with_fields: a key of meta is replaced or added, never removed
    const uenv::label_config c{
        .name = n("a"),
        .version = n("1"),
        .release = n("v1"),
        .meta = {{n("system"), "daint"}, {n("uarch"), "gh200"}}};
    const auto w = uenv::with_fields(
        c, {.name = n("b"),
            .version = n("2"),
            .meta = {{n("system"), "eiger"}, {n("site"), "cscs"}}});
    REQUIRE(w.name == n("b"));
    REQUIRE(w.version == n("2"));
    REQUIRE(w.release == n("v1"));
    REQUIRE(w.meta == std::map<uenv::name, std::string>{{n("site"), "cscs"},
                                                        {n("system"), "eiger"},
                                                        {n("uarch"), "gh200"}});
    REQUIRE(uenv::label_fields{}.empty());
    REQUIRE_FALSE(uenv::label_fields{.release = n("v1")}.empty());
    REQUIRE_FALSE(uenv::label_fields{.meta = {{n("system"), "x"}}}.empty());
}

TEST_CASE("image_or_layer", "[image]") {
    const uenv::image_or_layer layer = make_layer(tools);
    const uenv::image_or_layer image =
        uenv::make_composed_image(
            digest('f'), my_env_label(), "compilers and my tools",
            {at_home(prgenv), at_home(tools)}, my_env_views(), n("dev"))
            .value();

    REQUIRE(layer.is_layer());
    REQUIRE_FALSE(image.is_layer());

    REQUIRE(layer.label().name == n("tools"));
    REQUIRE(image.label().name == n("my-env"));

    // a layer is at its build mount point, with its name as its alias
    const auto ll = layer.layers();
    REQUIRE(ll.size() == 1u);
    REQUIRE(ll[0].alias == n("tools"));
    REQUIRE(ll[0].mount == mp("/user-environment/tools"));
    REQUIRE(aliases(image.layers()) ==
            std::vector<std::string>{"prgenv-gnu", "tools"});

    // the views of an image are its image views
    REQUIRE(image.views().size() == 2u);
    REQUIRE(image.views().at(n("dev")).include.size() == 2u);
    REQUIRE(image.default_view() == n("dev"));
    // a layer gets an image view for each layer view, as in a raise
    REQUIRE(layer.views().size() == 1u);
    REQUIRE(layer.views().at(n("tools")).include ==
            std::vector<uenv::layer_view_ref>{{n("tools"), n("tools")}});
    REQUIRE(layer.default_view() == n("tools"));
    const uenv::image_or_layer bare = make_layer(mlenv);
    REQUIRE(bare.views().empty());
    REQUIRE_FALSE(bare.default_view());

    // a copy is a value of its own
    auto copy = image;
    REQUIRE(copy.label() == image.label());
    copy = layer;
    REQUIRE(copy.is_layer());
    REQUIRE_FALSE(image.is_layer());
}

TEST_CASE("image_or_layer: one image view for each layer view", "[image]") {
    const uenv::image_or_layer l = make_layer(prgenv);
    const auto views = l.views();
    REQUIRE(views.size() == 2u);
    REQUIRE(views.at(n("prgenv")).include ==
            std::vector<uenv::layer_view_ref>{{n("prgenv-gnu"), n("prgenv")}});
    REQUIRE(views.at(n("modules")).include ==
            std::vector<uenv::layer_view_ref>{{n("prgenv-gnu"), n("modules")}});
}
