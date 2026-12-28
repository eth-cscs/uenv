// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/view.h>
#include <util/envvars.h>

#include "model_fixtures.h"

using namespace fixtures;
using json = nlohmann::json;
namespace of = uenv::oci_format;

namespace {

std::string text_of(const oci::blob& b) {
    const auto bytes = b.bytes();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

oci::digest sha256(std::string_view hex) {
    return oci::digest::parse(fmt::format("sha256:{}", hex)).value();
}

envvars::patch prepend(const char* var, const char* value) {
    envvars::patch p;
    p.update_prefix_path(var, {envvars::update_kind::prepend, {value}});
    return p;
}

uenv::config shared(const char* name, const char* version,
                    const char* description,
                    std::map<uenv::name, std::string> meta) {
    return {.name = n(name),
            .version = n(version),
            .release = n("v1"),
            .description = description,
            .meta = std::move(meta)};
}

// the layer configs and the image config of the example in the design of the
// format: the layers prgenv-gnu and tools, and the image my-env
uenv::layer_config prgenv_gnu_config() {
    return uenv::layer_config::make(
               shared("prgenv-gnu", "25.6",
                      "GNU compiler, MPI and common libraries",
                      {{n("uarch"), "zen2"}, {n("built-on"), "eiger"}}),
               mp("/user-environment"), false, false,
               {{n("prgenv"),
                 {.env = prepend("PATH", "/user-environment/env/prgenv/bin")}},
                {n("modules"),
                 {.env = prepend("MODULEPATH", "/user-environment/modules")}}},
               n("prgenv"))
        .value();
}

uenv::layer_config tools_config() {
    return uenv::layer_config::make(
               shared("tools", "1.0", "uv-based Python tools",
                      {{n("uarch"), "zen2"}, {n("built-on"), "eiger"}}),
               mp("/user-environment/tools"), true, false,
               {{n("tools"), {.env = prepend("PATH", "@uenv-root@/bin")}}},
               n("tools"))
        .value();
}

of::image_config my_env_config() {
    envvars::patch dev_env;
    dev_env.update_scalar("MY_TOOLS_ROOT", "/user-environment/tools");
    return of::image_config::make(
               shared("my-env", "1.0", "compilers and my tools",
                      {{n("uarch"), "zen2"}, {n("system"), "eiger"}}),
               {{n("dev"),
                 {.include = {{n("prgenv-gnu"), n("prgenv")},
                              {n("tools"), n("tools")}},
                  .env = dev_env}},
                {n("modules"), {.include = {{n("prgenv-gnu"), n("modules")}}}}},
               n("dev"))
        .value();
}

template <typename Config> oci::blob encoded(const Config& c) {
    return of::encode(of::to_json(c).value()).value();
}

// the JSON of a layer config as text, with one field replaced or removed
std::string layer_with(const char* key, std::optional<json> value) {
    auto j = of::to_json(prgenv_gnu_config()).value();
    if (value) {
        j[key] = *value;
    } else {
        j.erase(key);
    }
    return j.dump();
}

std::string image_with(const char* key, std::optional<json> value) {
    auto j = of::to_json(my_env_config()).value();
    if (value) {
        j[key] = *value;
    } else {
        j.erase(key);
    }
    return j.dump();
}

// the JSON of a config as text, with other views and no default view
std::string layer_with_views(json views) {
    auto j = of::to_json(prgenv_gnu_config()).value();
    j["views"] = std::move(views);
    j.erase("default_view");
    return j.dump();
}

std::string image_with_views(json views) {
    auto j = of::to_json(my_env_config()).value();
    j["views"] = std::move(views);
    j.erase("default_view");
    return j.dump();
}

} // namespace

//
// known digests: a change of the encoding can not pass without notice. The
// expected bytes were made with Python, json.dumps(sort_keys=True,
// separators=(',', ':')), which is JCS for these objects: they have only ASCII
// strings, booleans and objects.
//

TEST_CASE("oci_format: the layer config of prgenv-gnu", "[oci_format]") {
    const auto b = encoded(prgenv_gnu_config());
    REQUIRE(
        text_of(b) ==
        R"({"default_view":"prgenv","description":"GNU compiler, MPI and common libraries","meta":{"built-on":"eiger","uarch":"zen2"},"mount":"/user-environment","name":"prgenv-gnu","overlay":false,"release":"v1","relocatable":false,"version":"25.6","views":{"modules":{"env":{"list":{"MODULEPATH":[{"op":"prepend","value":["/user-environment/modules"]}]}}},"prgenv":{"env":{"list":{"PATH":[{"op":"prepend","value":["/user-environment/env/prgenv/bin"]}]}}}}})");
    REQUIRE(b.digest() == sha256("6d324ce6f875044302014f880215ff63"
                                 "0464b968cec8bed84646a259f365cbd1"));
}

TEST_CASE("oci_format: the layer config of tools", "[oci_format]") {
    const auto b = encoded(tools_config());
    REQUIRE(
        text_of(b) ==
        R"({"default_view":"tools","description":"uv-based Python tools","meta":{"built-on":"eiger","uarch":"zen2"},"mount":"/user-environment/tools","name":"tools","overlay":false,"release":"v1","relocatable":true,"version":"1.0","views":{"tools":{"env":{"list":{"PATH":[{"op":"prepend","value":["@uenv-root@/bin"]}]}}}}})");
    REQUIRE(b.digest() == sha256("f75f71b889bb52d058cec12c72a3a09a"
                                 "5dab98d69d8fc27205c72633712a8993"));
}

TEST_CASE("oci_format: the image config of my-env", "[oci_format]") {
    const auto b = encoded(my_env_config());
    REQUIRE(
        text_of(b) ==
        R"({"default_view":"dev","description":"compilers and my tools","meta":{"system":"eiger","uarch":"zen2"},"name":"my-env","release":"v1","version":"1.0","views":{"dev":{"env":{"scalar":{"MY_TOOLS_ROOT":"/user-environment/tools"}},"include":["prgenv-gnu:prgenv","tools:tools"]},"modules":{"include":["prgenv-gnu:modules"]}}})");
    REQUIRE(b.digest() == sha256("cc0a815f1750c9c32c44fbfa4989451a"
                                 "f1eddb5325a8a8dc2dc07e5eb259a815"));
}

//
// the manifests and the index of the example
//

namespace {

const oci::digest squashfs_a = sha256(std::string(64, 'a'));
const oci::digest squashfs_b = sha256(std::string(64, 'b'));

oci::blob encoded_manifest(const oci::manifest& m) {
    return of::encode(m).value();
}

oci::blob prgenv_gnu_manifest() {
    return encoded_manifest(of::make_layer_manifest(
        encoded(prgenv_gnu_config()), squashfs_a, 1048576));
}

oci::blob tools_manifest() {
    return encoded_manifest(
        of::make_layer_manifest(encoded(tools_config()), squashfs_b, 65536));
}

oci::blob my_env_wrapper() {
    return encoded_manifest(
        of::make_wrapper_manifest(encoded(my_env_config())));
}

// the layer entries of my-env, in the order of the index
std::vector<of::index_entry> my_env_layers() {
    return {{of::layer_descriptor(prgenv_gnu_manifest()), n("prgenv-gnu"),
             mp("/user-environment")},
            {of::layer_descriptor(tools_manifest()), n("tools"),
             mp("/user-environment/tools")}};
}

oci::image_index my_env_index() {
    return of::make_index(of::wrapper_descriptor(my_env_wrapper()),
                          my_env_layers())
        .value();
}

// the JSON of an object as text, after a change to its JSON
template <typename T, typename F> std::string changed(const T& object, F&& f) {
    auto j = json::parse(oci::to_json(object).dump());
    f(j);
    return j.dump();
}

} // namespace

TEST_CASE("oci_format: the layer manifests of the example", "[oci_format]") {
    const auto l1 = prgenv_gnu_manifest();
    REQUIRE(
        text_of(l1) ==
        R"({"artifactType":"application/vnd.uenv.layer.v1","config":{"digest":"sha256:6d324ce6f875044302014f880215ff630464b968cec8bed84646a259f365cbd1","mediaType":"application/vnd.uenv.layer-config.v1+json","size":447},"layers":[{"digest":"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","mediaType":"application/vnd.uenv.squashfs.v1","size":1048576}],"mediaType":"application/vnd.oci.image.manifest.v1+json","schemaVersion":2})");
    REQUIRE(l1.digest() == sha256("e3fa87c61fe9f5cfbe31bcc87312474f"
                                  "ef759cf8eb0862f7e1c2cc888c6ef11e"));
    const auto l2 = tools_manifest();
    REQUIRE(l2.digest() == sha256("be3735aa1d04f0d24a4b666801de3fdd"
                                  "f3dc3af7f30409ead0cd31ad9af708fb"));
    REQUIRE(l2.size() == 440u);
}

TEST_CASE("oci_format: the wrapper manifest and the index of the example",
          "[oci_format]") {
    const auto w = my_env_wrapper();
    REQUIRE(
        text_of(w) ==
        R"({"artifactType":"application/vnd.uenv.image-config.v1","config":{"digest":"sha256:cc0a815f1750c9c32c44fbfa4989451af1eddb5325a8a8dc2dc07e5eb259a815","mediaType":"application/vnd.uenv.image-config.v1+json","size":319},"layers":[{"data":"e30=","digest":"sha256:44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a","mediaType":"application/vnd.oci.empty.v1+json","size":2}],"mediaType":"application/vnd.oci.image.manifest.v1+json","schemaVersion":2})");
    REQUIRE(w.digest() == sha256("519804977c0511a2801a243542e9f5e2"
                                 "72e4302f4bf71b6d53876bf1b3788b66"));

    const auto i = of::encode(my_env_index()).value();
    REQUIRE(
        text_of(i) ==
        R"({"artifactType":"application/vnd.uenv.image.v1","manifests":[{"artifactType":"application/vnd.uenv.image-config.v1","digest":"sha256:519804977c0511a2801a243542e9f5e272e4302f4bf71b6d53876bf1b3788b66","mediaType":"application/vnd.oci.image.manifest.v1+json","size":458},{"annotations":{"vnd.uenv.layer":"prgenv-gnu","vnd.uenv.mount":"/user-environment"},"artifactType":"application/vnd.uenv.layer.v1","digest":"sha256:e3fa87c61fe9f5cfbe31bcc87312474fef759cf8eb0862f7e1c2cc888c6ef11e","mediaType":"application/vnd.oci.image.manifest.v1+json","size":442},{"annotations":{"vnd.uenv.layer":"tools","vnd.uenv.mount":"/user-environment/tools"},"artifactType":"application/vnd.uenv.layer.v1","digest":"sha256:be3735aa1d04f0d24a4b666801de3fddf3dc3af7f30409ead0cd31ad9af708fb","mediaType":"application/vnd.oci.image.manifest.v1+json","size":440}],"mediaType":"application/vnd.oci.image.index.v1+json","schemaVersion":2})");
    REQUIRE(i.digest() == sha256("54c4c27e707bff53e096fcc5b93b780e"
                                 "2be5680ca0f93c6229adf6035dfe5a0b"));
}

TEST_CASE("oci_format: make_index sorts the layers by mount point",
          "[oci_format]") {
    const auto wrapper = of::wrapper_descriptor(my_env_wrapper());
    auto layers = my_env_layers();
    std::swap(layers[0], layers[1]);
    REQUIRE(
        of::encode(of::make_index(wrapper, layers).value()).value().digest() ==
        of::encode(my_env_index()).value().digest());

    // the sort is stable: the layers of a stack keep their order, whatever
    // their digests
    const of::index_entry bottom{of::layer_descriptor(tools_manifest()),
                                 n("bottom"), mp("/ue")};
    const of::index_entry top{of::layer_descriptor(prgenv_gnu_manifest()),
                              n("top"), mp("/ue")};
    const of::index_entry other{of::layer_descriptor(tools_manifest()),
                                n("other"), mp("/a")};
    for (const auto& order :
         std::vector<std::vector<of::index_entry>>{{bottom, top, other},
                                                   {bottom, other, top},
                                                   {other, bottom, top}}) {
        const auto index = of::make_index(wrapper, order).value();
        REQUIRE(index.manifests.size() == 4u);
        REQUIRE(index.manifests[1].annotations.at("vnd.uenv.layer") == "other");
        REQUIRE(index.manifests[2].annotations.at("vnd.uenv.layer") ==
                "bottom");
        REQUIRE(index.manifests[3].annotations.at("vnd.uenv.layer") == "top");
    }

    // an image has at least one layer
    REQUIRE_FALSE(of::make_index(wrapper, {}));
}

TEST_CASE("oci_format: the manifests and the index round-trip",
          "[oci_format]") {
    {
        const auto l = of::parse_layer_manifest(text_of(prgenv_gnu_manifest()));
        REQUIRE(l);
        REQUIRE(l->config ==
                encoded(prgenv_gnu_config())
                    .descriptor_of(std::string{of::media_type_layer_config}));
        REQUIRE(l->squashfs.digest == squashfs_a);
        REQUIRE(l->squashfs.size == 1048576u);
    }
    {
        const auto w = of::parse_wrapper_manifest(text_of(my_env_wrapper()));
        REQUIRE(w);
        REQUIRE(w->config ==
                encoded(my_env_config())
                    .descriptor_of(std::string{of::media_type_image_config}));
    }
    {
        const auto i = of::encode(my_env_index()).value();
        const auto e = of::parse_image_index(text_of(i));
        REQUIRE(e);
        REQUIRE(e->wrapper.digest == my_env_wrapper().digest());
        REQUIRE(e->layers.size() == 2u);
        REQUIRE(e->layers[0].alias == n("prgenv-gnu"));
        REQUIRE(e->layers[0].mount == mp("/user-environment"));
        REQUIRE(e->layers[0].manifest.digest == prgenv_gnu_manifest().digest());
        REQUIRE(e->layers[1].alias == n("tools"));
        REQUIRE(e->layers[1].mount == mp("/user-environment/tools"));
        // the same entries make the same index
        REQUIRE(of::encode(of::make_index(e->wrapper, e->layers).value())
                    .value()
                    .digest() == i.digest());
    }
}

TEST_CASE("oci_format: the reader keeps the order of the index",
          "[oci_format]") {
    // the reader accepts the mount points in any order, and keeps the order
    // of the entries: the order of a stack is the order of its entries
    const auto text = changed(my_env_index(), [](json& j) {
        auto& ms = j["manifests"];
        std::swap(ms[1], ms[2]);
    });
    const auto e = of::parse_image_index(text);
    REQUIRE(e);
    REQUIRE(e->layers[0].alias == n("tools"));
    REQUIRE(e->layers[1].alias == n("prgenv-gnu"));
}

TEST_CASE("oci_format: a layer manifest is read strictly", "[oci_format]") {
    const auto m = of::make_layer_manifest(encoded(prgenv_gnu_config()),
                                           squashfs_a, 1048576);
    auto fails = [&](auto&& f) {
        return !of::parse_layer_manifest(changed(m, f));
    };
    REQUIRE_FALSE(of::parse_layer_manifest("not json"));
    REQUIRE(fails([](json& j) { j["mediaType"] = "application/json"; }));
    REQUIRE(fails([](json& j) { j.erase("artifactType"); }));
    REQUIRE(fails([](json& j) {
        j["artifactType"] = std::string{of::artifact_type_wrapper};
    }));
    REQUIRE(fails([](json& j) {
        j["config"]["mediaType"] = std::string{of::media_type_image_config};
    }));
    REQUIRE(fails([](json& j) { j.erase("config"); }));
    REQUIRE(fails([](json& j) { j["config"].erase("size"); }));
    REQUIRE(fails([](json& j) { j["layers"] = json::array(); }));
    REQUIRE(fails([](json& j) { j["layers"].push_back(j["layers"][0]); }));
    REQUIRE(fails([](json& j) {
        j["layers"][0]["mediaType"] = "application/x-squashfs";
    }));
    REQUIRE(fails([](json& j) { j["layers"][0].erase("size"); }));
    {
        // a later version of the layer type
        auto r = of::parse_layer_manifest(changed(m, [](json& j) {
            j["artifactType"] = "application/vnd.uenv.layer.v2";
        }));
        REQUIRE_FALSE(r);
        REQUIRE(r.error().starts_with("layer manifest: the object has the "
                                      "media type "
                                      "application/vnd.uenv.layer.v2"));
        REQUIRE(r.error().ends_with("Use a later version of uenv."));
    }
    // unknown fields are ignored
    REQUIRE_FALSE(fails([](json& j) { j["annotations"] = {{"k", "v"}}; }));
}

TEST_CASE("oci_format: a wrapper manifest is read strictly", "[oci_format]") {
    const auto m = of::make_wrapper_manifest(encoded(my_env_config()));
    auto fails = [&](auto&& f) {
        return !of::parse_wrapper_manifest(changed(m, f));
    };
    REQUIRE_FALSE(fails([](json&) {}));
    REQUIRE(fails([](json& j) {
        j["artifactType"] = std::string{of::artifact_type_layer};
    }));
    REQUIRE(fails([](json& j) {
        j["config"]["mediaType"] = std::string{of::media_type_layer_config};
    }));
    REQUIRE(fails([](json& j) { j["config"]["size"] = 0; }));
    // a layer manifest is not a wrapper
    REQUIRE_FALSE(of::parse_wrapper_manifest(text_of(prgenv_gnu_manifest())));
}

TEST_CASE("oci_format: an index is read strictly", "[oci_format]") {
    const auto index = my_env_index();
    auto error = [&](auto&& f) -> std::string {
        auto r = of::parse_image_index(changed(index, f));
        return r ? std::string{} : r.error();
    };
    REQUIRE(error([](json&) {}).empty());
    REQUIRE_FALSE(of::parse_image_index("not json"));
    // a manifest is not an index
    REQUIRE_FALSE(of::parse_image_index(text_of(prgenv_gnu_manifest())));
    REQUIRE_FALSE(error([](json& j) { j.erase("artifactType"); }).empty());
    REQUIRE_FALSE(error([](json& j) {
                      j["artifactType"] = std::string{of::artifact_type_layer};
                  }).empty());
    REQUIRE(error([](json& j) { j["manifests"] = json::array(); }) ==
            "image index: has no entries");
    REQUIRE(error([](json& j) {
                j["manifests"].erase(1);
                j["manifests"].erase(1);
            }) == "image index: has no layers");
    REQUIRE(error([](json& j) { j["manifests"].erase(0); }) ==
            "image index: the first entry is not the wrapper");
    REQUIRE(error([](json& j) {
                std::swap(j["manifests"][0], j["manifests"][1]);
            }) == "image index: the first entry is not the wrapper");
    REQUIRE(error([](json& j) {
                j["manifests"].push_back(j["manifests"][0]);
            }) == "image index: has more than one wrapper");
    REQUIRE(error([](json& j) {
                j["manifests"][1]["mediaType"] =
                    "application/vnd.oci.image.index.v1+json";
            }).starts_with("image index: entry 1 is an index"));
    REQUIRE(error([](json& j) {
                j["manifests"][1]["mediaType"] = "application/json";
            }).starts_with("image index: entry 1 has the media type"));
    REQUIRE(error([](json& j) { j["manifests"][1].erase("artifactType"); }) ==
            "image index: entry 1 has no artifact type");
    REQUIRE(error([](json& j) { j["manifests"][1].erase("size"); }) ==
            "image index: entry 1: the size is 0");
    REQUIRE_FALSE(error([](json& j) {
                      j["manifests"][1]["artifactType"] =
                          "application/vnd.oci.image.config.v1+json";
                  }).empty());
    REQUIRE(error([](json& j) {
                j["manifests"][0]["artifactType"] =
                    "application/vnd.uenv.image-config.v2";
            }).ends_with("Use a later version of uenv."));
    // the annotations of a layer entry
    REQUIRE(error([](json& j) {
                j["manifests"][1]["annotations"].erase("vnd.uenv.layer");
            }) == "image index: entry 1 has no annotation 'vnd.uenv.layer'");
    REQUIRE(error([](json& j) {
                j["manifests"][2]["annotations"].erase("vnd.uenv.mount");
            }) == "image index: entry 2 has no annotation 'vnd.uenv.mount'");
    REQUIRE(error([](json& j) {
                j["manifests"][1]["annotations"]["vnd.uenv.layer"] = "a b";
            })
                .starts_with("image index: entry 1: the alias 'a b' is not a "
                             "name"));
    REQUIRE(error([](json& j) {
                j["manifests"][1]["annotations"]["vnd.uenv.mount"] = "rel";
            })
                .starts_with("image index: entry 1: the mount point 'rel' is "
                             "not valid"));
    // other annotations are ignored
    REQUIRE(error([](json& j) {
                j["manifests"][1]["annotations"]["other"] = "x";
                j["annotations"] = {{"other", "x"}};
            }).empty());
}

//
// the objects of a layer or an image, and the tags
//

namespace {

// a layer of the example, with its file system image and its layer manifest
uenv::layer stored_layer(const uenv::layer_config& cfg,
                         const oci::digest& squashfs, std::uint64_t size) {
    const uenv::storage store{.size = size, .digest = squashfs};
    const auto objects = of::make_layer_objects(cfg, store).value();
    return uenv::layer::make(cfg, store, of::layer_descriptor(objects.manifest))
        .value();
}

uenv::composed_image my_env_image() {
    const auto c = my_env_config();
    return uenv::make_composed_image(
               std::nullopt, c.shared,
               {{n("prgenv-gnu"), mp("/user-environment"),
                 stored_layer(prgenv_gnu_config(), squashfs_a, 1048576)},
                {n("tools"), mp("/user-environment/tools"),
                 stored_layer(tools_config(), squashfs_b, 65536)}},
               c.views, c.default_view)
        .value();
}

} // namespace

TEST_CASE("oci_format: the objects of a layer", "[oci_format]") {
    const auto o = of::make_layer_objects(
        prgenv_gnu_config(), {.size = 1048576, .digest = squashfs_a});
    REQUIRE(o);
    REQUIRE(o->config.digest() == encoded(prgenv_gnu_config()).digest());
    REQUIRE(o->manifest.digest() == prgenv_gnu_manifest().digest());

    // a squashfs file that a user starts directly has no digest
    REQUIRE_FALSE(of::make_layer_objects(prgenv_gnu_config(), {.size = 1}));
    // a stored config has a version and a release
    auto c = prgenv_gnu_config();
    c.shared.version = std::nullopt;
    REQUIRE_FALSE(
        of::make_layer_objects(c, {.size = 1048576, .digest = squashfs_a}));
}

TEST_CASE("oci_format: the objects of an image", "[oci_format]") {
    const auto o = of::make_image_objects(my_env_image());
    REQUIRE(o);
    REQUIRE(o->config.digest() == encoded(my_env_config()).digest());
    REQUIRE(o->wrapper.digest() == my_env_wrapper().digest());
    REQUIRE(o->index.digest() == sha256("54c4c27e707bff53e096fcc5b93b780e"
                                        "2be5680ca0f93c6229adf6035dfe5a0b"));

    // the index has the alias and the mount point of each layer in the image,
    // not the name and the build mount point of the layer
    {
        // the layers at their build mount points
        const auto img = make_image("img", {prgenv, tools}).layers();
        auto moved =
            uenv::make_composed_image(
                std::nullopt, my_env_config().shared,
                {img[0], {n("my-tools"), mp("/opt/tools"), img[1].layer}}, {},
                std::nullopt)
                .value();
        auto e = of::parse_image_index(
            text_of(of::make_image_objects(moved).value().index));
        REQUIRE(e);
        REQUIRE(e->layers[0].alias == n("my-tools"));
        REQUIRE(e->layers[0].mount == mp("/opt/tools"));
        REQUIRE(e->layers[1].alias == n("prgenv-gnu"));
        REQUIRE(e->layers[1].mount == mp("/user-environment"));
    }
    // a layer without a layer manifest: a squashfs file
    auto file = prgenv;
    file.digest = std::nullopt;
    auto r = of::make_image_objects(make_image("img", {file}));
    REQUIRE_FALSE(r);
    REQUIRE(r.error() == "the image img/1.0:v1 has no objects: its layer "
                         "'prgenv-gnu' has no layer manifest");
    // the same layer, with a layer manifest
    REQUIRE(of::make_image_objects(make_image("img", {prgenv})));
}

TEST_CASE("oci_format: id_of", "[oci_format]") {
    REQUIRE(of::id_of(prgenv_gnu_manifest().digest()).string() ==
            "e3fa87c61fe9f5cf");
}

TEST_CASE("oci_format: make_tag", "[oci_format]") {
    const auto d = prgenv_gnu_manifest().digest();
    {
        auto t = of::make_tag(prgenv_gnu_config().shared, d);
        REQUIRE(t);
        REQUIRE(t->string() == "25.6-v1-e3fa87c61fe9f5cf");
    }
    // the readable part is shortened to make a tag of 128 characters
    {
        auto c = prgenv_gnu_config().shared;
        c.version = n(std::string(200, 'x').c_str());
        auto t = of::make_tag(c, d);
        REQUIRE(t);
        REQUIRE(t->string().size() == 128u);
        REQUIRE(t->string() == std::string(111, 'x') + "-e3fa87c61fe9f5cf");
    }
    {
        auto c = prgenv_gnu_config().shared;
        c.version = n(std::string(108, 'x').c_str());
        REQUIRE(of::make_tag(c, d)->string().size() == 128u);
        c.version = n(std::string(107, 'x').c_str());
        REQUIRE(of::make_tag(c, d)->string() ==
                std::string(107, 'x') + "-v1-e3fa87c61fe9f5cf");
    }
    // a tag needs a version and a release
    {
        auto c = prgenv_gnu_config().shared;
        c.release = std::nullopt;
        auto t = of::make_tag(c, d);
        REQUIRE_FALSE(t);
        REQUIRE(t.error() ==
                "prgenv-gnu has no tag: a tag needs a version and a release");
    }
}

//
// the readers
//

TEST_CASE("oci_format: a layer config round-trips", "[oci_format]") {
    for (const auto& c : {prgenv_gnu_config(), tools_config()}) {
        const auto b = encoded(c);
        auto parsed = of::parse_layer_config(text_of(b));
        REQUIRE(parsed);
        REQUIRE(parsed->shared == c.shared);
        REQUIRE(parsed->mount == c.mount);
        REQUIRE(parsed->relocatable == c.relocatable);
        REQUIRE(parsed->overlay == c.overlay);
        REQUIRE(parsed->default_view == c.default_view);
        REQUIRE(encoded(*parsed).digest() == b.digest());
    }
}

TEST_CASE("oci_format: an image config round-trips", "[oci_format]") {
    const auto b = encoded(my_env_config());
    auto parsed = of::parse_image_config(text_of(b));
    REQUIRE(parsed);
    REQUIRE(parsed->shared == my_env_config().shared);
    REQUIRE(parsed->default_view == n("dev"));
    REQUIRE(parsed->views.at(n("dev")).include ==
            std::vector<uenv::layer_view_ref>{{n("prgenv-gnu"), n("prgenv")},
                                              {n("tools"), n("tools")}});
    REQUIRE(encoded(*parsed).digest() == b.digest());
}

TEST_CASE("oci_format: the optional fields of a config", "[oci_format]") {
    // no description and no default view, a view with no env, and unknown
    // fields, which are ignored
    const auto l = of::parse_layer_config(
        R"({"name":"a","version":"1","release":"v1","meta":{},"mount":"/a",)"
        R"("relocatable":false,"overlay":true,"views":{"v":{}},"new":1})");
    REQUIRE(l);
    REQUIRE(l->shared.description.empty());
    REQUIRE_FALSE(l->default_view);
    REQUIRE(l->overlay);
    REQUIRE(l->views.at(n("v")).env.prefix_paths().empty());
    // an empty description is left out when it is written
    REQUIRE_FALSE(of::to_json(*l).value().contains("description"));

    const auto i = of::parse_image_config(
        R"({"name":"a","version":"1","release":"v1","meta":{},"views":{}})");
    REQUIRE(i);
    REQUIRE(i->views.empty());
}

TEST_CASE("oci_format: the required fields of a layer config", "[oci_format]") {
    for (const auto* key : {"name", "version", "release", "meta", "mount",
                            "relocatable", "overlay", "views"}) {
        DYNAMIC_SECTION(key) {
            auto r = of::parse_layer_config(layer_with(key, std::nullopt));
            REQUIRE_FALSE(r);
            REQUIRE(r.error() ==
                    fmt::format("layer config: the required field '{}' is "
                                "missing",
                                key));
        }
    }
}

TEST_CASE("oci_format: the required fields of an image config",
          "[oci_format]") {
    for (const auto* key : {"name", "version", "release", "meta", "views"}) {
        DYNAMIC_SECTION(key) {
            REQUIRE_FALSE(
                of::parse_image_config(image_with(key, std::nullopt)));
        }
    }
}

TEST_CASE("oci_format: the types of the fields of a config", "[oci_format]") {
    REQUIRE_FALSE(of::parse_layer_config("not json"));
    REQUIRE_FALSE(of::parse_layer_config("[]"));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("name", 1)));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("description", 1)));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("meta", "x")));
    REQUIRE_FALSE(
        of::parse_layer_config(layer_with("meta", json::parse(R"({"k": 1})"))));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("mount", 1)));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("relocatable", "false")));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("overlay", 0)));
    REQUIRE_FALSE(of::parse_layer_config(layer_with_views(json::array())));
    REQUIRE_FALSE(
        of::parse_layer_config(layer_with_views(json::parse(R"({"v": 1})"))));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("default_view", 1)));
    REQUIRE_FALSE(of::parse_image_config(
        image_with_views(json::parse(R"({"v": {"include": 1}})"))));
    REQUIRE_FALSE(of::parse_image_config(
        image_with_views(json::parse(R"({"v": {"include": [1]}})"))));
}

