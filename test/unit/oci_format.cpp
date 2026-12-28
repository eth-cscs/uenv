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
