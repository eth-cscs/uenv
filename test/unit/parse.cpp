// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <uenv/env.h>
#include <uenv/mount.h>
#include <uenv/parse.h>
#include <uenv/repo_config.h>
#include <util/lex.h>

// forward declare private parsers
namespace uenv {
util::expected<std::string, parse_error> parse_name(lex::lexer&);
util::expected<std::string, parse_error> parse_path(lex::lexer&);
util::expected<uenv_label, parse_error> parse_uenv_label(lex::lexer&);
util::expected<uenv_description, parse_error>
parse_uenv_description(lex::lexer&);
util::expected<view_description, parse_error>
parse_view_description(lex::lexer& L);
util::expected<mount_description, parse_error> parse_mount_entry(lex::lexer& L);
util::expected<repo_label, parse_error> parse_repo_label(lex::lexer& L);
util::expected<std::vector<tmpfs_description>, parse_error>
parse_tmpfs_list(std::string_view arg);
util::expected<std::vector<bindmount_description>, parse_error>
parse_bindmount_list(std::string_view arg);
} // namespace uenv

TEST_CASE("parse names", "[parse]") {
    for (const auto& in : {"default", "prgenv-gnu", "a", "x.y", "x_y", "_"}) {
        auto L = lex::lexer(in);
        auto result = uenv::parse_name(L);
        REQUIRE(result);
        REQUIRE(*result == in);
    }
}

TEST_CASE("parse layer view ref", "[parse]") {
    {
        auto r = uenv::parse_layer_view_ref("prgenv-gnu:modules");
        REQUIRE(r);
        REQUIRE(r->alias.string() == "prgenv-gnu");
        REQUIRE(r->view.string() == "modules");
    }
    {
        auto r = uenv::parse_layer_view_ref("i2.tools:v1.0");
        REQUIRE(r);
        REQUIRE(r->alias.string() == "i2.tools");
        REQUIRE(r->view.string() == "v1.0");
    }
    for (const auto& in : {"", "tools", "tools:", ":tools", "a:b:c", "a:b c",
                           "a b:c", "a/b:c", "a:@b"}) {
        REQUIRE_FALSE(uenv::parse_layer_view_ref(in));
    }
}

TEST_CASE("parse path", "[parse]") {
    // paths the filesystem cannot represent are rejected: longer than PATH_MAX
    // in total, or with a component longer than NAME_MAX. either would make
    // the std::filesystem calls that consume the path throw.
    {
        // 16 components of 255 characters plus their separators is 4096
        std::string longest;
        for (int i = 0; i < 16; ++i) {
            longest += "/" + std::string(255, 'a');
        }
        REQUIRE(!uenv::parse_path(longest));
        REQUIRE(uenv::parse_path(longest.substr(0, 4095)));
        std::string components = "/" + std::string(255, 'b');
        REQUIRE(uenv::parse_path(components));
        REQUIRE(!uenv::parse_path(components + "c"));
        for (int i = 0; i < 20; ++i) {
            components += "/" + std::string(200, 'b');
        }
        REQUIRE(!uenv::parse_path(components));
        REQUIRE(uenv::parse_path("/" + std::string(200, 'x') + "/" +
                                 std::string(200, 'y')));
    }
    for (const auto& in :
         {"./etc", "/etc", "/etc.", "/etc/usr/file.txt", "/etc-car/hole_s/_.",
          ".", "./.ssh/config", ".bashrc", ".2", "./2-w_00",
          "/tmp/uenv-repo/create-6urQBN"}) {
        auto L = lex::lexer(in);
        auto result = uenv::parse_path(L);
        REQUIRE(result);
        REQUIRE(*result == in);
    }
}

TEST_CASE("parse uenv label", "[parse]") {
    {
        auto L = lex::lexer("prgenv-gnu");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(!result->version);
        REQUIRE(!result->tag);
        REQUIRE(!result->uarch);
        REQUIRE(!result->system);
    }
    {
        auto L = lex::lexer("prgenv-gnu/24.7");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->version == "24.7");
        REQUIRE(!result->tag);
        REQUIRE(!result->uarch);
        REQUIRE(!result->system);
    }
    {
        auto L = lex::lexer("prgenv-gnu/24.7:v1");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->version == "24.7");
        REQUIRE(result->tag == "v1");
        REQUIRE(!result->uarch);
        REQUIRE(!result->system);
    }
    {
        auto L = lex::lexer("prgenv-gnu:v1");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(!result->version);
        REQUIRE(result->tag == "v1");
        REQUIRE(!result->uarch);
        REQUIRE(!result->system);
    }
    {
        auto L = lex::lexer("prgenv-gnu/24.7:v1@santis%a100");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->version == "24.7");
        REQUIRE(result->tag == "v1");
        REQUIRE(result->uarch == "a100");
        REQUIRE(result->system == "santis");
    }
    {
        auto L = lex::lexer("prgenv-gnu%a100");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->uarch == "a100");
    }
    {
        auto L = lex::lexer("prgenv-gnu/24.7:v1%a100@santis");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->version == "24.7");
        REQUIRE(result->tag == "v1");
        REQUIRE(result->uarch == "a100");
        REQUIRE(result->system == "santis");
    }
    {
        auto L = lex::lexer("prgenv-gnu/24.7:v1%a100");
        auto result = uenv::parse_uenv_label(L);
        REQUIRE(result);
        REQUIRE(result->name == "prgenv-gnu");
        REQUIRE(result->version == "24.7");
        REQUIRE(result->tag == "v1");
        REQUIRE(result->uarch == "a100");
        REQUIRE(!result->system);
    }
    for (auto defective_label : {
             "prgenv-gnu/:v1",
             "prgenv-gnu/wombat:",
             "prgenv-gnu/:v1",
             "prgenv-gnu/24:v1@",
             "prgenv-gnu/24:@",
             "prgenv-gnu/24:v1@gh200%",
             ".wombat",
         }) {
        auto L = lex::lexer(defective_label);
        REQUIRE(!uenv::parse_uenv_label(L));
    }
}

