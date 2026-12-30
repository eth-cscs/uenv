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
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/listing.h>
#include <uenv/lookup.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/sqlite.h>

#include "listing_fixtures.h"
#include "model_fixtures.h"
#include "store_fixtures.h"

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
                                keys, system, (layer ? "+" : "") + label)
        .value();
}

uenv::label_config label(const char* name, const char* version,
                         std::map<uenv::name, std::string> meta = {}) {
    return {.name = n(name),
            .version = n(version),
            .release = n("v1"),
            .meta = std::move(meta)};
}

// a layer whose blobs are in s, with no record. Its file system image is a
// file of text in dir: the name of the layer.
uenv::layer layer_in(store& s, const fs::path& dir, const char* name,
                     const char* mount) {
    return fixtures::put_layer(s, dir, name, mount, name);
}

// an image of layers, added to s: gives the digest of its index
oci::digest add_image(store& s, const char* name, const char* version,
                      const char* system,
                      const std::vector<uenv::layer>& layers) {
    std::vector<uenv::named_layer> named;
    for (const auto& l : layers) {
        named.push_back({l.label.name, l.mount, l});
    }
    const auto img = uenv::make_composed_image(
                         std::nullopt,
                         label(name, version,
                               {{n("system"), system}, {n("uarch"), "gh200"}}),
                         "", std::move(named), {}, std::nullopt)
                         .value();
    const auto o = uenv::oci_format::make_image_objects(img).value();
    REQUIRE(s.add(o.blobs(), o.index.digest()));
    return o.index.digest();
}