TEST_CASE("oci_format: the names and values of a config", "[oci_format]") {
    // each name has the grammar of a name in a label
    REQUIRE_FALSE(of::parse_layer_config(layer_with("name", "pr gnu")));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("version", "")));
    REQUIRE_FALSE(of::parse_layer_config(layer_with("release", "v/1")));
    REQUIRE_FALSE(of::parse_layer_config(
        layer_with("meta", json::parse(R"({"a key": "value"})"))));
    REQUIRE_FALSE(of::parse_layer_config(
        layer_with_views(json::parse(R"({"a view": {"env": {}}})"))));
    // the values of meta are text
    REQUIRE(of::parse_layer_config(
        layer_with("meta", json::parse(R"({"k": "any text"})"))));
    // the mount point
    REQUIRE_FALSE(of::parse_layer_config(layer_with("mount", "relative")));
    // the default view is a view
    {
        auto r = of::parse_layer_config(layer_with("default_view", "none"));
        REQUIRE_FALSE(r);
        REQUIRE(r.error() == "the default view 'none' of the layer "
                             "prgenv-gnu/25.6:v1 is not one of its views");
    }
    REQUIRE_FALSE(of::parse_image_config(image_with("default_view", "none")));
    // the helpers make a valid config from valid views
    REQUIRE(of::parse_layer_config(layer_with_views(json::object())));
    REQUIRE(of::parse_image_config(
        image_with_views(json::parse(R"({"v": {"include": ["a:b"]}})"))));
    // an include is alias:view
    for (const auto* include : {"tools", "tools:", "a:b:c", ""}) {
        REQUIRE_FALSE(of::parse_image_config(image_with_views(
            json{{"v", json{{"include", json::array({include})}}}})));
    }
}

