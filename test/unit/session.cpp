// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/image.h>
#include <uenv/session.h>
#include <uenv/view.h>

#include "model_fixtures.h"

using namespace fixtures;
using strings = std::vector<std::string>;

namespace {

uenv::resolved_uenv item_of(uenv::image_or_layer x,
                            std::optional<const char*> alias = {},
                            std::optional<const char*> mount = {}) {
    uenv::resolved_uenv it{.source = std::move(x)};
    if (alias) {
        it.alias = n(*alias);
    }
    if (mount) {
        it.mount = mp(*mount);
    }
    return it;
}

uenv::session start(std::vector<uenv::resolved_uenv> items,
                    const uenv::rule_set& rules = {}) {
    auto m = uenv::merge(std::move(items));
    REQUIRE(m);
    auto s = uenv::check(std::move(*m), rules);
    REQUIRE(s);
    return std::move(*s);
}

std::string start_error(std::vector<uenv::resolved_uenv> items,
                        const uenv::rule_set& rules = {}) {
    auto m = uenv::merge(std::move(items));
    REQUIRE(m);
    auto s = uenv::check(std::move(*m), rules);
    REQUIRE_FALSE(s);
    return s.error();
}

std::string merge_error(std::vector<uenv::resolved_uenv> items) {
    auto m = uenv::merge(std::move(items));
    REQUIRE_FALSE(m);
    return m.error();
}

strings view_names(const uenv::session& s) {
    strings out;
    for (auto& [name, _] : s.views()) {
        out.push_back(fmt::format("{}", name));
    }
    return out;
}

strings default_names(const uenv::session& s) {
    strings out;
    for (auto& v : s.default_views()) {
        out.push_back(fmt::format("{}", v));
    }
    return out;
}

strings includes(const uenv::session& s, std::optional<const char*> item,
                 const char* view) {
    std::optional<uenv::name> i;
    if (item) {
        i = n(*item);
    }
    strings out;
    for (auto& inc : s.views().at({i, n(view)}).include) {
        out.push_back(fmt::format("{}", inc));
    }
    return out;
}

strings item_layers(const uenv::session& s, std::size_t i) {
    strings out;
    for (auto& a : s.session_items().at(i).layers) {
        out.push_back(a.string());
    }
    return out;
}

} // namespace

TEST_CASE("merge: a list with no items", "[session]") {
    REQUIRE(merge_error({}) == "no image to start");
}

TEST_CASE("merge: one item keeps the names of the item", "[session]") {
    const auto s = start({item_of(my_env())});
    REQUIRE(aliases(s.layers()) == strings{"prgenv-gnu", "tools"});
    REQUIRE(view_names(s) == strings{"dev", "modules"});
    REQUIRE(default_names(s) == strings{"dev"});
    REQUIRE(includes(s, {}, "dev") ==
            strings{"prgenv-gnu:prgenv", "tools:tools"});
    REQUIRE(s.warnings().empty());

    REQUIRE(s.session_items().size() == 1u);
    REQUIRE(s.session_items()[0].name == n("my-env"));
    REQUIRE(item_layers(s, 0) == strings{"prgenv-gnu", "tools"});
}

TEST_CASE("merge: one layer keeps the names of the layer", "[session]") {
    const auto s = start({item_of(make_layer(tools))});
    REQUIRE(aliases(s.layers()) == strings{"tools"});
    REQUIRE(s.layers()[0].mount == mp("/user-environment/tools"));
    REQUIRE(view_names(s) == strings{"tools"});
    REQUIRE(includes(s, {}, "tools") == strings{"tools:tools"});
    REQUIRE(default_names(s) == strings{"tools"});
    REQUIRE(item_layers(s, 0) == strings{"tools"});
}

