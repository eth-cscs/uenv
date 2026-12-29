// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <uenv/concretise.h>
#include <uenv/environment.h>
#include <uenv/repo_config.h>
#include <uenv/session.h>
#include <uenv/store.h>
#include <util/envvars.h>
#include <util/fs.h>

#include "model_fixtures.h"
#include "store_fixtures.h"

using namespace fixtures;
using uenv::session_entry;
using uenv::session_request;
using kind = uenv::session_entry::kind_t;

namespace {

uenv::resolved_uenv uenv_of(uenv::image_or_layer x,
                            std::optional<const char*> alias = {},
                            std::optional<const char*> mount = {},
                            std::optional<std::string> repo = {}) {
    uenv::resolved_uenv it{.source = std::move(x), .repo = std::move(repo)};
    if (alias) {
        it.alias = n(*alias);
    }
    if (mount) {
        it.mount = mp(*mount);
    }
    return it;
}

// the entries of the session of the list, with the views and the default views
std::vector<session_entry> entries(std::vector<uenv::resolved_uenv> uenvs,
                                   std::vector<uenv::view_request> views = {}) {
    const auto s = uenv::make_session(uenvs, {}).value();
    const auto c = uenv::concretise(s, views, true).value();
    return uenv::session_entries(uenvs, s, c);
}

std::vector<std::string> names(const std::vector<uenv::view_request>& v) {
    std::vector<std::string> out;
    for (const auto& x : v) {
        out.push_back(format_as(x));
    }
    return out;
}

using strings = std::vector<std::string>;

// the telemetry of the session of the list, with the views and the default
// views
std::vector<uenv::telemetry_data>
telemetry(std::vector<uenv::resolved_uenv> uenvs,
          std::vector<uenv::view_request> views = {}) {
    const auto s = uenv::make_session(uenvs, {}).value();
    const auto c = uenv::concretise(s, views, true).value();
    const session_request request{
        .uenv = "the list", .view = "the views", .repo = std::nullopt};
    return uenv::session_telemetry(uenv::session_entries(uenvs, s, c), s, c,
                                   request);
}

session_entry::layer_t layer_of(const char* alias, const char* label,
                                const char* mount) {
    return {.alias = n(alias), .label = label, .mount = mp(mount)};
}

} // namespace

TEST_CASE("environment: the request of a session", "[uenv_environment]") {
    SECTION("to and from JSON") {
        const session_request r{
            .uenv = "solver-viz,+gdb", .view = "viz", .repo = std::nullopt};
        REQUIRE(uenv::to_string(r) ==
                R"({"repo":null,"uenv":"solver-viz,+gdb","view":"viz"})");
        REQUIRE(uenv::parse_session_request(uenv::to_string(r)) == r);
        const session_request all{.uenv = "a", .view = "b", .repo = "/r"};
        REQUIRE(uenv::parse_session_request(uenv::to_string(all)) == all);
    }
    SECTION("an option that is absent is null") {
        auto r = uenv::parse_session_request(R"({"uenv": "app"})");
        REQUIRE(r);
        REQUIRE(*r == session_request{.uenv = "app"});
    }
    SECTION("errors") {
        for (const auto* text :
             {"", "[]", "{}", R"({"uenv": 1})", R"({"uenv": "a", "view": 2})",
              R"({"uenv": "a")"}) {
            CAPTURE(text);
            auto r = uenv::parse_session_request(text);
            REQUIRE_FALSE(r);
            REQUIRE((r.error().starts_with("invalid request: ") ||
                     r.error() == "the request is not a JSON object"));
        }
    }
    SECTION("text that does not parse") {
        for (const auto& [text, error] :
             std::vector<std::pair<const char*, const char*>>{
                 {R"({"uenv": "%%%"})", "invalid uenv list '%%%': "},
                 {R"({"uenv": ""})", "invalid uenv list '': "},
                 {R"({"uenv": "a", "view": "a:b:c"})",
                  "invalid view 'a:b:c': "},
                 {R"({"uenv": "a", "view": ""})", "invalid view '': "},
                 {R"({"uenv": "a", "repo": "a b"})", "invalid repo 'a b': "}}) {
            CAPTURE(text);
            auto r = uenv::parse_session_request(text);
            REQUIRE_FALSE(r);
            REQUIRE(r.error().starts_with(error));
        }
    }
    SECTION("the text is kept as it is") {
        const session_request r{.uenv = "x=app/1.0:v1,+./tool.squashfs:/t",
                                .view = "x:app,tool",
                                .repo = "default,/scratch/repo"};
        REQUIRE(uenv::parse_session_request(uenv::to_string(r)) == r);
    }
    SECTION("from the environment") {
        envvars::state env{};
        REQUIRE_FALSE(uenv::request_from_env(env));
        env.set("UENV_REQUEST", R"({"uenv": "app", "view": null})");
        REQUIRE(uenv::request_from_env(env) == session_request{.uenv = "app"});
        // not valid: ignored
        env.set("UENV_REQUEST", "app");
        REQUIRE_FALSE(uenv::request_from_env(env));
    }
}