TEST_CASE("parse namespace uenv label", "[parse]") {
    {
        auto r = uenv::parse_uenv_nslabel("");
        REQUIRE(r);
        REQUIRE(!r->nspace);
        REQUIRE(r->label.empty());
    }
    {
        auto r = uenv::parse_uenv_nslabel("deploy::");
        REQUIRE(r);
        REQUIRE(r->nspace == "deploy");
        REQUIRE(r->label.empty());
    }
    {
        auto r = uenv::parse_uenv_nslabel("prgenv-gnu/24.7:v1");
        REQUIRE(r);
        REQUIRE(!r->nspace);
        REQUIRE(r->label.name == "prgenv-gnu");
        REQUIRE(r->label.version == "24.7");
        REQUIRE(r->label.tag == "v1");
        REQUIRE(!r->label.uarch);
        REQUIRE(!r->label.system);
    }
    {
        auto r = uenv::parse_uenv_nslabel("deploy:::v1");
        REQUIRE(r);
        REQUIRE(r->nspace == "deploy");
        REQUIRE(!r->label.name);
        REQUIRE(!r->label.version);
        REQUIRE(r->label.tag == "v1");
        REQUIRE(!r->label.uarch);
        REQUIRE(!r->label.system);
    }
    {
        auto r = uenv::parse_uenv_nslabel("wombat::@*");
        REQUIRE(r);
        REQUIRE(r->nspace == "wombat");
        REQUIRE(!r->label.name);
        REQUIRE(!r->label.version);
        REQUIRE(!r->label.tag);
        REQUIRE(!r->label.uarch);
        REQUIRE(r->label.system == "*");
    }
    for (auto defective_label : {
             "build::prgenv-gnu/:v1",
             "build::prgenv-gnu/wombat:",
             "build::.wombat",
             "-build::.wombat",
             "_build::.wombat",
         }) {
        REQUIRE(!uenv::parse_uenv_nslabel(defective_label));
    }
}

TEST_CASE("parse view list", "[parse]") {
    {
        auto in = "spack,modules";
        auto result = uenv::parse_view_args(in);
        REQUIRE(result);
        REQUIRE((*result)[0].name == "spack");
        REQUIRE(!(*result)[0].uenv);
        REQUIRE((*result)[1].name == "modules");
        REQUIRE(!(*result)[1].uenv);
    }
    {
        auto in = "default";
        auto result = uenv::parse_view_args(in);
        REQUIRE(result);
        REQUIRE((*result)[0].name == "default");
        REQUIRE(!(*result)[0].uenv);
    }
    {
        auto in = "prgenv-gnu:default,wombat";
        auto result = uenv::parse_view_args(in);
        REQUIRE(result);
        REQUIRE((*result)[0].name == "default");
        REQUIRE((*result)[0].uenv == "prgenv-gnu");
        REQUIRE((*result)[1].name == "wombat");
        REQUIRE(!(*result)[1].uenv);
    }
    for (auto in : {"", " ", "default, spack", "jack/bull"}) {
        REQUIRE(!uenv::parse_view_args(in));
    }
}

TEST_CASE("parse env_view list", "[parse]") {
    {
        auto in = "";
        auto result = uenv::parse_env_view_description(in);
        if (!result) {
            fmt::println("{}", result.error().message());
        }
        REQUIRE(result);
        REQUIRE(result->empty());
    }
    {
        auto in = "/img/store.squashfs:tools:develop-fast";
        auto result = uenv::parse_env_view_description(in);
        if (!result) {
            fmt::println("{}", result.error().message());
        }
        REQUIRE(result);
        REQUIRE(result->size() == 1u);
        REQUIRE((*result)[0].mount == "/img/store.squashfs");
        REQUIRE((*result)[0].name == "develop-fast");
        REQUIRE((*result)[0].uenv == "tools");
    }
    {
        // two views with a trailing comma
        auto in = "/img/store.squashfs:tools:easy,/images/"
                  "store.squashfs:application:default,";
        auto result = uenv::parse_env_view_description(in);
        if (!result) {
            fmt::println("{}", result.error().message());
        }
        REQUIRE(result);
        REQUIRE(result->size() == 2u);
        REQUIRE((*result)[0].mount == "/img/store.squashfs");
        REQUIRE((*result)[0].name == "easy");
        REQUIRE((*result)[0].uenv == "tools");
        REQUIRE((*result)[1].mount == "/images/store.squashfs");
        REQUIRE((*result)[1].name == "default");
        REQUIRE((*result)[1].uenv == "application");
    }
}

TEST_CASE("parse a view of a session", "[parse]") {
    auto v = uenv::parse_view_request("viz");
    REQUIRE(v);
    REQUIRE_FALSE(v->prefix);
    REQUIRE(v->name.string() == "viz");
    v = uenv::parse_view_request("base:modules");
    REQUIRE(v);
    REQUIRE(v->prefix->string() == "base");
    REQUIRE(v->name.string() == "modules");
    for (auto bad : {"", ":", "a:", ":b", "a:b:c", "a b", "a,b"}) {
        INFO(bad);
        REQUIRE_FALSE(uenv::parse_view_request(bad));
    }
    auto l = uenv::parse_view_requests("dev,tools:tools,");
    REQUIRE(l);
    REQUIRE(l->size() == 2u);
    REQUIRE(format_as((*l)[0]) == "dev");
    REQUIRE(format_as((*l)[1]) == "tools:tools");
    REQUIRE_FALSE(uenv::parse_view_requests("dev,a:b:c"));
}

TEST_CASE("parse a label with the layer marker", "[parse]") {
    auto m = uenv::parse_marked_label("+netcdf/4.9:v1@daint");
    REQUIRE(m);
    REQUIRE(m->layer);
    REQUIRE(m->label.name == "netcdf");
    REQUIRE(m->label.version == "4.9");
    REQUIRE(m->label.tag == "v1");
    REQUIRE(m->label.system == "daint");
    m = uenv::parse_marked_label("netcdf/4.9:v1");
    REQUIRE(m);
    REQUIRE_FALSE(m->layer);
    REQUIRE(m->label.name == "netcdf");
    // an empty label, with and without the marker
    m = uenv::parse_marked_label("+");
    REQUIRE(m);
    REQUIRE(m->layer);
    REQUIRE_FALSE(m->label.name);
    m = uenv::parse_marked_label("");
    REQUIRE(m);
    REQUIRE_FALSE(m->layer);
    REQUIRE_FALSE(m->label.name);
    // only the first character is a marker, and the error is at the position
    // in the whole input
    for (auto [text, loc] : {std::pair{"app/1.0+cuda", 7u},
                             {"++app", 1u},
                             {"app+", 3u},
                             {"+app/", 5u}}) {
        CAPTURE(text);
        m = uenv::parse_marked_label(text);
        REQUIRE_FALSE(m);
        REQUIRE(m.error().input == text);
        REQUIRE(m.error().loc == loc);
    }
}

