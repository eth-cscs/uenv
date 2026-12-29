// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <sys/stat.h>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <oci/digest.h>
#include <uenv/lookup.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/record_db.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/sqlite.h>

#include "model_fixtures.h"

namespace fs = std::filesystem;

using fixtures::digest;
using fixtures::mp;
using fixtures::n;
using uenv::label_keys;
using uenv::label_query;
using uenv::opened_store;
using uenv::store;

namespace {

uenv::label_query query(const std::string& label, bool layer = false,
                        std::optional<std::string> system = std::nullopt,
                        const label_keys& keys = {}) {
    return uenv::query_of_label(layer, uenv::parse_uenv_label(label).value(),
                                keys, system)
        .value();
}

uenv::label_config label(const char* name, const char* version,
                         std::map<uenv::name, std::string> meta = {}) {
    return {.name = n(name),
            .version = n(version),
            .release = n("v1"),
            .meta = std::move(meta)};
}

uenv::layer_record layer(const char* name, char d, const char* mount) {
    return {.digest = digest(d),
            .label = label(name, "1.0", {{n("uarch"), "zen2"}}),
            .mount = mp(mount),
            .squashfs = digest(static_cast<char>(d + 1)),
            .squashfs_size = 1000};
}

const uenv::uenv_date added{2026, 12, 28, 10, 11, 12};

uenv::image_record image(char d, const char* name, const char* version,
                         const char* system,
                         std::vector<uenv::layer_record> layers) {
    uenv::image_record r{
        .digest = digest(d),
        .label = label(name, version,
                       {{n("system"), system}, {n("uarch"), "gh200"}}),
        .added = added,
        .size = 1000};
    for (auto& l : layers) {
        r.layers.push_back({l.label.name, l.mount, l});
    }
    return r;
}

void add(store& s, const uenv::image_record& r) {
    REQUIRE(s.records().add(r, {r.digest}));
}

void add(store& s, const uenv::layer_record& l) {
    REQUIRE(s.records().add(
        uenv::standalone_layer{.layer = l, .added = added, .size = 1000},
        {l.digest}));
}

// two repositories, in order of priority
struct two_repos {
    fs::path dir = util::make_temp_dir().value();
    std::vector<opened_store> stores;

    two_repos() {
        for (const auto* name : {"first", "second"}) {
            stores.push_back({.repo = {.name = name, .path = dir / name},
                              .s = store::create(dir / name).value()});
        }
    }
    store& first() {
        return stores[0].s;
    }
    store& second() {
        return stores[1].s;
    }
};

} // namespace