TEST_CASE("environment: the entries of a session", "[uenv_environment]") {
    SECTION("one image") {
        const auto e = entries({uenv_of(my_env(), {}, {}, "default:/repo")});
        REQUIRE(e == std::vector<session_entry>{
                         {.name = n("my-env"),
                          .kind = kind::image,
                          .label = "my-env/1.0:v1",
                          .repo = "default:/repo",
                          .layers = {layer_of("prgenv-gnu", "prgenv-gnu/1.0:v1",
                                              "/user-environment"),
                                     layer_of("tools", "tools/1.0:v1",
                                              "/user-environment/tools")},
                          .views = {{.name = n("dev")}}}});
    }
    SECTION("a layer, and a squashfs file") {
        const auto file = make_layer({.name = "app",
                                      .mount = "/user-environment",
                                      .file = "/images/app.squashfs"});
        const auto e = entries(
            {uenv_of(file, "app"),
             uenv_of(make_layer(tools), "t", "/opt/tools", "default:/repo")});
        REQUIRE(e.size() == 2u);
        REQUIRE(e[0].name == n("app"));
        REQUIRE(e[0].kind == kind::file);
        REQUIRE(e[0].label == "/images/app.squashfs");
        REQUIRE_FALSE(e[0].digest);
        REQUIRE_FALSE(e[0].repo);
        REQUIRE(e[0].layers == std::vector{layer_of("app", "app/1.0:v1",
                                                    "/user-environment")});
        REQUIRE(e[0].views.empty());
        REQUIRE(e[1].kind == kind::layer);
        REQUIRE(e[1].label == "tools/1.0:v1");
        REQUIRE(e[1].digest == digest('d'));
        REQUIRE(e[1].repo == "default:/repo");
        // the layer is at the mount point of the list, and its view is in
        // the session as t:tools
        REQUIRE(e[1].layers ==
                std::vector{layer_of("t", "tools/1.0:v1", "/opt/tools")});
        REQUIRE(names(e[1].views) == strings{"tools"});
    }
    SECTION("a layer view of a layer of an image") {
        const auto e =
            entries({uenv_of(my_env())},
                    {{.prefix = n("prgenv-gnu"), .name = n("modules")},
                     {.name = n("modules")}});
        // the view of the layer, and the view of the image of the same name
        REQUIRE(names(e[0].views) == strings{"prgenv-gnu:modules", "modules"});
        // with two uenvs, the views of an image have the name of the uenv in
        // the session, and the entry has the name of the view
        const auto two =
            entries({uenv_of(my_env(), "env"), uenv_of(make_layer(gdb), "g")},
                    {{.prefix = n("env"), .name = n("modules")},
                     {.prefix = n("prgenv-gnu"), .name = n("prgenv")}});
        REQUIRE(names(two[0].views) == strings{"modules", "prgenv-gnu:prgenv"});
        REQUIRE(names(two[1].views) == strings{"gdb"});
    }
    SECTION("two images that share a layer") {
        const auto e = entries({uenv_of(py_env()), uenv_of(dbg_env())});
        REQUIRE(e.size() == 2u);
        // the base is in both
        REQUIRE(e[0].layers.front() == layer_of("prgenv-gnu",
                                                "prgenv-gnu/1.0:v1",
                                                "/user-environment"));
        REQUIRE(e[1].layers.front() == e[0].layers.front());
        REQUIRE(names(e[0].views) == strings{"py"});
        REQUIRE(names(e[1].views) == strings{"dbg"});
    }
}