TEST_CASE("parse the entries of a uenv list", "[parse]") {
    {
        auto r = uenv::parse_uenv_list_entries("prgenv-gnu/24.11:v1");
        REQUIRE(r);
        REQUIRE(r->size() == 1u);
        const auto& e = r->front();
        REQUIRE_FALSE(e.alias);
        REQUIRE_FALSE(e.layer);
        REQUIRE(e.what.label()->name == "prgenv-gnu");
        REQUIRE(e.what.label()->tag == "v1");
        REQUIRE_FALSE(e.what.mount());
    }
    {
        auto r = uenv::parse_uenv_list_entries(
            "gnu=prgenv-gnu/24.11:v1,tools=+tools/1.0:/user-environment/tools,"
            "+netcdf");
        REQUIRE(r);
        REQUIRE(r->size() == 3u);
        REQUIRE((*r)[0].alias == "gnu");
        REQUIRE_FALSE((*r)[0].layer);
        REQUIRE((*r)[0].what.label()->name == "prgenv-gnu");
        REQUIRE((*r)[1].alias == "tools");
        REQUIRE((*r)[1].layer);
        REQUIRE((*r)[1].what.label()->name == "tools");
        REQUIRE((*r)[1].what.label()->version == "1.0");
        REQUIRE((*r)[1].what.mount() == "/user-environment/tools");
        REQUIRE_FALSE((*r)[2].alias);
        REQUIRE((*r)[2].layer);
        REQUIRE((*r)[2].what.label()->name == "netcdf");
    }
    {
        // files, and a comma at the end
        auto r = uenv::parse_uenv_list_entries(
            "./store.squashfs:/user-environment,app=/images/app.squashfs,");
        REQUIRE(r);
        REQUIRE(r->size() == 2u);
        REQUIRE((*r)[0].what.filename() == "./store.squashfs");
        REQUIRE((*r)[0].what.mount() == "/user-environment");
        REQUIRE((*r)[1].alias == "app");
        REQUIRE((*r)[1].what.filename() == "/images/app.squashfs");
    }
    // a name that is not followed by '=' is a label
    {
        auto r = uenv::parse_uenv_list_entries("gnu");
        REQUIRE(r);
        REQUIRE_FALSE(r->front().alias);
        REQUIRE(r->front().what.label()->name == "gnu");
    }
    for (const auto* in :
         {"", "gnu=", "+", "a,,b", "a b", "gnu=gnu=x", "++a"}) {
        CAPTURE(in);
        REQUIRE_FALSE(uenv::parse_uenv_list_entries(in));
    }
}

TEST_CASE("parse uenv list", "[parse]") {
    {
        auto in = "prgenv-gnu/24.7:rc1:/user-environment";
        auto result = uenv::parse_uenv_args(in);
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto d = (*result)[0];
        auto l = *d.label();
        REQUIRE(l.name == "prgenv-gnu");
        REQUIRE(l.version == "24.7");
        REQUIRE(l.tag == "rc1");
        REQUIRE(*d.mount() == "/user-environment");
    }
    {
        // test case where no tag is provide - ensure that the mount
        // point after the : character is read correctly.
        auto in = "prgenv-gnu/24.7:/user-environment";
        auto result = uenv::parse_uenv_args(in);
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto d = (*result)[0];
        auto l = *d.label();
        REQUIRE(l.name == "prgenv-gnu");
        REQUIRE(l.version == "24.7");
        REQUIRE(*d.mount() == "/user-environment");
    }
    {
        // test that no mount point is handled correctly
        auto in = "prgenv-gnu/24.7:rc1";
        auto result = uenv::parse_uenv_args(in);
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto d = (*result)[0];
        auto l = *d.label();
        REQUIRE(l.name == "prgenv-gnu");
        REQUIRE(l.version == "24.7");
        REQUIRE(l.tag == "rc1");
        REQUIRE(!d.mount());
    }
    {
        auto in = "/scratch/.uenv-images/sdfklsdf890df9a87sdf/"
                  "store.squashfs:/"
                  "user-environment/store-asdf/my-image_mnt_point3//"
                  ",prgenv-nvidia";
        auto result = uenv::parse_uenv_args(in);
        REQUIRE(result);
        REQUIRE(result->size() == 2);
        auto d = (*result)[0];
        auto n = *d.filename();
        REQUIRE(n == "/scratch/.uenv-images/sdfklsdf890df9a87sdf/"
                     "store.squashfs");
        REQUIRE(*d.mount() ==
                "/user-environment/store-asdf/my-image_mnt_point3//");
        d = (*result)[1];
        auto l = *d.label();
        REQUIRE(l.name == "prgenv-nvidia");
        REQUIRE(!l.version);
        REQUIRE(!l.tag);
    }
}

TEST_CASE("parse mount", "[parse]") {
    {
        auto in = "/images/store.squashfs:/user-environment";
        auto result = uenv::parse_mount_list(in);
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto m = (*result)[0];
        REQUIRE(m.sqfs_path == "/images/store.squashfs");
        REQUIRE(m.mount_path == "/user-environment");
    }
    {
        auto in = "/images/store.squashfs:/user-environment,/images/"
                  "wombat.squashfs:/user-tools";
        auto result = uenv::parse_mount_list(in);
        REQUIRE(result);
        REQUIRE(result->size() == 2);
        auto m = (*result)[0];
        REQUIRE(m.sqfs_path == "/images/store.squashfs");
        REQUIRE(m.mount_path == "/user-environment");
        m = (*result)[1];
        REQUIRE(m.sqfs_path == "/images/wombat.squashfs");
        REQUIRE(m.mount_path == "/user-tools");
    }
    {
        auto in = "";
        auto result = uenv::parse_mount_list(in);
        REQUIRE(!result);
    }
}

// whether the mount points exist is not checked by the parsers: see
// "check_mount_points" in mount.cpp
TEST_CASE("parse tmpfs", "[parse]") {
    {
        // a list has at least one item: an option that was not given is
        // handled by parse_mount_request
        REQUIRE(!uenv::parse_tmpfs_list(""));
    }
    {
        // size is optional
        auto result = uenv::parse_tmpfs_list("/scratch");
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto t = (*result)[0];
        REQUIRE(t.mount == "/scratch");
        REQUIRE(!t.size);
    }
    {
        auto result = uenv::parse_tmpfs_list("/scratch:1024");
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto t = (*result)[0];
        REQUIRE(t.mount == "/scratch");
        REQUIRE(t.size == 1024u);
    }
    {
        // a path has to start with '/' or '.'
        auto result = uenv::parse_tmpfs_list("scratch");
        REQUIRE(!result);
    }
    {
        // size must be an integer
        auto result = uenv::parse_tmpfs_list("/scratch:big");
        REQUIRE(!result);
        REQUIRE(result.error().loc == 9u);
    }
    {
        // trailing input after the size is rejected
        auto result = uenv::parse_tmpfs_list("/scratch:1024:extra");
        REQUIRE(!result);
    }
    {
        // paths are returned as written: uenv::mount_plan::create
        // (mount.cpp) normalises them, so the parser does not touch the file
        // system
        auto result = uenv::parse_tmpfs_list("/scratch/./sub/../");
        REQUIRE(result);
        REQUIRE((*result)[0].mount == "/scratch/./sub/../");
    }
    {
        // a mount point that does not exist is not an error here
        auto result = uenv::parse_tmpfs_list(
            "/this-uenv-test-top-does-not-exist/sub/dir");
        REQUIRE(result);
        REQUIRE((*result)[0].mount ==
                "/this-uenv-test-top-does-not-exist/sub/dir");
    }
    {
        // --tmpfs takes a comma-separated list, the same list syntax --sqfs
        // uses
        auto result = uenv::parse_tmpfs_list("/scratch:1024,/data");
        REQUIRE(result);
        REQUIRE(result->size() == 2);
        REQUIRE((*result)[0].mount == "/scratch");
        REQUIRE((*result)[0].size == 1024u);
        REQUIRE((*result)[1].mount == "/data");
        REQUIRE(!(*result)[1].size);
    }
    {
        // a trailing comma is tolerated, as with --sqfs
        auto result = uenv::parse_tmpfs_list("/scratch,");
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        REQUIRE((*result)[0].mount == "/scratch");
    }
}

