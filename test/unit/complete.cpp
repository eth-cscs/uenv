// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_all.hpp>

#include <uenv/complete.h>
#include <uenv/repo_config.h>
#include <uenv/session.h>
#include <util/envvars.h>
#include <util/fs.h>

#include "model_fixtures.h"

namespace {

using strings = std::vector<std::string>;

strings values(const std::vector<uenv::candidate>& c) {
    strings v;
    for (auto& x : c) {
        v.push_back(x.value);
    }
    return v;
}

using fixtures::n;
using kind = uenv::object_record::kind_t;

// a record with the label name/version:release, and the system and the uarch
// as meta, if they are given
uenv::object_record record(const char* name, const char* version,
                           const char* release,
                           std::optional<const char*> system,
                           std::optional<const char*> uarch,
                           kind k = kind::image) {
    uenv::object_record r{.kind = k,
                          .digest = fixtures::digest('a'),
                          .label = {.name = n(name),
                                    .version = n(version),
                                    .release = n(release)}};
    if (system) {
        r.label.meta[uenv::names::system()] = *system;
    }
    if (uarch) {
        r.label.meta[uenv::names::uarch()] = *uarch;
    }
    return r;
}

const std::vector<uenv::object_record> records{
    record("prgenv-gnu", "24.11", "v1", "daint", "gh200"),
    record("prgenv-gnu", "24.11", "v2", "daint", "gh200"),
    record("prgenv-gnu", "24.11", "v1", "eiger", "zen2"),
    record("prgenv-nvfortran", "24.11", "v1", "daint", "gh200"),
    record("netcdf", "4.9", "v1", "eiger", "zen2"),
    // layers
    record("netstack", "1.0", "v1", std::nullopt, "gh200", kind::layer),
    record("prgenv-gnu", "24.11", "v1", std::nullopt, "zen2", kind::layer),
};

const uenv::label_keys keys{};

// a directory tree for path completion, with the working directory set to it
// for the lifetime of the fixture
struct tree {
    std::filesystem::path root;
    std::filesystem::path cwd;

    tree() {
        namespace fs = std::filesystem;
        root = *util::make_temp_dir();
        fs::create_directories(root / "images/old");
        fs::create_directories(root / ".hidden");
        for (auto f : {"images/a.squashfs", "images/b.squashfs",
                       "images/notes.txt", "a.squashfs", ".dot.squashfs"}) {
            std::ofstream(root / f) << "x";
        }
        cwd = fs::current_path();
        fs::current_path(root);
    }
    ~tree() {
        std::filesystem::current_path(cwd);
        std::filesystem::remove_all(root);
    }
};

envvars::state home(const std::filesystem::path& p) {
    envvars::state env;
    env.set("HOME", p.string());
    return env;
}

} // namespace