TEST_CASE("lookup: the query of a label", "[lookup]") {
    SECTION("each field") {
        auto q = query("prgenv-gnu/25.6:v1@daint%gh200");
        REQUIRE_FALSE(q.layer);
        REQUIRE(q.query.name == n("prgenv-gnu"));
        REQUIRE(q.query.version == n("25.6"));
        REQUIRE(q.query.release == n("v1"));
        REQUIRE(q.query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "daint"},
                                                  {n("uarch"), "gh200"}});
        REQUIRE_FALSE(q.query.id);
        REQUIRE_FALSE(q.by_id);
        REQUIRE(query("netcdf", true).layer);
    }
    SECTION("the default system") {
        REQUIRE(query("prgenv-gnu", false, "eiger").query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "eiger"}});
        // the label has a system
        REQUIRE(query("prgenv-gnu@daint", false, "eiger").query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "daint"}});
        // '*' is each system
        REQUIRE(query("prgenv-gnu@*", false, "eiger").query.meta.empty());
        REQUIRE(query("prgenv-gnu", false, "*").query.meta.empty());
        REQUIRE(query("prgenv-gnu").query.meta.empty());
    }
    SECTION("the keys of the site") {
        const label_keys keys{.at = n("cluster"), .percent = n("arch")};
        REQUIRE(query("app@daint%zen2", false, std::nullopt, keys).query.meta ==
                std::map<uenv::name, std::string>{{n("cluster"), "daint"},
                                                  {n("arch"), "zen2"}});
    }
    SECTION("an id") {
        const auto d = digest('a');
        const auto hex = std::string{d.hex()};
        using id_t = std::variant<oci::digest, util::uenv_id>;
        const id_t by_digest{d};
        REQUIRE(query(hex).by_id->id == by_digest);
        REQUIRE(query("sha256:" + hex).by_id->id == by_digest);
        auto q = query(hex.substr(0, 16), true);
        REQUIRE(q.layer);
        REQUIRE(q.by_id->id ==
                id_t{util::uenv_id::parse(hex.substr(0, 16)).value()});
        // the name is also a name
        REQUIRE(q.query.name == n(hex.substr(0, 16).c_str()));
        REQUIRE_FALSE(q.query.id);
        REQUIRE(query("sha256:" + hex).query.name == n("sha256"));
        REQUIRE(query("sha256:" + hex).query.release == n(hex.c_str()));
        // the query of the id has the system and the uarch of the label
        q = query(hex.substr(0, 16) + "%gh200", false, "daint");
        REQUIRE(q.by_id->meta ==
                std::map<uenv::name, std::string>{{n("system"), "daint"},
                                                  {n("uarch"), "gh200"}});
        REQUIRE(q.by_id->meta == q.query.meta);
        REQUIRE_FALSE(q.by_id->name);
        // a label with a version or a release is not an id
        REQUIRE_FALSE(query(hex.substr(0, 16) + "/1.0").by_id);
        REQUIRE_FALSE(query(hex.substr(0, 16) + ":v1").by_id);
        REQUIRE_FALSE(query("sha256:v1").by_id);
        REQUIRE(query("sha256:v1").query.release == n("v1"));
        // not lowercase hex, or another length
        REQUIRE_FALSE(query("ABCDEF0123456789").by_id);
        REQUIRE_FALSE(query(hex.substr(0, 15)).by_id);
    }
}

TEST_CASE("lookup: parse_label_query", "[lookup]") {
    auto parse = [](const char* text) {
        return uenv::parse_label_query(text, {}, "daint");
    };
    auto q = parse("+netcdf/4.9:v1%zen2");
    REQUIRE(q);
    REQUIRE(q->layer);
    REQUIRE(q->query.name == n("netcdf"));
    REQUIRE(q->query.version == n("4.9"));
    REQUIRE(q->query.release == n("v1"));
    REQUIRE(q->query.meta == std::map<uenv::name, std::string>{
                                 {n("system"), "daint"}, {n("uarch"), "zen2"}});
    q = parse("prgenv-gnu@*");
    REQUIRE(q);
    REQUIRE_FALSE(q->layer);
    REQUIRE(q->query.meta.empty());
    // an id, with and without the marker
    const auto hex = std::string{digest('a').hex()};
    q = parse(("+" + hex.substr(0, 16)).c_str());
    REQUIRE(q);
    REQUIRE(q->layer);
    REQUIRE(q->by_id);
    q = parse(("sha256:" + hex).c_str());
    REQUIRE(q);
    REQUIRE(q->by_id->id ==
            std::variant<oci::digest, util::uenv_id>{digest('a')});
    // each image, or each layer, of the system
    for (const auto* text : {"", "+"}) {
        q = parse(text);
        REQUIRE(q);
        REQUIRE(q->layer == (text[0] == '+'));
        REQUIRE_FALSE(q->query.name);
        REQUIRE_FALSE(q->query.id);
        REQUIRE_FALSE(q->by_id);
        REQUIRE(q->query.meta ==
                std::map<uenv::name, std::string>{{n("system"), "daint"}});
    }
    // errors
    for (const auto* text : {"++app", "app/", "app b", "app:/mnt"}) {
        CAPTURE(text);
        q = parse(text);
        REQUIRE_FALSE(q);
        REQUIRE(
            q.error().starts_with(fmt::format("invalid label '{}': ", text)));
    }
}