TEST_CASE("merge: one item with an alias or a mount point gets item names",
          "[session]") {
    // the one layer of the item takes the name of the item
    {
        const auto s = start({item_of(make_layer(tools), "t")});
        REQUIRE(aliases(s.layers()) == strings{"t"});
        REQUIRE(view_names(s) == strings{"t:tools"});
        REQUIRE(includes(s, "t", "tools") == strings{"t:tools"});
        REQUIRE(default_names(s) == strings{"t:tools"});
        REQUIRE(s.session_items()[0].name == n("t"));
        REQUIRE(item_layers(s, 0) == strings{"t"});
    }
    // a relocatable layer at a different mount point
    {
        const auto s =
            start({item_of(make_layer(tools), std::nullopt, "/opt/tools")});
        REQUIRE(s.layers()[0].mount == mp("/opt/tools"));
        REQUIRE(view_names(s) == strings{"tools:tools"});
        REQUIRE(s.warnings().empty());
    }
}

TEST_CASE("merge: two images", "[session]") {
    // my-app has prgenv-gnu and app, linaro-forge has one layer
    const layer_spec app{.name = "app",
                         .mount = "/user-environment/app",
                         .digest = 'f',
                         .views = {"app"},
                         .default_view = "app"};
    const layer_spec forge{.name = "linaro-forge",
                           .mount = "/user-tools",
                           .digest = '1',
                           .views = {"forge"},
                           .default_view = "forge"};
    const auto my_app = make_image(
        "my-app", {prgenv, app},
        {{n("app"), view_of({{"prgenv-gnu", "prgenv"}, {"app", "app"}})}},
        "app");
    const auto s = start(
        {item_of(my_app),
         item_of(make_image(
             "linaro-forge", {forge},
             {{n("forge"), view_of({{"linaro-forge", "forge"}})}}, "forge"))});

    REQUIRE(aliases(s.layers()) ==
            strings{"prgenv-gnu", "app", "linaro-forge"});
    // the views have the name of their item
    REQUIRE(view_names(s) == strings{"linaro-forge:forge", "my-app:app"});
    // the default view of each item, in the order of the list
    REQUIRE(default_names(s) == strings{"my-app:app", "linaro-forge:forge"});
    REQUIRE(includes(s, "my-app", "app") ==
            strings{"prgenv-gnu:prgenv", "app:app"});
    REQUIRE(includes(s, "linaro-forge", "forge") ==
            strings{"linaro-forge:forge"});

    REQUIRE(s.session_items().size() == 2u);
    REQUIRE(s.session_items()[0].name == n("my-app"));
    REQUIRE(item_layers(s, 0) == strings{"prgenv-gnu", "app"});
    REQUIRE(s.session_items()[1].name == n("linaro-forge"));
    REQUIRE(item_layers(s, 1) == strings{"linaro-forge"});
}

TEST_CASE("merge: two items with the same name need an alias", "[session]") {
    REQUIRE(merge_error({item_of(my_env()), item_of(my_env())}) ==
            "two items of the list have the name 'my-env': give one of them an "
            "alias, for example x=my-env/1.0:v1");
    // an alias gives each item a name: the layers are the same layers at the
    // same mount points, so they are mounted one time
    const auto s = start({item_of(my_env()), item_of(my_env(), "b")});
    REQUIRE(aliases(s.layers()) == strings{"prgenv-gnu", "tools"});
    REQUIRE(view_names(s) ==
            strings{"b:dev", "b:modules", "my-env:dev", "my-env:modules"});
    REQUIRE(item_layers(s, 1) == strings{"prgenv-gnu", "tools"});
}

TEST_CASE("merge: a layer in more than one item is mounted one time",
          "[session]") {
    // py-env and dbg-env share prgenv-gnu: one stack, prgenv-gnu at the bottom
    const auto s = start({item_of(py_env()), item_of(dbg_env())});
    REQUIRE(aliases(s.layers()) == strings{"prgenv-gnu", "pyenv", "gdb"});
    // the shared layer is a layer of each item
    REQUIRE(item_layers(s, 0) == strings{"prgenv-gnu", "pyenv"});
    REQUIRE(item_layers(s, 1) == strings{"prgenv-gnu", "gdb"});
    REQUIRE(s.warnings().empty());
}

