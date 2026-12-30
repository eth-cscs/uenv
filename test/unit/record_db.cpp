// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <oci/digest.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <uenv/uenv.h>
#include <util/fs.h>
#include <util/sqlite.h>

#include "model_fixtures.h"

using fixtures::digest;
using fixtures::mp;
using fixtures::n;
using uenv::record_db;
using uenv::record_query;

namespace {

uenv::label_config label(const char* name, const char* version = "1.0",
                         std::map<uenv::name, std::string> meta = {}) {
    return {.name = n(name),
            .version = n(version),
            .release = n("v1"),
            .meta = std::move(meta)};
}

uenv::layer_record layer(const char* name, char d, const char* mount,
                         bool relocatable = false) {
    return {.digest = digest(d),
            .label = label(name, "1.0", {{n("uarch"), "zen2"}}),
            .mount = mp(mount),
            .relocatable = relocatable,
            .squashfs = digest(static_cast<char>(d + 1)),
            .squashfs_size = 1000};
}

const uenv::uenv_date added{2026, 12, 28, 10, 11, 12};

// prgenv-gnu at the bottom of a stack at /user-environment, with pyenv on
// top: pyenv has the smaller digest, so an order by digest would swap them
const auto base = layer("prgenv-gnu", 'c', "/user-environment");
const auto pyenv = layer("pyenv", '2', "/user-environment");
const auto tools = layer("tools", 'e', "/opt/tools", true);

uenv::image_record py_env() {
    return {.digest = digest('a'),
            .label = label("py-env", "1.0",
                           {{n("system"), "daint"}, {n("uarch"), "gh200"}}),
            .added = added,
            .size = 3000,
            .layers = {{n("prgenv-gnu"), mp("/user-environment"), base},
                       {n("pyenv"), mp("/user-environment"), pyenv},
                       {n("tools"), mp("/user-environment/tools"), tools}}};
}

uenv::image_record dev_env() {
    return {.digest = digest('b'),
            .label = label("dev-env", "2.0", {{n("system"), "eiger"}}),
            .added = added,
            .size = 2000,
            .layers = {{n("base"), mp("/user-environment"), base}}};
}

// the blobs of an image: the index, the wrapper, the image config, and each
// layer manifest, layer config and squashfs. Only the digests matter here.
std::vector<oci::digest> blobs_of(const uenv::image_record& r,
                                  std::vector<char> own) {
    std::vector<oci::digest> out;
    for (auto c : own) {
        out.push_back(digest(c));
    }
    for (const auto& l : r.layers) {
        out.push_back(l.layer.digest);
        out.push_back(l.layer.squashfs);
    }
    return out;
}

record_db full_db() {
    auto db = record_db::memory().value();
    REQUIRE(db.add(py_env(), blobs_of(py_env(), {'a', '7', '8'})));
    REQUIRE(db.add(dev_env(), blobs_of(dev_env(), {'b', '9'})));
    REQUIRE(db.add(
        uenv::standalone_layer{.layer = tools, .added = added, .size = 1000},
        {tools.digest, tools.squashfs}));
    return db;
}

std::vector<std::string> names(const std::vector<uenv::image_record>& v) {
    std::vector<std::string> out;
    for (const auto& r : v) {
        out.push_back(r.label.name.string());
    }
    return out;
}

std::vector<std::string> names(const std::vector<uenv::layer_record>& v) {
    std::vector<std::string> out;
    for (const auto& r : v) {
        out.push_back(r.label.name.string());
    }
    return out;
}

} // namespace

TEST_CASE("record_db: an image round-trips", "[record_db]") {
    auto db = full_db();
    auto images = db.images({});
    REQUIRE(images);
    REQUIRE(names(*images) == std::vector<std::string>{"dev-env", "py-env"});
    REQUIRE(images->at(1) == py_env());
    REQUIRE(images->at(0) == dev_env());
}

TEST_CASE("record_db: the layers of an image keep their order", "[record_db]") {
    auto db = record_db::memory().value();
    auto r = py_env();
    // the order of the index, whatever the digests and the aliases
    std::swap(r.layers[0], r.layers[1]);
    REQUIRE(db.add(r, {}));
    auto images = db.images({});
    REQUIRE(images);
    REQUIRE(images->at(0).layers[0].alias == n("pyenv"));
    REQUIRE(images->at(0).layers[1].alias == n("prgenv-gnu"));
    REQUIRE(images->at(0).layers[2].alias == n("tools"));
}

