// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// Tests of the output of `uenv image ls` and `uenv image find`.

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <uenv/record_print.h>
#include <util/color.h>
#include <util/sha.h>

#include "model_fixtures.h"

using fixtures::mp;
using fixtures::n;
using json = nlohmann::json;
using uenv::object_record;
using uenv::record_group;
using uenv::record_time;

namespace {

const uenv::uenv_date added{2026, 12, 1, 10, 0, 0};

oci::digest digest_of(const std::string& text) {
    return oci::digest::sha256(util::sha256_string(text));
}

uenv::label_config
label(const std::string& name,
      std::initializer_list<std::pair<const char*, const char*>> meta) {
    uenv::label_config c{
        .name = n(name.c_str()), .version = n("1.0"), .release = n("v1")};
    for (const auto& [k, v] : meta) {
        c.meta[n(k)] = v;
    }
    return c;
}

object_record
record(const std::string& name,
       std::initializer_list<std::pair<const char*, const char*>> meta) {
    return {.digest = digest_of(name),
            .label = label(name, meta),
            .size = 4096,
            .time = added};
}

uenv::repo_description repo(const std::string& name, const std::string& path) {
    return {.name = name, .path = path};
}

// two repositories: an image with system and uarch, and a user image with no
// system
std::vector<record_group> two_repos() {
    return {{.repo = repo("default", "/scratch/repo"),
             .records = {record("prgenv-gnu",
                                {{"system", "daint"}, {"uarch", "gh200"}})}},
            {.repo = repo("team", "/store/team"),
             .records = {record("my-app", {{"uarch", "gh200"}})}}};
}

std::string templ(const std::vector<record_group>& g, const char* t,
                  record_time time = record_time::added) {
    auto out = uenv::format_template(g, t, time);
    REQUIRE(out);
    return *out;
}

std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < s.size()) {
        auto end = s.find('\n', start);
        out.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

} // namespace

TEST_CASE("record_print: the keys of a template", "[record_print]") {
    const auto r = record("x", {{"system", "daint"}, {"cluster", "alps"}});
    const std::vector<record_group> g{
        {.repo = repo("default", "/r"), .records = {r}}};
    REQUIRE(templ(g, "{name}/{version}:{release} {{x}} {tag}@{system}%{uarch} "
                     "{cluster} {id} {digest} {size} {date} {added} {repo} "
                     "{repo_path}") ==
            fmt::format("x/1.0:v1 {{x}} v1@daint%- alps {} {} 4096 - "
                        "2026-12-01T10:00:00Z default /r\n",
                        uenv::oci_format::id_of(r.digest).string(),
                        r.digest.string()));
    // the format specs of fmt
    REQUIRE(templ(g, "{name:>4}|{size:>6}") == "   x|  4096\n");
}

TEST_CASE("record_print: a template that is not valid", "[record_print]") {
    const auto g = two_repos();
    for (const auto* bad : {"{nope}", "{name", "name}", "{name:q}"}) {
        CAPTURE(bad);
        auto t = uenv::format_template(g, bad, record_time::added);
        REQUIRE_FALSE(t);
        REQUIRE(t.error().starts_with(fmt::format("--format '{}': ", bad)));
    }
    // a meta key that is not a name of fmt can not be used
    const std::vector<record_group> built{
        {.records = {record("x", {{"built-on", "zen2"}})}}};
    REQUIRE_FALSE(
        uenv::format_template(built, "{built-on}", record_time::added));
    // text with no key is valid
    REQUIRE(templ(g, "x") == "x\nx\n");
    REQUIRE(templ(g, "") == "\n\n");
}