TEST_CASE("parse bind mounts", "[parse]") {
    {
        // a list has at least one item: an option that was not given is
        // handled by parse_mount_request
        REQUIRE(!uenv::parse_bindmount_list(""));
    }
    {
        auto result = uenv::parse_bindmount_list("/host/dir:/container");
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        auto b = (*result)[0];
        REQUIRE(b.src == "/host/dir");
        REQUIRE(b.dst == "/container");
    }
    {
        // the ':' separating src and dst is required
        auto result = uenv::parse_bindmount_list("/host/dir");
        REQUIRE(!result);
        // the error points at the end of the input, where ':' was expected
        REQUIRE(result.error().loc == 9u);
    }
    {
        auto result = uenv::parse_bindmount_list("/host/dir,");
        REQUIRE(!result);
        REQUIRE(result.error().detail ==
                "expected a ':' separating the bind-mount src and dest, "
                "found ','");
    }
    {
        // a path has to start with '/' or '.'
        auto result = uenv::parse_bindmount_list("host/dir:/container");
        REQUIRE(!result);
    }
    {
        // trailing input after dst is rejected
        auto result = uenv::parse_bindmount_list("/host/dir:/container:extra");
        REQUIRE(!result);
    }
    {
        // --bind-mount takes a comma-separated list, the same list syntax
        // --sqfs uses
        auto result = uenv::parse_bindmount_list(
            "/host/a:/container-a,/host/b:/container-b");
        REQUIRE(result);
        REQUIRE(result->size() == 2);
        REQUIRE((*result)[0].src == "/host/a");
        REQUIRE((*result)[0].dst == "/container-a");
        REQUIRE((*result)[1].src == "/host/b");
        REQUIRE((*result)[1].dst == "/container-b");
    }
    {
        // a trailing comma is tolerated, as with --sqfs
        auto result = uenv::parse_bindmount_list("/host/a:/container-a,");
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        REQUIRE((*result)[0].src == "/host/a");
        REQUIRE((*result)[0].dst == "/container-a");
    }
}

TEST_CASE("parse registry entry", "[parse]") {
    {
        auto r = uenv::parse_registry_entry("deploy/balfrin/a100/mch/v8/rc1");
        REQUIRE(r);
        REQUIRE(r->nspace == "deploy");
        REQUIRE(r->system == "balfrin");
        REQUIRE(r->uarch == "a100");
        REQUIRE(r->name == "mch");
        REQUIRE(r->version == "v8");
        REQUIRE(r->tag == "rc1");
    }

    {
        auto r = uenv::parse_registry_entry(
            "build/eiger/zen2/prgenv-gnu/24.11/1529952520");
        REQUIRE(r);
        REQUIRE(r->nspace == "build");
        REQUIRE(r->system == "eiger");
        REQUIRE(r->uarch == "zen2");
        REQUIRE(r->name == "prgenv-gnu");
        REQUIRE(r->version == "24.11");
        REQUIRE(r->tag == "1529952520");
    }
    for (auto s : {
             "build/eiger/zen2/cp2k/2024.3/1456857513",
             "deploy/todi/gh200/cp2k/2024.3/v1",
             "deploy/daint/gh200/cp2k/2024.3/v1",
             "deploy/eiger/zen2/cp2k/2024.3/v1",
             "build/eiger/zen2/prgenv-gnu/24.7/1459977671",
             "build/eiger/zen2/julia/24.9/1462160001",
             "deploy/todi/gh200/linaro-forge/24.0.2/v1",
             "build/todi/gh200/prgenv-gnu/24.7/1465755671",
             "build/todi/gh200/eurohack/24.9/1466916530",
             "build/eiger/zen2/cp2k/2024.3/1468668296",
             "build/todi/gh200/eurohack/24.9/1475733521",
             "deploy/todi/gh200/eurohack/24.9/rc1",
             "deploy/todi/gh200/quantumespresso/v7.3.1/v2",
             "build/balfrin/a100/climana/24.10/1481801863",
             "deploy/balfrin/a100/climana/24.10/rc1",
             "build/todi/gh200/eurohack/24.9/1481930276",
             "deploy/todi/gh200/eurohack/24.9/v2",
             "build/todi/gh200/eurohack/24.9-nvhpc/1486605082",
             "deploy/todi/gh200/eurohack/24.9-nvhpc/v2-nvhpc",
             "build/todi/gh200/eurohack/24.9-nvhpc/1486538704",
             "deploy/balfrin/a100/climana/24.10/v1",
             "build/eiger/zen2/prgenv-gnu/24.7/1496614274",
             "build/todi/gh200/gromacs/2024/1502090596",
             "build/todi/gh200/cp2k/2024.3/1502220409",
             "deploy/todi/gh200/cp2k/2024.3/v2",
             "build/balfrin/a100/mch/prgenv-icon/1518374117",
             "deploy/balfrin/a100/mch/prgenv-icon/rc1",
             "build/balfrin/a100/mch/v8/1529719759",
             "deploy/balfrin/a100/mch/v8/rc1",
             "build/eiger/zen2/prgenv-gnu/24.11/1529952520",
         }) {
        auto r = uenv::parse_registry_entry(s);
        REQUIRE(r);
    }

    // invalid input that was involved in a crash
    {
        auto r = uenv::parse_registry_entry(
            "service/eiger/zen2/prgenv/test/v1/1902620939");
        REQUIRE(!r);
    }
}