TEST_CASE("lookup: find_unique_object", "[lookup]") {
    two_repos r;
    const auto base = layer("prgenv-gnu", 'c', "/user-environment");
    const auto tools = layer("tools", 'e', "/opt/tools");
    add(r.first(), image('a', "py-env", "1.0", "daint", {base}));
    add(r.second(), image('b', "py-env", "2.0", "daint", {base}));
    add(r.second(), image('d', "dev-env", "1.0", "eiger", {base}));
    add(r.second(), tools);

    SECTION("in the order of the stores") {
        auto f = uenv::find_unique_object(r.stores, query("py-env/2.0"),
                                          "py-env/2.0");
        REQUIRE(f);
        REQUIRE(f->store_index == 1u);
        REQUIRE(f->digest == digest('b'));
        REQUIRE(f->label ==
                label("py-env", "2.0",
                      {{n("system"), "daint"}, {n("uarch"), "gh200"}}));
        // an object in two stores is found in the first
        add(r.first(), image('b', "py-env", "2.0", "daint", {base}));
        f = uenv::find_unique_object(r.stores, query("py-env/2.0"),
                                     "py-env/2.0");
        REQUIRE(f);
        REQUIRE(f->store_index == 0u);
    }
    SECTION("an image or a layer") {
        // the marker finds a layer on its own, and a layer that is only
        // inside an image
        auto f =
            uenv::find_unique_object(r.stores, query("tools", true), "+tools");
        REQUIRE(f);
        REQUIRE(f->digest == digest('e'));
        f = uenv::find_unique_object(r.stores, query("prgenv-gnu", true),
                                     "+prgenv-gnu");
        REQUIRE(f);
        REQUIRE(f->digest == digest('c'));
        // a lookup never falls back from images to layers
        auto e = uenv::find_unique_object(r.stores, query("tools"), "tools");
        REQUIRE_FALSE(e);
        REQUIRE(e.error() == "no image matches 'tools'");
        e = uenv::find_unique_object(r.stores, query("py-env", true),
                                     "+py-env");
        REQUIRE_FALSE(e);
        REQUIRE(e.error() == "no layer matches '+py-env'");
    }
    SECTION("the system") {
        auto f = uenv::find_unique_object(
            r.stores, query("py-env", false, "eiger"), "py-env");
        REQUIRE_FALSE(f);
        f = uenv::find_unique_object(r.stores, query("dev-env", false, "eiger"),
                                     "dev-env");
        REQUIRE(f);
        REQUIRE(f->digest == digest('d'));
    }
    SECTION("an id") {
        const auto hex = std::string{digest('d').hex()};
        auto f = uenv::find_unique_object(r.stores, query(hex.substr(0, 16)),
                                          hex.substr(0, 16));
        REQUIRE(f);
        REQUIRE(f->digest == digest('d'));
        f = uenv::find_unique_object(r.stores, query(hex), hex);
        REQUIRE(f);
        REQUIRE(f->digest == digest('d'));
        f = uenv::find_unique_object(r.stores, query("sha256:" + hex),
                                     "sha256:" + hex);
        REQUIRE(f);
        REQUIRE(f->digest == digest('d'));
        // the id of a layer, with the marker
        const auto tools_id = std::string{digest('e').hex()}.substr(0, 16);
        f = uenv::find_unique_object(r.stores, query(tools_id, true),
                                     "+" + tools_id);
        REQUIRE(f);
        REQUIRE(f->digest == digest('e'));
        // the system of the label, or the default system, applies to the id
        f = uenv::find_unique_object(r.stores,
                                     query(hex.substr(0, 16), false, "daint"),
                                     hex.substr(0, 16));
        REQUIRE_FALSE(f);
        f = uenv::find_unique_object(
            r.stores, query(hex.substr(0, 16) + "@*", false, "daint"),
            hex.substr(0, 16) + "@*");
        REQUIRE(f);
        REQUIRE(f->digest == digest('d'));
    }
    SECTION("a name that has the form of an id") {
        // an image whose name is the id of another image: the label matches
        // both, as in v1
        const auto id = std::string{digest('d').hex()}.substr(0, 16);
        add(r.first(), image('f', id.c_str(), "1.0", "daint", {base}));
        auto f = uenv::find_unique_object(r.stores, query(id), id);
        REQUIRE_FALSE(f);
        REQUIRE(f.error() ==
                fmt::format("'{0}' matches more than one image: give the id\n"
                            "  {0}/1.0:v1 system=daint,uarch=gh200 id={1}\n"
                            "  dev-env/1.0:v1 system=eiger,uarch=gh200 id={0}",
                            id, uenv::oci_format::id_of(digest('f'))));
        // with no object that has the id, the name is found
        const auto no_id = std::string{digest('7').hex()}.substr(0, 16);
        add(r.second(), image('8', no_id.c_str(), "1.0", "daint", {}));
        f = uenv::find_unique_object(r.stores, query(no_id), no_id);
        REQUIRE(f);
        REQUIRE(f->digest == digest('8'));
    }
    SECTION("more than one match") {
        auto f = uenv::find_unique_object(r.stores, query("py-env"), "py-env");
        REQUIRE_FALSE(f);
        REQUIRE(f.error() ==
                fmt::format("'py-env' matches more than one image: give the "
                            "id\n"
                            "  py-env/1.0:v1 system=daint,uarch=gh200 id={}\n"
                            "  py-env/2.0:v1 system=daint,uarch=gh200 id={}",
                            uenv::oci_format::id_of(digest('a')),
                            uenv::oci_format::id_of(digest('b'))));
    }
    SECTION("no stores") {
        std::vector<opened_store> none;
        auto f = uenv::find_unique_object(none, query("py-env"), "py-env");
        REQUIRE_FALSE(f);
        REQUIRE(f.error() == "no image matches 'py-env'");
    }
}