TEST_CASE("complete_label", "[complete]") {
    using uenv::complete_label;
    const std::optional<std::string> daint = "daint";

    REQUIRE(values(complete_label("", records, daint, keys)) ==
            strings{"prgenv-gnu/24.11:v1", "prgenv-gnu/24.11:v2",
                    "prgenv-nvfortran/24.11:v1"});
    REQUIRE(values(complete_label("prgenv-g", records, daint, keys)) ==
            strings{"prgenv-gnu/24.11:v1", "prgenv-gnu/24.11:v2"});
    REQUIRE(values(complete_label("prgenv-gnu/24.11:v2", records, daint,
                                  keys)) == strings{"prgenv-gnu/24.11:v2"});
    REQUIRE(complete_label("prgenv-gnu/24.11:v2", records, daint, keys)[0]
                .description == "@daint%gh200");
    REQUIRE(values(complete_label("net", records, daint, keys)).empty());

    SECTION("without a system every record is offered once") {
        REQUIRE(values(complete_label("", records, std::nullopt, keys)) ==
                strings{"netcdf/4.9:v1", "prgenv-gnu/24.11:v1",
                        "prgenv-gnu/24.11:v2", "prgenv-nvfortran/24.11:v1"});
    }
    SECTION("@system: every system") {
        REQUIRE(
            values(
                complete_label("prgenv-gnu/24.11:v1@", records, daint, keys)) ==
            strings{"prgenv-gnu/24.11:v1@daint", "prgenv-gnu/24.11:v1@eiger"});
        REQUIRE(values(complete_label("net@", records, daint, keys)).empty());
        REQUIRE(values(complete_label("netcdf/4.9:v1@e", records, daint,
                                      keys)) == strings{"netcdf/4.9:v1@eiger"});
    }
    SECTION("%uarch") {
        REQUIRE(values(complete_label("prgenv-gnu/24.11:v1%", records, daint,
                                      keys)) ==
                strings{"prgenv-gnu/24.11:v1%gh200"});
        REQUIRE(values(complete_label("prgenv-gnu/24.11:v1@eiger%", records,
                                      daint, keys)) ==
                strings{"prgenv-gnu/24.11:v1@eiger%zen2"});
        REQUIRE(values(complete_label("prgenv-gnu/24.11:v1%zen2@", records,
                                      daint, keys)) ==
                strings{"prgenv-gnu/24.11:v1%zen2@eiger"});
    }
    SECTION("the layer marker: the layers") {
        // a layer with no system is offered on each system
        REQUIRE(values(complete_label("+", records, daint, keys)) ==
                strings{"+netstack/1.0:v1", "+prgenv-gnu/24.11:v1"});
        REQUIRE(values(complete_label("+net", records, daint, keys)) ==
                strings{"+netstack/1.0:v1"});
        REQUIRE(complete_label("+net", records, daint, keys)[0].description ==
                "%gh200");
        REQUIRE(values(complete_label("+prgenv-gnu/24.11:v1%", records, daint,
                                      keys)) ==
                strings{"+prgenv-gnu/24.11:v1%zen2"});
        // with no system, a layer has no @system to offer
        REQUIRE(
            values(complete_label("+netstack/1.0:v1@", records, daint, keys))
                .empty());
        REQUIRE(
            values(complete_label("+netcdf", records, daint, keys)).empty());
    }
    SECTION("the label keys") {
        // '@' is the key uarch, and '%' the key system
        const uenv::label_keys swapped{.at = uenv::names::uarch(),
                                       .percent = uenv::names::system()};
        const std::optional<std::string> zen2 = "zen2";
        REQUIRE(values(complete_label("", records, zen2, swapped)) ==
                strings{"netcdf/4.9:v1", "prgenv-gnu/24.11:v1"});
        REQUIRE(
            values(complete_label("netcdf/4.9:v1@", records, zen2, swapped)) ==
            strings{"netcdf/4.9:v1@zen2"});
        REQUIRE(
            values(complete_label("netcdf/4.9:v1%", records, zen2, swapped)) ==
            strings{"netcdf/4.9:v1%eiger"});
    }
    SECTION("text that would be special in SQL is only text") {
        REQUIRE(
            values(complete_label("prgenv_", records, daint, keys)).empty());
        REQUIRE(values(complete_label("%", records, daint, keys)).empty());
        REQUIRE(values(complete_label("'", records, daint, keys)).empty());
    }
}