TEST_CASE("oci_format: a stored config has a version and a release",
          "[oci_format]") {
    auto c = prgenv_gnu_config();
    c.shared.release = std::nullopt;
    auto j = of::to_json(c);
    REQUIRE_FALSE(j);
    REQUIRE(j.error() == "the layer config of prgenv-gnu can not be stored: a "
                         "stored config has a version and a release");
    auto i = my_env_config();
    i.shared.version = std::nullopt;
    REQUIRE_FALSE(of::to_json(i));
}

//
// the environment grammar
//

TEST_CASE("oci_format: env round-trips", "[oci_format]") {
    const auto j = json::parse(R"({
        "list": {
            "PATH": [{"op": "prepend", "value": ["/a", "/b"]},
                     {"op": "append", "value": ["/c"]}],
            "LD_LIBRARY_PATH": [{"op": "set", "value": []}],
            "MANPATH": [{"op": "unset", "value": []}]
        },
        "scalar": {"CC": "gcc", "CXX": null}
    })");
    auto p = of::env_from_json(j);
    REQUIRE(p);
    REQUIRE(p->prefix_paths().at("PATH").updates().size() == 2u);
    REQUIRE(p->prefix_paths().at("PATH").updates()[0].op ==
            envvars::update_kind::prepend);
    REQUIRE(p->prefix_paths().at("PATH").updates()[0].values ==
            std::vector<std::string>{"/a", "/b"});
    REQUIRE(p->scalars().at("CC").value == "gcc");
    REQUIRE_FALSE(p->scalars().at("CXX").value);
    REQUIRE(of::env_to_json(*p) == j);

    // a patch with no updates
    REQUIRE(of::env_to_json(envvars::patch{}) == json::object());
    REQUIRE(of::env_from_json(json::object()));
}