TEST_CASE("merge: the order of the list sets the order of a stack",
          "[session]") {
    REQUIRE(aliases(start({item_of(py_env()), item_of(dbg_env())}).layers()) ==
            strings{"prgenv-gnu", "pyenv", "gdb"});
    REQUIRE(aliases(start({item_of(dbg_env()), item_of(py_env())}).layers()) ==
            strings{"prgenv-gnu", "gdb", "pyenv"});
}

TEST_CASE("merge: a clash of layer aliases renames the later layer",
          "[session]") {
    // two different layers with the alias tools, in two images
    const layer_spec tools2{.name = "tools",
                            .mount = "/user-tools",
                            .relocatable = true,
                            .digest = '2',
                            .views = {"tools"},
                            .default_view = "tools"};
    const auto t1 = make_image("t1", {tools},
                               {{n("tools"), view_of({{"tools", "tools"}})}});
    const auto t2 = make_image("t2", {tools2},
                               {{n("tools"), view_of({{"tools", "tools"}})}});
    // with one layer, the item gives the layer its name: no clash
    {
        const auto s = start({item_of(t1), item_of(t2)});
        REQUIRE(aliases(s.layers()) == strings{"t1", "t2"});
        REQUIRE(s.warnings().empty());
    }
    // with more than one layer, the layers keep their aliases
    const auto i1 = make_image("i1", {prgenv, tools},
                               {{n("tools"), view_of({{"tools", "tools"}})}});
    const layer_spec base2{
        .name = "base", .mount = "/user-tools", .digest = '3'};
    const layer_spec tools3{.name = "tools",
                            .mount = "/user-tools/tools",
                            .relocatable = true,
                            .digest = '4',
                            .views = {"tools"}};
    const auto i2 = make_image("i2", {base2, tools3},
                               {{n("tools"), view_of({{"tools", "tools"}})}});
    const auto s = start({item_of(i1), item_of(i2)});
    REQUIRE(aliases(s.layers()) ==
            strings{"prgenv-gnu", "tools", "base", "i2.tools"});
    REQUIRE(s.warnings() ==
            strings{"the layer 'tools' of i2 has the alias of a layer of an "
                    "earlier item: it is renamed 'i2.tools'"});
    // the include of each view of i2 names the renamed layer
    REQUIRE(includes(s, "i1", "tools") == strings{"tools:tools"});
    REQUIRE(includes(s, "i2", "tools") == strings{"i2.tools:tools"});
    REQUIRE(item_layers(s, 1) == strings{"base", "i2.tools"});
}

TEST_CASE("merge: only a layer can move", "[session]") {
    REQUIRE(merge_error({item_of(my_env(), std::nullopt, "/opt")}) ==
            "the image my-env/1.0:v1 can not be mounted at /opt: only a layer "
            "can be mounted at a different mount point. Give the layer, with "
            "the layer marker '+', instead.");
    // an image with one layer, at the mount point that it has
    const auto t = make_image("t", {tools});
    REQUIRE(uenv::merge({item_of(t, std::nullopt, "/user-environment/tools")}));
    REQUIRE_FALSE(uenv::merge({item_of(t, std::nullopt, "/opt/tools")}));
}

TEST_CASE("check: the layers of a session are sorted", "[session]") {
    // tools is inside the mount point of prgenv-gnu: it is mounted after it
    const auto s =
        start({item_of(make_layer(tools)), item_of(make_layer(prgenv))});
    REQUIRE(aliases(s.layers()) == strings{"prgenv-gnu", "tools"});
}

