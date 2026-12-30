// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// The tests of registry::copy, on zot registries (see zot_fixtures.h). Each
// test uses repositories of its own. Without zot, the tests SKIP.

#include <filesystem>
#include <optional>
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
#include <util/fs.h>
#include <util/sha.h>
#include <util/url.h>

#include "listing_fixtures.h"
#include "store_fixtures.h"
#include "zot_fixtures.h"

namespace {

using fixtures::n;
namespace reg = uenv::registry;

oci::repository repo(std::string_view text) {
    auto r = oci::repository::parse(text);
    REQUIRE(r);
    return *r;
}

oci::client client_of(const util::url& origin, const oci::repository& r) {
    auto c = oci::client::create(origin, r);
    REQUIRE(c);
    return std::move(*c);
}

// the target of a registry with the prefix
reg::target target_of(const std::string& base, std::string_view prefix) {
    return {
        .name = base, .origin = *util::parse_url(base), .prefix = repo(prefix)};
}

// Push the objects of a layer to the repository of c: its file system image, a
// file with the text content, its layer config and its layer manifest.
uenv::layer push_layer(oci::client& c, const std::filesystem::path& dir,
                       const char* name, const char* mount,
                       const std::string& content) {
    const auto file = dir / name;
    fixtures::write(file, content);
    const auto hex = util::sha256_file(file);
    REQUIRE(hex);
    const uenv::storage st{.size = content.size(),
                           .digest = oci::digest::sha256(*hex),
                           .file = file};
    const auto cfg = fixtures::layer_config(name, mount);
    const auto o = uenv::oci_format::make_layer_objects(cfg, st).value();
    REQUIRE(c.put_blob(*st.digest, file));
    REQUIRE(c.put_blob_bytes(o.config.digest(), std::string{o.config.text()}));
    REQUIRE(c.put_manifest(oci::reference::digest(o.manifest.digest()),
                           std::string{o.manifest.text()}));
    return uenv::layer::make(cfg, st,
                             uenv::oci_format::layer_descriptor(o.manifest))
        .value();
}

// a building block: the layer, with its tag
struct pushed_layer {
    uenv::layer layer;
    oci::tag tag;
};

pushed_layer push_building_block(oci::client& c,
                                 const std::filesystem::path& dir,
                                 const char* name, const char* mount,
                                 const std::string& content) {
    auto l = push_layer(c, dir, name, mount, content);
    const auto d = *l.digest();
    const auto body = c.get_manifest(oci::reference::digest(d)).value().body;
    auto tag = uenv::oci_format::make_tag(l.label, d).value();
    REQUIRE(c.put_manifest(oci::reference::tag(tag), body));
    return {std::move(l), std::move(tag)};
}

// an image in the repository of c, with its tag
struct pushed_image {
    uenv::composed_image image;
    oci::digest digest;
    oci::tag tag;
    // the descriptor of the index, a subject of referrers
    oci::descriptor descriptor;
};

pushed_image push_image(oci::client& c, const char* name,
                        std::vector<uenv::named_layer> layers) {
    auto img =
        uenv::make_composed_image(std::nullopt,
                                  {.name = n(name),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}},
                                  "", std::move(layers), {}, std::nullopt)
            .value();
    const auto o = uenv::oci_format::make_image_objects(img).value();
    for (const auto* b : {&o.config, &o.empty}) {
        REQUIRE(c.put_blob_bytes(b->digest(), std::string{b->text()}));
    }
    REQUIRE(c.put_manifest(oci::reference::digest(o.wrapper.digest()),
                           std::string{o.wrapper.text()}));
    auto tag =
        uenv::oci_format::make_tag(img.label(), o.index.digest()).value();
    REQUIRE(c.put_manifest(oci::reference::tag(tag),
                           std::string{o.index.text()}, oci::media_type_index));
    return {.image = std::move(img),
            .digest = o.index.digest(),
            .tag = std::move(tag),
            .descriptor =
                o.index.descriptor_of(std::string{oci::media_type_index})};
}