TEST_CASE("complete_registry_label", "[complete]") {
    using uenv::complete_registry_label;
    const std::optional<std::string> daint = "daint";
    const strings registries{"cscs", "cscs/build", "jfrog"};
    const std::vector<uenv::object_record> build{
        record("prgenv-gnu", "24.11", "1551223269", "daint", "gh200"),
    };
    // the registries whose records have been asked for
    strings asked;
    const uenv::registry_records listing =
        [&](const std::string& r) -> std::vector<uenv::object_record> {
        asked.push_back(r);
        if (r == "cscs") {
            return records;
        }
        if (r == "cscs/build") {
            return build;
        }
        return {};
    };
    const auto complete = [&](std::string_view prefix,
                              const std::optional<std::string>& default_reg) {
        return values(complete_registry_label(prefix, registries, default_reg,
                                              listing, daint, keys));
    };

    SECTION("in the default registry") {
        const std::optional<std::string> cscs = "cscs";
        // nothing typed: the labels in the default registry only
        REQUIRE(complete("", cscs) == strings{"prgenv-gnu/24.11:v1",
                                              "prgenv-gnu/24.11:v2",
                                              "prgenv-nvfortran/24.11:v1"});
        REQUIRE(asked == strings{"cscs"});
        // the registries are offered once something has been typed
        REQUIRE(complete("j", cscs) == strings{"jfrog::"});
        REQUIRE(complete("cscs", cscs) == strings{"cscs/build::", "cscs::"});
        REQUIRE(complete("prgenv-n", cscs) ==
                strings{"prgenv-nvfortran/24.11:v1"});
        REQUIRE(complete("+", cscs) ==
                strings{"+netstack/1.0:v1", "+prgenv-gnu/24.11:v1"});
        // another registry
        REQUIRE(complete("cscs/build::", cscs) ==
                strings{"cscs/build::prgenv-gnu/24.11:1551223269"});
        REQUIRE(complete("cscs::prgenv-gnu/24.11:v1@", cscs) ==
                strings{"cscs::prgenv-gnu/24.11:v1@daint",
                        "cscs::prgenv-gnu/24.11:v1@eiger"});
        REQUIRE(complete("cscs::+n", cscs) ==
                strings{"cscs::+netstack/1.0:v1"});
        REQUIRE(complete("jfrog::", cscs).empty());
    }
    SECTION("the registry first") {
        REQUIRE(complete("", std::nullopt) ==
                strings{"cscs/build::", "cscs::", "jfrog::"});
        REQUIRE(asked.empty());
        REQUIRE(complete_registry_label("", registries, std::nullopt, listing,
                                        daint, keys)[0]
                    .description == "registry");
        REQUIRE(complete("j", std::nullopt) == strings{"jfrog::"});
        REQUIRE(complete("prgenv", std::nullopt).empty());
        REQUIRE(complete("cscs/build::p", std::nullopt) ==
                strings{"cscs/build::prgenv-gnu/24.11:1551223269"});
    }
}

TEST_CASE("complete_registry_destination", "[complete]") {
    const strings registries{"cscs", "jfrog"};
    const std::vector<uenv::object_record> source{
        record("prgenv-gnu", "24.11", "1551223269", "daint", "gh200"),
    };
    const auto complete = [&](std::string_view prefix,
                              const std::vector<uenv::object_record>& from) {
        return values(uenv::complete_registry_destination(prefix, registries,
                                                          from, keys));
    };

    // the registry first
    REQUIRE(complete("", source) == strings{"cscs::", "jfrog::"});
    REQUIRE(complete("j", source) == strings{"jfrog::"});
    // then the name and version of the source, leaving the release to the
    // user
    REQUIRE(complete("cscs::", source) == strings{"cscs::prgenv-gnu/24.11:"});
    REQUIRE(complete("cscs::prgenv-gnu/2", source) ==
            strings{"cscs::prgenv-gnu/24.11:"});
    REQUIRE(complete("cscs::netcdf", source).empty());
    REQUIRE(complete("cscs::prgenv-gnu/24.11:v1", source).empty());
    // then the system and uarch of the source
    REQUIRE(complete("cscs::prgenv-gnu/24.11:v1@", source) ==
            strings{"cscs::prgenv-gnu/24.11:v1@daint%gh200"});
    REQUIRE(complete("cscs::prgenv-gnu/24.11:v1@da", source) ==
            strings{"cscs::prgenv-gnu/24.11:v1@daint%gh200"});
    REQUIRE(complete("cscs::prgenv-gnu/24.11:v1@eiger", source).empty());

    SECTION("a source on several systems") {
        const std::vector<uenv::object_record> sources{
            record("prgenv-gnu", "24.11", "v1", "daint", "gh200"),
            record("prgenv-gnu", "24.11", "v1", "eiger", "zen2"),
        };
        REQUIRE(complete("cscs::", sources) ==
                strings{"cscs::prgenv-gnu/24.11:"});
        REQUIRE(complete("cscs::prgenv-gnu/24.11:v2@", sources) ==
                strings{"cscs::prgenv-gnu/24.11:v2@daint%gh200",
                        "cscs::prgenv-gnu/24.11:v2@eiger%zen2"});
    }
    SECTION("a layer: only the registry") {
        const std::vector<uenv::object_record> layer{
            record("netstack", "1.0", "v1", std::nullopt, "gh200", kind::layer),
        };
        REQUIRE(complete("", layer) == strings{"cscs::", "jfrog::"});
        REQUIRE(complete("cscs::", layer).empty());
    }
    SECTION("no source") {
        REQUIRE(complete("cscs::", {}).empty());
    }
}

