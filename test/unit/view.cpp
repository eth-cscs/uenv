// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/name.h>
#include <uenv/view.h>

namespace {
uenv::name n(const char* text) {
    return uenv::name::parse(text).value();
}
} // namespace

TEST_CASE("the text of a view reference", "[view]") {
    REQUIRE(fmt::format("{}", uenv::layer_view_ref{n("gnu"), n("default")}) ==
            "gnu:default");

    REQUIRE(fmt::format("{}", uenv::image_view_name{{}, n("default")}) ==
            "default");
    REQUIRE(fmt::format("{}", uenv::image_view_name{n("app"), n("default")}) ==
            "app:default");

    REQUIRE(fmt::format("{}", uenv::view_request{{}, n("modules")}) ==
            "modules");
    REQUIRE(fmt::format("{}", uenv::view_request{n("app"), n("modules")}) ==
            "app:modules");
}

TEST_CASE("view references compare by their parts", "[view]") {
    using uenv::view_request;
    REQUIRE(view_request{{}, n("a")} == view_request{{}, n("a")});
    REQUIRE(view_request{{}, n("a")} != view_request{n("x"), n("a")});
    // no item comes before an item, then the order of the item and the name
    REQUIRE(view_request{{}, n("z")} < view_request{n("a"), n("a")});
    REQUIRE(view_request{n("a"), n("z")} < view_request{n("b"), n("a")});

    using uenv::layer_view_ref;
    REQUIRE(layer_view_ref{n("a"), n("z")} < layer_view_ref{n("b"), n("a")});
    REQUIRE(layer_view_ref{n("a"), n("a")} < layer_view_ref{n("a"), n("b")});
}
