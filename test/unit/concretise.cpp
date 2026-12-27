// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/concretise.h>
#include <uenv/session.h>
#include <uenv/view.h>
#include <util/envvars.h>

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

uenv::session start(std::vector<uenv::resolved_uenv> items) {
    return uenv::check(uenv::merge(std::move(items)).value(), {}).value();
}

uenv::view_request req(const char* text) {
    const std::string t = text;
    const auto colon = t.find(':');
    if (colon == std::string::npos) {
        return {.name = n(text)};
    }
    return {.item = n(t.substr(0, colon).c_str()),
            .name = n(t.substr(colon + 1).c_str())};
}

// each patch, as the PATH that it prepends, or "-" for a patch with no PATH
// (the env of an image view, in the fixtures)
strings patches(const uenv::concrete_image& c) {
    strings out;
    for (const auto& p : c.patches) {
        auto it = p.prefix_paths().find("PATH");
        out.push_back(it == p.prefix_paths().end()
                          ? "-"
                          : it->second.updates().front().values.front());
    }
    return out;
}

strings views(const uenv::concrete_image& c) {
    strings out;
    for (const auto& v : c.views) {
        out.push_back(fmt::format("{}", v));
    }
    return out;
}

uenv::concrete_image load(const uenv::session& s,
                          std::vector<const char*> names,
                          bool use_default_views = true) {
    std::vector<uenv::view_request> v;
    for (auto name : names) {
        v.push_back(req(name));
    }
    auto c = uenv::concretise(s, v, use_default_views);
    REQUIRE(c);
    return std::move(*c);
}

std::string concretise_error(const uenv::session& s,
                             std::vector<const char*> names) {
    std::vector<uenv::view_request> v;
    for (auto name : names) {
        v.push_back(req(name));
    }
    auto c = uenv::concretise(s, v, true);
    REQUIRE_FALSE(c);
    return c.error();
}

} // namespace

TEST_CASE("concretise: the mount list", "[concretise]") {
    const auto c = load(start({item_of(my_env())}), {}, false);
    REQUIRE(c.mounts.size() == 2u);
    REQUIRE(c.mounts[0].first == "/images/prgenv-gnu.squashfs");
    REQUIRE(c.mounts[0].second == mp("/user-environment"));
    REQUIRE(c.mounts[1].first == "/images/tools.squashfs");
    REQUIRE(c.mounts[1].second == mp("/user-environment/tools"));
    REQUIRE(c.patches.empty());
    REQUIRE(c.views.empty());
}

TEST_CASE("concretise: an overlay stack is mounted from the bottom",
          "[concretise]") {
    const auto c =
        load(start({item_of(py_env()), item_of(dbg_env())}), {}, false);
    REQUIRE(c.mounts.size() == 3u);
    REQUIRE(c.mounts[0].first == "/images/prgenv-gnu.squashfs");
    REQUIRE(c.mounts[1].first == "/images/pyenv.squashfs");
    REQUIRE(c.mounts[2].first == "/images/gdb.squashfs");
}

TEST_CASE("concretise: a layer that is not pulled", "[concretise]") {
    layer_spec remote = tools;
    remote.pulled = false;
    auto c = uenv::concretise(start({item_of(make_layer(remote))}), {}, true);
    REQUIRE_FALSE(c);
    REQUIRE(c.error() == "the layer 'tools' has no local file system image: "
                         "pull the image first");
}

TEST_CASE("concretise: the default view of one item", "[concretise]") {
    const auto s = start({item_of(my_env())});
    // dev includes prgenv-gnu:prgenv and tools:tools, then its own env
    const auto c = load(s, {});
    REQUIRE(views(c) == strings{"dev"});
    REQUIRE(patches(c) == strings{"/user-environment/prgenv/bin",
                                  "/user-environment/tools/tools/bin", "-"});
    // --no-default-view
    REQUIRE(load(s, {}, false).patches.empty());
}

TEST_CASE("concretise: a named view replaces the default view of its item",
          "[concretise]") {
    const auto s = start({item_of(my_env())});
    const auto c = load(s, {"modules"});
    REQUIRE(views(c) == strings{"modules"});
    REQUIRE(patches(c) == strings{"/user-environment/modules/bin", "-"});
    // a layer view, as alias:view
    const auto l = load(s, {"tools:tools"});
    REQUIRE(views(l) == strings{"tools:tools"});
    REQUIRE(patches(l) == strings{"/user-environment/tools/tools/bin"});
}

TEST_CASE("concretise: the views are loaded in the order of the request",
          "[concretise]") {
    const auto s = start({item_of(my_env())});
    const auto c = load(s, {"tools:tools", "modules"});
    REQUIRE(views(c) == strings{"tools:tools", "modules"});
    REQUIRE(patches(c) == strings{"/user-environment/tools/tools/bin",
                                  "/user-environment/modules/bin", "-"});
}

TEST_CASE("concretise: @uenv-root@ is the mount point in the session",
          "[concretise]") {
    // a relocatable layer, moved
    const auto s =
        start({item_of(make_layer(tools), std::nullopt, "/opt/tools")});
    const auto c = load(s, {});
    REQUIRE(views(c) == strings{"tools:tools"});
    REQUIRE(patches(c) == strings{"/opt/tools/tools/bin", "-"});
    REQUIRE(c.mounts[0].second == mp("/opt/tools"));
}

TEST_CASE("concretise: the default view of an item does not depend on the "
          "other items",
          "[concretise]") {
    const auto s = start(
        {item_of(my_env()), item_of(make_layer(tools), "t", "/opt/tools")});
    // the default views of my-env and t, in the order of the list
    REQUIRE(views(load(s, {})) == strings{"my-env:dev", "t:tools"});
    // a view of my-env: then the default view of t
    const auto c = load(s, {"my-env:modules"});
    REQUIRE(views(c) == strings{"my-env:modules", "t:tools"});
    REQUIRE(patches(c) == strings{"/user-environment/modules/bin", "-",
                                  "/opt/tools/tools/bin", "-"});
    // a layer view of my-env is a view of my-env
    REQUIRE(views(load(s, {"prgenv-gnu:modules"})) ==
            strings{"prgenv-gnu:modules", "t:tools"});
}

TEST_CASE("concretise: a view name with no item", "[concretise]") {
    const auto s = start(
        {item_of(my_env()), item_of(make_layer(tools), "t", "/opt/tools")});
    // the one item that has the view: the name in the session is recorded
    REQUIRE(views(load(s, {"modules"})) ==
            strings{"my-env:modules", "t:tools"});
    // more than one item has it
    const auto both = start({item_of(my_env()), item_of(my_env(), "b")});
    REQUIRE(concretise_error(both, {"dev"}) ==
            "more than one item has the view 'dev': give one of b:dev, "
            "my-env:dev");
}

TEST_CASE("concretise: a shared layer belongs to the first item",
          "[concretise]") {
    const auto s = start({item_of(py_env()), item_of(dbg_env())});
    // prgenv-gnu:modules is a view of py-env, the first item that has the
    // layer: so the default view of py-env is not loaded
    REQUIRE(views(load(s, {"prgenv-gnu:modules"})) ==
            strings{"prgenv-gnu:modules", "dbg-env:dbg"});
}

TEST_CASE("concretise: a name that is not a view", "[concretise]") {
    const auto s = start({item_of(make_layer(tools))});
    REQUIRE(concretise_error(s, {"nope"}) ==
            "'nope' is not a view of the session. The views are: tools, "
            "tools:tools");
    REQUIRE_FALSE(uenv::concretise(s, {req("x:tools")}, true));
}