TEST_CASE("record_print: a value that a record does not have is -",
          "[record_print]") {
    auto g = two_repos();
    REQUIRE(lines(templ(g, "{name}/{version}:{tag}@{system}%{uarch} {repo} "
                           "{repo_path}")) ==
            std::vector<std::string>{
                "prgenv-gnu/1.0:v1@daint%gh200 default /scratch/repo",
                "my-app/1.0:v1@-%gh200 team /store/team"});
    // ls has no date of a push, and find has no time of an add or a repo
    REQUIRE(templ(g, "{date} {added}") ==
            "- 2026-12-01T10:00:00Z\n- 2026-12-01T10:00:00Z\n");
    std::vector<record_group> found{{.records = {record("prgenv-gnu", {})}}};
    REQUIRE(templ(found, "{date} {added} {repo}", record_time::pushed) ==
            "2026-12-01 - -\n");
    // system and uarch are keys when no record has them
    REQUIRE(templ(found, "{system}%{uarch}") == "-%-\n");
    // a meta key of another record
    found[0].records.push_back(record("tools", {{"cluster", "alps"}}));
    REQUIRE(templ(found, "{name} {cluster}") == "prgenv-gnu -\ntools alps\n");
    // no version and no release: a squashfs file that a user starts
    found[0].records[0].label.version = std::nullopt;
    found[0].records[0].label.release = std::nullopt;
    REQUIRE(lines(templ(found, "{version}:{tag}"))[0] == "-:-");
}

TEST_CASE("record_print: a meta key with the name of another key",
          "[record_print]") {
    // the other key is used: the meta key is in the table and the JSON
    const std::vector<record_group> g{
        {.records = {record("x", {{"name", "meta-name"}, {"size", "big"}})}}};
    REQUIRE(templ(g, "{name} {size}") == "x 4096\n");
    color::set_color(false);
    REQUIRE(lines(uenv::format_table(g, {}))[1].starts_with(
        "x/1.0:v1  name=meta-name,size=big"));
    REQUIRE(json::parse(uenv::format_json(g, record_time::added))[0]["meta"] ==
            json{{"name", "meta-name"}, {"size", "big"}});
}

TEST_CASE("record_print: the table shows each repository", "[record_print]") {
    color::set_color(false);
    auto g = two_repos();
    auto out = lines(uenv::format_table(g, {}));
    REQUIRE(out.size() == 7u);
    REQUIRE(out[0] == "repo default:/scratch/repo");
    REQUIRE(out[1].starts_with("uenv"));
    REQUIRE(out[2].starts_with("prgenv-gnu/1.0:v1  system=daint,uarch=gh200"));
    REQUIRE(out[3].empty());
    REQUIRE(out[4] == "repo team:/store/team");
    REQUIRE(out[6].starts_with("my-app/1.0:v1  uarch=gh200"));
    // --no-header: one list, with no headings
    auto flat = lines(uenv::format_table(g, {.header = false}));
    REQUIRE(flat.size() == 2u);
    REQUIRE(flat[0].starts_with("prgenv-gnu/1.0:v1"));
    REQUIRE(flat[1].starts_with("my-app/1.0:v1   "));
    // a registry: no heading, and the date of the push
    std::vector<record_group> found{{.records = {record("prgenv-gnu", {})}}};
    auto f = lines(uenv::format_table(found, {.time = record_time::pushed}));
    REQUIRE(f.size() == 2u);
    REQUIRE(f[0].starts_with("uenv"));
    REQUIRE(f[0].ends_with("date"));
    REQUIRE(f[1].ends_with("2026-12-01"));
}

TEST_CASE("record_print: the columns of the table", "[record_print]") {
    color::set_color(false);
    auto r = record("prgenv-gnu", {{"system", "daint"}});
    auto l = record("tools", {});
    l.kind = object_record::kind_t::layer;
    l.size = 3u << 20;
    const std::vector<record_group> g{{.records = {r, l}}};
    const auto id_r = uenv::oci_format::id_of(r.digest).string();
    const auto id_l = uenv::oci_format::id_of(l.digest).string();
    // the widths of the columns are 17, 12, 16 and 5, with 2 spaces between
    // them. The size is aligned to the right.
    auto sp = [](std::size_t k) { return std::string(k, ' '); };
    REQUIRE(lines(uenv::format_table(g, {})) ==
            std::vector<std::string>{
                "uenv" + sp(15) + "meta" + sp(10) + "id" + sp(17) + "size",
                "prgenv-gnu/1.0:v1  system=daint  " + id_r + sp(4) + "4kB",
                "+tools/1.0:v1" + sp(20) + id_l + sp(2) + "3.0MB"});
}