// attach a referrer of the artifact type to the subject, in the repository of
// c. Its config is the empty blob, which the repository must have.
void attach(oci::client& c, const oci::descriptor& subject,
            std::string_view artifact_type, const std::string& content) {
    const auto b = oci::blob::make(content);
    REQUIRE(c.put_blob_bytes(b.digest(), content));
    REQUIRE(c.put_blob_bytes(oci::empty_config_descriptor().digest,
                             std::string{oci::empty_config_body}));
    oci::manifest m{.artifact_type = std::string{artifact_type},
                    .layers = {b.descriptor_of("text/plain")},
                    .subject = oci::descriptor{.media_type = subject.media_type,
                                               .digest = subject.digest,
                                               .size = subject.size}};
    const auto body = oci::serialize_manifest(m);
    REQUIRE(c.put_manifest(
        oci::reference::digest(oci::blob::make(body).digest()), body));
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

const std::string sbom = "application/spdx+json";
const std::string signature = "application/vnd.dev.sigstore.bundle.v0.3+json";
const std::string status = "application/vnd.uenv.status.v1+json";

// the rules of the examples: an SBOM of a layer travels with a copy and a
// compose, a signature only with a copy, and a status never
const std::vector<uenv::referrer_rule> rules{
    {.name = "uenv/sbom",
     .artifact_type = sbom,
     .subjects = {uenv::referrer_subject::layer},
     .travel = {uenv::referrer_op::copy, uenv::referrer_op::compose}},
    {.name = "uenv/signature",
     .artifact_type = signature,
     .subjects = {uenv::referrer_subject::image},
     .travel = {uenv::referrer_op::copy}},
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

// An image in a source repository, and a destination: each test makes one,
// with repositories of its own. The endpoints refer to the listings of the
// setup, so it can not be copied or moved.
struct copy_setup {
    // the image app/2.0:v1@daint, of the layers base and tools, in
    // <name>/src/app. dst is <name>/dst, in the registry dst_base.
    copy_setup(const std::string& base, std::string_view name,
               const std::string& dst_base)
        : src(target_of(base, fmt::format("{}/src", name))),
          dst(target_of(dst_base, fmt::format("{}/dst", name))),
          src_client(client_of(src.origin, src.repository(n("app")).value())),
          dir(util::make_temp_dir().value()),
          base_layer(push_layer(src_client, dir, "base", "/user-environment",
                                fmt::format("the base of {}", name))),
          tools_layer(push_layer(src_client, dir, "tools", "/user-tools",
                                 fmt::format("the tools of {}", name))),
          image(push_image(src_client, "app",
                           {{.alias = n("base"),
                             .mount = fixtures::mp("/user-environment"),
                             .layer = base_layer},
                            {.alias = n("tools"),
                             .mount = fixtures::mp("/user-tools"),
                             .layer = tools_layer}})) {
        auto rec = uenv::object_record_of(image.image, image.digest);
        rec.repository = src.repository(n("app"))->string();
        rec.tag = image.tag.string();
        src_state->records.push_back(rec);
    }
    copy_setup(const copy_setup&) = delete;
    copy_setup& operator=(const copy_setup&) = delete;

    oci::client dst_client(const char* name) const {
        return client_of(dst.origin, dst.repository(n(name)).value());
    }

    reg::target src;
    reg::target dst;
    oci::client src_client;
    std::filesystem::path dir;
    uenv::layer base_layer;
    uenv::layer tools_layer;
    pushed_image image;

    // what the listings were given, and what they hold
    std::shared_ptr<fixtures::mock_listing_state> src_state =
        std::make_shared<fixtures::mock_listing_state>();
    std::shared_ptr<fixtures::mock_listing_state> dst_state =
        std::make_shared<fixtures::mock_listing_state>();
    uenv::listing src_listing{fixtures::mock_listing{src_state}};
    uenv::listing dst_listing{fixtures::mock_listing{dst_state}};
    const reg::endpoint from{.where = src, .objects = src_listing};
    const reg::endpoint to{.where = dst, .objects = dst_listing};
};

#define REQUIRE_REGISTRY()                                                     \
    if (fixtures::registry_base().empty()) {                                   \
        SKIP("no zot binary available for the registry tests");                \
    }

} // namespace

TEST_CASE("registry copy: an image to a repository of the same registry",
          "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    copy_setup s(base, "copy-same", base);
    attach(s.src_client, s.image.descriptor, signature, "signed");
    attach(s.src_client, s.image.descriptor, status, "ok");
    attach(s.src_client, *s.base_layer.manifest, sbom, "the parts of base");
    attach(s.src_client, *s.base_layer.manifest, status, "ok");

    auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules);
    REQUIRE(r);
    // the same object, with the same tag, in the repository of its name
    REQUIRE(r->digest == s.image.digest);
    REQUIRE(r->tag == s.image.tag);
    REQUIRE(r->repository.string() == "copy-same/dst/app");
    auto dst = s.dst_client("app");
    auto got = dst.get_manifest(oci::reference::tag(r->tag));
    REQUIRE(got);
    REQUIRE(got->digest == s.image.digest);

    // the referrers that travel with a copy
    REQUIRE(referrer_types(dst, s.image.digest) ==
            std::multiset<std::string>{signature});
    REQUIRE(referrer_types(dst, *s.base_layer.digest()) ==
            std::multiset<std::string>{sbom});
    REQUIRE(referrer_types(dst, *s.tools_layer.digest()).empty());

    // the listings: a lookup in the source, and the writes in the
    // destination
    REQUIRE(s.src_state->calls == std::vector<std::string>{"find"});
    REQUIRE(s.dst_state->calls ==
            std::vector<std::string>{"prepare:app",
                                     fmt::format("added:{}", s.image.digest)});
    const auto& rec = s.dst_state->records.at(0);
    REQUIRE(rec.kind == uenv::object_record::kind_t::image);
    REQUIRE(rec.label == s.image.image.label());
    REQUIRE(rec.repository == "copy-same/dst/app");
    REQUIRE(rec.tag == r->tag.string());
    REQUIRE(rec.time);
    REQUIRE(rec.layers.size() == 2u);
    // the two file system images are part of the size
    REQUIRE(rec.size > s.base_layer.store.size + s.tools_layer.store.size);

    // a second copy writes the same objects, and the referrers once
    auto again = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules);
    REQUIRE(again);
    REQUIRE(again->digest == r->digest);
    REQUIRE(referrer_types(dst, s.image.digest) ==
            std::multiset<std::string>{signature});
}