TEST_CASE("record_db: queries", "[record_db]") {
    auto db = full_db();
    auto images = [&](const record_query& q) {
        return names(db.images(q).value());
    };
    using v = std::vector<std::string>;
    REQUIRE(images({.name = n("py-env")}) == v{"py-env"});
    REQUIRE(images({.name = n("none")}).empty());
    REQUIRE(images({.version = n("2.0")}) == v{"dev-env"});
    REQUIRE(images({.release = n("v1")}) == v{"dev-env", "py-env"});
    REQUIRE(images({.release = n("v2")}).empty());
    // meta: a record without the key matches each value
    REQUIRE(images({.meta = {{n("system"), "daint"}}}) == v{"py-env"});
    REQUIRE(images({.meta = {{n("uarch"), "gh200"}}}) ==
            v{"dev-env", "py-env"});
    REQUIRE(images({.meta = {{n("uarch"), "zen2"}}}) == v{"dev-env"});
    REQUIRE(images({.meta = {{n("system"), "daint"}, {n("uarch"), "zen2"}}})
                .empty());
    // the digest, or the id
    REQUIRE(images({.id = digest('b')}) == v{"dev-env"});
    REQUIRE(images({.id = uenv::oci_format::id_of(digest('a'))}) ==
            v{"py-env"});
    REQUIRE(images({.id = uenv::oci_format::id_of(digest('f'))}).empty());
    // a partial name: each name that starts with it
    REQUIRE(images({.name = n("py"), .partial_name = true}) == v{"py-env"});
    REQUIRE(images({.name = n("py-env"), .partial_name = true}) == v{"py-env"});
    REQUIRE(images({.name = n("py"), .partial_name = false}).empty());
    REQUIRE(images({.name = n("env"), .partial_name = true}).empty());
    REQUIRE(names(db.layers({.name = n("p"), .partial_name = true}).value()) ==
            v{"prgenv-gnu", "pyenv"});
    // '_' is a character of a name, not a wildcard
    REQUIRE(images({.name = n("py_"), .partial_name = true}).empty());

    // the layers: each layer is recorded once, also when it is in two images
    REQUIRE(names(db.layers({}).value()) == v{"prgenv-gnu", "pyenv", "tools"});
    REQUIRE(names(db.layers({.name = n("tools")}).value()) == v{"tools"});
    REQUIRE(db.layers({.id = digest('c')}).value() ==
            std::vector<uenv::layer_record>{base});
    // the layers on their own
    auto standalone = db.standalone_layers({});
    REQUIRE(standalone);
    REQUIRE(*standalone == std::vector<uenv::standalone_layer>{
                               {.layer = tools, .added = added, .size = 1000}});
    REQUIRE(db.standalone_layers({.name = n("pyenv")}).value().empty());

    REQUIRE(names(db.images_with_layer(base.digest).value()) ==
            v{"dev-env", "py-env"});
    REQUIRE(names(db.images_with_layer(tools.digest).value()) == v{"py-env"});
    REQUIRE(db.images_with_layer(digest('f')).value().empty());
}

TEST_CASE("record_db: a query binds its values", "[record_db]") {
    auto db = full_db();
    // text that would change the SQL if it was not bound
    auto r = db.images({.meta = {{n("uarch"), "x' OR '1'='1"}}});
    REQUIRE(r);
    REQUIRE(names(*r) == std::vector<std::string>{"dev-env"});
}

TEST_CASE("record_db: blobs", "[record_db]") {
    auto db = full_db();
    auto b = db.blobs_of(digest('b'));
    REQUIRE(b);
    REQUIRE(*b == std::vector<oci::digest>{digest('9'), digest('b'),
                                           digest('c'), digest('d')});
    REQUIRE(db.blobs_of(digest('f')).value().empty());
    auto all = db.all_blobs();
    REQUIRE(all);
    REQUIRE(all->size() == 11u);
    REQUIRE(std::is_sorted(
        all->begin(), all->end(),
        [](const auto& x, const auto& y) { return x.string() < y.string(); }));
}

TEST_CASE("record_db: remove", "[record_db]") {
    auto db = full_db();
    // py-env shares prgenv-gnu with dev-env, and tools with the layer on its
    // own: only its own blobs and those of pyenv are released
    auto released = db.remove(digest('a'));
    REQUIRE(released);
    std::sort(
        released->begin(), released->end(),
        [](const auto& x, const auto& y) { return x.string() < y.string(); });
    REQUIRE(*released == std::vector<oci::digest>{pyenv.digest, pyenv.squashfs,
                                                  digest('7'), digest('8'),
                                                  digest('a')});
    REQUIRE(names(db.images({}).value()) ==
            std::vector<std::string>{"dev-env"});
    // the layer rows that no record uses are removed
    REQUIRE(names(db.layers({}).value()) ==
            std::vector<std::string>{"prgenv-gnu", "tools"});

    // removing the image of a layer on its own keeps the layer, and the other
    // way around
    REQUIRE(db.remove(tools.digest).value() ==
            std::vector<oci::digest>{tools.digest, tools.squashfs});
    REQUIRE(names(db.layers({}).value()) ==
            std::vector<std::string>{"prgenv-gnu"});
    REQUIRE(db.remove(digest('b')));
    REQUIRE(db.layers({}).value().empty());
    REQUIRE(db.all_blobs().value().empty());

    // a digest that is not an image or a layer on its own
    auto r = db.remove(digest('a'));
    REQUIRE_FALSE(r);
    REQUIRE(r.error().starts_with(
        fmt::format("{} is not an image or a layer on its own", digest('a'))));
}