TEST_CASE("environment: UENV_SESSION", "[uenv_environment]") {
    const std::vector<session_entry> in{
        {.name = n("solver-viz"),
         .kind = kind::image,
         .label = "solver-viz/1.0:v1",
         .digest = digest('a'),
         .repo = "default:/repo",
         .layers = {layer_of("base", "base/1.0:v1", "/user-environment")},
         .views = {{.name = n("viz")},
                   {.prefix = n("base"), .name = n("modules")}}},
        {.name = n("app"),
         .kind = kind::file,
         .label = "/images/app.squashfs",
         .layers = {layer_of("app", "app", "/ue")}}};
    SECTION("to and from JSON") {
        const auto text = uenv::to_string(in);
        REQUIRE(text.starts_with(fmt::format(
            R"([{{"digest":"{}","kind":"image","label":)"
            R"("solver-viz/1.0:v1","layers":[{{"alias":"base",)"
            R"("label":"base/1.0:v1","mount":"/user-environment"}}],)"
            R"("name":"solver-viz","repo":"default:/repo",)"
            R"("views":["viz","base:modules"]}},)",
            digest('a').string())));
        REQUIRE(uenv::parse_session_entries(text) == in);
        REQUIRE(uenv::parse_session_entries("[]") ==
                std::vector<session_entry>{});
    }
    SECTION("errors") {
        const auto good = nlohmann::json::parse(uenv::to_string(in));
        auto changed = [&](auto&& f) {
            auto j = good;
            f(j[0]);
            return uenv::parse_session_entries(j.dump());
        };
        for (auto r :
             {uenv::parse_session_entries("{}"),
              uenv::parse_session_entries("[1]"),
              changed([](auto& e) { e["kind"] = "other"; }),
              changed([](auto& e) { e["name"] = "a b"; }),
              changed([](auto& e) { e["digest"] = "sha256:x"; }),
              changed([](auto& e) { e["layers"][0]["mount"] = "rel"; }),
              changed([](auto& e) { e["views"] = {1}; }),
              changed([](auto& e) { e["views"] = {"a:b:c"}; }),
              changed([](auto& e) { e.erase("label"); })}) {
            REQUIRE_FALSE(r);
            REQUIRE((r.error().starts_with("invalid session: ") ||
                     r.error() == "the session is not a JSON array"));
        }
    }
}