TEST_CASE("registry copy: a new release and a new system", "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    copy_setup s(base, "copy-relabel", base);
    attach(s.src_client, s.image.descriptor, signature, "signed");
    attach(s.src_client, *s.base_layer.manifest, sbom, "the parts of base");
    attach(s.src_client, *s.base_layer.manifest, status, "ok");
    // a signature travels with a copy, and not with a compose
    attach(s.src_client, *s.base_layer.manifest, signature, "base is signed");

    const uenv::label_fields relabel{.release = n("v2"),
                                     .meta = {{n("system"), "santis"}}};
    auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, relabel, rules);
    REQUIRE(r);
    // a new image, with the same layers
    REQUIRE(r->digest != s.image.digest);
    REQUIRE(r->tag.string().starts_with("2.0-v2-"));
    auto dst = s.dst_client("app");
    auto index = dst.get_manifest(oci::reference::tag(r->tag));
    REQUIRE(index);
    REQUIRE(index->digest == r->digest);
    auto entries = uenv::oci_format::parse_image_index(index->body);
    REQUIRE(entries);
    std::set<std::string> layers;
    for (const auto& e : entries->layers) {
        layers.insert(e.manifest.digest.string());
    }
    REQUIRE(layers == std::set<std::string>{s.base_layer.digest()->string(),
                                            s.tools_layer.digest()->string()});
    // the image config has the new label
    auto wrapper =
        dst.get_manifest(oci::reference::digest(entries->wrapper.digest));
    REQUIRE(wrapper);
    auto w = uenv::oci_format::parse_wrapper_manifest(wrapper->body);
    REQUIRE(w);
    const auto file = s.dir / "config";
    REQUIRE(dst.get_blob_to_file(w->config.digest, file));
    auto cfg =
        uenv::oci_format::parse_image_config(util::read_file(file).value());
    REQUIRE(cfg);
    REQUIRE(cfg->label.release == n("v2"));
    REQUIRE(cfg->label.meta.at(n("system")) == "santis");
    REQUIRE(cfg->label.version == n("2.0"));

    // no referrer of the image, and the referrers of a layer that travel with
    // a compose
    REQUIRE(referrer_types(dst, r->digest).empty());
    REQUIRE(referrer_types(dst, s.image.digest).empty());
    REQUIRE(referrer_types(dst, *s.base_layer.digest()) ==
            std::multiset<std::string>{sbom});

    // the listing has the new image
    const auto& rec = s.dst_state->records.at(0);
    REQUIRE(rec.digest == r->digest);
    REQUIRE(rec.label.release == n("v2"));
    REQUIRE(rec.label.meta.at(n("system")) == "santis");

    // fields that do not change the label: the same image
    auto same = reg::copy(s.from, query("app/2.0:v1"), s.to,
                          {.release = n("v1")}, rules);
    REQUIRE(same);
    REQUIRE(same->digest == s.image.digest);

    // a new name: the repository of the name
    auto renamed = reg::copy(s.from, query("app/2.0:v1"), s.to,
                             {.name = n("other")}, rules);
    REQUIRE(renamed);
    REQUIRE(renamed->repository.string() == "copy-relabel/dst/other");
    REQUIRE(s.dst_state->calls.at(4) == "prepare:other");
}