TEST_CASE("record_db: a layer of an image is not a layer on its own",
          "[record_db]") {
    auto db = full_db();
    REQUIRE_FALSE(db.remove(base.digest));
    REQUIRE(db.images({}).value().size() == 2u);
}

TEST_CASE("record_db: add", "[record_db]") {
    auto db = full_db();
    // a record that is already in the database is not changed
    auto changed = py_env();
    changed.size = 1;
    REQUIRE(db.add(changed, {}));
    REQUIRE(db.images({.id = digest('a')}).value().at(0) == py_env());

    // a stored config has a version and a release
    auto image = dev_env();
    image.digest = digest('f');
    image.label.release = std::nullopt;
    auto r = db.add(image, {});
    REQUIRE_FALSE(r);
    REQUIRE(r.error() == "the image dev-env can not be recorded: it has no "
                         "version and release");
    auto l = layer("gdb", '5', "/user-environment");
    l.label.version = std::nullopt;
    REQUIRE_FALSE(db.add(uenv::standalone_layer{.layer = l}, {}));
    image = dev_env();
    image.digest = digest('f');
    image.layers[0].layer = l;
    REQUIRE_FALSE(db.add(image, {}));
    // a failed add is rolled back
    REQUIRE_FALSE(db.images({.id = digest('f')}).value().size());
    REQUIRE(db.blobs_of(digest('f')).value().empty());
}

TEST_CASE("record_db: open", "[record_db]") {
    using mode = util::sqlite::open_mode;
    const auto dir = util::make_temp_dir().value();
    const auto path = dir / "index.db";

    // a database that does not exist
    REQUIRE_FALSE(record_db::open(path, mode::readonly));
    REQUIRE_FALSE(record_db::open(path, mode::readwrite));
    {
        auto db = record_db::open(path, mode::create);
        REQUIRE(db);
        REQUIRE(db->add(dev_env(), {digest('b')}));
    }
    // create opens a database that exists
    REQUIRE(record_db::open(path, mode::create).value().images({})->size() ==
            1u);
    {
        auto db = record_db::open(path, mode::readonly);
        REQUIRE(db);
        REQUIRE(db->images({}).value() ==
                std::vector<uenv::image_record>{dev_env()});
        // a database opened to read can not be written
        REQUIRE_FALSE(db->add(py_env(), {}));
        REQUIRE_FALSE(db->remove(digest('b')));
    }
    {
        // a database with a layout version that uenv does not know
        auto raw = util::sqlite::database::open(path, mode::readwrite).value();
        REQUIRE(raw.set_user_version(3));
    }
    for (auto m : {mode::readonly, mode::readwrite, mode::create}) {
        auto db = record_db::open(path, m);
        REQUIRE_FALSE(db);
        REQUIRE(db.error() ==
                fmt::format("the database {} has the layout version 3, and "
                            "this version of uenv reads only version 2",
                            path.string()));
    }
    // an empty database that uenv did not create
    const auto empty = dir / "empty.db";
    util::sqlite::database::open(empty, mode::create).value();
    REQUIRE_FALSE(record_db::open(empty, mode::readonly));
    REQUIRE_FALSE(record_db::open(empty, mode::readwrite));
    REQUIRE(record_db::open(empty, mode::create));
    REQUIRE(record_db::open(empty, mode::readonly));
}

TEST_CASE("record_db: an invalid record is an error", "[record_db]") {
    using mode = util::sqlite::open_mode;
    const auto dir = util::make_temp_dir().value();
    const auto path = dir / "index.db";
    REQUIRE(record_db::open(path, mode::create).value().add(dev_env(), {}));
    // a change that only something other than uenv can make
    auto damage = [&](const std::string& sql) {
        auto raw = util::sqlite::database::open(path, mode::readwrite).value();
        REQUIRE(raw.exec(sql));
    };
    auto error = [&]() {
        auto r = record_db::open(path, mode::readonly).value().images({});
        return r ? std::string{} : r.error();
    };
    REQUIRE(error().empty());
    damage("UPDATE images SET name = 'a b'");
    REQUIRE(error().starts_with(
        fmt::format("the database {} has an invalid record of {}: the name "
                    "'a b' is not a name",
                    path.string(), digest('b'))));
    damage("UPDATE images SET name = 'dev-env', added = 'yesterday'");
    REQUIRE(error().find("the added 'yesterday' is not a date") !=
            std::string::npos);
    damage("UPDATE images SET added = '2026-12-28', size = -1");
    REQUIRE(error().find("the size -1 is negative") != std::string::npos);
    damage("UPDATE images SET size = 1; UPDATE layers SET relocatable = 2");
    REQUIRE(error().find("the relocatable 2 is not 0 or 1") !=
            std::string::npos);
    damage("UPDATE layers SET relocatable = 0, mount = 'relative'");
    REQUIRE(error().find("the mount 'relative' is not a mount point") !=
            std::string::npos);
}