TEST_CASE("date", "[parse]") {
    {
        auto in = "2024-12-3";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(result);
        REQUIRE(result->year == 2024);
        REQUIRE(result->month == 12);
        REQUIRE(result->day == 3);
    }
    {
        auto in = "2024-12-03";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(result);
        REQUIRE(result->year == 2024);
        REQUIRE(result->month == 12);
        REQUIRE(result->day == 3);
    }
    {
        auto in = "2024-2-29";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(result);
        REQUIRE(result->year == 2024);
        REQUIRE(result->month == 2);
        REQUIRE(result->day == 29);
    }
    {
        auto in = "2024-03-11 17:08:35.976000+00:00";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(result);
        REQUIRE(result->year == 2024);
        REQUIRE(result->month == 3);
        REQUIRE(result->day == 11);
        REQUIRE(result->hour == 17);
        REQUIRE(result->minute == 8);
        REQUIRE(result->second == 35);

        REQUIRE(*result == *uenv::parse_uenv_date("2024-03-11 17:08:35"));
    }
    {
        auto in = "2024-10-15T11:46:22.533Z";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(result);
        REQUIRE(result->year == 2024);
        REQUIRE(result->month == 10);
        REQUIRE(result->day == 15);
        REQUIRE(result->hour == 11);
        REQUIRE(result->minute == 46);
        REQUIRE(result->second == 22);
    }
    {
        for (auto in : {"2024-0-3", "2024-13-3", "2023-2-29"}) {
            auto result = uenv::parse_uenv_date(in);
            REQUIRE(!result);
        }
    }
    {
        auto in = "2024-1a-3";
        auto result = uenv::parse_uenv_date(in);
        REQUIRE(!result);
    }
}

TEST_CASE("config_line", "[parse]") {
    for (auto in : {"", " ", "  ", " \t ", "# comment", "    # comment ##"}) {
        auto result = uenv::parse_config_line(in);
        // successful parse
        REQUIRE(result);
        // parsed result should evaluate to false (empty line)
        REQUIRE(!(*result));
    }
    for (auto in : {"a=b", " a=b ", "a = b", "a = b    \t"}) {
        auto result = uenv::parse_config_line(in);
        // successful parse
        REQUIRE(result);
        REQUIRE(result->key == "a");
        REQUIRE(result->value == "b");
    }
    for (auto in : {"wombats=", "wombats = "}) {
        auto result = uenv::parse_config_line(in);
        REQUIRE(result);
        REQUIRE(result->key == "wombats");
        REQUIRE(result->value.empty());
    }
    {
        auto result = uenv::parse_config_line("wombats = 42.3 kilos ");
        REQUIRE(result);
        REQUIRE(result->key == "wombats");
        REQUIRE(result->value == "42.3 kilos");
    }
    for (auto valid_key : {"w", "wombat", "x2", "x_2", "xx_yy", "use-color",
                           "_hidden", "hidden_", "_"}) {
        auto result =
            uenv::parse_config_line(fmt::format("{}=value", valid_key));
        REQUIRE(result);
        REQUIRE(result->key == valid_key);
        REQUIRE(result->value == "value");
    }
    for (auto invalid_key : {"2x", "-x", "4"}) {
        auto result =
            uenv::parse_config_line(fmt::format("{}=value", invalid_key));
        REQUIRE(!result);
    }
}

TEST_CASE("cluster", "[parse]") {
    // parse_cluster_name(const std::string& in);
    //
    // the first part of a hyphenated name is dropped, because some CSCS
    // clusters used to be use alps-NAME to name the cluster.
    // REQUIRE(uenv::parse_cluster_name("alps-eiger").value() ==
    // "eiger");
    REQUIRE(uenv::parse_cluster_name("eiger").value() == "eiger");
    REQUIRE(uenv::parse_cluster_name("daint").value() == "daint");
    REQUIRE(uenv::parse_cluster_name("  eiger_ln002 ").value() ==
            "eiger_ln002");
    // * is a wildcard that means "all", which is represented by an
    // empty std::optional
    REQUIRE(uenv::parse_cluster_name("*").value() == std::nullopt);

    REQUIRE(!uenv::parse_cluster_name("*wombat"));

    // we do not permit dash or comma in cluster names
    REQUIRE(!uenv::parse_cluster_name("alps-,"));
    REQUIRE(!uenv::parse_cluster_name("alps,"));
    REQUIRE(!uenv::parse_cluster_name("alps-daint"));
    // empty names are not permitted
    REQUIRE(!uenv::parse_cluster_name(""));

    // maybe the following should be enabled in the future, i.e. strip
    // alps- and glob remaining - into the cluster name
    REQUIRE(!uenv::parse_cluster_name("alps-daint-ln002"));
}

TEST_CASE("xthostname", "[parse]") {
    REQUIRE(uenv::parse_xthostname("eiger").value() == "eiger");
    REQUIRE(uenv::parse_xthostname("alps-eiger").value() == "eiger");
    REQUIRE(uenv::parse_xthostname("daint").value() == "daint");
    REQUIRE(uenv::parse_xthostname("alps-daint").value() == "daint");
    REQUIRE(uenv::parse_xthostname("  eiger_ln002 ").value() == "eiger_ln002");

    // we do not permit trailing dash or comma in cluster names
    REQUIRE(!uenv::parse_xthostname("alps-"));
    REQUIRE(!uenv::parse_xthostname("alps-eiger-"));
    REQUIRE(!uenv::parse_xthostname("alps,"));
    // empty names are not permitted
    REQUIRE(!uenv::parse_xthostname(""));

    // maybe the following should be enabled in the future, i.e. strip
    // alps- and glob remaining - into the cluster name
    REQUIRE(!uenv::parse_xthostname("alps-daint-ln002"));
}

TEST_CASE("repo_name", "[parse]") {
    REQUIRE(uenv::parse_repo_name("repo").value() == "repo");
    REQUIRE(uenv::parse_repo_name("main").value() == "main");
    REQUIRE(uenv::parse_repo_name("main2").value() == "main2");
    REQUIRE(uenv::parse_repo_name("main-2").value() == "main-2");
    REQUIRE(uenv::parse_repo_name("foo_bar").value() == "foo_bar");
    REQUIRE(uenv::parse_repo_name("_").value() == "_");

    REQUIRE(!uenv::parse_repo_name(""));
    REQUIRE(!uenv::parse_repo_name("-main"));
    REQUIRE(!uenv::parse_repo_name("2"));
    REQUIRE(!uenv::parse_repo_name("main?"));
}