TEST_CASE("check: an overlay layer alone", "[session]") {
    const auto item = item_of(make_layer(pyenv));
    REQUIRE(
        start_error({item}) ==
        "the layer 'pyenv' is an overlay layer: it needs a base below it at "
        "/user-environment; give the base first in the list, or use "
        "--ignore-overlay to inspect the layer alone");

    // --ignore-overlay: a warning
    const auto s = start({item}, {.ignore_overlay = true});
    REQUIRE(aliases(s.layers()) == strings{"pyenv"});
    REQUIRE(s.warnings() ==
            strings{"the layer 'pyenv' is an overlay layer: --ignore-overlay "
                    "mounts it alone at /user-environment"});
    // --force does not relax it
    REQUIRE_FALSE(uenv::check(*uenv::merge({item}), {.force = true}));
}

TEST_CASE("check: an overlay layer on its base", "[session]") {
    // the base first: a valid stack
    const auto s =
        start({item_of(make_layer(prgenv)), item_of(make_layer(pyenv))});
    REQUIRE(aliases(s.layers()) == strings{"prgenv-gnu", "pyenv"});
    REQUIRE(s.warnings().empty());
    // the base on top
    REQUIRE_FALSE(uenv::check(
        *uenv::merge({item_of(make_layer(pyenv)), item_of(make_layer(prgenv))}),
        {}));
}

TEST_CASE("check: --force moves a layer that is not relocatable", "[session]") {
    const auto item = item_of(make_layer(prgenv), std::nullopt, "/opt/gnu");
    REQUIRE(
        start_error({item}) ==
        "the layer 'prgenv-gnu' is not relocatable: it can only be mounted "
        "at /user-environment, not /opt/gnu; use --force to mount it there");
    const auto s = start({item}, {.force = true});
    REQUIRE(s.layers()[0].mount == mp("/opt/gnu"));
    REQUIRE(s.warnings() ==
            strings{"the layer 'prgenv-gnu' is not relocatable: --force mounts "
                    "it at /opt/gnu, and its views can have wrong paths"});
    // --ignore-overlay does not relax it
    REQUIRE_FALSE(uenv::check(*uenv::merge({item}), {.ignore_overlay = true}));
}

TEST_CASE("check: the same squashfs file two times in a stack is not relaxed",
          "[session]") {
    // a squashfs file has no digest, so the merge does not mount it one time
    const layer_spec base{.name = "base", .mount = "/ue", .file = "/b.sq"};
    const layer_spec top{
        .name = "top", .mount = "/ue", .overlay = true, .file = "/t.sq"};
    const std::vector<uenv::resolved_uenv> items{
        item_of(make_layer(base)), item_of(make_layer(top), "t1"),
        item_of(make_layer(top), "t2")};
    const auto error =
        "the layers 't1' and 't2' are the same layer: one layer can be in the "
        "overlay stack at /ue only one time";
    REQUIRE(start_error(items) == error);
    REQUIRE(start_error(items, {.ignore_overlay = true, .force = true}) ==
            error);
}

TEST_CASE("check: the warnings of the merge are in the session", "[session]") {
    // the rename of the merge, and an overlay rule that the rule set relaxes
    const layer_spec base2{
        .name = "base", .mount = "/user-tools", .digest = '3'};
    const layer_spec tools3{.name = "tools",
                            .mount = "/user-tools/tools",
                            .relocatable = true,
                            .digest = '4'};
    const auto i1 = make_image("i1", {prgenv, tools});
    const auto i2 = make_image("i2", {base2, tools3});
    // an overlay layer with no base below it
    const layer_spec lone{
        .name = "lone", .mount = "/lone", .overlay = true, .digest = '5'};
    const auto s = start({item_of(i1), item_of(i2), item_of(make_layer(lone))},
                         {.ignore_overlay = true});
    REQUIRE(s.warnings().size() == 2u);
    REQUIRE(s.warnings()[0].starts_with("the layer 'tools' of i2"));
    REQUIRE(s.warnings()[1].starts_with("the layer 'lone'"));
}

TEST_CASE("check: no layers", "[session]") {
    REQUIRE_FALSE(uenv::check(uenv::merged_items{}, {}));
}