TEST_CASE("complete_uenv_list", "[complete]") {
    using uenv::complete_uenv_list;
    const std::optional<std::string> daint = "daint";
    tree t;
    envvars::state env = home(t.root);

    REQUIRE(values(complete_uenv_list("prgenv-n", records, daint, keys, env)) ==
            strings{"prgenv-nvfortran/24.11:v1"});
    SECTION("comma separated") {
        REQUIRE(values(complete_uenv_list("prgenv-gnu/24.11:v1,prgenv-n",
                                          records, daint, keys, env)) ==
                strings{"prgenv-gnu/24.11:v1,prgenv-nvfortran/24.11:v1"});
        REQUIRE(values(complete_uenv_list("prgenv-gnu,./im", records, daint,
                                          keys, env)) ==
                strings{"prgenv-gnu,./images/"});
    }
    SECTION("squashfs files") {
        REQUIRE(values(complete_uenv_list("./", records, daint, keys, env)) ==
                strings{"./a.squashfs", "./images/"});
        REQUIRE(values(complete_uenv_list("./images/", records, daint, keys,
                                          env)) ==
                strings{"./images/a.squashfs", "./images/b.squashfs",
                        "./images/old/"});
        REQUIRE(values(complete_uenv_list("./.", records, daint, keys, env)) ==
                strings{"./../", "./.dot.squashfs", "./.hidden/"});
        REQUIRE(values(complete_uenv_list("~/images/b", records, daint, keys,
                                          env)) ==
                strings{"~/images/b.squashfs"});
        auto abs = (t.root / "images/a").string();
        REQUIRE(values(complete_uenv_list(abs, records, daint, keys, env)) ==
                strings{abs + ".squashfs"});
    }
    SECTION("files when there are no labels") {
        REQUIRE(values(complete_uenv_list("", {}, daint, keys, env)) ==
                strings{"./a.squashfs", "./images/"});
        REQUIRE(values(complete_uenv_list("x", {}, daint, keys, env)).empty());
    }
    SECTION("mount points") {
        REQUIRE(values(complete_uenv_list("prgenv-gnu/24.11:v1:./im", records,
                                          daint, keys, env)) ==
                strings{"prgenv-gnu/24.11:v1:./images/"});
        REQUIRE(values(complete_uenv_list("prgenv-gnu:./images/", records,
                                          daint, keys, env)) ==
                strings{"prgenv-gnu:./images/old/"});
        REQUIRE(values(complete_uenv_list("./a.squashfs:./i", records, daint,
                                          keys, env)) ==
                strings{"./a.squashfs:./images/"});
        REQUIRE(values(complete_uenv_list("x,./a.squashfs:~/", records, daint,
                                          keys, env)) ==
                strings{"x,./a.squashfs:~/images/"});
        REQUIRE(values(complete_uenv_list("+netstack/1.0:v1:./im", records,
                                          daint, keys, env)) ==
                strings{"+netstack/1.0:v1:./images/"});
    }
    SECTION("the layer marker") {
        REQUIRE(values(complete_uenv_list("prgenv-gnu/24.11:v1,+n", records,
                                          daint, keys, env)) ==
                strings{"prgenv-gnu/24.11:v1,+netstack/1.0:v1"});
    }
    SECTION("an alias") {
        REQUIRE(values(complete_uenv_list("dev=prgenv-n", records, daint, keys,
                                          env)) ==
                strings{"dev=prgenv-nvfortran/24.11:v1"});
        REQUIRE(
            values(complete_uenv_list("a,net=+", records, daint, keys, env)) ==
            strings{"a,net=+netstack/1.0:v1", "a,net=+prgenv-gnu/24.11:v1"});
        REQUIRE(values(complete_uenv_list("img=./images/a", records, daint,
                                          keys, env)) ==
                strings{"img=./images/a.squashfs"});
        // not a name: no alias
        REQUIRE(values(complete_uenv_list("./a=", records, daint, keys, env))
                    .empty());
    }
}