TEST_CASE("parse repo label", "[parse]") {
    {
        auto L = lex::lexer("wombat");
        auto result = uenv::parse_repo_label(L);
        REQUIRE(result);
        REQUIRE(result.value().is_name());
        REQUIRE(!result.value().is_path());
        REQUIRE(!result.value().is_name_path());
        REQUIRE(result.value().as_name() == "wombat");
    }
    {
        auto L = lex::lexer("/path/to/repo");
        auto result = uenv::parse_repo_label(L);
        REQUIRE(result);
        REQUIRE(!result.value().is_name());
        REQUIRE(result.value().is_path());
        REQUIRE(!result.value().is_name_path());
        REQUIRE(result.value().as_path() == "/path/to/repo");
    }
    {
        auto L = lex::lexer("wombat=/the/burrow");
        auto result = uenv::parse_repo_label(L);
        REQUIRE(result);
        REQUIRE(!result.value().is_name());
        REQUIRE(!result.value().is_path());
        REQUIRE(result.value().is_name_path());
        auto d = result.value().as_name_path();
        REQUIRE(d.name == "wombat");
        REQUIRE(d.path == "/the/burrow");
    }
    {
        auto L = lex::lexer(",");
        auto result = uenv::parse_repo_label(L);
        REQUIRE(!result);
        REQUIRE(result.error().detail ==
                "expected a repo description (one of [name], [path] or "
                "[name,path])");
    }
    {
        auto L = lex::lexer("wombat=x");
        auto result = uenv::parse_repo_label(L);
        REQUIRE(!result);
        REQUIRE(result.error().detail.starts_with("expected a path"));
    }

    //
    // test the public interface that takes a string as input
    //
    {
        auto result = uenv::parse_repo_label(" wombat=/the/burrow   ");
        REQUIRE(result);
        REQUIRE(!result.value().is_name());
        REQUIRE(!result.value().is_path());
        REQUIRE(result.value().is_name_path());
        auto d = result.value().as_name_path();
        REQUIRE(d.name == "wombat");
        REQUIRE(d.path == "/the/burrow");
    }
    {
        auto result = uenv::parse_repo_label(" wombat\t");
        REQUIRE(result);
        REQUIRE(result.value().is_name());
        REQUIRE(!result.value().is_path());
        REQUIRE(!result.value().is_name_path());
        REQUIRE(result.value().as_name() == "wombat");
    }
    {
        auto result = uenv::parse_repo_label("\t/path/to/repo ");
        REQUIRE(result);
        REQUIRE(!result.value().is_name());
        REQUIRE(result.value().is_path());
        REQUIRE(!result.value().is_name_path());
        REQUIRE(result.value().as_path() == "/path/to/repo");
    }
    // the public interface will generate an error if there are
    // additional tokens after the first full label has been read
    {
        auto result = uenv::parse_repo_label("wombat,dingo");
        REQUIRE(!result);
        REQUIRE(result.error().message().starts_with("unexpected symbol ,"));
    }
    {
        auto result = uenv::parse_repo_label("");
        REQUIRE(!result);
        REQUIRE(result.error().message().starts_with(
            "expected a repo description (one of [name], [path] or "
            "[name,path])"));
    }
}

TEST_CASE("semver", "[parse]") {
    for (std::string s : {"0.1", "1.2.1", "2.3.1", "2.3-dev-3+build-23"}) {
        REQUIRE(uenv::parse_semver(s));
    }
    for (std::string s : {"0.1+git@23", "1.2.23a", "32"}) {
        REQUIRE(!uenv::parse_semver(s));
    }
    {
        auto r = uenv::parse_semver("1.2");
        REQUIRE(r->major == 1);
        REQUIRE(r->minor == 2);
        REQUIRE(r->patch == 0);
        REQUIRE(!r->prerelease);
        REQUIRE(!r->build);
    }
    {
        auto r = uenv::parse_semver("1.2.3");
        REQUIRE(r->major == 1);
        REQUIRE(r->minor == 2);
        REQUIRE(r->patch == 3);
        REQUIRE(!r->prerelease);
        REQUIRE(!r->build);
    }
    {
        auto r = uenv::parse_semver("1.2-dev.2-latest");
        REQUIRE(r->major == 1);
        REQUIRE(r->minor == 2);
        REQUIRE(r->patch == 0);
        REQUIRE(r->prerelease == "dev.2-latest");
        REQUIRE(!r->build);
    }
    {
        auto r = uenv::parse_semver("1.2+git-abcd123");
        REQUIRE(r->major == 1);
        REQUIRE(r->minor == 2);
        REQUIRE(r->patch == 0);
        REQUIRE(!r->prerelease);
        REQUIRE(r->build == "git-abcd123");
    }
    {
        auto r = uenv::parse_semver("1.2.32-abcd.23+git-abcd123");
        REQUIRE(r->major == 1);
        REQUIRE(r->minor == 2);
        REQUIRE(r->patch == 32);
        REQUIRE(r->prerelease == "abcd.23");
        REQUIRE(r->build == "git-abcd123");
    }

    auto S = [](std::string input) -> util::semver {
        return uenv::parse_semver(input).value();
    };

    REQUIRE(S("1.2.7") == S("1.2.7"));
    // the patch is implicitly 0
    REQUIRE(S("1.2") == S("1.2.0"));
    // check that prereleases are checked if present
    REQUIRE(S("1.2-rc2") == S("1.2.0-rc2"));
    // check that prereleases are checked if present on one argument
    REQUIRE(S("1.2-rc2") < S("1.2"));
    // check that builds are ignored
    REQUIRE(S("1.2-rc2+build3") == S("1.2-rc2+build4"));

    // examples from semver spec

    // https://semver.org/#spec-item-10
    //  note we don't enforce that numbers following points can't have
    //  leading zeros so we parse invalid semver, however valid semver
    //  are parsed correctly
    for (std::string s :
         {"1.0.0-alpha+001", "1.0.0+20130313144700",
          "1.0.0-beta+exp.sha.5114f85", "1.0.0+21AF26D3----117B344092BD"}) {
        REQUIRE(uenv::parse_semver(s));
    }

    // https://semver.org/#spec-item-11
    //  11.2
    REQUIRE(S("1.0.0") < S("2.0.0"));
    REQUIRE(S("2.0.0") < S("2.1.0"));
    REQUIRE(S("2.1.0") < S("2.1.1"));
    //  11.3
    REQUIRE(S("1.0.0-alpha") < S("1.0.0"));
    //  11.4
    //  we don't implement correct testing of prerelease dot versions
}

// the date fields are 32 bit: a value that only fits in 64 bits is rejected
// rather than truncated to its low 32 bits.
TEST_CASE("date out of range integers", "[parse]") {
    for (auto in :
         {"2024-4294967297-01", "4294969320-01-01", "2024-01-4294967297",
          "2024-01-01 4294967296:00:00", "2024-01-01 00:4294967296:00",
          "2024-01-01 00:00:4294967296", "18446744073709551616-01-01"}) {
        REQUIRE(!uenv::parse_uenv_date(in));
    }
}