TEST_CASE("oci_format: env is read strictly", "[oci_format]") {
    auto fails = [](const char* text) {
        return !of::env_from_json(json::parse(text));
    };
    REQUIRE(fails(R"([])"));
    REQUIRE(fails(R"({"list": []})"));
    REQUIRE(fails(R"({"scalar": []})"));
    // variable names
    REQUIRE(fails(R"({"scalar": {"1X": "a"}})"));
    REQUIRE(fails(R"({"scalar": {"A-B": "a"}})"));
    REQUIRE(fails(R"({"scalar": {"": "a"}})"));
    REQUIRE(fails(R"({"list": {"A B": [{"op": "set", "value": []}]}})"));
    // values
    REQUIRE(fails(R"({"scalar": {"X": 1}})"));
    REQUIRE(fails(R"({"list": {"PATH": {"op": "set"}}})"));
    REQUIRE(fails(R"({"list": {"PATH": [1]}})"));
    REQUIRE(fails(R"({"list": {"PATH": [{"value": ["/a"]}]}})"));
    REQUIRE(
        fails(R"({"list": {"PATH": [{"op": "insert", "value": ["/a"]}]}})"));
    REQUIRE(fails(R"({"list": {"PATH": [{"op": "set"}]}})"));
    REQUIRE(fails(R"({"list": {"PATH": [{"op": "set", "value": "/a"}]}})"));
    REQUIRE(fails(R"({"list": {"PATH": [{"op": "set", "value": [1]}]}})"));
    // a variable is a value or a prefix path, not both
    {
        auto r = of::env_from_json(json::parse(
            R"({"scalar": {"PATH": "/a"},
                "list": {"PATH": [{"op": "set", "value": ["/b"]}]}})"));
        REQUIRE_FALSE(r);
        REQUIRE(r.error() == "env: 'PATH' is both in 'list' and in 'scalar'");
    }
    // unknown fields are ignored
    REQUIRE_FALSE(fails(
        R"({"new": 1, "list": {"P": [{"op": "set", "value": [], "x": 2}]}})"));
}

