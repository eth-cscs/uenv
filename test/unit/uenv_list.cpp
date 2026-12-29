// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <oci/digest.h>
#include <uenv/lookup.h>
#include <uenv/session.h>
#include <uenv/store.h>
#include <uenv/uenv_list.h>
#include <util/fs.h>

#include "model_fixtures.h"
#include "store_fixtures.h"

namespace fs = std::filesystem;

using fixtures::mp;
using fixtures::n;
using fixtures::put_image;
using fixtures::put_layer;
using fixtures::write;
using uenv::label_query;
using uenv::opened_store;
using uenv::store;
using uenv::uenv_request;

namespace {

std::vector<uenv_request> parse(const std::string& text,
                                std::optional<std::string> system = {}) {
    return uenv::parse_uenv_list(text, {}, system).value();
}

const label_query& query_of(const uenv_request& r) {
    return std::get<label_query>(r.what);
}

// a repository with the image my-env/2.0:v1@daint of the layers base and
// tools, and tools/1.0:v1 on its own
struct repo {
    fs::path dir = util::make_temp_dir().value();
    std::vector<opened_store> stores;
    std::optional<oci::digest> image;
    std::optional<oci::digest> tools;

    repo() {
        auto s = store::create(dir / "repo").value();
        auto base = put_layer(s, dir, "base", "/user-environment", "base");
        auto t = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
        image = put_image(s, "my-env",
                          {{n("base"), mp("/user-environment"), base},
                           {n("tools"), mp("/opt/tools"), t}});
        tools = *t.digest();
        REQUIRE(s.add({}, *image));
        REQUIRE(s.add({}, *tools));
        stores.push_back(
            {.repo = {.name = "repo", .path = dir / "repo"},
             .s = store::open(dir / "repo", util::sqlite::open_mode::readonly)
                      .value()});
    }
};

} // namespace

TEST_CASE("uenv_list: parse", "[uenv_list]") {
    SECTION("labels") {
        auto r = parse("env=my-env/2.0:v1:/ue,+tools/1.0@daint", "eiger");
        REQUIRE(r.size() == 2u);
        REQUIRE(r[0].text == "env=my-env/2.0:v1");
        REQUIRE(r[0].alias == n("env"));
        REQUIRE(r[0].mount == mp("/ue"));
        REQUIRE_FALSE(query_of(r[0]).layer);
        REQUIRE(query_of(r[0]).query.name == n("my-env"));
        REQUIRE(query_of(r[0]).query.release == n("v1"));
        // the default system
        REQUIRE(query_of(r[0]).query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "eiger"}});
        REQUIRE(r[1].text == "+tools/1.0@daint");
        REQUIRE_FALSE(r[1].alias);
        REQUIRE_FALSE(r[1].mount);
        REQUIRE(query_of(r[1]).layer);
        REQUIRE(query_of(r[1]).query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "daint"}});
    }
    SECTION("an id") {
        const auto hex = std::string{fixtures::digest('a').hex()};
        auto r = parse(hex.substr(0, 16));
        REQUIRE(query_of(r[0]).by_id);
    }
    SECTION("a file, with an absolute path") {
        auto r = parse("app=./images/../app.squashfs:/ue");
        REQUIRE(r[0].text == "app=./images/../app.squashfs");
        REQUIRE(std::get<fs::path>(r[0].what) ==
                fs::current_path() / "app.squashfs");
        REQUIRE(r[0].mount == mp("/ue"));
    }
    SECTION("errors") {
        auto error = [](const std::string& text) {
            auto r = uenv::parse_uenv_list(text, {}, std::nullopt);
            REQUIRE_FALSE(r);
            return r.error();
        };
        REQUIRE(error("").starts_with("invalid list of uenv '': "));
        // the parser of the list refuses a relative mount point
        REQUIRE(error("my-env/1.0:v1:relative")
                    .starts_with(
                        "invalid list of uenv 'my-env/1.0:v1:relative': "));
        REQUIRE(error("+./app.squashfs") ==
                "invalid uenv '+./app.squashfs': the layer marker is for a "
                "label, not a file");
    }
}

