// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <uenv/image.h>
#include <uenv/image_write.h>
#include <uenv/layer.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sqlite.h>

#include "model_fixtures.h"
#include "store_fixtures.h"

using fixtures::mp;
using fixtures::n;
using fixtures::put_layer;
using fixtures::write;
using uenv::store;
namespace fs = std::filesystem;

namespace {

// a layer config with the view "tools"
uenv::layer_config tools_config() {
    return uenv::layer_config::make(
               {.name = n("tools"),
                .version = n("1.0"),
                .release = n("v1"),
                .meta = {{n("uarch"), "zen2"}}},
               "the tools", mp("/opt/tools"), false, false,
               {{n("tools"), fixtures::path_view("/opt/tools/bin")}},
               n("tools"))
        .value();
}

std::vector<std::string> files_in(const fs::path& dir) {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(dir)) {
        out.push_back(e.path().filename().string());
    }
    return out;
}

} // namespace

TEST_CASE("image_write: add a squashfs file as a layer", "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    write(dir / "tools.squashfs", "tools fs");

    std::uint64_t copied = 0;
    auto d = uenv::add_squashfs(s, dir / "tools.squashfs", tools_config(), {},
                                true, [&](std::uint64_t n) { copied = n; });
    REQUIRE(d);
    REQUIRE(copied == 8u);

    // the record of a layer on its own, with the digest of its layer manifest
    auto layers = s.records().standalone_layers({}).value();
    REQUIRE(layers.size() == 1u);
    REQUIRE(layers[0].layer.digest == *d);
    REQUIRE(layers[0].layer.label.name == n("tools"));
    REQUIRE(layers[0].layer.squashfs_size == 8u);
    REQUIRE(s.records().images({}).value().empty());

    // the file is a blob of the store
    REQUIRE(util::read_file(s.blob_path(layers[0].layer.squashfs)).value() ==
            "tools fs");
    auto loaded = s.load(*d);
    REQUIRE(loaded);
    REQUIRE(loaded->object.is_layer());
    REQUIRE(loaded->object.as_layer().views.contains(n("tools")));

    // the same file again: the same layer, and one record
    auto again =
        uenv::add_squashfs(s, dir / "tools.squashfs", tools_config(), {}, true);
    REQUIRE(again == d);
    REQUIRE(s.records().standalone_layers({}).value().size() == 1u);
}

TEST_CASE("image_write: add a squashfs file as an image", "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    write(dir / "tools.squashfs", "tools fs");

    auto d = uenv::add_squashfs(s, dir / "tools.squashfs", tools_config(),
                                {{n("system"), "daint"}}, false);
    REQUIRE(d);

    // the record of an image, with the digest of its index and the meta of
    // the layer and of the image
    auto images = s.records().images({}).value();
    REQUIRE(images.size() == 1u);
    const auto& r = images[0];
    REQUIRE(r.digest == *d);
    REQUIRE(r.label.name == n("tools"));
    REQUIRE(r.label.meta.at(n("system")) == "daint");
    REQUIRE(r.label.meta.at(n("uarch")) == "zen2");
    REQUIRE(r.layers.size() == 1u);
    REQUIRE(r.layers[0].alias == n("tools"));
    REQUIRE(r.layers[0].mount == mp("/opt/tools"));
    // the layer is not recorded on its own
    REQUIRE(s.records().standalone_layers({}).value().empty());

    // the image view of the layer view, and the empty blob
    auto loaded = s.load(*d);
    REQUIRE(loaded);
    REQUIRE(loaded->object.as_image().views().size() == 1u);
    REQUIRE(s.has_blob(oci::empty_config_descriptor().digest));
}

TEST_CASE("image_write: a layer config that can not be stored",
          "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    write(dir / "tools.squashfs", "tools fs");

    const auto cfg =
        uenv::layer_config::make({.name = n("tools")}, "", mp("/opt/tools"),
                                 false, false, {}, std::nullopt)
            .value();
    for (bool as_layer : {true, false}) {
        auto d =
            uenv::add_squashfs(s, dir / "tools.squashfs", cfg, {}, as_layer);
        REQUIRE_FALSE(d);
        REQUIRE(d.error() ==
                "a layer needs a name, a version and a release, for example "
                "prgenv-gnu/24.11:v1");
    }
    // the file is not copied
    REQUIRE(files_in(dir / "repo" / "v2" / "blobs" / "sha256").empty());
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());
}

TEST_CASE("image_write: a file that can not be read", "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    REQUIRE_FALSE(uenv::add_squashfs(s, dir / "missing.squashfs",
                                     tools_config(), {}, false));
    REQUIRE(s.records().images({}).value().empty());
    REQUIRE(files_in(dir / "repo" / "v2" / "blobs" / "sha256").empty());
}

TEST_CASE("image_write: a store opened to read", "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    store::create(dir / "repo").value();
    auto s =
        store::open(dir / "repo", util::sqlite::open_mode::readonly).value();
    write(dir / "tools.squashfs", "tools fs");
    REQUIRE_FALSE(uenv::add_squashfs(s, dir / "tools.squashfs", tools_config(),
                                     {}, true));
}

TEST_CASE("image_write: write an image of layers in the store",
          "[image_write]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    const auto img =
        uenv::make_composed_image(std::nullopt,
                                  {.name = n("my-env"),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}},
                                  "",
                                  {{n("base"), mp("/user-environment"), base},
                                   {n("tools"), mp("/opt/tools"), tools}},
                                  {}, std::nullopt)
            .value();

    SECTION("an image") {
        auto d = uenv::write_image(s, img);
        REQUIRE(d);
        auto images = s.records().images({}).value();
        REQUIRE(images.size() == 1u);
        REQUIRE(images[0].digest == *d);
        REQUIRE(images[0].layers.size() == 2u);
        // the same image again: one record
        REQUIRE(uenv::write_image(s, img) == d);
        REQUIRE(s.records().images({}).value().size() == 1u);
        // an image that was read is not made again
        auto read = s.load(*d).value();
        REQUIRE_FALSE(uenv::write_image(s, read.object.as_image()));
    }
    SECTION("a layer that is not in the store") {
        fs::remove(s.blob_path(*base.store.digest));
        auto d = uenv::write_image(s, img);
        REQUIRE_FALSE(d);
        REQUIRE(d.error().starts_with(
            fmt::format("the blob {} of ", *base.store.digest)));
        REQUIRE(s.records().images({}).value().empty());
    }
}
