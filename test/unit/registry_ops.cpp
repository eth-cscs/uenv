// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// The tests of registry::push, pull, remove and attach, on a zot registry (see
// zot_fixtures.h). Each test uses repositories of its own. Without zot, the
// tests SKIP.

#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <oci/client.h>
#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/lookup.h>
#include <uenv/oci_format.h>
#include <uenv/record_print.h>
#include <uenv/registry.h>
#include <uenv/settings.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/url.h>

#include "listing_fixtures.h"
#include "store_fixtures.h"
#include "zot_fixtures.h"

namespace {

using fixtures::mp;
using fixtures::n;
namespace reg = uenv::registry;
namespace fs = std::filesystem;

#define REQUIRE_REGISTRY()                                                     \
    if (fixtures::registry_base().empty()) {                                   \
        SKIP("no zot binary available for the registry tests");                \
    }

const std::string sbom = "application/spdx+json";
const std::string status = "application/vnd.uenv.status.v1+json";

const std::vector<uenv::referrer_rule> rules{
    {.name = "uenv/sbom",
     .artifact_type = sbom,
     .subjects = {uenv::referrer_subject::layer},
     .travel = {uenv::referrer_op::copy, uenv::referrer_op::compose}},
    {.name = "uenv/status",
     .artifact_type = status,
     .subjects = {uenv::referrer_subject::image, uenv::referrer_subject::layer},
     .travel = {}},
};

uenv::label_query query(std::string_view text) {
    auto q = uenv::parse_label_query(text, {}, std::nullopt);
    REQUIRE(q);
    return *q;
}

oci::client client_of(const reg::target& t, const char* name) {
    auto c = oci::client::create(t.origin, t.repository(n(name)).value());
    REQUIRE(c);
    return std::move(*c);
}

// the artifact types of the referrers of the subject, in the repository of c
std::multiset<std::string> referrer_types(oci::client& c,
                                          const oci::digest& subject) {
    auto list = c.referrers(subject);
    REQUIRE(list);
    std::multiset<std::string> out;
    for (const auto& d : *list) {
        out.insert(d.artifact_type.value_or(""));
    }
    return out;
}

// the name, and a number that no other setup of the run has: each section of
// a test runs the test again, and must not see what the last one wrote
std::string unique(std::string_view name) {
    static int count = 0;
    return fmt::format("{}-{}", name, ++count);
}

// A store with the building blocks base and tools, and the image app/2.0:v1 of
// the two, and a registry with a listing. Each test has a prefix of its own in
// the registry. The endpoint refers to the listing of the setup, so it can not
// be copied or moved.
struct ops_setup {
    explicit ops_setup(std::string_view name)
        : dir(util::make_temp_dir().value()),
          s(uenv::store::create(dir / "local").value()),
          base(fixtures::put_layer(s, dir, "base", "/user-environment",
                                   fmt::format("the base of {}", name))),
          tools(fixtures::put_layer(s, dir, "tools", "/user-tools",
                                    fmt::format("the tools of {}", name))),
          image(fixtures::put_image(s, "app",
                                    {{n("base"), mp("/user-environment"), base},
                                     {n("tools"), mp("/user-tools"), tools}})),
          where{.name = fixtures::registry_base(),
                .origin = *util::parse_url(fixtures::registry_base()),
                .prefix = oci::repository::parse(unique(name)).value()} {
        REQUIRE(s.add({}, *base.digest()));
        REQUIRE(s.add({}, *tools.digest()));
        REQUIRE(s.add({}, image));
    }
    ops_setup(const ops_setup&) = delete;
    ops_setup& operator=(const ops_setup&) = delete;

    // a second store, to pull into
    uenv::store other_store() {
        return uenv::store::create(dir / "other").value();
    }

    fs::path dir;
    uenv::store s;
    uenv::layer base;
    uenv::layer tools;
    oci::digest image;
    reg::target where;
    std::shared_ptr<fixtures::mock_listing_state> state =
        std::make_shared<fixtures::mock_listing_state>();
    uenv::listing listing{fixtures::mock_listing{state}};
    const reg::endpoint at{.where = where, .objects = listing};
};

// the file system image of the layer in the store s, as text
std::string squashfs_of(uenv::store& s, const uenv::layer& l) {
    return util::read_file(*s.blob_file(*l.store.digest)).value();
}

} // namespace

