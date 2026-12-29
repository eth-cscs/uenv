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