// a layer on its own, added to s: gives the digest of its layer manifest
oci::digest add_layer(store& s, const uenv::layer& l) {
    REQUIRE(s.add({}, *l.digest()));
    return *l.digest();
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

TEST_CASE("lookup: find_records", "[lookup]") {
    two_repos r;
    auto& s = r.stores[1].s;
    const auto base = layer_in(s, r.dir, "prgenv-gnu", "/user-environment");
    const auto tools = layer_in(s, r.dir, "tools", "/opt/tools");
    const auto a = add_image(s, "py-env", "1.0", "daint", {base});
    const auto b = add_image(s, "py-env", "2.0", "daint", {base});
    const auto d = add_image(s, "dev-env", "1.0", "eiger", {base});
    add_layer(s, tools);
    using kind = uenv::object_record::kind_t;
    auto digests = [](const std::vector<uenv::object_record>& records) {
        std::vector<oci::digest> out;
        for (const auto& record : records) {
            out.push_back(record.digest);
        }
        return out;
    };

    // the images, in the order of the store
    auto f = uenv::find_records(s, query("py-env"));
    REQUIRE(f);
    REQUIRE(digests(*f) == std::vector{a, b});
    REQUIRE((*f)[0].kind == kind::image);
    REQUIRE((*f)[0].time);
    f = uenv::find_records(s, uenv::label_query{});
    REQUIRE(f);
    REQUIRE(digests(*f) == std::vector{d, a, b});
    // a partial name
    auto q = query("py");
    REQUIRE(uenv::find_records(s, q).value().empty());
    q.query.partial_name = true;
    REQUIRE(digests(uenv::find_records(s, q).value()) == std::vector{a, b});

    // each layer: a layer on its own is a building block, with its time
    f = uenv::find_records(s, uenv::label_query{.layer = true});
    REQUIRE(f);
    REQUIRE(digests(*f) == std::vector{*base.digest(), *tools.digest()});
    REQUIRE((*f)[0].kind == kind::layer);
    REQUIRE_FALSE((*f)[0].building_block);
    REQUIRE_FALSE((*f)[0].time);
    REQUIRE((*f)[1].building_block);
    REQUIRE((*f)[1].time);
    REQUIRE((*f)[1].size > 0u);

    // an id is listed once, also when the name matches it too
    const auto id = std::string{a.hex()}.substr(0, 16);
    f = uenv::find_records(s, query(id));
    REQUIRE(f);
    REQUIRE(digests(*f) == std::vector{a});
    // an image whose name is the id of another: both are listed
    const auto e = add_image(s, id.c_str(), "1.0", "daint", {base});
    f = uenv::find_records(s, query(id));
    REQUIRE(f);
    REQUIRE(digests(*f) == std::vector{e, a});
    REQUIRE(uenv::find_records(s, query("tools")).value().empty());
}

TEST_CASE("lookup: find_unique_object", "[lookup]") {
    two_repos r;
    const auto base1 =
        layer_in(r.first(), r.dir, "prgenv-gnu", "/user-environment");
    const auto base2 =
        layer_in(r.second(), r.dir, "prgenv-gnu", "/user-environment");
    const auto tools = layer_in(r.second(), r.dir, "tools", "/opt/tools");
    const auto a = add_image(r.first(), "py-env", "1.0", "daint", {base1});
    const auto b = add_image(r.second(), "py-env", "2.0", "daint", {base2});
    const auto d = add_image(r.second(), "dev-env", "1.0", "eiger", {base2});
    add_layer(r.second(), tools);

    SECTION("in the order of the stores") {
        auto f = uenv::find_unique_object(r.stores, query("py-env/2.0"));
        REQUIRE(f);
        REQUIRE(f->store_index == 1u);
        REQUIRE(f->digest == b);
        REQUIRE(f->label ==
                label("py-env", "2.0",
                      {{n("system"), "daint"}, {n("uarch"), "gh200"}}));
        // an object in two stores is found in the first
        REQUIRE(add_image(r.first(), "py-env", "2.0", "daint", {base1}) == b);
        f = uenv::find_unique_object(r.stores, query("py-env/2.0"));
        REQUIRE(f);
        REQUIRE(f->store_index == 0u);
    }
    SECTION("an image or a layer") {
        // the marker finds a layer on its own, and a layer that is only
        // inside an image
        auto f = uenv::find_unique_object(r.stores, query("tools", true));
        REQUIRE(f);
        REQUIRE(f->digest == *tools.digest());
        f = uenv::find_unique_object(r.stores, query("prgenv-gnu", true));
        REQUIRE(f);
        REQUIRE(f->digest == *base2.digest());
        // a lookup never falls back from images to layers
        auto e = uenv::find_unique_object(r.stores, query("tools"));
        REQUIRE_FALSE(e);
        REQUIRE(e.error() == "no image matches 'tools'");
        e = uenv::find_unique_object(r.stores, query("py-env", true));
        REQUIRE_FALSE(e);
        REQUIRE(e.error() == "no layer matches '+py-env'");
    }
    SECTION("the system") {
        auto f =
            uenv::find_unique_object(r.stores, query("py-env", false, "eiger"));
        REQUIRE_FALSE(f);
        f = uenv::find_unique_object(r.stores,
                                     query("dev-env", false, "eiger"));
        REQUIRE(f);
        REQUIRE(f->digest == d);
    }
    SECTION("an id") {
        const auto hex = std::string{d.hex()};
        auto f = uenv::find_unique_object(r.stores, query(hex.substr(0, 16)));
        REQUIRE(f);
        REQUIRE(f->digest == d);
        f = uenv::find_unique_object(r.stores, query(hex));
        REQUIRE(f);
        REQUIRE(f->digest == d);
        f = uenv::find_unique_object(r.stores, query("sha256:" + hex));
        REQUIRE(f);
        REQUIRE(f->digest == d);
        // the id of a layer, with the marker
        const auto tools_id = std::string{tools.digest()->hex()}.substr(0, 16);
        f = uenv::find_unique_object(r.stores, query(tools_id, true));
        REQUIRE(f);
        REQUIRE(f->digest == *tools.digest());
        // the system of the label, or the default system, applies to the id
        f = uenv::find_unique_object(r.stores,
                                     query(hex.substr(0, 16), false, "daint"));
        REQUIRE_FALSE(f);
        f = uenv::find_unique_object(
            r.stores, query(hex.substr(0, 16) + "@*", false, "daint"));
        REQUIRE(f);
        REQUIRE(f->digest == d);
    }
    SECTION("a name that has the form of an id") {
        // an image whose name is the id of another image: the label matches
        // both, as in v1
        const auto id = std::string{d.hex()}.substr(0, 16);
        const auto f_id =
            add_image(r.first(), id.c_str(), "1.0", "daint", {base1});
        auto f = uenv::find_unique_object(r.stores, query(id));
        REQUIRE_FALSE(f);
        REQUIRE(f.error() ==
                fmt::format("'{0}' matches more than one image: give the id\n"
                            "  {0}/1.0:v1 system=daint,uarch=gh200 id={1}\n"
                            "  dev-env/1.0:v1 system=eiger,uarch=gh200 id={0}",
                            id, uenv::oci_format::id_of(f_id)));
        // with no object that has the id, the name is found
        const auto no_id = std::string{digest('7').hex()}.substr(0, 16);
        const auto named =
            add_image(r.second(), no_id.c_str(), "1.0", "daint", {base2});
        f = uenv::find_unique_object(r.stores, query(no_id));
        REQUIRE(f);
        REQUIRE(f->digest == named);
    }
    SECTION("more than one match") {
        auto f = uenv::find_unique_object(r.stores, query("py-env"));
        REQUIRE_FALSE(f);
        REQUIRE(f.error() ==
                fmt::format("'py-env' matches more than one image: give the "
                            "id\n"
                            "  py-env/1.0:v1 system=daint,uarch=gh200 id={}\n"
                            "  py-env/2.0:v1 system=daint,uarch=gh200 id={}",
                            uenv::oci_format::id_of(a),
                            uenv::oci_format::id_of(b)));
    }
    SECTION("no stores") {
        std::vector<opened_store> none;
        auto f = uenv::find_unique_object(none, query("py-env"));
        REQUIRE_FALSE(f);
        REQUIRE(f.error() == "no image matches 'py-env'");
    }
}

TEST_CASE("lookup: label_fields_of", "[lookup]") {
    const label_keys keys{.at = n("cluster")};
    auto fields = [&](const char* text) {
        auto l = uenv::parse_uenv_label(text);
        REQUIRE(l);
        return uenv::label_fields_of(*l, keys);
    };
    REQUIRE(fields("")->empty());
    REQUIRE(*fields("a/1:v2@daint%gh200") ==
            uenv::label_fields{
                .name = n("a"),
                .version = n("1"),
                .release = n("v2"),
                .meta = {{n("cluster"), "daint"}, {n("uarch"), "gh200"}}});
    REQUIRE(*fields(":v2") == uenv::label_fields{.release = n("v2")});
    auto star = fields("@*");
    REQUIRE_FALSE(star);
    REQUIRE_THAT(star.error(), Catch::Matchers::ContainsSubstring("'*'"));
}

TEST_CASE("lookup: matches", "[lookup]") {
    const label_keys keys{};
    auto q = [&](const char* text) {
        auto r = uenv::parse_label_query(text, keys, std::nullopt);
        REQUIRE(r);
        return *r;
    };
    const uenv::label_config label{.name = n("app"),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}};
    const auto d = digest('a');
    REQUIRE(uenv::matches(q("app/2.0:v1@daint"), false, label, d));
    REQUIRE(uenv::matches(q("app"), false, label, d));
    // a key that the label does not have matches each value
    REQUIRE(uenv::matches(q("app%gh200"), false, label, d));
    REQUIRE_FALSE(uenv::matches(q("app@santis"), false, label, d));
    REQUIRE_FALSE(uenv::matches(q("app/2.0:v2"), false, label, d));
    REQUIRE_FALSE(uenv::matches(q("other"), false, label, d));
    // the kind
    REQUIRE_FALSE(uenv::matches(q("+app"), false, label, d));
    REQUIRE(uenv::matches(q("+app"), true, label, d));
    // an id matches the digest, with the meta of the label
    const auto id = uenv::oci_format::id_of(d).string();
    REQUIRE(uenv::matches(q(id.c_str()), false, label, d));
    REQUIRE(uenv::matches(q(d.string().c_str()), false, label, d));
    REQUIRE_FALSE(uenv::matches(q(id.c_str()), false, label, digest('b')));
    REQUIRE_FALSE(uenv::matches(q((id + "@santis").c_str()), false, label, d));
}