TEST_CASE("uenv_list: resolve", "[uenv_list]") {
    repo r;

    SECTION("an image and a layer") {
        auto u = uenv::resolve_uenvs(
            r.stores, parse("env=my-env,+tools/1.0:/opt/other", "daint"));
        REQUIRE(u);
        REQUIRE(u->size() == 2u);
        const auto& image = (*u)[0];
        REQUIRE(image.alias == n("env"));
        REQUIRE_FALSE(image.mount);
        REQUIRE_FALSE(image.source.is_layer());
        REQUIRE(image.source.as_image().digest() == r.image);
        REQUIRE(image.source.as_image().layers().size() == 2u);
        REQUIRE(image.repo ==
                fmt::format("repo:{}", (r.dir / "repo").string()));
        const auto& layer = (*u)[1];
        REQUIRE_FALSE(layer.alias);
        REQUIRE(layer.mount == mp("/opt/other"));
        REQUIRE(layer.source.is_layer());
        REQUIRE(layer.source.as_layer().digest() == r.tools);
        // the store file of the layer is its blob
        REQUIRE(layer.source.as_layer().store.file ==
                r.stores[0]
                    .s.blob_file(*layer.source.as_layer().store.digest)
                    .value());
    }
    SECTION("the input of a session") {
        auto u = uenv::resolve_uenvs(r.stores, parse("my-env"));
        REQUIRE(u);
        auto s = uenv::make_session(std::move(*u), {});
        REQUIRE(s);
        REQUIRE(s->layers().size() == 2u);
    }
    SECTION("the first error stops the list") {
        auto u = uenv::resolve_uenvs(r.stores, parse("my-env,other,+my-env"));
        REQUIRE_FALSE(u);
        REQUIRE(u.error() == "no image matches 'other'");
    }
}

TEST_CASE("uenv_list: resolve one uenv", "[uenv_list]") {
    repo r;
    auto one = [](const std::string& text) { return parse(text).front(); };

    SECTION("an image") {
        auto u = uenv::resolve_uenv(r.stores, one("env=my-env:/ue"));
        REQUIRE(u);
        REQUIRE(u->alias == n("env"));
        REQUIRE(u->mount == mp("/ue"));
        REQUIRE(u->source.as_image().digest() == r.image);
    }
    SECTION("a squashfs file") {
        write(r.dir / "app.squashfs", "not a squashfs image");
        auto u = uenv::resolve_uenv(
            r.stores,
            one(fmt::format("app={}:/ue", (r.dir / "app.squashfs").string())));
        REQUIRE(u);
        REQUIRE(u->alias == n("app"));
        // the mount point of the user is in the layer
        REQUIRE_FALSE(u->mount);
        REQUIRE(u->source.as_layer().mount == mp("/ue"));
        REQUIRE(u->source.as_layer().store.file == r.dir / "app.squashfs");
        REQUIRE_FALSE(u->source.as_layer().digest());
        REQUIRE_FALSE(u->repo);
    }
    SECTION("a label that is not found") {
        auto u = uenv::resolve_uenv(r.stores, one("other"));
        REQUIRE_FALSE(u);
        REQUIRE(u.error() == "no image matches 'other'");
        u = uenv::resolve_uenv(r.stores, one("+my-env"));
        REQUIRE_FALSE(u);
        REQUIRE(u.error() == "no layer matches '+my-env'");
    }
    SECTION("an object that can not be loaded") {
        fs::remove(r.stores[0].s.blob_file(*r.image).value());
        auto u = uenv::resolve_uenv(r.stores, one("my-env"));
        REQUIRE_FALSE(u);
        REQUIRE(u.error().starts_with(fmt::format(
            "unable to load 'my-env' from {}: ", (r.dir / "repo").string())));
    }
}
