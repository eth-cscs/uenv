// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <uenv/layer.h>
#include <uenv/squashfs_layer.h>
#include <util/fs.h>

#include "model_fixtures.h"

namespace fs = std::filesystem;

using fixtures::mp;
using fixtures::n;

namespace {

// the images that the test setup makes, or nothing
std::optional<fs::path> apptool() {
    auto exe = util::exe_path();
    if (!exe) {
        return std::nullopt;
    }
    auto p = exe->parent_path() / "data/sqfs/apptool";
    if (!fs::is_regular_file(p / "standalone/app43.squashfs")) {
        return std::nullopt;
    }
    return p;
}

std::vector<std::string> view_names(const uenv::layer& l) {
    std::vector<std::string> out;
    for (const auto& [k, v] : l.views) {
        out.push_back(k.string());
    }
    return out;
}

} // namespace

TEST_CASE("squashfs_layer: meta/env.json", "[squashfs_layer]") {
    auto data = apptool();
    if (!data) {
        SKIP("the squashfs images of the tests are not there");
    }
    const auto dir = util::make_temp_dir().value();

    SECTION("in the squashfs file") {
        const auto sqfs = *data / "standalone/app43.squashfs";
        auto l = uenv::layer_from_squashfs(sqfs, std::nullopt);
        REQUIRE(l);
        REQUIRE(l->label.name == n("app"));
        REQUIRE_FALSE(l->label.version);
        REQUIRE_FALSE(l->label.release);
        REQUIRE(l->description == "A simple app uenv for testing");
        REQUIRE(l->mount == mp("/user-environment"));
        REQUIRE(view_names(*l) ==
                std::vector<std::string>{"app", "modules", "spack"});
        REQUIRE_FALSE(l->relocatable);
        REQUIRE_FALSE(l->overlay);
        // not hashed, and not stored
        REQUIRE_FALSE(l->digest());
        REQUIRE_FALSE(l->manifest);
        REQUIRE_FALSE(l->store.digest);
        REQUIRE(l->store.file == sqfs);
        REQUIRE(l->store.size == fs::file_size(sqfs));
    }
    SECTION("next to the squashfs file, which comes first") {
        fs::copy_file(*data / "standalone/app43.squashfs",
                      dir / "store.squashfs");
        fs::copy(*data / "tool/meta", dir / "meta",
                 fs::copy_options::recursive);
        auto l =
            uenv::layer_from_squashfs(dir / "store.squashfs", std::nullopt);
        REQUIRE(l);
        REQUIRE(l->label.name == n("tool"));
        REQUIRE(l->mount == mp("/user-tools"));
        const auto info = uenv::find_meta_path(dir / "store.squashfs");
        REQUIRE(info.path == dir / "meta");
        REQUIRE(info.env == dir / "meta" / "env.json");
    }
    SECTION("the mount point of the user") {
        auto l = uenv::layer_from_squashfs(*data / "standalone/app43.squashfs",
                                           mp("/opt/app"));
        REQUIRE(l);
        REQUIRE(l->mount == mp("/opt/app"));
        REQUIRE(view_names(*l).size() == 3u);
    }
    SECTION("meta/env.json that can not be read") {
        fs::copy_file(*data / "standalone/app43.squashfs",
                      dir / "app.squashfs");
        fs::create_directory(dir / "meta");
        std::ofstream(dir / "meta" / "env.json") << "{ not json";
        auto l = uenv::layer_from_squashfs(dir / "app.squashfs", std::nullopt);
        REQUIRE_FALSE(l);
        REQUIRE(l.error().starts_with("no mount point provided for"));
        l = uenv::layer_from_squashfs(dir / "app.squashfs", mp("/ue"));
        REQUIRE(l);
        REQUIRE(l->label.name == n("app"));
        REQUIRE(l->views.empty());
    }
    SECTION("meta/env.json that is not a layer config") {
        fs::copy_file(*data / "standalone/app43.squashfs",
                      dir / "app.squashfs");
        fs::create_directory(dir / "meta");
        std::ofstream(dir / "meta" / "env.json")
            << R"({"name": "app", "mount": "relative/path", "views": {}})";
        auto l = uenv::layer_from_squashfs(dir / "app.squashfs", mp("/ue"));
        REQUIRE_FALSE(l);
        REQUIRE(l.error().starts_with(fmt::format(
            "{}: meta/env.json: ", (dir / "app.squashfs").string())));
    }
}

TEST_CASE("squashfs_layer: a file with no meta data", "[squashfs_layer]") {
    const auto dir = util::make_temp_dir().value();
    // not a squashfs image: unsquashfs finds no meta/env.json in it
    std::ofstream(dir / "my-image.squashfs") << "data";

    auto l = uenv::layer_from_squashfs(dir / "my-image.squashfs", std::nullopt);
    REQUIRE_FALSE(l);
    REQUIRE(l.error() ==
            fmt::format("no mount point provided for {0}: give one, for "
                        "example {0}:/user-environment",
                        (dir / "my-image.squashfs").string()));

    l = uenv::layer_from_squashfs(dir / "my-image.squashfs", mp("/ue"));
    REQUIRE(l);
    REQUIRE(l->label.name == n("my-image"));
    REQUIRE(l->mount == mp("/ue"));
    REQUIRE(l->views.empty());
    REQUIRE_FALSE(l->default_view);
    REQUIRE(l->store.size == 4u);

    // a file name that is not a name
    std::ofstream(dir / "+bad.squashfs") << "data";
    l = uenv::layer_from_squashfs(dir / "+bad.squashfs", mp("/ue"));
    REQUIRE(l);
    REQUIRE(l->label.name == n("anonymous"));
}

TEST_CASE("squashfs_layer: not a file", "[squashfs_layer]") {
    const auto dir = util::make_temp_dir().value();
    auto l = uenv::layer_from_squashfs(dir / "missing.squashfs", mp("/ue"));
    REQUIRE_FALSE(l);
    REQUIRE(l.error().starts_with(fmt::format(
        "the uenv image {} ", (dir / "missing.squashfs").string())));
    l = uenv::layer_from_squashfs(dir, mp("/ue"));
    REQUIRE_FALSE(l);
}