TEST_CASE("record_print: the JSON names the repository", "[record_print]") {
    auto j = json::parse(uenv::format_json(two_repos(), record_time::added));
    REQUIRE(j.size() == 2u);
    REQUIRE(j[0]["repo"] ==
            json{{"name", "default"}, {"path", "/scratch/repo"}});
    REQUIRE(j[1]["repo"]["name"] == "team");
    REQUIRE(j[0]["added"] == "2026-12-01T10:00:00Z");
    // a registry: no repo, and the time of the push
    auto f = json::parse(uenv::format_json({{.records = {record("x", {})}}},
                                           record_time::pushed));
    REQUIRE(!f[0].contains("repo"));
    REQUIRE(f[0]["pushed"] == "2026-12-01T10:00:00Z");
}

TEST_CASE("record_print: the JSON of a record", "[record_print]") {
    auto r = record("x", {{"system", "daint"}});
    r.layers = {{.alias = n("base"),
                 .mount = mp("/user-environment"),
                 .digest = digest_of("base"),
                 .label = label("base", {{"uarch", "gh200"}})}};
    r.repository = "deploy/daint/x";
    r.tag = "1.0-v1";
    REQUIRE(uenv::record_json(r, record_time::pushed) ==
            json{{"kind", "image"},
                 {"label", "x/1.0:v1"},
                 {"name", "x"},
                 {"version", "1.0"},
                 {"release", "v1"},
                 {"meta", {{"system", "daint"}}},
                 {"id", uenv::oci_format::id_of(r.digest).string()},
                 {"digest", r.digest.string()},
                 {"size", 4096},
                 {"layers",
                  {{{"alias", "base"},
                    {"mount", "/user-environment"},
                    {"digest", digest_of("base").string()},
                    {"label", "base/1.0:v1"},
                    {"meta", {{"uarch", "gh200"}}}}}},
                 {"pushed", "2026-12-01T10:00:00Z"},
                 {"repository", "deploy/daint/x"},
                 {"tag", "1.0-v1"}});
    // a layer has building_block, and a layer of images has no time
    auto l = r;
    l.kind = object_record::kind_t::layer;
    l.time = std::nullopt;
    l.repository = std::nullopt;
    const auto lj = uenv::record_json(l, record_time::added);
    REQUIRE(lj["kind"] == "layer");
    REQUIRE(lj["building_block"] == false);
    REQUIRE_FALSE(lj.contains("added"));
    REQUIRE_FALSE(lj.contains("repository"));
}

TEST_CASE("record_print: the records of a repository", "[record_print]") {
    const uenv::layer_record base{.digest = digest_of("base"),
                                  .label = label("base", {{"uarch", "gh200"}}),
                                  .mount = mp("/user-environment"),
                                  .squashfs = digest_of("base fs"),
                                  .squashfs_size = 1000};
    SECTION("an image") {
        const uenv::image_record img{
            .digest = digest_of("img"),
            .label = label("img", {{"system", "daint"}}),
            .added = added,
            .size = 5000,
            .layers = {{n("os"), mp("/opt/os"), base}}};
        const auto r = uenv::object_record_of(img);
        REQUIRE(r.kind == object_record::kind_t::image);
        REQUIRE(r.digest == img.digest);
        REQUIRE(r.label == img.label);
        REQUIRE(r.size == 5000u);
        REQUIRE(r.time == added);
        REQUIRE(r.layers.size() == 1u);
        REQUIRE(r.layers[0].alias == n("os"));
        REQUIRE(r.layers[0].mount == mp("/opt/os"));
        REQUIRE(r.layers[0].digest == base.digest);
        REQUIRE(r.layers[0].label == base.label);
    }
    SECTION("a layer on its own") {
        const auto r = uenv::object_record_of(uenv::standalone_layer{
            .layer = base, .added = added, .size = 3000});
        REQUIRE(r.kind == object_record::kind_t::layer);
        REQUIRE(r.digest == base.digest);
        REQUIRE(r.size == 3000u);
        REQUIRE(r.time == added);
        REQUIRE(r.building_block);
        REQUIRE(r.layers.size() == 1u);
        REQUIRE(r.layers[0].alias == n("base"));
        REQUIRE(r.layers[0].mount == mp("/user-environment"));
    }
    SECTION("a layer that is only a part of images") {
        const auto r = uenv::object_record_of(base);
        REQUIRE(r.kind == object_record::kind_t::layer);
        REQUIRE(r.size == 1000u);
        REQUIRE_FALSE(r.time);
        REQUIRE_FALSE(r.building_block);
        REQUIRE(r.layers.size() == 1u);
    }
}