TEST_CASE("registry push: an image, and a pull of it", "[registry][push]") {
    REQUIRE_REGISTRY();
    ops_setup o("push-image");
    auto w = reg::push(o.s, o.image, o.at, rules);
    REQUIRE(w);
    REQUIRE(w->repository == o.where.repository(n("app")).value());
    REQUIRE(w->digest == o.image);
    REQUIRE(w->tag.string().starts_with("2.0-v1-"));
    auto c = client_of(o.where, "app");
    REQUIRE(c.get_manifest(oci::reference::tag(w->tag)).value().digest ==
            o.image);
    // the image writes only to its own repository
    auto base = client_of(o.where, "base");
    REQUIRE_FALSE(base.list_tags());

    // the listing: prepare, then added
    REQUIRE(o.state->calls ==
            std::vector<std::string>{"prepare:app",
                                     fmt::format("added:{}", o.image)});
    const auto& rec = o.state->records.at(0);
    REQUIRE(rec.repository == w->repository.string());
    REQUIRE(rec.tag == w->tag.string());
    REQUIRE(rec.time);
    REQUIRE(rec.size > o.base.store.size + o.tools.store.size);

    // a second push writes the same objects
    REQUIRE(reg::push(o.s, o.image, o.at, rules));

    // a pull by label, with the listing that the push wrote
    auto other = o.other_store();
    std::vector<oci::digest> downloads;
    const reg::transfer t{.progress = [&](const reg::transfer_progress& p) {
        REQUIRE(p.what == reg::transfer_progress::step::download);
        if (std::ranges::find(downloads, p.blob) == downloads.end()) {
            downloads.push_back(p.blob);
        }
    }};
    auto d = reg::pull(o.at, query("app/2.0:v1"), other, t);
    REQUIRE(d);
    REQUIRE(*d == o.image);
    REQUIRE(std::set<oci::digest>(downloads.begin(), downloads.end()) ==
            std::set<oci::digest>{*o.base.store.digest, *o.tools.store.digest});
    auto loaded = other.load(o.image);
    REQUIRE(loaded);
    REQUIRE(loaded->object.label() == o.s.load(o.image).value().object.label());
    REQUIRE(squashfs_of(other, o.base) == squashfs_of(o.s, o.base));
    REQUIRE(squashfs_of(other, o.tools) == squashfs_of(o.s, o.tools));
    REQUIRE(other.images({}).value().size() == 1u);

    // a second pull downloads no file system image
    downloads.clear();
    REQUIRE(reg::pull(o.at, query("app/2.0:v1"), other, t));
    REQUIRE(downloads.empty());
}

TEST_CASE("registry push: a building block, and its referrers",
          "[registry][push]") {
    REQUIRE_REGISTRY();
    ops_setup o("push-block");
    auto block = reg::push(o.s, *o.base.digest(), o.at, rules);
    REQUIRE(block);
    REQUIRE(block->repository == o.where.repository(n("base")).value());
    REQUIRE(block->digest == *o.base.digest());

    // referrers of the building block: an SBOM travels with a compose, a
    // status does not
    REQUIRE(reg::attach(o.at, query("+base"), "uenv/sbom", "the parts", rules));
    REQUIRE(reg::attach(o.at, query("+base"), "uenv/status", "ok", rules));

    auto img = reg::push(o.s, o.image, o.at, rules);
    REQUIRE(img);
    auto c = client_of(o.where, "app");
    REQUIRE(referrer_types(c, *o.base.digest()) ==
            std::multiset<std::string>{sbom});
    REQUIRE(referrer_types(c, *o.tools.digest()).empty());
    REQUIRE(referrer_types(c, o.image).empty());

    // a pull of the building block by its label with the layer marker
    auto other = o.other_store();
    auto d = reg::pull(o.at, query("+base"), other);
    REQUIRE(d);
    REQUIRE(*d == *o.base.digest());
    REQUIRE(other.standalone_layers({}).value().size() == 1u);
}

TEST_CASE("registry push: errors", "[registry][push]") {
    REQUIRE_REGISTRY();
    ops_setup o("push-errors");
    SECTION("a tag that points at a different object") {
        auto w = reg::push(o.s, o.image, o.at, rules);
        REQUIRE(w);
        // a different image with the same label: its index at the tag
        const auto img =
            uenv::make_composed_image(
                std::nullopt, o.s.load(o.image).value().object.label(),
                "a different image", o.s.load(o.image).value().object.layers(),
                {}, std::nullopt)
                .value();
        const auto objects = uenv::oci_format::make_image_objects(img).value();
        for (const auto& b : objects.blobs()) {
            REQUIRE(o.s.put_bytes(b));
        }
        REQUIRE(o.s.add({}, objects.index.digest()));
        REQUIRE(reg::push(o.s, objects.index.digest(), o.at, rules));
        auto c = client_of(o.where, "app");
        REQUIRE(c.put_manifest(oci::reference::tag(w->tag),
                               std::string{objects.index.text()},
                               oci::media_type_index));
        auto again = reg::push(o.s, o.image, o.at, rules);
        REQUIRE_FALSE(again);
        REQUIRE_THAT(again.error(), Catch::Matchers::ContainsSubstring(
                                        "uenv does not change a tag"));
    }
    SECTION("a destination that refuses the name") {
        o.state->refused.insert("app");
        auto r = reg::push(o.s, o.image, o.at, rules);
        REQUIRE_FALSE(r);
        auto c = client_of(o.where, "app");
        REQUIRE_FALSE(c.list_tags());
    }
    SECTION("an object that is not in the store") {
        const auto none =
            oci::digest::sha256(util::sha256_string("not in the store"));
        REQUIRE_FALSE(reg::push(o.s, none, o.at, rules));
    }
    SECTION("a push that is stopped") {
        const reg::transfer t{.should_abort = [] { return true; }};
        auto r = reg::push(o.s, o.image, o.at, rules, t);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring("stopped"));
    }
}