TEST_CASE("registry copy: a new image has each of its blobs",
          "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    // no referrers, which would also write the empty blob
    copy_setup s(base, "copy-blobs", base);
    auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {.release = n("v2")},
                       rules);
    REQUIRE(r);
    auto dst = s.dst_client("app");
    auto index = dst.get_manifest(oci::reference::digest(r->digest)).value();
    auto entries = uenv::oci_format::parse_image_index(index.body).value();
    auto wrapper =
        dst.get_manifest(oci::reference::digest(entries.wrapper.digest))
            .value();
    auto w = uenv::oci_format::parse_wrapper_manifest(wrapper.body).value();
    std::vector<oci::digest> blobs{
        w.config.digest, oci::empty_config_descriptor().digest,
        *s.base_layer.store.digest, *s.tools_layer.store.digest};
    for (const auto& d : blobs) {
        INFO(d.string());
        REQUIRE(dst.blob_exists(d).value());
    }
}

TEST_CASE("registry copy: a building block", "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    auto src = target_of(base, "copy-layer/src");
    auto dst = target_of(base, "copy-layer/dst");
    auto c = client_of(src.origin, src.repository(n("netstack")).value());
    auto dir = util::make_temp_dir().value();
    auto bb =
        push_building_block(c, dir, "netstack", "/user-tools", "netstack");
    attach(c, *bb.layer.manifest, sbom, "the parts of netstack");
    attach(c, *bb.layer.manifest, status, "ok");

    fixtures::mock_listing src_state;
    fixtures::mock_listing dst_state;
    auto rec = uenv::object_record_of(bb.layer, *bb.layer.digest());
    rec.repository = src.repository(n("netstack"))->string();
    src_state.state->records.push_back(rec);
    uenv::listing src_listing{src_state};
    uenv::listing dst_listing{dst_state};
    const reg::endpoint from{.where = src, .objects = src_listing};
    const reg::endpoint to{.where = dst, .objects = dst_listing};

    // a label with no marker refers to an image
    auto image = reg::copy(from, query("netstack/1.0:v1"), to, {}, rules);
    REQUIRE(!image);
    REQUIRE_THAT(image.error(),
                 Catch::Matchers::ContainsSubstring("no image matches"));

    auto r = reg::copy(from, query("+netstack/1.0:v1"), to, {}, rules);
    REQUIRE(r);
    REQUIRE(r->digest == *bb.layer.digest());
    REQUIRE(r->tag == bb.tag);
    auto d = client_of(dst.origin, dst.repository(n("netstack")).value());
    REQUIRE(d.get_manifest(oci::reference::tag(bb.tag)));
    REQUIRE(referrer_types(d, *bb.layer.digest()) ==
            std::multiset<std::string>{sbom});
    const auto& added = dst_state.state->records.at(0);
    REQUIRE(added.kind == uenv::object_record::kind_t::layer);
    REQUIRE(added.building_block);

    // the label of a layer can not be changed
    auto changed = reg::copy(from, query("+netstack/1.0:v1"), to,
                             {.release = n("v2")}, rules);
    REQUIRE(!changed);
    REQUIRE_THAT(changed.error(),
                 Catch::Matchers::ContainsSubstring("is a layer"));
}