//
// media types and the encoding
//

TEST_CASE("oci_format: check_media_type", "[oci_format]") {
    REQUIRE(of::check_media_type(of::media_type_layer_config,
                                 of::media_type_layer_config));
    {
        // a later version: a later uenv can read it
        auto r =
            of::check_media_type("application/vnd.uenv.layer-config.v2+json",
                                 of::media_type_layer_config);
        REQUIRE_FALSE(r);
        REQUIRE(r.error() ==
                "the object has the media type "
                "application/vnd.uenv.layer-config.v2+json, version 2 of "
                "vnd.uenv.layer-config: this version of uenv reads only "
                "version 1. Use a later version of uenv.");
    }
    {
        auto r = of::check_media_type("application/vnd.uenv.squashfs.v0",
                                      of::media_type_squashfs);
        REQUIRE_FALSE(r);
        REQUIRE(r.error().ends_with("reads only version 1"));
    }
    {
        // a different type
        auto r = of::check_media_type(of::media_type_image_config,
                                      of::media_type_layer_config);
        REQUIRE_FALSE(r);
        REQUIRE(r.error() == "the object has the media type "
                             "'application/vnd.uenv.image-config.v1+json', not "
                             "'application/vnd.uenv.layer-config.v1+json'");
    }
    // not a media type of uenv, or not of the form of one
    for (const auto* found : {"application/vnd.oci.image.manifest.v1+json",
                              "application/vnd.uenv.layer-config+json",
                              "application/vnd.uenv.layer-config.v+json",
                              "application/vnd.uenv.layer-config.v1+xml",
                              "application/vnd.uenv.layer-config.v1+json+json",
                              "application/vnd.uenv.v1",
                              "application/vnd.uenv.layer-config.v1 ", ""}) {
        auto r = of::check_media_type(found, of::media_type_layer_config);
        REQUIRE_FALSE(r);
        REQUIRE(r.error().starts_with("the object has the media type '"));
    }
}

TEST_CASE("oci_format: encode", "[oci_format]") {
    const auto b = of::encode(json::parse(R"({"b": [1, true], "a": null})"));
    REQUIRE(b);
    REQUIRE(text_of(*b) == R"({"a":null,"b":[1,true]})");
    REQUIRE(b->digest() ==
            oci::blob::make(R"({"a":null,"b":[1,true]})").digest());
    // what JCS can not encode
    REQUIRE_FALSE(of::encode(json(1.5)));
    REQUIRE_FALSE(of::encode(json{{"a", std::string{"\xff"}}}));
}