TEST_CASE("environment: UENV_TELEMETRY", "[uenv_environment]") {
    SECTION("one entry for each layer, with the first item that has it") {
        const auto t = telemetry(
            {uenv_of(py_env(), {}, {}, "default:/repo"), uenv_of(dbg_env())});
        REQUIRE(t.size() == 3u);
        const auto& base = t[0];
        REQUIRE(base.name == "prgenv-gnu");
        REQUIRE(base.label == "prgenv-gnu/1.0:v1");
        REQUIRE(base.mount == "/user-environment");
        REQUIRE(base.sqfs == "/images/prgenv-gnu.squashfs");
        REQUIRE(base.digest == digest('a').hex());
        // the view py loads prgenv-gnu:prgenv, and dbg only gdb:gdb
        REQUIRE(base.views == strings{"prgenv"});
        REQUIRE(base.item == "py-env");
        REQUIRE(base.item_kind == "image");
        REQUIRE(base.item_label == "py-env/1.0:v1");
        REQUIRE_FALSE(base.item_digest);
        REQUIRE(base.item_repo == "default:/repo");
        REQUIRE(base.request_uenv == "the list");
        REQUIRE(base.request_view == "the views");
        REQUIRE_FALSE(base.request_repo);
        strings names, items;
        for (const auto& e : t) {
            names.push_back(e.name);
            items.push_back(*e.item);
        }
        REQUIRE(names == strings{"prgenv-gnu", "pyenv", "gdb"});
        REQUIRE(items == strings{"py-env", "py-env", "dbg-env"});
        REQUIRE(t[2].views == strings{"gdb"});
        REQUIRE_FALSE(t[2].item_repo);
        // the entries are valid UENV_TELEMETRY
        const auto back = uenv::parse_telemetry(uenv::to_string(t));
        REQUIRE(back);
        REQUIRE(back->size() == 3u);
        REQUIRE((*back)[0].item_repo == "default:/repo");
    }
    SECTION("a layer view that two views load is in the entry once") {
        const auto t =
            telemetry({uenv_of(my_env())},
                      {{.name = n("dev")},
                       {.name = n("modules")},
                       {.prefix = n("prgenv-gnu"), .name = n("prgenv")}});
        REQUIRE(t[0].name == "prgenv-gnu");
        REQUIRE(t[0].views == strings{"prgenv", "modules"});
        REQUIRE(t[1].views == strings{"tools"});
    }
    SECTION("a layer and a squashfs file") {
        const auto file = make_layer({.name = "app",
                                      .mount = "/user-environment",
                                      .file = "/images/app.squashfs"});
        const auto t =
            telemetry({uenv_of(file), uenv_of(make_layer(tools), "t")});
        REQUIRE(t.size() == 2u);
        REQUIRE(t[0].item_kind == "file");
        REQUIRE(t[0].item_label == "/images/app.squashfs");
        REQUIRE_FALSE(t[0].digest);
        REQUIRE_FALSE(t[0].item_digest);
        REQUIRE(t[1].name == "t");
        REQUIRE(t[1].item == "t");
        REQUIRE(t[1].item_kind == "layer");
        REQUIRE(t[1].item_digest == digest('d').string());
        REQUIRE(t[1].views == strings{"tools"});
    }
}

TEST_CASE("environment: in a session, and the variables for a setuid program",
          "[uenv_environment]") {
    envvars::state env;
    REQUIRE_FALSE(uenv::in_uenv_session(env));
    env.set("UENV_MOUNT_LIST", "/a.squashfs:/ue");
    REQUIRE_FALSE(uenv::in_uenv_session(env));
    env.set("UENV_VIEW", "/ue:a:v");
    REQUIRE(uenv::in_uenv_session(env));

    env.set("LD_LIBRARY_PATH", "/lib");
    env.set("TMPDIR", "/tmp/x");
    env.set("PATH", "/bin");
    uenv::forward_unsecure_variables(env, "FWD_");
    REQUIRE(env.get("FWD_LD_LIBRARY_PATH") == "/lib");
    REQUIRE(env.get("FWD_TMPDIR") == "/tmp/x");
    REQUIRE(env.get("LD_LIBRARY_PATH") == "/lib");
    REQUIRE_FALSE(env.get("FWD_PATH"));
    REQUIRE_FALSE(env.get("FWD_UENV_VIEW"));
    REQUIRE(env.variables().size() == 7u);
}

namespace {

namespace fs = std::filesystem;

// the squashfs files that the test setup makes, or nothing
std::optional<fs::path> standalone() {
    auto exe = util::exe_path();
    if (!exe) {
        return std::nullopt;
    }
    auto p = exe->parent_path() / "data/sqfs/apptool/standalone";
    if (!fs::is_regular_file(p / "app43.squashfs")) {
        return std::nullopt;
    }
    return p;
}

uenv::repo_list repos_of(std::vector<uenv::repo_description> v) {
    uenv::repo_list l;
    l.accumulate(v);
    return l;
}

uenv::session_options options_of(std::string uenv,
                                 std::optional<std::string> view = {}) {
    return {.request = {.uenv = std::move(uenv), .view = std::move(view)}};
}

} // namespace