TEST_CASE("registry push_layout", "[registry][push]") {
    REQUIRE_REGISTRY();
    ops_setup o("push-layout");
    // a layout of the image: its blobs, and an index.json with its entry
    const auto layout = o.dir / "layout";
    fs::create_directories(layout / "blobs" / "sha256");
    const auto blobs = o.s.blobs_of(o.image).value();
    for (const auto& d : blobs) {
        fs::copy_file(*o.s.blob_file(d), layout / "blobs" / "sha256" / d.hex());
    }
    const auto entry = o.s.load(o.image).value().descriptors.front();
    auto write_index = [&](std::vector<oci::descriptor> entries) {
        fixtures::write(
            layout / "index.json",
            oci::to_json(oci::image_index{.manifests = entries}).dump());
    };

    SECTION("one image") {
        write_index({entry});
        auto w = reg::push_layout(layout, o.at, rules);
        REQUIRE(w);
        REQUIRE(w->digest == o.image);
        REQUIRE(w->repository == o.where.repository(n("app")).value());
        auto c = client_of(o.where, "app");
        REQUIRE(c.get_manifest(oci::reference::tag(w->tag)));
    }
    SECTION("an index.json with two entries") {
        write_index({entry, entry});
        auto r = reg::push_layout(layout, o.at, rules);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("must list one"));
    }
    SECTION("a layout with no file system image") {
        write_index({entry});
        fs::remove(layout / "blobs" / "sha256" / o.base.store.digest->hex());
        auto r = reg::push_layout(layout, o.at, rules);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "has no file system image"));
    }
    SECTION("a blob that does not have its digest") {
        write_index({entry});
        const auto wrapper = o.s.load(o.image).value().descriptors.at(1);
        fixtures::write(layout / "blobs" / "sha256" / wrapper.digest.hex(),
                        "{}");
        REQUIRE_FALSE(reg::push_layout(layout, o.at, rules));
    }
    SECTION("a directory that is not a layout") {
        REQUIRE_FALSE(reg::push_layout(o.dir / "none", o.at, rules));
    }
}

TEST_CASE("registry pull: errors", "[registry][pull]") {
    REQUIRE_REGISTRY();
    ops_setup o("pull-errors");
    REQUIRE(reg::push(o.s, o.image, o.at, rules));
    auto other = o.other_store();
    SECTION("an exact object needs no listing") {
        o.state->records.clear();
        auto d =
            reg::pull(o.at,
                      reg::exact_object{
                          .repository = o.where.repository(n("app")).value(),
                          .reference = oci::reference::digest(o.image)},
                      other);
        REQUIRE(d);
        REQUIRE(*d == o.image);
    }
    SECTION("a listing that gives a different image") {
        o.state->records.at(0).label.release = n("v9");
        auto r = reg::pull(o.at, query("app/2.0:v9"), other);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "the listing is not correct"));
        REQUIRE(other.images({}).value().empty());
        REQUIRE_FALSE(other.has_blob(*o.base.store.digest));
    }
    SECTION("a pull that is stopped records nothing") {
        const reg::transfer t{.should_abort = [] { return true; }};
        auto r = reg::pull(o.at, query("app/2.0:v1"), other, t);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring("stopped"));
        REQUIRE(other.images({}).value().empty());
    }
    SECTION("no match") {
        auto r = reg::pull(o.at, query("none"), other);
        REQUIRE_FALSE(r);
        REQUIRE(r.error() == "no image matches 'none'");
    }
}