TEST_CASE("complete_path", "[complete]") {
    using uenv::complete_path;
    using uenv::path_filter;
    tree t;
    envvars::state env = home(t.root);

    REQUIRE(values(complete_path("", {}, env)) ==
            strings{"a.squashfs", "images/"});
    REQUIRE(values(complete_path("images/", {}, env)) ==
            strings{"images/a.squashfs", "images/b.squashfs",
                    "images/notes.txt", "images/old/"});
    REQUIRE(values(complete_path("images/", {.files = false}, env)) ==
            strings{"images/old/"});
    REQUIRE(values(complete_path("images/", {.glob = "*.txt"}, env)) ==
            strings{"images/notes.txt", "images/old/"});
    REQUIRE(values(complete_path("~", {}, env)) == strings{"~/"});
    REQUIRE(values(complete_path("~/i", {}, env)) == strings{"~/images/"});
    REQUIRE(values(complete_path("~/i", {}, envvars::state{})).empty());
    // variables are expanded to list the directory, and kept in the values
    REQUIRE(values(complete_path("$HOME/i", {}, env)) ==
            strings{"$HOME/images/"});
    REQUIRE(values(complete_path("${HOME}/images/o", {}, env)) ==
            strings{"${HOME}/images/old/"});
    REQUIRE(values(complete_path("missing/", {}, env)).empty());
    REQUIRE(values(complete_path("images/..", {}, env)) ==
            strings{"images/../"});
    REQUIRE(values(complete_path(".", {.files = false}, env)) ==
            strings{"../", ".hidden/"});
}

TEST_CASE("complete_views", "[complete]") {
    using fixtures::my_env;
    using fixtures::py_env;
    using uenv::complete_views;
    const auto session = [](std::vector<uenv::resolved_uenv> uenvs) {
        return uenv::make_session(std::move(uenvs), {}).value();
    };

    SECTION("one uenv: the image views keep their names") {
        const auto s = session({{.source = my_env()}});
        REQUIRE(values(complete_views("", s)) ==
                strings{"dev", "modules", "prgenv-gnu:modules",
                        "prgenv-gnu:prgenv", "tools:tools"});
        REQUIRE(values(complete_views("d", s)) == strings{"dev"});
        REQUIRE(values(complete_views("dev,t", s)) ==
                strings{"dev,tools:tools"});
        REQUIRE(values(complete_views("dev,x", s)).empty());
    }
    SECTION("two uenvs: uenv:view") {
        const auto s = session({{.source = my_env()}, {.source = py_env()}});
        REQUIRE(values(complete_views("", s)) ==
                strings{"my-env:dev", "my-env:modules", "prgenv-gnu:modules",
                        "prgenv-gnu:prgenv", "py-env:py", "pyenv:pyenv",
                        "tools:tools"});
        REQUIRE(values(complete_views("py", s)) ==
                strings{"py-env:py", "pyenv:pyenv"});
    }
    SECTION("the descriptions") {
        auto image = fixtures::make_image(
            "app", {fixtures::prgenv},
            {{n("dev"), uenv::image_view{.description = "the dev view"}}});
        const auto s = session({{.source = image}});
        REQUIRE(complete_views("d", s).at(0).description == "the dev view");
    }
}