TEST_CASE("environment: prepare_session", "[uenv_environment]") {
    auto data = standalone();
    if (!data) {
        SKIP("the squashfs images of the tests are not there");
    }
    const auto app = (*data / "app43.squashfs").string();
    const auto tool = (*data / "tool.squashfs").string();
    const auto dir = util::make_temp_dir().value();
    // a v1 repository that the user can write: open_stores refuses it
    fs::create_directories(dir / "v1");
    std::ofstream(dir / "v1" / "index.db") << "";
    const auto v1 = repos_of({{.name = "v1", .path = dir / "v1"}});

    envvars::state calling;
    calling.set("PATH", "/bin");
    calling.set("LD_LIBRARY_PATH", "/lib");
    calling.set("UENV_LABEL", "old");
    calling.set("UENV_REPO", "old");

    SECTION("squashfs files: the repositories are not opened") {
        const auto opts = options_of(fmt::format("{},{}", app, tool), "app");
        auto p = uenv::prepare_session(opts, v1, std::nullopt, calling, "FWD_");
        REQUIRE(p);
        REQUIRE(p->mounts.size() == 2u);
        REQUIRE(p->mounts[0] == app + ":/user-environment");
        REQUIRE(p->errors.empty());
        const auto& env = p->environment;
        REQUIRE(env.get("PATH") == "/user-environment/env/app/bin:/bin");
        REQUIRE(env.get("UENV_MOUNT_LIST") ==
                fmt::format("{},{}", p->mounts[0], p->mounts[1]));
        // app, then the default view of tool
        REQUIRE(env.get("UENV_VIEW") == "app:app,tool:defaultwombat");
        REQUIRE(env.get("WOMBAT") == "soup");
        REQUIRE(uenv::parse_session_request(*env.get("UENV_REQUEST")) ==
                opts.request);
        auto entries = uenv::parse_session_entries(*env.get("UENV_SESSION"));
        REQUIRE(entries);
        REQUIRE(entries->size() == 2u);
        REQUIRE((*entries)[0].kind == kind::file);
        REQUIRE((*entries)[0].label == app);
        auto t = uenv::parse_telemetry(*env.get("UENV_TELEMETRY"));
        REQUIRE(t);
        REQUIRE(t->size() == 2u);
        REQUIRE((*t)[0].views == strings{"app"});
        REQUIRE((*t)[0].request_view == "app");
        REQUIRE(p->telemetry.size() == 2u);
        REQUIRE_FALSE(env.get("UENV_LABEL"));
        REQUIRE_FALSE(env.get("UENV_REPO"));
        REQUIRE(env.get("FWD_LD_LIBRARY_PATH") == "/lib");
        REQUIRE(uenv::in_uenv_session(env));
        // the calling environment does not change
        REQUIRE(calling.get("PATH") == "/bin");
    }
    SECTION("no default view, and no forward") {
        auto opts = options_of(tool);
        opts.use_default_views = false;
        auto p = uenv::prepare_session(opts, v1, std::nullopt, calling,
                                       std::nullopt);
        REQUIRE(p);
        REQUIRE(p->environment.get("UENV_VIEW") == "");
        REQUIRE_FALSE(p->environment.get("WOMBAT"));
        REQUIRE(p->environment.get("PATH") == "/bin");
        REQUIRE_FALSE(p->environment.get("FWD_LD_LIBRARY_PATH"));
        REQUIRE(uenv::in_uenv_session(p->environment));
    }
    SECTION("the values of the views read the calling environment") {
        calling.set("USER", "bob");
        // a value of the calling environment is not expanded
        calling.set("PATH", "${@USER@}");
        auto p = uenv::prepare_session(options_of(tool, "wombat,tool"), v1,
                                       std::nullopt, calling, std::nullopt);
        REQUIRE(p);
        REQUIRE(p->environment.get("WOMBAT") == "soup for bob");
        REQUIRE(p->environment.get("PATH") ==
                "/user-tools/env/tool/bin:${@USER@}");
        REQUIRE(p->warnings.empty());
        REQUIRE(p->errors.empty());
    }
    SECTION("the report of the patches: the session starts") {
        auto p = uenv::prepare_session(options_of(tool, "wombat"), v1,
                                       std::nullopt, calling, std::nullopt);
        REQUIRE(p);
        REQUIRE(p->environment.get("WOMBAT") == "soup for ");
        REQUIRE(p->warnings ==
                strings{"the variable USER is not set: it is replaced with "
                        "an empty string"});
        // a meta/env.json next to the squashfs file comes first
        fs::copy_file(app, dir / "store.squashfs");
        fs::create_directories(dir / "meta");
        std::ofstream(dir / "meta" / "env.json") << R"({
            "name": "broken", "mount": "/user-environment", "description": "",
            "views": {"v": {"root": "/user-environment", "env": {
                "version": 1, "type": "augment",
                "values": {"list": {}, "scalar": {"B": "a${@USER"}}}}}})";
        p = uenv::prepare_session(
            options_of((dir / "store.squashfs").string(), "v"), v1,
            std::nullopt, calling, std::nullopt);
        REQUIRE(p);
        REQUIRE(p->environment.get("B") == "a");
        REQUIRE(p->errors.size() == 1u);
        REQUIRE(p->errors[0].starts_with("the value 'a${@USER' has '${@'"));
    }
    SECTION("errors") {
        auto error = [&](uenv::session_options opts,
                         const uenv::repo_list& repos) {
            auto p = uenv::prepare_session(opts, repos, std::nullopt, calling,
                                           std::nullopt);
            REQUIRE_FALSE(p);
            return p.error();
        };
        REQUIRE(error(options_of(""), v1).starts_with("invalid list of uenv"));
        REQUIRE(error(options_of(app, "a:b:c"), v1)
                    .starts_with("invalid --view 'a:b:c': "));
        REQUIRE(error(options_of(app, "none"), v1)
                    .starts_with("'none' is not a view of the session"));
        // a label opens the repositories
        REQUIRE(error(options_of("app"), v1)
                    .starts_with(fmt::format("the repository {} is out of date",
                                             (dir / "v1").string())));
    }
}

