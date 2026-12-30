// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <string>

#include <catch2/catch_all.hpp>

#include <uenv/meta.h>
#include <uenv/v1_meta.h>
#include <uenv/view.h>
#include <util/envvars.h>

#include "model_fixtures.h"

using fixtures::mp;
using fixtures::n;

namespace {

uenv::v1::meta app_meta() {
    envvars::patch env;
    env.update_scalar("APP", "/user-environment/app");
    return {.name = "app",
            .description = "the app",
            .mount = "/user-environment",
            .views = {{"app", {"app", "the main view", env}},
                      {"modules", {"modules", "", {}}}},
            .default_view = "app"};
}

} // namespace

TEST_CASE("v1_meta: a layer config", "[v1_meta]") {
    auto c = uenv::v1::make_layer_config(app_meta());
    REQUIRE(c);
    REQUIRE(c->label == uenv::label_config{.name = n("app")});
    REQUIRE(c->description == "the app");
    REQUIRE(c->mount == mp("/user-environment"));
    REQUIRE_FALSE(c->relocatable);
    REQUIRE_FALSE(c->overlay);
    REQUIRE(c->views.size() == 2u);
    REQUIRE(c->views.at(n("app")).description == "the main view");
    REQUIRE(c->views.at(n("app")).env.scalars().at("APP").value ==
            "/user-environment/app");
    REQUIRE(c->default_view == n("app"));

    // a description that is null in env.json
    auto m = app_meta();
    m.description = std::nullopt;
    REQUIRE(uenv::v1::make_layer_config(m)->description.empty());

    // the flags of env.json
    m = app_meta();
    m.relocatable = true;
    REQUIRE(uenv::v1::make_layer_config(m)->relocatable);
    REQUIRE_FALSE(uenv::v1::make_layer_config(m)->overlay);
    m = app_meta();
    m.overlay = true;
    REQUIRE(uenv::v1::make_layer_config(m)->overlay);
    REQUIRE_FALSE(uenv::v1::make_layer_config(m)->relocatable);
}

TEST_CASE("v1_meta: a field that is not valid", "[v1_meta]") {
    auto error = [](auto change) {
        auto m = app_meta();
        change(m);
        auto c = uenv::v1::make_layer_config(m);
        REQUIRE_FALSE(c);
        return c.error();
    };
    CHECK(error([](uenv::v1::meta& m) {
              m.name = "my app";
          }).starts_with("meta/env.json: the name "));
    CHECK(error([](uenv::v1::meta& m) {
              m.mount = "user-environment";
          }).starts_with("meta/env.json: "));
    CHECK(error([](uenv::v1::meta& m) {
              m.views["bad view"] = {"bad view", "", {}};
          }).starts_with("meta/env.json: the view name "));
    CHECK(error([](uenv::v1::meta& m) {
              m.default_view = "bad view";
          }).starts_with("meta/env.json: the default view "));
    // the default view is not one of the views
    CHECK(error([](uenv::v1::meta& m) {
              m.default_view = "spack";
          }).starts_with("meta/env.json: "));
}

TEST_CASE("v1_meta: the label of the v1 database", "[v1_meta]") {
    using uenv::v1::v1_label;
    // the name of the database replaces the name of env.json, and the tag is
    // the release
    auto c = uenv::v1::make_layer_config(
        app_meta(),
        v1_label{.name = "prgenv", .version = "24.11", .tag = "v2"});
    REQUIRE(c);
    REQUIRE(c->label == uenv::label_config{.name = n("prgenv"),
                                           .version = n("24.11"),
                                           .release = n("v2")});
    REQUIRE(c->mount == mp("/user-environment"));
    REQUIRE(c->views.size() == 2u);

    auto error = [](v1_label l) {
        auto c = uenv::v1::make_layer_config(app_meta(), l);
        REQUIRE_FALSE(c);
        return c.error();
    };
    CHECK(error({.name = "my env", .version = "1", .tag = "v1"})
              .starts_with("the v1 database: the name "));
    CHECK(error({.name = "env", .version = "1 0", .tag = "v1"})
              .starts_with("the v1 database: the version "));
    CHECK(error({.name = "env", .version = "1", .tag = "v 1"})
              .starts_with("the v1 database: the tag "));
    // a field of env.json is still checked
    auto m = app_meta();
    m.mount = "relative";
    REQUIRE_FALSE(uenv::v1::make_layer_config(
        m, v1_label{.name = "env", .version = "1", .tag = "v1"}));
}