TEST_CASE("lookup: open_stores", "[lookup]") {
    const auto dir = util::make_temp_dir().value();
    auto repo = [&](const char* name) {
        return uenv::repo_description{.name = name, .path = dir / name};
    };
    auto list = [](std::vector<uenv::repo_description> v) {
        uenv::repo_list l;
        l.accumulate(v);
        return l;
    };
    REQUIRE(store::create(dir / "v2"));

    SECTION("a v2 repository") {
        auto s = uenv::open_stores(list({repo("v2")}));
        REQUIRE(s);
        REQUIRE(s->size() == 1u);
        REQUIRE(s->front().repo.name == "v2");
        // open to read
        REQUIRE_FALSE(s->front().s.remove(digest('a')));
    }
    SECTION("no repositories") {
        auto s = uenv::open_stores(list({}));
        REQUIRE(s);
        REQUIRE(s->empty());
    }
    // a v1 repository: an index.db at the root
    fs::create_directories(dir / "v1");
    std::ofstream(dir / "v1" / "index.db") << "";
    SECTION("a v1 repository that the user can write") {
        auto s = uenv::open_stores(list({repo("v2"), repo("v1")}));
        REQUIRE_FALSE(s);
        REQUIRE(s.error() ==
                fmt::format("the repository {0} is out of date: update it "
                            "with `uenv repo update {0}`",
                            (dir / "v1").string()));
    }
    SECTION("a v1 repository that the user can not write is skipped") {
        fs::permissions(dir / "v1",
                        fs::perms::owner_read | fs::perms::owner_exec);
        auto s = uenv::open_stores(list({repo("v1"), repo("v2")}));
        fs::permissions(dir / "v1", fs::perms::owner_all);
        REQUIRE(s);
        REQUIRE(s->size() == 1u);
        REQUIRE(s->front().repo.name == "v2");
    }
    SECTION("a repository that is not there") {
        auto s = uenv::open_stores(list({repo("v2"), repo("missing")}));
        REQUIRE_FALSE(s);
        REQUIRE(s.error() == fmt::format("there is no repository at {}",
                                         (dir / "missing").string()));
    }
}