TEST_CASE("environment: prepare_session of a layer in a repository",
          "[uenv_environment]") {
    const auto dir = util::make_temp_dir().value();
    auto s = uenv::store::create(dir / "repo").value();
    const auto base =
        fixtures::put_layer(s, dir, "base", "/user-environment", "base fs");
    REQUIRE(s.add({}, *base.digest()));
    const auto repos = repos_of({{.name = "default", .path = dir / "repo"}});
    const auto blob = s.blob_file(*base.store.digest).value();

    SECTION("the layer") {
        auto p = uenv::prepare_session(options_of("+base"), repos, std::nullopt,
                                       {}, std::nullopt);
        REQUIRE(p);
        REQUIRE(p->mounts == strings{blob.string() + ":/user-environment"});
        auto e =
            uenv::parse_session_entries(*p->environment.get("UENV_SESSION"));
        REQUIRE(e);
        REQUIRE(e->at(0).kind == kind::layer);
        REQUIRE(e->at(0).repo ==
                fmt::format("default:{}", (dir / "repo").string()));
    }
    SECTION("a warning of the session") {
        // base is not relocatable: --force makes the move a warning
        auto opts = options_of("+base:/opt/base");
        REQUIRE_FALSE(
            uenv::prepare_session(opts, repos, std::nullopt, {}, std::nullopt));
        opts.rules.force = true;
        auto p =
            uenv::prepare_session(opts, repos, std::nullopt, {}, std::nullopt);
        REQUIRE(p);
        REQUIRE(p->mounts == strings{blob.string() + ":/opt/base"});
        REQUIRE(p->warnings.size() == 1u);
        REQUIRE(p->errors.empty());
    }
    SECTION("a squashfs file that is missing") {
        fs::remove(blob);
        auto p = uenv::prepare_session(options_of("+base"), repos, std::nullopt,
                                       {}, std::nullopt);
        REQUIRE_FALSE(p);
        REQUIRE(p.error() ==
                fmt::format("the squashfs file {} of the layer 'base' does "
                            "not exist",
                            blob.string()));
    }
}