TEST_CASE("lookup: matches a record query", "[lookup]") {
    const uenv::label_config label{.name = n("app"),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}};
    const auto d = digest('a');
    REQUIRE(uenv::matches(uenv::record_query{}, label, d));
    REQUIRE(uenv::matches({.name = n("app"), .version = n("2.0")}, label, d));
    REQUIRE_FALSE(uenv::matches({.name = n("other")}, label, d));
    // a partial name: each name that starts with it
    REQUIRE(uenv::matches({.name = n("ap"), .partial_name = true}, label, d));
    REQUIRE(uenv::matches({.name = n("app"), .partial_name = true}, label, d));
    REQUIRE_FALSE(uenv::matches({.name = n("ap")}, label, d));
    REQUIRE_FALSE(
        uenv::matches({.name = n("pp"), .partial_name = true}, label, d));
    REQUIRE_FALSE(
        uenv::matches({.name = n("app2"), .partial_name = true}, label, d));
    REQUIRE_FALSE(uenv::matches({.version = n("3.0")}, label, d));
    REQUIRE_FALSE(uenv::matches({.release = n("v2")}, label, d));
    REQUIRE(uenv::matches({.meta = {{n("system"), "daint"}}}, label, d));
    REQUIRE_FALSE(uenv::matches({.meta = {{n("system"), "eiger"}}}, label, d));
    // a key that the label does not have matches each value
    REQUIRE(uenv::matches({.meta = {{n("uarch"), "gh200"}}}, label, d));
    // the id: the digest, or its first 16 hex characters
    REQUIRE(uenv::matches({.id = d}, label, d));
    REQUIRE_FALSE(uenv::matches({.id = digest('b')}, label, d));
    REQUIRE(uenv::matches({.id = uenv::oci_format::id_of(d)}, label, d));
    REQUIRE_FALSE(
        uenv::matches({.id = uenv::oci_format::id_of(digest('b'))}, label, d));
}

