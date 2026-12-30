// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <fstream>
#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>
#include <toml++/toml.hpp>

#include <uenv/repo_config.h>
#include <uenv/settings.h>
#include <util/envvars.h>
#include <util/fs.h>

namespace uenv::impl::v1 {
util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path, const envvars::state&);
} // namespace uenv::impl::v1

namespace uenv::impl::v2 {
util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path, const envvars::state&);

util::expected<config_base, uenv::config_error>
parse_config_toml(const toml::table& input, const envvars::state& calling_env);
} // namespace uenv::impl::v2

namespace uenv {
config_base default_config(const envvars::state& env);
config_base merge(const config_base& lhs, const config_base& rhs);
} // namespace uenv

TEST_CASE("read config files v1", "[settings]") {
    auto exe = util::exe_path();
    if (!exe) {
        SKIP("unable to find path of unit executable");
    }
    auto config_root = exe->parent_path() / "data/config-files";

    using namespace uenv::impl::v1;

    {
        auto result = read_config_file(config_root / "empty", {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(!result->color);
    }
    {
        auto result = read_config_file(config_root / "all", {});
        REQUIRE(result);
        REQUIRE(!result->repos.empty());
        REQUIRE(result->repos.front().path == "/path/to/config");
        REQUIRE(result->color);
        REQUIRE(result->color.value() == false);
    }
    {
        auto result = read_config_file(config_root / "set-repo", {});
        REQUIRE(result);
        REQUIRE(!result->repos.empty());
        REQUIRE(result->repos.front().path == "/path/to/config");
        REQUIRE(!result->color);
    }
    {
        envvars::state env{};
        env.set("HOME", "/users/wombat");
        auto result = read_config_file(config_root / "set-repo-envvar", env);
        REQUIRE(result);
        REQUIRE(!result->repos.empty());
        REQUIRE(result->repos.front().path == "/users/wombat/.uenv");
        REQUIRE(!result->color);
    }

    {
        auto result = read_config_file(config_root / "set-color-true", {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(result->color);
        REQUIRE(result->color.value() == true);
    }
    {
        auto result = read_config_file(config_root / "set-color-false", {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(result->color);
        REQUIRE(result->color.value() == false);
    }

    for (auto fname : {"invalid-key", "invalid-line1", "invalid-line2"}) {
        auto result = read_config_file(config_root / fname, {});
        REQUIRE(!result);
    }
}

TEST_CASE("read config toml", "[settings]") {
    // the location of the test inputs is relative to the path of the current
    // executable
    auto exe = util::exe_path();
    if (!exe) {
        SKIP("unable to find path of unit executable");
    }
    auto config_root = exe->parent_path() / "data/config-files";

    using namespace uenv::impl::v2;
    using namespace std::string_view_literals;

    // check reading from a file
    {
        auto result = read_config_file(config_root / "empty.toml", {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(!result->color);
        REQUIRE(!result->elastic_config);
    }
    {
        auto result = read_config_file(config_root / "all.toml", {});
        REQUIRE(result);
        REQUIRE(!result->repos.empty());
        const auto& repo = result->repos.front();
        REQUIRE(repo.path == "/home/repo");
        REQUIRE(repo.name == "main");
        REQUIRE(result->color);
        REQUIRE(result->color.value() == true);
        REQUIRE(result->elastic_config);
        REQUIRE(result->elastic_config.value() == "https://url/elastic:3000");
    }

    // check parsing of raw toml input
    {
        const auto input = toml::parse("color = true");
        auto result = uenv::impl::v2::parse_config_toml(input, {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(result->color);
        REQUIRE(result->color.value() == true);
        REQUIRE(!result->elastic_config);
    }
    {
        const auto input = toml::parse("color = false");
        auto result = parse_config_toml(input, {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(result->color);
        REQUIRE(result->color.value() == false);
        REQUIRE(!result->elastic_config);
    }

    {
        const std::string_view input = R"(
color=true
[elastic]
url = "https://my-elastic")"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
        REQUIRE(result->color);
        REQUIRE(result->color.value() == true);
        REQUIRE(result->elastic_config);
        REQUIRE(result->elastic_config.value() == "https://my-elastic");
    }
    {
        // registries, with and without a namespace, and the default
        const std::string_view input = R"(
default_registry = 'deploy'
[[registries]]
name = 'deploy'
url = 'jfrog.svc.cscs.ch/uenv'
namespace = 'production/deploy'
[[registries]]
name = 'local'
url = 'http://127.0.0.1:5000')"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(result);
        REQUIRE(result->registries.size() == 2u);
        const auto& deploy = result->registries[0];
        REQUIRE(deploy.name.string() == "deploy");
        // a url with no scheme, as the CSCS deployment writes it, is https
        REQUIRE(deploy.url.string() == "https://jfrog.svc.cscs.ch/uenv");
        REQUIRE(deploy.namespace_path->string() == "production/deploy");
        const auto& local = result->registries[1];
        // an explicit http:// is kept, so that a local registry can be used
        REQUIRE(local.url.string() == "http://127.0.0.1:5000");
        REQUIRE(!local.namespace_path);
        REQUIRE(result->default_registry);
        REQUIRE(result->default_registry->string() == "deploy");
    }
    {
        // the [registry] table of uenv 10 is ignored, with each of its keys:
        // the rest of the file is read
        const std::string_view input = R"(
system_name = 'daint'
[registry]
url = "jfrog.svc.cscs.ch/uenv"
default_namespace = "deploy"
listing_url = "not even a url"
artifactory_url = "not even a url")"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(result);
        REQUIRE(result->registries.empty());
        REQUIRE(result->system_name == "daint");
    }
    {
        // the label keys
        const std::string_view input = R"(
[label]
at = 'cluster'
percent = 'gpu')"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(result);
        REQUIRE(result->label_at->string() == "cluster");
        REQUIRE(result->label_percent->string() == "gpu");
    }
    {
        // the errors name the key
        for (const auto& [body, key] :
             std::vector<std::pair<std::string_view, std::string_view>>{
                 {"[[registries]]\nname='a'\nurl='bad host/uenv'\n",
                  "registries.url"},
                 {"[[registries]]\nname='a'\nurl='file://x/uenv'\n",
                  "http or https"},
                 {"[[registries]]\nname='a'\nurl='a.b'\nnamespace='x//y'\n",
                  "registries.namespace"},
                 {"[[registries]]\nname='a'\nurl='a.b'\nnamespace='x y'\n",
                  "registries.namespace"},
                 // the namespace and the path of the url are repository names
                 {"[[registries]]\nname='a'\nurl='a.b'\nnamespace='Deploy'\n",
                  "lowercase"},
                 {"[[registries]]\nname='a'\nurl='ghcr.io/Lab'\n",
                  "the path of the url"},
                 {"[[registries]]\nname='a b'\nurl='a.b'\n", "registries.name"},
                 {"[[registries]]\nname='a'\nurl='a.b'\ncatalogue='c'\n",
                  "registries.catalogue"},
                 {"[[registries]]\nname='a'\nurl='a.b'\n"
                  "[[registries]]\nname='a'\nurl='c.d'\n",
                  "two times"},
                 {"[[registries]]\nurl='a.b'\n", "registries.name"},
                 {"[[registries]]\nname='a'\n", "registries.url"},
                 {"default_registry = 'a b'\n", "default_registry"},
                 {"[label]\nat = '@'\n", "label.at"},
                 {"[label]\nhash = 'x'\n", "label.hash"},
             }) {
            INFO(body);
            auto result = parse_config_toml(toml::parse(body), {});
            REQUIRE_FALSE(result);
            REQUIRE(result.error().message.find(key) != std::string::npos);
        }
    }
    {
        const std::string_view input = R"(
[[repositories]]
name = "therepo"
path = "/home/bobsmith/.uenvrepo")"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(result);
        REQUIRE(result->repos.size() == 1u);
        REQUIRE(result->repos[0].path == "/home/bobsmith/.uenvrepo");
        REQUIRE(result->repos[0].name == "therepo");
        REQUIRE(!result->color);
        REQUIRE(!result->elastic_config);
    }

    // check variable expansion in repository path
    {
        const std::string_view input = R"(
[[repositories]]
name = "envrepo"
path = "${REPO}/.uenv")"sv;
        auto env = envvars::state{};
        env.set("REPO", "/repopath");
        auto result = parse_config_toml(toml::parse(input), env);
        REQUIRE(result);
        REQUIRE(result->repos.size() == 1u);
        const auto& repo = result->repos.front();
        REQUIRE(repo.path == "/repopath/.uenv");
        REQUIRE(repo.name == "envrepo");
    }

    // check error reporting
    {
        auto result = parse_config_toml(toml::parse("wombat = true"), {});
        REQUIRE(!result);
        REQUIRE(fmt::format("{}", result.error()) ==
                "(line 1) unexpected key 'wombat'");
    }
    {
        const std::string_view input = R"([[repositories]]
path = "/home/bobsmith/.uenvrepo"
home = "hello" # this will be an error")"sv;
        auto result = parse_config_toml(toml::parse(input), {});
        REQUIRE(!result);
        REQUIRE(fmt::format("{}", result.error()) ==
                "(line 3) unexpected key 'home'");
    }
    {
        // parsing of an invalid toml file
        auto result = read_config_file(config_root / "error.toml", {});
        REQUIRE(!result);
    }
}

// malformed documents are reported as a configuration error (or accepted),
// never an assertion failure, a stack overflow or an exception.
TEST_CASE("read config files v2 malformed", "[settings]") {
    using namespace uenv::impl::v2;

    auto dir = util::make_temp_dir().value();
    auto write = [&](const std::string& name, const std::string& body) {
        auto path = dir / name;
        std::ofstream f(path);
        f << body;
        return path;
    };

    {
        // an empty repositories array is valid and adds nothing
        auto result =
            read_config_file(write("empty-repos", "repositories = []\n"), {});
        REQUIRE(result);
        REQUIRE(result->repos.empty());
    }
    {
        // a DEL character where a key is expected
        auto result = read_config_file(write("del", "[\n\x7f"), {});
        REQUIRE(!result);
        REQUIRE(result.error().find("line 1") != std::string::npos);
    }
    {
        // a non-ascii code point in a bare key position
        auto result = read_config_file(write("latin1", "1\xc3\x81\t"), {});
        REQUIRE(!result);
    }
    {
        // a dotted key with more segments than the parser's nesting limit: the
        // nested tables are walked and destroyed recursively, so the depth has
        // to be bounded before it can overflow the stack
        std::string deep = "[";
        for (int i = 0; i < 200000; ++i) {
            deep += "a.";
        }
        deep += "a]\nx = 1\n";
        auto result = read_config_file(write("deep-key", deep), {});
        REQUIRE(!result);
        REQUIRE(result.error().find("dotted key depth") != std::string::npos);

        // the same limit applies to a key-value pair
        std::string deep_kv;
        for (int i = 0; i < 200000; ++i) {
            deep_kv += "a.";
        }
        deep_kv += "a = 1\n";
        REQUIRE(!read_config_file(write("deep-kv", deep_kv), {}));
    }
    {
        // a date-time separator that is not followed by a time, a value that
        // looks like a local date-time written with a space but ends in a
        // comment, and a value terminator where an array element is expected
        for (const auto& body :
             {"url = 1979-05-27Turl07:32:00\n", "a = 1979-05-27T\n",
              "e = 10p7-07-00 5#\n", "a = 1979-05-27 5#\n", "a = [}\n",
              "a = [[[#\n", "a = [1, ]]\n"}) {
            INFO(body);
            REQUIRE(!read_config_file(write("date", body), {}));
        }
    }
    {
        // deeply nested arrays and inline tables are refused by toml++'s
        // nesting limit
        REQUIRE(!read_config_file(
            write("deep-array", "a = " + std::string(100000, '[') +
                                    std::string(100000, ']') + "\n"),
            {}));
    }
    {
        // a repository path the filesystem cannot represent is a config
        // error, not an exception from std::filesystem
        for (const auto& path : {"/" + std::string(5000, 'a'),
                                 "/" + std::string(300, 'a') + "/b"}) {
            auto result = read_config_file(
                write("long-path",
                      "[[repositories]]\nname = 'a'\npath = '" + path + "'\n"),
                {});
            REQUIRE(!result);
            REQUIRE(result.error().find("longer than") != std::string::npos);
        }
    }
    {
        // an unterminated ${ in a path is passed through, not read past the
        // end of the value
        envvars::state env{};
        env.set("HOME", "/users/wombat");
        auto result = read_config_file(
            write("unterminated",
                  "[[repositories]]\nname = 'a'\npath = '${HOME'\n"),
            env);
        REQUIRE(!result);
    }
    {
        // wrong types for every key
        for (const auto& body : {
                 "color = 'yes'\n",
                 "system_name = 1\n",
                 "system_name = ''\n",
                 "repositories = 1\n",
                 "repositories = [1]\n",
                 "[[repositories]]\nname = 1\npath = '/x'\n",
                 "[[repositories]]\nname = 'a'\npath = 1\n",
                 "[[repositories]]\nname = 'a'\n",
                 "[[repositories]]\npath = '/x'\n",
                 "registries = 1\n",
                 "registries = [1]\n",
                 "[[registries]]\nname = 1\nurl = 'a.b'\n",
                 "[[registries]]\nname = 'a'\nurl = 1\n",
                 "[[registries]]\nname = 'a'\nurl = 'a.b'\nnamespace = 1\n",
                 "default_registry = 1\n",
                 "label = 1\n",
                 "[label]\nat = 1\n",
                 "elastic = 'x'\n",
                 "[elastic]\nurl = 1\n",
                 "[elastic]\n",
             }) {
            INFO(body);
            auto result = read_config_file(write("bad", body), {});
            REQUIRE(!result);
            REQUIRE(!result.error().empty());
        }
    }
}

TEST_CASE("repository priority", "[settings]") {
    using namespace uenv::impl::v2;
    using uenv::repo_description;

    auto parse = [](const std::string& body) {
        return parse_config_toml(
            toml::parse("[[repositories]]\nname = 'a'\npath = '/x'\n" + body),
            {});
    };

    {
        auto result = parse("priority = 9\n");
        REQUIRE(result);
        REQUIRE(result->repos.size() == 1u);
        REQUIRE(result->repos[0].priority == 9u);
    }
    {
        auto result = parse("priority = 0\n");
        REQUIRE(result);
        REQUIRE(result->repos[0].priority == 0u);
    }
    {
        auto result = parse("");
        REQUIRE(result);
        REQUIRE(result->repos[0].priority ==
                repo_description::default_priority);
    }
    for (const auto& body :
         {"priority = -1\n", "priority = '9'\n", "priority = 1.5\n",
          "priority = true\n", "priority = 4294967296\n"}) {
        INFO(body);
        auto result = parse(body);
        REQUIRE(!result);
        REQUIRE(result.error().message.find("repository.priority") !=
                std::string::npos);
    }
}

TEST_CASE("default repository", "[settings]") {
    using uenv::repo_description;
    constexpr auto default_priority = repo_description::default_priority - 1;

    // the fallback: $SCRATCH/.uenv-images, then $HOME/.uenv/repo
    {
        envvars::state env{};
        env.set("SCRATCH", "/s");
        env.set("HOME", "/h");
        auto cfg = uenv::default_config(env);
        REQUIRE(cfg.repos.size() == 1u);
        REQUIRE(cfg.repos[0].name == "default");
        REQUIRE(cfg.repos[0].path == "/s/.uenv-images");
        REQUIRE(cfg.repos[0].priority == default_priority);
    }
    {
        envvars::state env{};
        env.set("HOME", "/h");
        auto cfg = uenv::default_config(env);
        REQUIRE(cfg.repos.size() == 1u);
        REQUIRE(cfg.repos[0].name == "default");
        REQUIRE(cfg.repos[0].path == "/h/.uenv/repo");
    }
    {
        auto cfg = uenv::default_config(envvars::state{});
        REQUIRE(cfg.repos.empty());
    }
    // no site-specific locations are chosen from the user or cluster name
    {
        envvars::state env{};
        env.set("USER", "wombat");
        env.set("CLUSTER_NAME", "daint");
        env.set("SCRATCH", "/s");
        auto cfg = uenv::default_config(env);
        REQUIRE(cfg.repos.size() == 1u);
        REQUIRE(cfg.repos[0].path == "/s/.uenv-images");
    }

    // a repository named "default" in a configuration file, with environment
    // variables interpolated, replaces the fallback
    {
        envvars::state env{};
        env.set("USER", "wombat");
        env.set("SCRATCH", "/s");
        const std::string_view input = R"(
[[repositories]]
name = "default"
path = "/ritom/scratch/cscs/${USER}/.uenv-images"
priority = 9
)";
        auto sys = uenv::impl::v2::parse_config_toml(toml::parse(input), env);
        REQUIRE(sys);
        auto cfg = uenv::merge(*sys, uenv::default_config(env));
        REQUIRE(cfg.repos.size() == 1u);
        REQUIRE(cfg.repos[0].name == "default");
        REQUIRE(cfg.repos[0].path == "/ritom/scratch/cscs/wombat/.uenv-images");
        REQUIRE(cfg.repos[0].priority == 9u);
    }
    // a repository with another name is added alongside the default
    {
        envvars::state env{};
        env.set("SCRATCH", "/s");
        const std::string_view input = R"(
[[repositories]]
name = "team"
path = "/store/team"
)";
        auto sys = uenv::impl::v2::parse_config_toml(toml::parse(input), env);
        REQUIRE(sys);
        auto cfg = uenv::merge(*sys, uenv::default_config(env));
        REQUIRE(cfg.repos.size() == 2u);
        REQUIRE(cfg.repos[0].name == "default");
        REQUIRE(cfg.repos[0].path == "/s/.uenv-images");
        REQUIRE(cfg.repos[1].name == "team");
    }
}

TEST_CASE("user_cache_path", "[settings]") {
    envvars::state env;
    REQUIRE(!uenv::user_cache_path(env));
    env.set("HOME", "/home/user");
    REQUIRE(uenv::user_cache_path(env) == "/home/user/.cache/uenv");
    env.set("XDG_CACHE_HOME", "/cache");
    REQUIRE(uenv::user_cache_path(env) == "/cache/uenv");
}

TEST_CASE("registries of the site and the user", "[settings]") {
    auto parse = [](std::string_view text) {
        auto c = uenv::impl::v2::parse_config_toml(toml::parse(text), {});
        REQUIRE(c);
        return *c;
    };
    const auto site = parse(R"(
default_registry = 'deploy'
[label]
at = 'cluster'
[[registries]]
name = 'deploy'
url = 'jfrog.svc.cscs.ch/uenv'
namespace = 'deploy'
[[registries]]
name = 'build'
url = 'jfrog.svc.cscs.ch/uenv'
namespace = 'build')");
    const auto user = parse(R"(
[label]
percent = 'gpu'
[[registries]]
name = 'build'
url = 'ghcr.io/lab'
[[registries]]
name = 'mine'
url = 'localhost:5000')");

    // the user is the more specific layer
    auto merged = uenv::merge(user, site);
    REQUIRE(merged.registries.size() == 3u);
    auto find = [&](std::string_view name) {
        auto it = std::ranges::find_if(merged.registries, [&](auto& r) {
            return r.name.string() == name;
        });
        REQUIRE(it != merged.registries.end());
        return *it;
    };
    REQUIRE(find("deploy").url.string() == "https://jfrog.svc.cscs.ch/uenv");
    // the entry of the user replaces the entry of the site, with its
    // namespace
    REQUIRE(find("build").url.string() == "https://ghcr.io/lab");
    REQUIRE(!find("build").namespace_path);
    // a loopback host with no scheme is http
    REQUIRE(find("mine").url.string() == "http://localhost:5000");
    REQUIRE(merged.default_registry->string() == "deploy");

    // each label key comes from the layer that sets it
    auto cfg = uenv::generate_configuration(merged);
    REQUIRE(cfg.registries == merged.registries);
    REQUIRE(cfg.default_registry == merged.default_registry);
    REQUIRE(cfg.label.at.string() == "cluster");
    REQUIRE(cfg.label.percent.string() == "gpu");

    // with no [label], the keys are system and uarch
    auto plain = uenv::generate_configuration(uenv::config_base{});
    REQUIRE(plain.label.at.string() == "system");
    REQUIRE(plain.label.percent.string() == "uarch");
    REQUIRE(plain.registries.empty());
    REQUIRE(!plain.default_registry);
}

TEST_CASE("referrers", "[settings]") {
    using uenv::referrer_op;
    using uenv::referrer_subject;
    auto parse = [](std::string_view text) {
        return uenv::impl::v2::parse_config_toml(toml::parse(text), {});
    };
    const auto site = parse(R"(
[[referrers]]
name          = 'uenv/sbom'
artifact_type = 'application/spdx+json'
subjects      = ['layer']
travel        = ['copy', 'compose']
fan_out       = true

[[referrers]]
name          = 'uenv/status'
artifact_type = 'application/vnd.uenv.status.v1+json'
subjects      = ['image', 'layer']
travel        = []
fan_out       = false)");
    REQUIRE(site);
    REQUIRE(site->referrers.size() == 2u);
    const auto& sbom = site->referrers[0];
    REQUIRE(sbom.name == "uenv/sbom");
    REQUIRE(sbom.artifact_type == "application/spdx+json");
    REQUIRE(sbom.subjects == std::set{referrer_subject::layer});
    REQUIRE(sbom.travel == std::set{referrer_op::copy, referrer_op::compose});
    REQUIRE(sbom.fan_out);
    const auto& status = site->referrers[1];
    REQUIRE(status.subjects ==
            std::set{referrer_subject::image, referrer_subject::layer});
    REQUIRE(status.travel.empty());
    REQUIRE(!status.fan_out);

    // the rules reach the configuration
    auto cfg = uenv::generate_configuration(*site);
    REQUIRE(cfg.referrers == site->referrers);
    // a layer with no rules does not remove the rules of a layer below it
    REQUIRE(uenv::merge(uenv::config_base{}, *site).referrers ==
            site->referrers);

    // a rule, with one key changed or removed
    auto rule = [](std::string_view name, std::string_view type,
                   std::string_view subjects, std::string_view travel,
                   std::string_view fan_out) {
        std::string out = "[[referrers]]\n";
        for (auto [key, value] :
             {std::pair{"name", name}, std::pair{"artifact_type", type},
              std::pair{"subjects", subjects}, std::pair{"travel", travel},
              std::pair{"fan_out", fan_out}}) {
            if (!value.empty()) {
                out += fmt::format("{} = {}\n", key, value);
            }
        }
        return out;
    };
    const std::string_view n = "'a/b'";
    const std::string_view t = "'a/b'";
    const std::string_view s = "['image']";
    const std::string_view tr = "['copy']";
    const std::string_view f = "false";
    REQUIRE(parse(rule(n, t, s, tr, f)));
    for (auto [text, error] :
         std::initializer_list<std::pair<std::string, std::string_view>>{
             {rule("", t, s, tr, f), "referrers.name is not defined"},
             {rule(n, "", s, tr, f), "referrers.artifact_type is not defined"},
             {rule(n, t, "", tr, f), "referrers.subjects is not defined"},
             {rule(n, t, s, "", f), "referrers.travel is not defined"},
             {rule(n, t, s, tr, ""), "referrers.fan_out is not defined"},
             {rule("'a//b'", t, s, tr, f), "referrers.name 'a//b'"},
             {rule("'a b'", t, s, tr, f), "referrers.name 'a b'"},
             {rule("3", t, s, tr, f), "referrers.name must be a string"},
             {rule(n, "'json'", s, tr, f), "not a valid media type"},
             {rule(n, t, "[]", tr, f), "referrers.subjects of 'a/b' is empty"},
             {rule(n, t, "['index']", tr, f),
              "'index' is not one of image, layer"},
             {rule(n, t, s, "['pull']", f),
              "'pull' is not one of copy, compose"},
             {rule(n, t, s, "'copy'", f), "must be an array of strings"},
             {rule(n, t, s, "[1]", f), "must be an array of strings"},
             {rule(n, t, s, tr, "'no'"), "fan_out must be boolean"},
             {rule(n, t, s, tr, f) + "colour = 'red'\n",
              "unexpected key 'referrers.colour'"},
             {rule(n, t, s, tr, f) + rule(n, "'c/d'", s, tr, f),
              "the referrer 'a/b' is defined two times"},
             {rule(n, t, s, tr, f) + rule("'c'", t, s, tr, f),
              "the referrers 'a/b' and 'c' have the same artifact_type"},
             {"referrers = 'x'\n", "referrers must be an array of tables"},
             {"referrers = [1]\n", "each entry of referrers must be a table"},
         }) {
        CAPTURE(text);
        auto c = parse(text);
        REQUIRE(!c);
        REQUIRE_THAT(c.error().message,
                     Catch::Matchers::ContainsSubstring(std::string{error}));
    }
}

TEST_CASE("referrers in the configuration of a user are ignored",
          "[settings]") {
    auto dir = util::make_temp_dir().value();
    std::filesystem::create_directories(dir / "uenv");
    {
        std::ofstream f(dir / "uenv" / "config.toml");
        f << R"([[referrers]]
name          = 'uenv/sbom'
artifact_type = 'application/spdx+json'
subjects      = ['layer']
travel        = ['copy']
fan_out       = false
)";
    }
    envvars::state env;
    env.set("XDG_CONFIG_HOME", dir.string());
    auto cfg = uenv::load_config({}, std::nullopt, env,
                                 uenv::user_config_mode::read_only);
    REQUIRE(cfg);
    REQUIRE(std::ranges::none_of(
        cfg->referrers, [](const auto& r) { return r.name == "uenv/sbom"; }));
    REQUIRE(std::ranges::any_of(cfg->warnings, [](const auto& w) {
        return w.find("[[referrers]]") != std::string::npos;
    }));
}