TEST_CASE("registry copy: an exact object needs no listing",
          "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    copy_setup s(base, "copy-exact", base);
    s.src_state->records.clear();
    const auto src_repo = s.src.repository(n("app")).value();
    auto from = s.from;
    // a full reference has the whole repository in the object
    from.where.prefix.reset();
    for (const auto& ref : {oci::reference::tag(s.image.tag),
                            oci::reference::digest(s.image.digest)}) {
        auto r = reg::copy(
            from, reg::exact_object{.repository = src_repo, .reference = ref},
            s.to, {}, rules);
        REQUIRE(r);
        REQUIRE(r->digest == s.image.digest);
    }
    REQUIRE(s.src_state->calls.empty());
}

TEST_CASE("registry copy: errors", "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();

    SECTION("a tag that points at a different object") {
        copy_setup s(base, "copy-tag", base);
        auto dst = s.dst_client("app");
        const std::string other =
            R"({"schemaVersion":2,"mediaType":"application/vnd.oci.image.index.v1+json","manifests":[]})";
        REQUIRE(dst.put_manifest(oci::reference::tag(s.image.tag), other,
                                 oci::media_type_index));
        auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "uenv does not change a tag"));
        REQUIRE(s.dst_state->calls.empty());
    }
    SECTION("a listing that gives a different image") {
        copy_setup s(base, "copy-wrong", base);
        auto& rec = s.src_state->records.at(0);
        rec.label.release = n("v9");
        auto r = reg::copy(s.from, query("app/2.0:v9"), s.to, {}, rules);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring(
                                    "the listing is not correct"));
    }
    SECTION("a label that matches more than one image") {
        copy_setup s(base, "copy-two", base);
        auto rec = s.src_state->records.at(0);
        rec.digest = fixtures::digest('a');
        s.src_state->records.push_back(rec);
        auto r = reg::copy(s.from, query("app"), s.to, {}, rules);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("give the id"));
    }
    SECTION("a destination that refuses the name") {
        copy_setup s(base, "copy-refused", base);
        s.dst_state->refused.insert("app");
        auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("no right to write"));
        // nothing was written
        auto dst = s.dst_client("app");
        REQUIRE(!dst.get_manifest(oci::reference::tag(s.image.tag)));
    }
    SECTION("a name that is not a repository name") {
        copy_setup s(base, "copy-name", base);
        auto r = reg::copy(s.from, query("app/2.0:v1"), s.to,
                           {.name = n("App")}, rules);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("lowercase"));
    }
}

TEST_CASE("registry copy: between two registries", "[registry][copy]") {
    REQUIRE_REGISTRY();
    const auto& base = fixtures::registry_base();
    const auto& other = fixtures::second_registry_base();
    if (other.empty()) {
        SKIP("no second zot registry");
    }

    SECTION("the blobs are downloaded and uploaded") {
        copy_setup s(base, "copy-two-registries", other);
        attach(s.src_client, *s.base_layer.manifest, sbom, "the parts of base");
        std::set<std::pair<int, std::string>> steps;
        const reg::transfer t{.progress = [&](const reg::transfer_progress& p) {
            steps.emplace(static_cast<int>(p.what), p.blob.string());
            REQUIRE(p.done <= p.total);
        }};
        auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules, t);
        REQUIRE(r);
        REQUIRE(r->digest == s.image.digest);
        auto dst = s.dst_client("app");
        REQUIRE(dst.get_manifest(oci::reference::tag(r->tag)));
        REQUIRE(referrer_types(dst, *s.base_layer.digest()) ==
                std::multiset<std::string>{sbom});
        // the file system image of each layer went through this client
        for (const auto* l : {&s.base_layer, &s.tools_layer}) {
            const auto d = l->store.digest->string();
            REQUIRE(steps.contains(
                {static_cast<int>(reg::transfer_progress::step::download), d}));
            REQUIRE(steps.contains(
                {static_cast<int>(reg::transfer_progress::step::upload), d}));
        }
        // a second copy finds each blob in the destination
        steps.clear();
        REQUIRE(reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules, t));
        REQUIRE(steps.empty());
    }
    SECTION("a copy that is stopped") {
        copy_setup s(base, "copy-stopped", other);
        const reg::transfer t{.should_abort = [] { return true; }};
        auto r = reg::copy(s.from, query("app/2.0:v1"), s.to, {}, rules, t);
        REQUIRE(!r);
        REQUIRE_THAT(r.error(), Catch::Matchers::ContainsSubstring("stopped"));
        auto dst = s.dst_client("app");
        REQUIRE(!dst.get_manifest(oci::reference::tag(s.image.tag)));
    }
}