TEST_CASE("registry remove", "[registry][remove]") {
    REQUIRE_REGISTRY();
    ops_setup o("remove");
    auto img = reg::push(o.s, o.image, o.at, rules);
    REQUIRE(img);
    auto block = reg::push(o.s, *o.base.digest(), o.at, rules);
    REQUIRE(block);
    auto app = client_of(o.where, "app");
    auto base = client_of(o.where, "base");

    SECTION("an image, by its label") {
        o.state->calls.clear();
        auto r = reg::remove(o.at, query("app/2.0:v1"));
        REQUIRE(r);
        REQUIRE(r->digest == o.image);
        REQUIRE(r->repository == o.where.repository(n("app")).value());
        REQUIRE_FALSE(app.get_manifest(oci::reference::tag(img->tag)));
        // the building block of a layer of the image is not deleted
        REQUIRE(base.get_manifest(oci::reference::tag(block->tag)));
        REQUIRE(o.state->calls ==
                std::vector<std::string>{"find",
                                         fmt::format("deleted:{}", o.image)});
    }
    SECTION("a building block, with the layer marker") {
        // with no marker, the label is of an image
        auto none = reg::remove(o.at, query("base"));
        REQUIRE_FALSE(none);
        REQUIRE(none.error() == "no image matches 'base'");
        auto r = reg::remove(o.at, query("+base"));
        REQUIRE(r);
        REQUIRE(r->digest == *o.base.digest());
        REQUIRE_FALSE(base.get_manifest(oci::reference::tag(block->tag)));
        // the image keeps its copy of the layer
        REQUIRE(app.get_manifest(oci::reference::digest(*o.base.digest())));
        REQUIRE(app.get_manifest(oci::reference::tag(img->tag)));
    }
    SECTION("an exact object") {
        o.state->calls.clear();
        auto r = reg::remove(
            o.at,
            reg::exact_object{.repository = img->repository,
                              .reference = oci::reference::tag(img->tag)});
        REQUIRE(r);
        REQUIRE(r->digest == o.image);
        REQUIRE_FALSE(app.get_manifest(oci::reference::digest(o.image)));
        REQUIRE(o.state->calls.back() == fmt::format("deleted:{}", o.image));
    }
    SECTION("a listing that gives a layer for the label of an image") {
        auto rec = o.state->records.at(1);
        REQUIRE(rec.kind == uenv::object_record::kind_t::layer);
        rec.kind = uenv::object_record::kind_t::image;
        o.state->records = {rec};
        auto r = reg::remove(o.at, query("base"));
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "the listing is not correct"));
        REQUIRE(base.get_manifest(oci::reference::tag(block->tag)));
    }
    SECTION("a layer that an image in its repository uses") {
        // the layer of the image app in the repository of app: as a building
        // block app would be
        auto r = reg::remove(
            o.at, reg::exact_object{
                      .repository = img->repository,
                      .reference = oci::reference::digest(*o.base.digest())});
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "the image app/2.0:v1"));
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "delete the image first"));
        REQUIRE(app.get_manifest(oci::reference::digest(*o.base.digest())));
    }
}

TEST_CASE("registry attach", "[registry][attach]") {
    REQUIRE_REGISTRY();
    ops_setup o("attach");
    REQUIRE(reg::push(o.s, o.image, o.at, rules));
    auto app = client_of(o.where, "app");

    SECTION("a status of an image") {
        auto r = reg::attach(o.at, query("app/2.0:v1"), "uenv/status",
                             R"({"status": "deprecated"})", rules);
        REQUIRE(r);
        REQUIRE(r->artifact_type == status);
        REQUIRE(referrer_types(app, o.image) ==
                std::multiset<std::string>{status});
        auto m = oci::parse_manifest(
            app.get_manifest(oci::reference::digest(r->digest)).value().body);
        REQUIRE(m);
        REQUIRE(m->subject->digest == o.image);
        REQUIRE(m->subject->media_type == oci::media_type_index);
        REQUIRE(app.get_blob(m->layers.at(0).digest).value() ==
                R"({"status": "deprecated"})");
        // the same referrer again: the same manifest
        auto again = reg::attach(o.at, query("app/2.0:v1"), "uenv/status",
                                 R"({"status": "deprecated"})", rules);
        REQUIRE(again);
        REQUIRE(again->digest == r->digest);
        REQUIRE(referrer_types(app, o.image).size() == 1u);
    }
    SECTION("an SBOM of a layer") {
        auto r = reg::attach(
            o.at,
            reg::exact_object{
                .repository = o.where.repository(n("app")).value(),
                .reference = oci::reference::digest(*o.base.digest())},
            "uenv/sbom", "the parts", rules);
        REQUIRE(r);
        REQUIRE(referrer_types(app, *o.base.digest()) ==
                std::multiset<std::string>{sbom});
    }
    SECTION("a kind that the rule does not allow for the subject") {
        auto r = reg::attach(o.at, query("app/2.0:v1"), "uenv/sbom",
                             "the parts", rules);
        REQUIRE_FALSE(r);
        REQUIRE(r.error() ==
                "a referrer of the kind 'uenv/sbom' can not be attached to an "
                "image");
    }
    SECTION("a kind with no rule") {
        auto r =
            reg::attach(o.at, query("app/2.0:v1"), "uenv/other", "x", rules);
        REQUIRE_FALSE(r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "no rule for the kind of referrer"));
        REQUIRE(referrer_types(app, o.image).empty());
    }
}