TEST_CASE("complete_system", "[complete]") {
    REQUIRE(values(uenv::complete_system("", records, keys)) ==
            strings{"daint", "eiger"});
    REQUIRE(values(uenv::complete_system("e", records, keys)) ==
            strings{"eiger"});
    const uenv::label_keys swapped{.at = uenv::names::uarch(),
                                   .percent = uenv::names::system()};
    REQUIRE(values(uenv::complete_system("", records, swapped)) ==
            strings{"gh200", "zen2"});
}

TEST_CASE("complete_repo", "[complete]") {
    tree t;
    envvars::state env = home(t.root);
    uenv::repo_list repos;
    repos.accumulate(std::vector<uenv::repo_description>{
        {.name = "default", .path = "/repos/default"},
        {.name = "deploy", .path = "/repos/deploy"},
        {.name = "user", .path = "/repos/user"}});

    REQUIRE(values(uenv::complete_repo("de", repos, env)) ==
            strings{"default", "deploy"});
    REQUIRE(uenv::complete_repo("u", repos, env)[0].description ==
            "/repos/user");
    REQUIRE(values(uenv::complete_repo("./", repos, env)) ==
            strings{"./images/"});
    REQUIRE(values(uenv::complete_repo("mine=./i", repos, env)) ==
            strings{"mine=./images/"});
    REQUIRE(values(uenv::complete_repo("user,d", repos, env)) ==
            strings{"user,default", "user,deploy"});
}

TEST_CASE("shell_expand", "[complete]") {
    using uenv::shell_expand;
    envvars::state env;
    env.set("HOME", "/home/user");
    REQUIRE(shell_expand("~", env) == "/home/user");
    REQUIRE(shell_expand("~/repo", env) == "/home/user/repo");
    REQUIRE(shell_expand("~/'a b'", env) == "/home/user/a b");
    // only an unquoted ~ at the start of the word is expanded
    REQUIRE(shell_expand("'~/repo'", env) == "~/repo");
    REQUIRE(shell_expand("\\~/repo", env) == "~/repo");
    REQUIRE(shell_expand("a~/repo", env) == "a~/repo");
    REQUIRE(shell_expand("--repo=~/repo", env) == "--repo=~/repo");
    // ~user is not expanded
    REQUIRE(shell_expand("~user/repo", env) == "~user/repo");
    // variables, outside single quotes
    env.set("SCRATCH", "/scratch/user");
    REQUIRE(shell_expand("$SCRATCH/repo", env) == "/scratch/user/repo");
    REQUIRE(shell_expand("--repo=${SCRATCH}/repo", env) ==
            "--repo=/scratch/user/repo");
    REQUIRE(shell_expand("\"$SCRATCH\"/a", env) == "/scratch/user/a");
    REQUIRE(shell_expand("'$SCRATCH'", env) == "$SCRATCH");
    REQUIRE(shell_expand("\\$SCRATCH", env) == "$SCRATCH");
    REQUIRE(shell_expand("$UNSET/a", env) == "/a");
    REQUIRE(shell_expand("$", env) == "$");
    REQUIRE(shell_expand("$1x", env) == "$1x");
    REQUIRE(shell_expand("${SCRATCH", env) == "${SCRATCH");
    REQUIRE(shell_expand("~/repo", envvars::state{}) == "~/repo");
}

TEST_CASE("shell_unquote", "[complete]") {
    using uenv::shell_unquote;
    REQUIRE(shell_unquote("") == "");
    REQUIRE(shell_unquote("abc") == "abc");
    REQUIRE(shell_unquote("'a b'") == "a b");
    REQUIRE(shell_unquote("\"a b\"") == "a b");
    REQUIRE(shell_unquote("a\\ b") == "a b");
    REQUIRE(shell_unquote("'a\\b'") == "a\\b");
    REQUIRE(shell_unquote("\"a\\\"b\\c\"") == "a\"b\\c");
    REQUIRE(shell_unquote("x'y'\"z\"") == "xyz");
    // incomplete words, as they are typed
    REQUIRE(shell_unquote("'a b") == "a b");
    REQUIRE(shell_unquote("\"a") == "a");
    REQUIRE(shell_unquote("a\\") == "a");
}