// a NUL byte inside the input is an invalid character, not the end of the
// input: nothing after it may be silently dropped.
TEST_CASE("embedded NUL is rejected", "[parse]") {
    using namespace std::string_literals;
    REQUIRE(!uenv::parse_uenv_label("prgenv-gnu\0garbage"s));
    REQUIRE(!uenv::parse_uenv_label("\0"s));
    REQUIRE(!uenv::parse_uenv_nslabel("deploy::prgenv-gnu\0/24.7"s));
    REQUIRE(!uenv::parse_uenv_args("prgenv-gnu\0,wombat"s));
    REQUIRE(!uenv::parse_uenv_description("/images/store.squashfs\0:/x"s));
    REQUIRE(!uenv::parse_path("/a\0b"s));
    REQUIRE(!uenv::parse_view_args("spack\0modules"s));
    REQUIRE(!uenv::parse_env_view_description("/img/store.squashfs:t:v\0x"s));
    REQUIRE(!uenv::parse_mount_list("/a.squashfs:/b\0c"s));
    REQUIRE(!uenv::parse_registry_entry("deploy/balfrin/a100/mch/v8/rc1\0x"s));
    REQUIRE(!uenv::parse_uenv_date("2024-12-3\0x"s));
    REQUIRE(!uenv::parse_cluster_name("eiger\0x"s));
    REQUIRE(!uenv::parse_xthostname("alps-eiger\0x"s));
    REQUIRE(!uenv::parse_repo_name("main\0x"s));
    REQUIRE(!uenv::parse_repo_label("main=/store\0x"s));
    REQUIRE(!uenv::parse_repo_list("main,/store\0x"s));
    REQUIRE(!uenv::parse_semver("1.2.3\0x"s));
}

// bytes outside the ascii alphabet of the grammars are rejected, and every
// parser returns an error rather than looping on the invalid token.
TEST_CASE("invalid bytes are rejected", "[parse]") {
    for (auto in : {"prgenv-gnu\x80", "prgenv-gnu/24.7:v1\xc3\xbc", "\xff",
                    "prgenv\\gnu", "prgenv{gnu}", "prg|env"}) {
        REQUIRE(!uenv::parse_uenv_label(in));
        REQUIRE(!uenv::parse_uenv_nslabel(in));
        REQUIRE(!uenv::parse_uenv_args(in));
        REQUIRE(!uenv::parse_view_args(in));
        REQUIRE(!uenv::parse_repo_list(in));
        REQUIRE(!uenv::parse_semver(in));
        REQUIRE(!uenv::parse_cluster_name(in));
    }
    REQUIRE(!uenv::parse_path("/images/st\xc3\xb6re.squashfs"));
    REQUIRE(!uenv::parse_mount_list("/a\x80.squashfs:/b"));
    REQUIRE(!uenv::parse_uenv_date("2024-12-3\x80"));
}

// parse_string reports the token it found, not the name of the thing it was
// looking for
TEST_CASE("parse_string error message", "[parse]") {
    const auto r = uenv::parse_cluster_name("-");
    REQUIRE(!r);
    REQUIRE(r.error().detail == "expected cluster, found '-'");
}

// the namespace look-ahead is linear in the length of the name: a label with
// a hundred thousand name tokens parses in the same time as a short one.
TEST_CASE("parse namespace uenv label long input", "[parse]") {
    const std::string name(200000, 'a');
    {
        auto r = uenv::parse_uenv_nslabel(name + "::prgenv-gnu/24.7:v1");
        REQUIRE(r);
        REQUIRE(r->nspace == name);
        REQUIRE(r->label.name == "prgenv-gnu");
    }
    {
        // the same name without '::' is a plain label, after rewinding
        auto r = uenv::parse_uenv_nslabel(name + "/24.7:v1");
        REQUIRE(r);
        REQUIRE(!r->nspace);
        REQUIRE(r->label.name == name);
        REQUIRE(r->label.version == "24.7");
    }
    {
        // many short tokens
        std::string dashed;
        for (int i = 0; i < 100000; ++i) {
            dashed += "a-";
        }
        dashed += "a";
        auto r = uenv::parse_uenv_nslabel(dashed + "::x");
        REQUIRE(r);
        REQUIRE(r->nspace == dashed);
    }
}

TEST_CASE("parse_address_text", "[parse]") {
    using text = uenv::address_text;
    auto parse = [](std::string_view in) {
        auto r = uenv::parse_address_text(in);
        INFO(in);
        if (!r) {
            FAIL(r.error().message());
        }
        return *r;
    };

    // a label: its text is not checked here
    for (auto in : {"", "+", "foo", "foo/26.3:v2", "+netcdf/4.9:v1@daint%gh200",
                    "foo/26.3:v2@daint", "0123456789abcdef", "foo:v1",
                    "wombat/soup/foo:v1", "Foo/1.0"}) {
        auto a = parse(in);
        auto* l = std::get_if<text::label>(&a.form);
        REQUIRE(l);
        REQUIRE(l->text == in);
    }

    // reg[/ns]::label
    {
        auto a = parse("build::foo/26.3:v2");
        auto& n = std::get<text::named>(a.form);
        REQUIRE(n.registry.string() == "build");
        REQUIRE(!n.ns);
        REQUIRE(n.label == "foo/26.3:v2");
    }
    {
        auto a = parse("cscs/wombat/soup::+foo/26.3:v2@daint");
        auto& n = std::get<text::named>(a.form);
        REQUIRE(n.registry.string() == "cscs");
        REQUIRE(n.ns->string() == "wombat/soup");
        REQUIRE(n.label == "+foo/26.3:v2@daint");
    }
    {
        // a label with a '.' needs a registry
        auto a = parse("deploy::foo.bar/1.0");
        REQUIRE(std::get<text::named>(a.form).label == "foo.bar/1.0");
    }
    {
        // an empty label: each image of the registry
        auto a = parse("deploy::");
        REQUIRE(std::get<text::named>(a.form).label.empty());
    }

    // a full reference
    {
        auto a = parse("ghcr.io/lab/foo:26.3-v2-3fa9c2e1d04b7a65");
        auto& e = std::get<text::exact>(a.form);
        REQUIRE(e.host.string() == "https://ghcr.io");
        REQUIRE(e.repository.string() == "lab/foo");
        REQUIRE(e.reference.is_tag());
        REQUIRE(e.reference.string() == "26.3-v2-3fa9c2e1d04b7a65");
    }
    {
        // a loopback host is http
        auto a = parse("localhost:5000/wombat/soup/prgenv-gnu:v1");
        auto& e = std::get<text::exact>(a.form);
        REQUIRE(e.host.string() == "http://localhost:5000");
        REQUIRE(e.repository.string() == "wombat/soup/prgenv-gnu");
        REQUIRE(e.reference.string() == "v1");
    }
    {
        auto a = parse("localhost/foo:v1");
        REQUIRE(std::get<text::exact>(a.form).host.string() ==
                "http://localhost");
    }
    {
        const std::string digest = "sha256:" + std::string(64, 'a');
        auto a = parse("ghcr.io/lab/foo@" + digest);
        auto& e = std::get<text::exact>(a.form);
        REQUIRE(e.repository.string() == "lab/foo");
        REQUIRE(e.reference.is_digest());
        REQUIRE(e.reference.string() == digest);
    }
    {
        // the tag is after the last '/': the ':' of a port is not a tag
        auto a = parse("127.0.0.1:5000/foo:v1");
        auto& e = std::get<text::exact>(a.form);
        REQUIRE(e.host.string() == "http://127.0.0.1:5000");
        REQUIRE(e.repository.string() == "foo");
        REQUIRE(e.reference.string() == "v1");
    }

    // errors, with the part and the place of the error
    for (auto [in, why, at] :
         std::vector<std::tuple<std::string_view, std::string_view, unsigned>>{
             {"::foo", "the registry", 0},
             {"/a::foo", "the registry", 0},
             {"a b::foo", "the registry", 1},
             {"a//b::foo", "the namespace", 2},
             {"a/Wombat::foo", "the namespace", 2},
             {"a/wom-::foo", "the namespace", 6},
             {"ghcr.io/lab/foo", "a tag or a digest", 15},
             {"localhost:5000/foo", "a tag or a digest", 18},
             {"ghcr.io/lab/foo:", "the tag is empty", 16},
             {"ghcr.io/foo@", "the digest is empty", 12},
             {"ghcr.io//foo:v1", "the repository", 8},
             {"ghcr.io/:v1", "the repository", 8},
             {"ghcr.io/Lab/foo:v1", "the repository", 8},
             {"ghcr.io/lab/foo-:v1", "the repository", 16},
             {"ghcr.io/lab/foo:-v1", "the tag", 16},
             {"ghcr.io/lab/foo@sha256:abc", "the digest", 23},
         }) {
        INFO(in);
        auto r = uenv::parse_address_text(in);
        REQUIRE(!r);
        INFO(r.error().message());
        REQUIRE(r.error().detail.find(why) != std::string::npos);
        REQUIRE(r.error().loc == at);
        REQUIRE(r.error().input == in);
    }
}