TEST_CASE("lookup: find_unique_record", "[lookup]") {
    fixtures::mock_listing state;
    auto record = [](char c, const char* release, bool layer) {
        return uenv::object_record{
            .kind = layer ? uenv::object_record::kind_t::layer
                          : uenv::object_record::kind_t::image,
            .digest = digest(c),
            .label = {.name = n("app"),
                      .version = n("2.0"),
                      .release = n(release),
                      .meta = {{n("system"), "daint"}}}};
    };
    state.state->records = {record('a', "v1", false), record('b', "v2", false),
                            record('c', "v1", true)};
    uenv::listing l{state};
    auto q = [](const char* text) {
        auto r = uenv::parse_label_query(text, {}, std::nullopt);
        REQUIRE(r);
        return *r;
    };
    // the kind of the query: an image, or a layer
    auto one = uenv::find_unique_record(l, q("app/2.0:v1"));
    REQUIRE(one);
    REQUIRE(one->digest == digest('a'));
    auto layer = uenv::find_unique_record(l, q("+app/2.0:v1"));
    REQUIRE(layer);
    REQUIRE(layer->digest == digest('c'));
    // by id
    const auto id = uenv::oci_format::id_of(digest('b')).string();
    auto by_id = uenv::find_unique_record(l, q(id.c_str()));
    REQUIRE(by_id);
    REQUIRE(by_id->digest == digest('b'));

    // a name that is also the id of its record: found once
    const auto own_id = uenv::oci_format::id_of(digest('d')).string();
    auto own = record('d', "v1", false);
    own.label = {.name = n(own_id.c_str())};
    state.state->records.push_back(own);
    auto by_both = uenv::find_unique_record(l, q(own_id.c_str()));
    REQUIRE(by_both);
    REQUIRE(by_both->digest == digest('d'));

    auto none = uenv::find_unique_record(l, q("app/3.0"));
    REQUIRE_FALSE(none);
    REQUIRE(none.error() == "no image matches 'app/3.0'");
    auto two = uenv::find_unique_record(l, q("app"));
    REQUIRE_FALSE(two);
    REQUIRE_THAT(two.error(),
                 Catch::Matchers::StartsWith(
                     "'app' matches more than one image: give the id"));
    REQUIRE_THAT(two.error(),
                 Catch::Matchers::ContainsSubstring(
                     uenv::oci_format::id_of(digest('a')).string()));

    struct failing {
        uenv::listing_result<std::vector<uenv::object_record>>
        find(const uenv::record_query&) {
            return util::unexpected{std::string{"the registry is down"}};
        }
        uenv::listing_result<void> refresh() {
            return {};
        }
        uenv::listing_result<void> prepare(const uenv::name&) {
            return {};
        }
        uenv::listing_result<void> added(const uenv::object_record&) {
            return {};
        }
        uenv::listing_result<void> deleted(const uenv::object_record&) {
            return {};
        }
    };
    uenv::listing down{failing{}};
    auto err = uenv::find_unique_record(down, q("app"));
    REQUIRE_FALSE(err);
    REQUIRE(err.error() == "the registry is down");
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
