// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/envvars.h>

namespace {

uenv::name n(const char* text) {
    return uenv::name::parse(text).value();
}

uenv::mount_point mp(const char* text) {
    return uenv::mount_point::parse(text).value();
}

oci::digest digest_of(char c) {
    return oci::digest::parse("sha256:" + std::string(64, c)).value();
}

oci::descriptor manifest_of(char c) {
    return oci::descriptor{.media_type = std::string(oci::media_type_manifest),
                           .digest = digest_of(c),
                           .size = 1234};
}

// tools: a relocatable layer, with one view
uenv::label_config tools_label() {
    return {.name = n("tools"),
            .version = n("1.0"),
            .release = n("v1"),
            .meta = {{n("uarch"), "zen2"}}};
}

std::map<uenv::name, uenv::layer_view> tools_views() {
    envvars::patch p;
    p.update_prefix_path("PATH",
                         {envvars::update_kind::prepend, {"@uenv-root@/bin"}});
    return {{n("tools"), uenv::layer_view{.description = "", .env = p}}};
}

uenv::layer_config tools_layer_config() {
    return uenv::layer_config::make(tools_label(), "uv-based Python tools",
                                    mp("/user-environment/tools"), true, false,
                                    tools_views(), n("tools"))
        .value();
}

} // namespace

TEST_CASE("the text of a config", "[layer]") {
    REQUIRE(fmt::format("{}", tools_label()) == "tools/1.0:v1");
    // a squashfs file that a user starts directly has no version or release
    REQUIRE(fmt::format("{}", uenv::label_config{.name = n("store")}) ==
            "store");
    REQUIRE(fmt::format("{}", uenv::label_config{.name = n("a"),
                                                 .version = n("1")}) == "a");
    REQUIRE(fmt::format("{}", uenv::label_config{.name = n("a"),
                                                 .release = n("v1")}) == "a");
}

TEST_CASE("a layer config has its default view", "[layer]") {
    const auto cfg = tools_layer_config();
    REQUIRE(cfg.label == tools_label());
    REQUIRE(cfg.description == "uv-based Python tools");
    REQUIRE(cfg.mount == mp("/user-environment/tools"));
    REQUIRE(cfg.relocatable);
    REQUIRE_FALSE(cfg.overlay);
    REQUIRE(cfg.views.size() == 1u);
    REQUIRE(cfg.default_view == n("tools"));

    // no default view
    REQUIRE(uenv::layer_config::make(tools_label(), "", mp("/tools"), false,
                                     false, tools_views(), std::nullopt));
    // no views, and no default view
    REQUIRE(uenv::layer_config::make(tools_label(), "", mp("/tools"), false,
                                     false, {}, std::nullopt));

    // a default view that is not one of the views
    auto bad = uenv::layer_config::make(tools_label(), "", mp("/tools"), false,
                                        false, tools_views(), n("dev"));
    REQUIRE_FALSE(bad);
    REQUIRE(bad.error() == "the default view 'dev' of the layer tools/1.0:v1 "
                           "is not one of its views");
    REQUIRE_FALSE(uenv::layer_config::make(tools_label(), "", mp("/tools"),
                                           false, false, {}, n("tools")));
}

TEST_CASE("a layer has the fields of its config", "[layer]") {
    const uenv::storage store{.kind = uenv::storage::kind_t::squashfs,
                              .size = 4096,
                              .digest = digest_of('b'),
                              .file = "/repo/images/b/store.squashfs"};
    const auto l =
        uenv::layer::make(tools_layer_config(), store, manifest_of('a'));
    REQUIRE(l);

    REQUIRE(l->label == tools_label());
    REQUIRE(l->description == "uv-based Python tools");
    REQUIRE(l->mount == mp("/user-environment/tools"));
    REQUIRE(l->relocatable);
    REQUIRE_FALSE(l->overlay);
    REQUIRE(l->views.size() == 1u);
    REQUIRE(l->views.contains(n("tools")));
    REQUIRE(l->default_view == n("tools"));

    REQUIRE(l->store.size == 4096u);
    REQUIRE(l->store.digest == digest_of('b'));
    REQUIRE(l->store.file == "/repo/images/b/store.squashfs");

    // the identity of the layer is the digest of its manifest, not of its file
    // system image
    REQUIRE(l->manifest == manifest_of('a'));
    REQUIRE(l->digest() == digest_of('a'));
}

TEST_CASE("a layer has a manifest if and only if its image has a digest",
          "[layer]") {
    const uenv::storage hashed{.size = 1, .digest = digest_of('b')};
    const uenv::storage file{.size = 1, .file = "/scratch/tools.squashfs"};

    REQUIRE(uenv::layer::make(tools_layer_config(), hashed, manifest_of('a')));

    // a squashfs file that a user starts directly: no manifest, no identity
    auto direct = uenv::layer::make(tools_layer_config(), file);
    REQUIRE(direct);
    REQUIRE_FALSE(direct->manifest);
    REQUIRE_FALSE(direct->digest());

    const std::string error =
        "the layer tools/1.0:v1 must have a layer manifest if and only if its "
        "file system image has a digest";
    auto no_manifest = uenv::layer::make(tools_layer_config(), hashed);
    REQUIRE_FALSE(no_manifest);
    REQUIRE(no_manifest.error() == error);
    auto no_digest =
        uenv::layer::make(tools_layer_config(), file, manifest_of('a'));
    REQUIRE_FALSE(no_digest);
    REQUIRE(no_digest.error() == error);
}