TEST_CASE("parse_registry_selector", "[parse]") {
    auto url = [](std::string_view in) {
        auto r = uenv::parse_registry_selector(in);
        INFO(in);
        REQUIRE(r);
        auto* u = std::get_if<uenv::registry_url>(&*r);
        REQUIRE(u);
        return u->string();
    };
    REQUIRE(url("ghcr.io/lab") == "https://ghcr.io/lab");
    REQUIRE(url("localhost") == "http://localhost");
    REQUIRE(url("localhost:5000") == "http://localhost:5000");
    // a port makes a host, with no '.'
    REQUIRE(url("myhost:5000") == "https://myhost:5000");
    REQUIRE(url("https://jfrog/uenv") == "https://jfrog/uenv");
    REQUIRE(url("http://ghcr.io") == "http://ghcr.io");

    // the rule of a host is the rule of a full reference
    REQUIRE(url("[::1]:5000") == "http://[::1]:5000");
    for (auto [selector, address] :
         std::vector<std::pair<const char*, const char*>>{
             {"my.reg", "my.reg/foo:v1"},
             {"myhost:5000", "myhost:5000/foo:v1"},
             {"localhost", "localhost/foo:v1"},
             {"localhostx", "localhostx/foo:v1"},
             {"deploy", "deploy/foo:v1"}}) {
        INFO(selector);
        auto r = uenv::parse_registry_selector(selector);
        REQUIRE(r);
        auto a = uenv::parse_address_text(address);
        REQUIRE(a);
        REQUIRE(std::holds_alternative<uenv::registry_url>(*r) ==
                std::holds_alternative<uenv::address_text::exact>(a->form));
    }
    REQUIRE(std::holds_alternative<uenv::name>(
        *uenv::parse_registry_selector("localhostx")));

    for (auto in : {"deploy", "build", "my-registry_2"}) {
        auto r = uenv::parse_registry_selector(in);
        INFO(in);
        REQUIRE(r);
        REQUIRE(std::get<uenv::name>(*r).string() == in);
    }

    for (auto [in, why] :
         std::vector<std::pair<std::string_view, std::string_view>>{
             {"", "not the name of a registry or a url"},
             {"dep loy", "not the name of a registry or a url"},
             {"deploy/x", "not the name of a registry or a url"},
             {"file://x/uenv", "http or https"},
         }) {
        INFO(in);
        auto r = uenv::parse_registry_selector(in);
        REQUIRE(!r);
        REQUIRE(r.error().detail.find(why) != std::string::npos);
    }
}

TEST_CASE("parse_registry_url", "[parse]") {
    auto url = [](std::string_view text) {
        auto u = uenv::parse_registry_url(text);
        INFO(text);
        REQUIRE(u);
        return u->string();
    };
    REQUIRE(url("jfrog.svc.cscs.ch/uenv") == "https://jfrog.svc.cscs.ch/uenv");
    REQUIRE(url("ghcr.io") == "https://ghcr.io");
    // a loopback host is http, unless the scheme is given
    REQUIRE(url("localhost:5000") == "http://localhost:5000");
    REQUIRE(url("localhost") == "http://localhost");
    REQUIRE(url("127.0.0.1:5000/uenv") == "http://127.0.0.1:5000/uenv");
    REQUIRE(url("[::1]:5000") == "http://[::1]:5000");
    // a DNS name that starts with 127. is not a loopback host
    REQUIRE(url("127.example.com/uenv") == "https://127.example.com/uenv");
    REQUIRE(url("https://localhost:5000") == "https://localhost:5000");
    REQUIRE(url("http://ghcr.io") == "http://ghcr.io");
    for (auto bad : {"file://x/uenv", "bad host/uenv", "", "ghcr.io/lab?x=1",
                     "ghcr.io/lab#x"}) {
        INFO(bad);
        REQUIRE(!uenv::parse_registry_url(bad));
    }

    // the origin and the path, without the '/' around it
    auto u = uenv::parse_registry_url("https://jfrog.svc.cscs.ch/uenv/deploy/");
    REQUIRE(u);
    REQUIRE(u->origin.string() == "https://jfrog.svc.cscs.ch");
    REQUIRE(u->path->string() == "uenv/deploy");
    REQUIRE(u->string() == "https://jfrog.svc.cscs.ch/uenv/deploy");
    REQUIRE_FALSE(uenv::parse_registry_url("ghcr.io")->path);
    REQUIRE_FALSE(uenv::parse_registry_url("ghcr.io/")->path);
    // the path is a repository name: the error is at its place in the text
    for (auto [text, at] : std::vector<std::pair<const char*, unsigned>>{
             {"ghcr.io/Lab", 8},
             {"https://ghcr.io/lab/Foo", 20},
             {"ghcr.io//lab", 8},
             {"ghcr.io/lab//x", 12}}) {
        INFO(text);
        auto e = uenv::parse_registry_url(text);
        REQUIRE(!e);
        REQUIRE(e.error().loc == at);
    }
}
